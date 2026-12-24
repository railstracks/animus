#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace animus::kernel::calls {

/// Audio-out pipeline for the calls lane (#338, Calls Tier 1 ticket 5).
///
/// TTS WAV in → parse (16-bit PCM or 32-bit float, mono or stereo, any
/// source rate from 8 to 96 kHz) → resample to 48 kHz mono
/// (windowed-sinc polyphase) →
/// 20 ms frames (960 samples) → Opus encode (VOIP mode, 48 kHz mono —
/// decision 6) → paced frames out, one per 20 ms of speech.
///
/// Cortex-shaped seams (decision 1): the frame sink, the clock, the
/// sleeper and the abort check are callbacks — the pipeline holds no
/// track and no thread, and never touches signaling. Offline tests
/// drive a fake clock; the adapter wires the audio track and a steady
/// clock.
///
/// `say` is blocking by design (#338, Dec 9): Play() returns when the
/// last frame has been sent and has had its 20 ms to play out, so nothing
/// is ever queued and there is no playback queue to cancel. The one early
/// exit is the abort check — the call ended — which stops between frames.
///
/// Threading: not internally synchronized. Prepare() touches no shared
/// state; Play() blocks its caller for the phrase duration.
struct AudioOutConfig {
    static constexpr int kSampleRate = 48000;  // decision 6: Opus at 48 kHz
    static constexpr int kFrameMs = 20;        // decision 6: 20 ms frames
    static constexpr int kFrameSamples =       // 960
        kSampleRate * kFrameMs / 1000;

    /// Opus bitrate target for mono speech, bits per second. The encoder
    /// runs VBR: it spends far less on silence and averages near this, so
    /// a relayed call stays predictable.
    int bitrate_bps = 48000;
    /// Resampler filter half-length in source samples. 48 keeps the
    /// passband flat to 10 kHz from a 22.05 kHz source and takes a
    /// source-Nyquist signal 49 dB down (AudioOutPipelineTests).
    int resampler_half_taps = 48;
};

/// PCM read from a TTS WAV. `error` is empty on success and names the
/// defect otherwise; a failed parse never carries samples.
struct WavPcm {
    int sample_rate = 0;
    int channels = 0;               // as stored in the file
    std::vector<int16_t> samples;   // mono (stereo averaged), 16-bit
    std::string error;
    bool ok() const { return error.empty(); }
};

/// One phrase ready to send: an Opus packet per 20 ms of speech.
struct PreparedPhrase {
    std::vector<std::vector<uint8_t>> frames;
    int source_rate = 0;   // the WAV's sample rate, for logs
    std::string error;     // empty when the frames are usable
    bool ok() const { return error.empty(); }
    /// Speech duration: every frame plays for 20 ms.
    double SpeechSeconds() const {
        return static_cast<double>(frames.size()) * AudioOutConfig::kFrameMs /
               1000.0;
    }
};

/// Outcome of one Play().
struct PlayResult {
    size_t frames_sent = 0;
    size_t frames_total = 0;
    bool aborted = false;  // the abort check fired: the call ended mid-phrase
    std::string error;     // the sink refused a frame, or a seam was missing
    /// Every frame went out and the last one has played out.
    bool complete() const { return error.empty() && !aborted; }
};

class AudioOutPipeline {
public:
    /// Frame sink: send one encoded 20 ms frame. False when the track
    /// can take no more (closed, transport gone).
    using FrameSink = std::function<bool(const std::vector<uint8_t>& packet)>;
    /// Monotonic clock, seconds.
    using Clock = std::function<double()>;
    /// Sleep until a monotonic instant, seconds. The pacer's only wait.
    using Sleeper = std::function<void(double until_s)>;
    /// True once the phrase must stop (the call ended).
    using AbortCheck = std::function<bool()>;

    explicit AudioOutPipeline(AudioOutConfig cfg = {});

    /// WAV bytes → Opus frames at the call's codec (decision 6). The
    /// last frame is zero-padded to 20 ms.
    PreparedPhrase Prepare(const std::vector<uint8_t>& wav) const;

    // ---- pure helpers, offline-testable ----

    /// RIFF/WAVE parser: 16-bit PCM or 32-bit float, mono or stereo
    /// (averaged to mono), 8–96 kHz. Anything else is a named error, so
    /// a TTS service that changes its output fails `say` loudly instead
    /// of feeding the encoder garbage.
    static WavPcm ParseWav(const std::vector<uint8_t>& bytes);

    /// Windowed-sinc resample, mono. A lowpass with unity DC gain per
    /// phase: cutoff at 95% of the lower rate's Nyquist, so it is an
    /// anti-alias filter when downsampling and an anti-image filter when
    /// upsampling. Identity when the rates are equal; empty when either
    /// rate is not positive.
    static std::vector<int16_t> Resample(const std::vector<int16_t>& in,
                                         int in_rate, int out_rate,
                                         int half_taps);

    /// Send the phrase at the 20 ms cadence, blocking for its duration.
    /// Frame i is due at start + i × 20 ms on the clock — absolute, so
    /// a late wake-up never drifts the schedule. Returns early when the
    /// abort check fires (between frames) or the sink refuses a frame.
    static PlayResult Play(const PreparedPhrase& phrase, FrameSink sink,
                           Clock now, Sleeper sleep_until,
                           AbortCheck aborted);

private:
    /// 48 kHz mono PCM → Opus packets, one per 20 ms. Sets `error` and
    /// returns nothing when the encoder fails.
    std::vector<std::vector<uint8_t>> EncodeFrames(const std::vector<int16_t>& pcm,
                                                   std::string& error) const;

    AudioOutConfig cfg_;
};

} // namespace animus::kernel::calls
