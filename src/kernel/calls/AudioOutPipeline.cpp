// AudioOutPipeline — audio-out pipeline for the calls lane (#338).
// TTS WAV → 48 kHz mono → 20 ms frames → Opus (VOIP) → paced frames.
// Cortex-shaped seams (decision 1): the sink, clock, sleeper and abort
// check are callbacks; no track and no thread live here, and signaling
// code never sees audio.

#include "animus_kernel/calls/AudioOutPipeline.h"
#include "animus_kernel/Log.h"

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace animus::kernel::calls {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMinRateHz = 8000;
constexpr int kMaxRateHz = 96000;
constexpr int kOpusMaxPacket = 1275;  // one 20 ms frame at the top bitrate

uint16_t Le16(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 static_cast<uint16_t>(p[1] << 8));
}

uint32_t Le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int16_t ToInt16(double v) {
    if (std::isnan(v)) return 0;
    return static_cast<int16_t>(std::clamp(std::lround(v), -32768L, 32767L));
}

int Gcd(int a, int b) {
    while (b != 0) {
        const int t = a % b;
        a = b;
        b = t;
    }
    return a;
}

std::string FourCc(const uint8_t* id) {
    std::string s;
    for (int i = 0; i < 4; ++i) {
        s += (id[i] >= 32 && id[i] < 127) ? static_cast<char>(id[i]) : '?';
    }
    return s;
}

using OpusEncoderPtr =
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)>;

} // namespace

AudioOutPipeline::AudioOutPipeline(AudioOutConfig cfg) : cfg_(cfg) {}

// ---- WAV parse ----

WavPcm AudioOutPipeline::ParseWav(const std::vector<uint8_t>& bytes) {
    WavPcm out;
    const auto fail = [&out](const std::string& why) {
        out = WavPcm{};
        out.error = "WAV: " + why;
        return out;
    };

    const size_t n = bytes.size();
    if (n < 12) {
        return fail("shorter than a RIFF header (" + std::to_string(n) +
                    " bytes)");
    }
    if (std::memcmp(bytes.data(), "RIFF", 4) != 0 ||
        std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) {
        return fail("not a RIFF/WAVE file");
    }

    // Chunks are walked, never assumed to sit at fixed offsets: a WAV
    // may carry LIST/INFO ahead of fmt, and fmt need not be first.
    bool have_fmt = false;
    uint16_t tag = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    uint32_t rate = 0;
    const uint8_t* data = nullptr;
    size_t data_size = 0;
    size_t off = 12;
    while (off + 8 <= n) {
        const uint8_t* id = bytes.data() + off;
        const uint32_t size = Le32(id + 4);
        const size_t body = off + 8;
        if (size > n - body) {
            return fail("truncated " + FourCc(id) + " chunk (declared " +
                        std::to_string(size) + " bytes, " +
                        std::to_string(n - body) + " present)");
        }
        if (std::memcmp(id, "fmt ", 4) == 0) {
            if (size < 16) {
                return fail("fmt chunk holds " + std::to_string(size) +
                            " bytes (16 needed)");
            }
            tag = Le16(id + 8);
            channels = Le16(id + 10);
            rate = Le32(id + 12);
            bits = Le16(id + 22);
            have_fmt = true;
        } else if (std::memcmp(id, "data", 4) == 0) {
            data = id + 8;
            data_size = size;
        }
        // Chunks are word-aligned: an odd size carries one pad byte.
        off = body + size + (size & 1);
    }
    if (!have_fmt) return fail("no fmt chunk");
    if (!data) return fail("no data chunk");

    const bool pcm16 = (tag == 1 && bits == 16);
    const bool float32 = (tag == 3 && bits == 32);
    if (!pcm16 && !float32) {
        return fail("unsupported format: tag " + std::to_string(tag) + ", " +
                    std::to_string(bits) +
                    "-bit (16-bit PCM and 32-bit float are supported)");
    }
    if (channels != 1 && channels != 2) {
        return fail(std::to_string(channels) +
                    " channels (mono or stereo only)");
    }
    if (rate < static_cast<uint32_t>(kMinRateHz) ||
        rate > static_cast<uint32_t>(kMaxRateHz)) {
        return fail("sample rate " + std::to_string(rate) +
                    " Hz (supported: 8000-96000)");
    }

    const size_t frame_bytes =
        static_cast<size_t>(channels) * (bits / 8);
    // A partial trailing frame (a stray pad byte) is dropped: at most
    // one sample, where a strict reading would reject a playable file.
    const size_t frames = data_size / frame_bytes;
    if (frames == 0) {
        return fail("data chunk holds no sample frames (" +
                    std::to_string(data_size) + " bytes)");
    }

    out.sample_rate = static_cast<int>(rate);
    out.channels = channels;
    out.samples.resize(frames);
    if (pcm16) {
        // Frame i starts at i × frame_bytes: 2 per sample in 16-bit PCM,
        // 4 in float. A stereo frame holds its left sample, then its right.
        for (size_t i = 0; i < frames; ++i) {
            const uint8_t* frame = data + frame_bytes * i;
            const int32_t l = static_cast<int16_t>(Le16(frame));
            if (channels == 1) {
                out.samples[i] = static_cast<int16_t>(l);
            } else {
                const int32_t r = static_cast<int16_t>(Le16(frame + 2));
                out.samples[i] = static_cast<int16_t>((l + r) / 2);
            }
        }
    } else {
        const auto sample = [](const uint8_t* p) {
            const uint32_t u = Le32(p);
            float f = 0.0f;
            std::memcpy(&f, &u, sizeof(f));
            if (std::isnan(f)) return 0.0;
            return std::clamp(static_cast<double>(f), -1.0, 1.0);
        };
        for (size_t i = 0; i < frames; ++i) {
            const uint8_t* frame = data + frame_bytes * i;
            const double l = sample(frame);
            const double mono =
                channels == 1 ? l : (l + sample(frame + 4)) / 2.0;
            out.samples[i] = ToInt16(mono * 32767.0);
        }
    }
    return out;
}

// ---- resample ----

std::vector<int16_t> AudioOutPipeline::Resample(const std::vector<int16_t>& in,
                                                int in_rate, int out_rate,
                                                int half_taps) {
    if (in_rate <= 0 || out_rate <= 0) return {};
    if (in_rate == out_rate || in.empty()) return in;

    // Output m sits at m × in/out on the input timeline: m × M / L with
    // the rates reduced by their gcd. The fraction cycles through L
    // values, so the windowed-sinc kernel needs exactly L phases.
    const int g = Gcd(in_rate, out_rate);
    const int64_t L = out_rate / g;
    const int64_t M = in_rate / g;
    const int T = std::max(half_taps, 2);
    const int taps = 2 * T;
    const auto out_n = static_cast<size_t>(
        (static_cast<uint64_t>(in.size()) *
             static_cast<uint64_t>(out_rate) +
         static_cast<uint64_t>(in_rate) - 1) /
        static_cast<uint64_t>(in_rate));

    // Kernel: 2·fc·sinc(2·fc·t) under a Blackman window. fc sits at
    // 95% of the LOWER rate's Nyquist. The scale falls out of the
    // per-phase normalization below; only the zero/first-null spacing
    // matters here (2·fc, not fc: the kernel's nulls are its band edge).
    const double fc =
        0.95 * 0.5 * std::min(in_rate, out_rate) / in_rate;
    std::vector<double> table(static_cast<size_t>(L) * taps);
    for (int64_t r = 0; r < L; ++r) {
        double* ph = table.data() + static_cast<size_t>(r) * taps;
        double sum = 0.0;
        for (int k = 0; k < taps; ++k) {
            // Tap k weights input q + k − (T − 1), at distance t from
            // the output instant q + r/L.
            const double t =
                static_cast<double>(r) / static_cast<double>(L) -
                static_cast<double>(k - (T - 1));
            const double x = t / T;  // −1 … 1 across the kernel
            const double win = 0.42 + 0.5 * std::cos(kPi * x) +
                               0.08 * std::cos(2 * kPi * x);
            const double arg = 2 * kPi * fc * t;
            const double s = (t == 0.0) ? 1.0 : std::sin(arg) / arg;
            ph[k] = s * win;
            sum += ph[k];
        }
        // Unity DC gain per phase: phases whose gains differed would
        // modulate everything they touched at the fractional-rate period.
        for (int k = 0; k < taps; ++k) ph[k] /= sum;
    }

    std::vector<int16_t> out(out_n);
    const int64_t n_in = static_cast<int64_t>(in.size());
    for (size_t m = 0; m < out_n; ++m) {
        const int64_t p = static_cast<int64_t>(m) * M;
        const int64_t q = p / L;
        const double* ph = table.data() + static_cast<size_t>(p % L) * taps;
        // Samples off either end of the input read as zero.
        const int k_lo = static_cast<int>(std::max<int64_t>(T - 1 - q, 0));
        const int k_hi =
            static_cast<int>(std::min<int64_t>(n_in - q + T - 1, taps));
        double acc = 0.0;
        for (int k = k_lo; k < k_hi; ++k) {
            acc += static_cast<double>(
                       in[static_cast<size_t>(q + k - (T - 1))]) *
                   ph[k];
        }
        out[m] = ToInt16(acc);
    }
    return out;
}

// ---- encode ----

std::vector<std::vector<uint8_t>> AudioOutPipeline::EncodeFrames(
    const std::vector<int16_t>& pcm, std::string& error) const {
    int opus_err = OPUS_OK;
    OpusEncoderPtr enc(opus_encoder_create(AudioOutConfig::kSampleRate, 1,
                                           OPUS_APPLICATION_VOIP, &opus_err),
                       opus_encoder_destroy);
    if (!enc || opus_err != OPUS_OK) {
        error = "audio-out: Opus encoder create failed (code " +
                std::to_string(opus_err) + ")";
        return {};
    }
    // TTS output is speech: tell the encoder, and set the bitrate target.
    if (opus_encoder_ctl(enc.get(), OPUS_SET_BITRATE(cfg_.bitrate_bps)) !=
            OPUS_OK ||
        opus_encoder_ctl(enc.get(), OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)) !=
            OPUS_OK) {
        error = "audio-out: Opus encoder rejected its settings (bitrate " +
                std::to_string(cfg_.bitrate_bps) + ")";
        return {};
    }

    std::vector<std::vector<uint8_t>> frames;
    const size_t n = pcm.size();
    std::vector<opus_int16> buf(AudioOutConfig::kFrameSamples, 0);
    std::vector<unsigned char> packet(kOpusMaxPacket);
    for (size_t pos = 0; pos < n; pos += AudioOutConfig::kFrameSamples) {
        const size_t take =
            std::min<size_t>(AudioOutConfig::kFrameSamples, n - pos);
        std::fill(buf.begin(), buf.end(), 0);  // the tail frame is zero-padded
        for (size_t i = 0; i < take; ++i) buf[i] = pcm[pos + i];
        const int len =
            opus_encode(enc.get(), buf.data(), AudioOutConfig::kFrameSamples,
                        packet.data(), kOpusMaxPacket);
        if (len < 0) {
            error = "audio-out: Opus encode failed at frame " +
                    std::to_string(frames.size()) + " (code " +
                    std::to_string(len) + ")";
            return {};
        }
        frames.emplace_back(packet.begin(), packet.begin() + len);
    }
    return frames;
}

// ---- prepare ----

PreparedPhrase AudioOutPipeline::Prepare(const std::vector<uint8_t>& wav) const {
    PreparedPhrase out;
    const WavPcm pcm = ParseWav(wav);
    if (!pcm.ok()) {
        out.error = pcm.error;
        ALOG_WARNING("calls", "audio-out: TTS WAV rejected: " << pcm.error);
        return out;
    }
    out.source_rate = pcm.sample_rate;
    const std::vector<int16_t> pcm48 =
        Resample(pcm.samples, pcm.sample_rate, AudioOutConfig::kSampleRate,
                 cfg_.resampler_half_taps);
    out.frames = EncodeFrames(pcm48, out.error);
    if (!out.error.empty()) {
        ALOG_WARNING("calls", "audio-out: encode failed: " << out.error);
        return out;
    }
    // Counts and rates only: audio content never reaches a log.
    ALOG_INFO("calls", "audio-out: prepared " << out.frames.size() << " frames ("
              << out.SpeechSeconds() << " s) from a " << pcm.sample_rate
              << " Hz, " << pcm.channels << "-ch WAV");
    return out;
}

// ---- play ----

PlayResult AudioOutPipeline::Play(const PreparedPhrase& phrase,
                                  FrameSink sink, Clock now,
                                  Sleeper sleep_until, AbortCheck aborted) {
    PlayResult r;
    r.frames_total = phrase.frames.size();
    if (!phrase.ok()) {
        r.error = phrase.error;
        return r;
    }
    if (!sink || !now || !sleep_until) {
        r.error = "audio-out: play needs a frame sink, a clock and a sleeper";
        return r;
    }

    const double frame_s =
        static_cast<double>(AudioOutConfig::kFrameMs) / 1000.0;
    const double start = now();
    for (size_t i = 0; i < phrase.frames.size(); ++i) {
        if (i > 0) sleep_until(start + static_cast<double>(i) * frame_s);
        // Checked after the wait and before the send: a leave that
        // lands mid-phrase costs at most one frame.
        if (aborted && aborted()) {
            r.aborted = true;
            ALOG_INFO("calls", "audio-out: phrase stopped after "
                      << r.frames_sent << " of " << r.frames_total
                      << " frames (call ended)");
            return r;
        }
        if (!sink(phrase.frames[i])) {
            r.error = "audio-out: the audio track refused frame " +
                      std::to_string(i) + " of " + std::to_string(r.frames_total);
            ALOG_WARNING("calls", r.error);
            return r;
        }
        ++r.frames_sent;
    }
    // The last frame needs its own 20 ms to play out at the far end:
    // the call returns when the phrase has been spoken, not sent.
    if (!phrase.frames.empty()) {
        sleep_until(start + static_cast<double>(phrase.frames.size()) * frame_s);
    }
    return r;
}

} // namespace animus::kernel::calls
