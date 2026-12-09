// AudioOutPipelineTests — #338 offline unit gates: WAV parsing (chunk
// walk, both sample formats, named rejections), the windowed-sinc
// resampler (tone fidelity, Nyquist rejection, length, unity DC gain),
// the Opus frame contract through a real decode roundtrip (decision 6:
// 48 kHz mono, 20 ms, 960 samples), the zero-padded tail (byte-exact
// against the same PCM with explicit zeros), and the pacer on a fake
// clock (absolute due times, abort between frames, a refusing sink). No
// network, no thread, no real time in ctest.

#include "animus_kernel/calls/AudioOutPipeline.h"

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

using animus::kernel::calls::AudioOutConfig;
using animus::kernel::calls::AudioOutPipeline;
using animus::kernel::calls::PlayResult;
using animus::kernel::calls::PreparedPhrase;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kFrame = AudioOutConfig::kFrameSamples;  // 960

int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ok] " : "[FAIL] ") << what << "\n";
    if (!ok) ++failures;
}

bool Near(double a, double b, double tol) { return std::abs(a - b) <= tol; }

// ---- little-endian WAV builder ----

void Put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xff));
    b.push_back(static_cast<uint8_t>(v >> 8));
}

void Put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        b.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xff));
    }
}

std::vector<uint8_t> Bytes(const std::string& s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

// One chunk with a correct size; an odd body gets its pad byte.
void PutChunk(std::vector<uint8_t>& b, const std::string& id,
              const std::vector<uint8_t>& body) {
    b.insert(b.end(), id.begin(), id.end());
    Put32(b, static_cast<uint32_t>(body.size()));
    b.insert(b.end(), body.begin(), body.end());
    if (body.size() & 1) b.push_back(0);
}

std::vector<uint8_t> FmtBody(uint16_t tag, uint16_t channels, uint32_t rate,
                             uint16_t bits) {
    std::vector<uint8_t> f;
    Put16(f, tag);
    Put16(f, channels);
    Put32(f, rate);
    Put32(f, rate * channels * bits / 8);                  // byte rate
    Put16(f, static_cast<uint16_t>(channels * bits / 8));  // block align
    Put16(f, bits);
    return f;
}

std::vector<uint8_t> Pcm16Bytes(const std::vector<int16_t>& interleaved) {
    std::vector<uint8_t> b;
    for (int16_t s : interleaved) Put16(b, static_cast<uint16_t>(s));
    return b;
}

std::vector<uint8_t> Float32Bytes(const std::vector<float>& interleaved) {
    std::vector<uint8_t> b;
    for (float f : interleaved) {
        uint32_t u = 0;
        std::memcpy(&u, &f, sizeof(u));
        Put32(b, u);
    }
    return b;
}

std::vector<uint8_t> StartRiff(const std::string& form) {
    std::vector<uint8_t> b = Bytes("RIFF");
    Put32(b, 0);
    b.insert(b.end(), form.begin(), form.end());
    return b;
}

void SealRiff(std::vector<uint8_t>& b) {
    const uint32_t size = static_cast<uint32_t>(b.size() - 8);
    for (int i = 0; i < 4; ++i) {
        b[4 + i] = static_cast<uint8_t>((size >> (8 * i)) & 0xff);
    }
}

// A plain RIFF/WAVE file: fmt, then data.
std::vector<uint8_t> MakeWav(uint16_t tag, int channels, int rate, int bits,
                             const std::vector<uint8_t>& sample_bytes) {
    std::vector<uint8_t> b = StartRiff("WAVE");
    PutChunk(b, "fmt ",
             FmtBody(tag, static_cast<uint16_t>(channels),
                     static_cast<uint32_t>(rate), static_cast<uint16_t>(bits)));
    PutChunk(b, "data", sample_bytes);
    SealRiff(b);
    return b;
}

// ---- signals and probes ----

std::vector<int16_t> Sine(int rate, int freq_hz, size_t n, double amp) {
    std::vector<int16_t> v(n);
    for (size_t i = 0; i < n; ++i) {
        const double t = static_cast<double>(i) / rate;
        v[i] = static_cast<int16_t>(
            std::lround(amp * 32767.0 * std::sin(2.0 * kPi * freq_hz * t)));
    }
    return v;
}

std::vector<int16_t> Zeros(size_t n) { return std::vector<int16_t>(n, 0); }

std::vector<int16_t> Alternating(size_t n) {
    std::vector<int16_t> v(n);
    for (size_t i = 0; i < n; ++i) {
        v[i] = static_cast<int16_t>((i % 2 == 0) ? 32767 : -32767);
    }
    return v;
}

// Peak over the steady region: both ends skipped (the filter's edge).
double Peak(const std::vector<int16_t>& v, size_t skip) {
    int64_t p = 0;
    for (size_t i = skip; i + skip < v.size(); ++i) {
        p = std::max<int64_t>(p, std::abs(static_cast<int>(v[i])));
    }
    return static_cast<double>(p);
}

double ToDb(double ratio) { return 20.0 * std::log10(ratio); }

// Rising zero-crossings in the steady region: a frequency probe.
int RisingCrossings(const std::vector<int16_t>& v, size_t skip) {
    int c = 0;
    for (size_t i = skip + 1; i + skip < v.size(); ++i) {
        if (v[i - 1] < 0 && v[i] >= 0) ++c;
    }
    return c;
}

double Rms(const std::vector<int16_t>& v, size_t from, size_t count) {
    double acc = 0.0;
    size_t n = 0;
    for (size_t i = from; i < v.size() && i < from + count; ++i) {
        acc += static_cast<double>(v[i]) * v[i];
        ++n;
    }
    return n > 0 ? std::sqrt(acc / n) : 0.0;
}

// ---- Opus decode roundtrip ----

// Decodes every packet back to 48 kHz PCM with a fresh decoder. False
// when creation fails or any packet is not 960 samples.
bool DecodeAll(const std::vector<std::vector<uint8_t>>& frames,
               std::vector<std::vector<int16_t>>& out) {
    int err = OPUS_OK;
    OpusDecoder* dec =
        opus_decoder_create(AudioOutConfig::kSampleRate, 1, &err);
    if (!dec || err != OPUS_OK) {
        if (dec) opus_decoder_destroy(dec);
        return false;
    }
    out.assign(frames.size(), {});
    bool ok = true;
    for (size_t i = 0; i < frames.size(); ++i) {
        out[i].assign(kFrame, 0);
        const int n = opus_decode(dec, frames[i].data(),
                                  static_cast<opus_int32>(frames[i].size()),
                                  out[i].data(), kFrame, 0);
        if (n != kFrame) ok = false;
    }
    opus_decoder_destroy(dec);
    return ok;
}

// The decoded stream as one signal, the first `skip_frames` dropped
// (the decoder's start-up).
std::vector<int16_t> Flatten(const std::vector<std::vector<int16_t>>& frames,
                             size_t skip_frames) {
    std::vector<int16_t> v;
    for (size_t i = skip_frames; i < frames.size(); ++i) {
        v.insert(v.end(), frames[i].begin(), frames[i].end());
    }
    return v;
}

// ---- fake clock for the pacer ----

// Sleeping advances time to the requested instant and records it. A
// hook fires after a chosen sleep, to land an abort or a late wake-up
// mid-phrase.
class FakeClock {
public:
    double t = 100.0;
    double t0 = 0.0;         // phrase start, set by RunPlay
    std::vector<double> slept_until;
    int hook_at_sleep = -1;  // 1-based sleep number the hook fires after
    std::function<void()> hook;

    double Now() { return t; }
    void SleepUntil(double until) {
        t = std::max(t, until);
        slept_until.push_back(until);
        if (hook && hook_at_sleep == static_cast<int>(slept_until.size())) {
            hook();
        }
    }
};

// A phrase of n one-byte frames, each carrying its index.
PreparedPhrase IndexedPhrase(int n) {
    PreparedPhrase phrase;
    for (int i = 0; i < n; ++i) {
        phrase.frames.push_back({static_cast<uint8_t>(i)});
    }
    return phrase;
}

struct Played {
    std::vector<std::vector<uint8_t>> accepted;  // frames the sink took
    int attempts = 0;                            // frames handed to the sink
    PlayResult result;
};

// Runs the pacer over the fake clock. `abort_at` (1-based sleep number,
// 0 = before the first frame) ends the call during that wait;
// `refuse_index` makes the sink refuse that frame; `lateness_at` makes
// that wake-up late by `lateness_s`.
Played RunPlay(const PreparedPhrase& phrase, FakeClock& fc, int abort_at = -1,
               int refuse_index = -1, int lateness_at = -1,
               double lateness_s = 0.0, bool with_sleeper = true) {
    Played played;
    bool abort = (abort_at == 0);
    fc.t0 = fc.t;
    fc.hook_at_sleep = -1;
    if (abort_at > 0 || lateness_at > 0) {
        fc.hook_at_sleep = std::max(abort_at, lateness_at);
    }
    fc.hook = [&]() {
        if (abort_at == fc.hook_at_sleep) abort = true;
        if (lateness_at == fc.hook_at_sleep) fc.t += lateness_s;
    };
    AudioOutPipeline::Sleeper sleeper;
    if (with_sleeper) sleeper = [&](double until) { fc.SleepUntil(until); };
    played.result = AudioOutPipeline::Play(
        phrase,
        [&](const std::vector<uint8_t>& p) {
            ++played.attempts;
            if (static_cast<int>(p[0]) == refuse_index) return false;
            played.accepted.push_back(p);
            return true;
        },
        [&] { return fc.Now(); }, sleeper, [&] { return abort; });
    return played;
}

// Waits recorded, relative to the phrase start: waits of 20, 40, … up
// to n × 20 ms — one before each frame after the first, plus the last
// frame's play-out.
bool DueTimesAre(const FakeClock& fc, int n) {
    if (static_cast<int>(fc.slept_until.size()) != n) return false;
    for (size_t i = 0; i < fc.slept_until.size(); ++i) {
        const double due = 0.02 * static_cast<double>(i + 1);
        if (!Near(fc.slept_until[i] - fc.t0, due, 1e-9)) return false;
    }
    return true;
}

std::string Db(double v) {
    return std::to_string(static_cast<double>(static_cast<float>(v)));
}

} // namespace

int main() {
    const AudioOutPipeline pipe;

    // ============ WAV parse ============

    // --- Chunks are walked: LIST and an odd-sized chunk ahead of fmt.
    {
        const std::vector<int16_t> pcm = {0, 1, -1, 32767, -32768, 1234};
        std::vector<uint8_t> b = StartRiff("WAVE");
        PutChunk(b, "LIST", Bytes("INFO"));
        PutChunk(b, "junk", Bytes("xyz"));  // odd size: exercises the pad byte
        PutChunk(b, "fmt ", FmtBody(1, 1, 22050, 16));
        PutChunk(b, "data", Pcm16Bytes(pcm));
        SealRiff(b);
        const auto w = AudioOutPipeline::ParseWav(b);
        check(w.ok() && w.sample_rate == 22050 && w.channels == 1 &&
                  w.samples == pcm,
              "ParseWav: 16-bit mono found behind LIST and a padded chunk");
    }

    // --- Stereo is averaged to mono, sample by sample.
    {
        const auto w = AudioOutPipeline::ParseWav(
            MakeWav(1, 2, 44100, 16, Pcm16Bytes({100, 200, -300, 100})));
        check(w.ok() && w.channels == 2 &&
                  w.samples == std::vector<int16_t>({150, -100}),
              "ParseWav: stereo averaged to mono");
    }

    // --- 32-bit float, mono and stereo; out-of-range values clamp.
    {
        const auto mono = AudioOutPipeline::ParseWav(
            MakeWav(3, 1, 22050, 32, Float32Bytes({0.25f})));
        check(mono.ok() && mono.samples == std::vector<int16_t>({8192}),
              "ParseWav: 32-bit float mono scales to int16");
        const auto st = AudioOutPipeline::ParseWav(MakeWav(
            3, 2, 22050, 32,
            Float32Bytes({0.5f, 0.5f, -1.0f, -1.0f, 2.0f, 2.0f})));
        check(st.ok() && st.channels == 2 &&
                  st.samples == std::vector<int16_t>({16384, -32767, 32767}),
              "ParseWav: 32-bit float stereo averaged, clamped to range");
    }

    // --- Rejections: each names the defect and carries nothing.
    {
        struct Case {
            std::vector<uint8_t> bytes;
            std::string needle;
            const char* label;
        };
        const std::vector<uint8_t> good =
            MakeWav(1, 1, 22050, 16, Pcm16Bytes(Sine(22050, 440, 440, 0.3)));
        std::vector<uint8_t> no_fmt = StartRiff("WAVE");
        PutChunk(no_fmt, "data", Pcm16Bytes({1, 2, 3}));
        SealRiff(no_fmt);
        std::vector<uint8_t> short_fmt = StartRiff("WAVE");
        {
            const std::vector<uint8_t> full = FmtBody(1, 1, 22050, 16);
            PutChunk(short_fmt, "fmt ",
                     std::vector<uint8_t>(full.begin(), full.begin() + 14));
            PutChunk(short_fmt, "data", Pcm16Bytes({1, 2, 3}));
            SealRiff(short_fmt);
        }
        std::vector<uint8_t> not_wave = StartRiff("AVI ");
        SealRiff(not_wave);
        const std::vector<uint8_t> oggs = {'O', 'G', 'G', 'S', 0, 0, 0, 0,
                                           0, 0, 0, 0};
        const std::vector<Case> cases = {
            {std::vector<uint8_t>(good.begin(), good.begin() + 8),
             "shorter than a RIFF header", "8 bytes"},
            {oggs, "not a RIFF/WAVE file", "OGGS magic"},
            {not_wave, "not a RIFF/WAVE file", "RIFF but not WAVE"},
            {std::vector<uint8_t>(good.begin(), good.end() - 10),
             "truncated data chunk", "data chunk cut short"},
            {MakeWav(1, 1, 48000, 24, {1, 2, 3, 4, 5, 6}),
             "tag 1, 24-bit", "24-bit PCM"},
            {MakeWav(6, 1, 8000, 8, {0xd5, 0x55}), "tag 6, 8-bit", "a-law"},
            {MakeWav(1, 3, 48000, 16, Pcm16Bytes({1, 2, 3, 4, 5, 6})),
             "3 channels", "three channels"},
            {MakeWav(1, 1, 4000, 16, Pcm16Bytes({1, 2})),
             "sample rate 4000 Hz", "4 kHz"},
            {MakeWav(1, 1, 0, 16, Pcm16Bytes({1, 2})), "sample rate 0 Hz",
             "zero rate"},
            {no_fmt, "no fmt chunk", "no fmt chunk"},
            {short_fmt, "fmt chunk holds 14 bytes", "14-byte fmt"},
            {MakeWav(1, 1, 22050, 16, {}), "holds no sample frames",
             "empty data"},
        };
        for (const auto& c : cases) {
            const auto w = AudioOutPipeline::ParseWav(c.bytes);
            const bool named = w.error.find(c.needle) != std::string::npos;
            check(!w.ok() && w.samples.empty() && w.sample_rate == 0 && named,
                  std::string("ParseWav rejects, by name: ") + c.label +
                      " [" + w.error + "]");
        }
    }

    // ============ Resample ============

    // --- Equal rates are an exact copy; a bad rate gives nothing.
    {
        const std::vector<int16_t> in = {1, -2, 3};
        check(AudioOutPipeline::Resample(in, 48000, 48000, 48) == in,
              "Resample: equal rates are an exact copy");
        check(AudioOutPipeline::Resample(in, 0, 48000, 48).empty() &&
                  AudioOutPipeline::Resample(in, 22050, -1, 48).empty(),
              "Resample: a non-positive rate gives no output");
    }

    // --- Length: output samples = ceil(input × out/in).
    {
        check(AudioOutPipeline::Resample(std::vector<int16_t>(147, 0), 22050,
                                         48000, 48)
                  .size() == 320,
              "Resample: 147 samples at 22.05 kHz become 320 at 48 kHz");
        check(AudioOutPipeline::Resample(std::vector<int16_t>(100, 0), 44100,
                                         48000, 48)
                  .size() == 109,
              "Resample: length rounds up (100 at 44.1 kHz -> 109)");
        check(AudioOutPipeline::Resample(std::vector<int16_t>(160, 0), 16000,
                                         48000, 48)
                  .size() == 480,
              "Resample: 160 samples at 16 kHz become 480 at 48 kHz");
    }

    // --- A 1 kHz tone keeps its frequency and its level.
    {
        const auto in = Sine(22050, 1000, 2205, 0.5);
        const auto out = AudioOutPipeline::Resample(in, 22050, 48000, 48);
        const int crossings = RisingCrossings(out, 400);
        const double level = ToDb(Peak(out, 400) / Peak(in, 0));
        check(out.size() == 4800 && std::abs(crossings - 83) <= 1,
              "Resample: 1 kHz stays 1 kHz (" + std::to_string(crossings) +
                  " crossings in 0.083 s)");
        check(std::abs(level) < 0.2,
              "Resample: 1 kHz keeps its level (" + Db(level) + " dB)");
    }

    // --- The passband holds near the source Nyquist: 9 and 10 kHz from
    //     22.05 kHz (0.82 and 0.91 of Nyquist), 7 kHz from 16 kHz (0.875).
    {
        const auto a = Sine(22050, 9000, 2205, 0.5);
        const auto b = Sine(22050, 10000, 2205, 0.5);
        const auto c = Sine(16000, 7000, 1600, 0.5);
        const double da =
            ToDb(Peak(AudioOutPipeline::Resample(a, 22050, 48000, 48), 400) /
                 Peak(a, 0));
        const double db =
            ToDb(Peak(AudioOutPipeline::Resample(b, 22050, 48000, 48), 400) /
                 Peak(b, 0));
        const double dc =
            ToDb(Peak(AudioOutPipeline::Resample(c, 16000, 48000, 48), 400) /
                 Peak(c, 0));
        check(std::abs(da) < 0.3 && std::abs(db) < 0.3 && std::abs(dc) < 0.3,
              "Resample: passband flat to 0.9 of the source Nyquist (9k " +
                  Db(da) + " dB, 10k " + Db(db) + " dB, 7k-at-16k " + Db(dc) +
                  " dB)");
    }

    // --- A source-Nyquist signal is removed, not smeared. Alternating
    //     full-scale samples: linear interpolation would pass half of it.
    {
        const auto a = AudioOutPipeline::Resample(Alternating(1600), 16000,
                                                  48000, 48);
        const auto b =
            AudioOutPipeline::Resample(Alternating(2205), 22050, 48000, 48);
        const double worst = std::max(Peak(a, 400), Peak(b, 400));
        check(worst < 655,
              "Resample: source-Nyquist alternation stays under 2% of full "
              "scale (" +
                  std::to_string(static_cast<long>(worst)) + ")");
    }

    // --- Unity DC gain per phase: a constant stays that constant.
    {
        const auto out = AudioOutPipeline::Resample(
            std::vector<int16_t>(1000, 1000), 22050, 48000, 48);
        bool flat = out.size() == 2177;
        for (size_t i = 200; flat && i + 200 < out.size(); ++i) {
            flat = std::abs(out[i] - 1000) <= 1;
        }
        check(flat, "Resample: DC is preserved (no per-phase ripple)");
    }

    // ============ Encode: the codec's frame contract (decision 6) ============

    {
        const auto wav =
            MakeWav(1, 1, 48000, 16, Pcm16Bytes(Sine(48000, 440, 48000, 0.3)));
        const auto phrase = pipe.Prepare(wav);
        check(phrase.ok() && phrase.frames.size() == 50,
              "Encode: 1 s of speech is 50 frames of 20 ms");
        check(phrase.source_rate == 48000 &&
                  Near(phrase.SpeechSeconds(), 1.0, 1e-9),
              "Encode: source rate and speech duration are reported");
        bool sized = true;
        size_t smallest = 1275;
        size_t largest = 0;
        for (const auto& f : phrase.frames) {
            sized = sized && !f.empty() && f.size() <= 1275;
            smallest = std::min(smallest, f.size());
            largest = std::max(largest, f.size());
        }
        check(sized, "Encode: every packet is 1 to 1275 bytes (" +
                          std::to_string(smallest) + " to " +
                          std::to_string(largest) + " for this tone)");

        std::vector<std::vector<int16_t>> pcm;
        check(DecodeAll(phrase.frames, pcm),
              "Encode: every packet decodes to 960 samples");
        bool roundtrip = false;
        int crossings = 0;
        double level = 0.0;
        if (pcm.size() == 50) {
            const auto flat = Flatten(pcm, 2);  // 0.96 s after start-up
            crossings = RisingCrossings(flat, 0);
            level = ToDb(Peak(flat, 0) / 9830.0);
            roundtrip = crossings >= 416 && crossings <= 428 &&
                        std::abs(level) < 1.0;
        }
        check(roundtrip,
              "Encode: a 440 Hz tone comes back at 440 Hz (" +
                  std::to_string(crossings) + " crossings in 0.96 s) and its "
                  "own level (" + Db(level) + " dB)");

        // Same input, same packets.
        check(pipe.Prepare(wav).frames == phrase.frames,
              "Encode: same input, same packets");

        // Silence packs smaller than speech: the encoder sees the signal.
        const auto quiet = pipe.Prepare(
            MakeWav(1, 1, 48000, 16, Pcm16Bytes(Zeros(48000))));
        size_t max_quiet = 0;
        size_t min_tone = 1275;
        for (const auto& f : quiet.frames) max_quiet = std::max(max_quiet, f.size());
        for (const auto& f : phrase.frames) min_tone = std::min(min_tone, f.size());
        check(quiet.ok() && quiet.frames.size() == 50 && max_quiet < min_tone,
              "Resample/Encode: silence packs smaller than speech");
    }

    // --- The tail frame is zero-padded: 960 + 100 samples must encode to
    //     exactly the packets the same PCM followed by 860 zeros gives.
    //     An exact comparison — a stale buffer would change the packet.
    {
        std::vector<int16_t> pcm = Sine(48000, 440, kFrame + 100, 0.3);
        const auto tail = pipe.Prepare(
            MakeWav(1, 1, 48000, 16, Pcm16Bytes(pcm)));
        pcm.resize(2 * kFrame, 0);  // the same phrase, its pad typed out
        const auto typed = pipe.Prepare(
            MakeWav(1, 1, 48000, 16, Pcm16Bytes(pcm)));
        check(tail.ok() && tail.frames.size() == 2,
              "Tail: 960 + 100 samples make two frames");
        check(typed.ok() && typed.frames.size() == 2 &&
                  tail.frames == typed.frames,
              "Tail: the padded frame is, byte for byte, the frame the same "
              "PCM with 860 explicit zeros encodes to");
    }

    // --- What the far end hears: the tone ends inside the tail frame and
    //     the padded part decodes to the codec's floor. The codec delays
    //     its output by about 6.5 ms in the mode it picks for this tone,
    //     so the stop lands near 8.5 ms: the first half still carries the
    //     tone, the second half is 20 dB under the speech.
    {
        const auto phrase = pipe.Prepare(MakeWav(
            1, 1, 48000, 16,
            Pcm16Bytes(Sine(48000, 440, 3 * kFrame + 100, 0.3))));
        bool heard = false;
        std::vector<std::vector<int16_t>> pcm;
        if (phrase.ok() && phrase.frames.size() == 4 &&
            DecodeAll(phrase.frames, pcm)) {
            const double steady = Rms(pcm[2], 0, kFrame);  // a full frame
            const double first = Rms(pcm[3], 0, kFrame / 2);
            const double second = Rms(pcm[3], kFrame / 2, kFrame / 2);
            heard = steady > 1000.0 && first > 0.5 * steady &&
                    second < 0.1 * steady;
        }
        check(heard,
              "Tail: past the codec's delay the padded half decodes to the "
              "codec floor, 20 dB under the speech");
    }

    // --- A whole number of frames makes no empty extra frame.
    {
        const auto exact = pipe.Prepare(MakeWav(
            1, 1, 48000, 16, Pcm16Bytes(Sine(48000, 440, 2 * kFrame, 0.3))));
        check(exact.ok() && exact.frames.size() == 2,
              "Encode: 1920 samples are exactly two frames");
    }

    // --- Through the resampler: a 22.05 kHz phrase is re-timed, not
    //     re-pitched (leg-2 lesson: a rate slip halves playback speed).
    {
        const auto phrase = pipe.Prepare(MakeWav(
            1, 1, 22050, 16, Pcm16Bytes(Sine(22050, 1000, 2205, 0.5))));
        const bool count = phrase.ok() && phrase.source_rate == 22050 &&
                           phrase.frames.size() == 5 &&
                           Near(phrase.SpeechSeconds(), 0.1, 1e-9);
        check(count,
              "Prepare: 0.1 s at 22.05 kHz is 5 frames (0.1 s) at 48 kHz");
        bool pitched = false;
        int crossings = 0;
        double level = 0.0;
        std::vector<std::vector<int16_t>> pcm;
        if (count && DecodeAll(phrase.frames, pcm)) {
            const auto flat = Flatten(pcm, 2);  // 0.06 s
            crossings = RisingCrossings(flat, 0);
            level = ToDb(Peak(flat, 0) / 16383.0);
            pitched = std::abs(crossings - 60) <= 4 && std::abs(level) < 1.5;
        }
        check(pitched,
              "Prepare: the 1 kHz tone is still 1 kHz after resample and "
              "encode (" +
                  std::to_string(crossings) + " crossings in 0.06 s, " +
                  Db(level) + " dB)");
    }

    // --- A TTS error body is a named failure, never audio.
    {
        const auto phrase = pipe.Prepare(Bytes("{\"error\":\"no such voice\"}"));
        check(!phrase.ok() && phrase.frames.empty() &&
                  phrase.error.find("not a RIFF/WAVE file") != std::string::npos,
              "Prepare: a non-WAV body fails by name");
    }

    // ============ Play: pacing and early exits, on a fake clock ============

    {
        FakeClock fc;
        const auto p = RunPlay(IndexedPhrase(5), fc);
        const bool ordered =
            p.result.complete() && p.result.frames_sent == 5 &&
            p.result.frames_total == 5 && p.attempts == 5 &&
            p.accepted == IndexedPhrase(5).frames;
        check(ordered, "Play: five frames go out in order, complete");
        check(DueTimesAre(fc, 5),
              "Play: frame i is due at start + i x 20 ms; the last plays out "
              "to +100 ms");
    }
    {
        FakeClock fc;
        const auto p = RunPlay(IndexedPhrase(5), fc, 0);
        check(p.result.aborted && p.result.frames_sent == 0 &&
                  p.attempts == 0 && fc.slept_until.empty(),
              "Play: a call that already ended sends nothing and waits for "
              "nothing");
    }
    {
        FakeClock fc;
        const auto p = RunPlay(IndexedPhrase(5), fc, 3);
        const bool stopped =
            p.result.aborted && p.result.frames_sent == 3 && p.attempts == 3 &&
            p.accepted == IndexedPhrase(3).frames &&
            fc.slept_until.size() == 3 && Near(fc.t - fc.t0, 0.06, 1e-9);
        check(stopped,
              "Play: a leave mid-phrase stops at the next frame boundary (3 "
              "of 5 sent, no further waits)");
    }
    {
        FakeClock fc;
        const auto p = RunPlay(IndexedPhrase(5), fc, -1, 2);
        const bool refused =
            !p.result.complete() && !p.result.aborted &&
            p.result.frames_sent == 2 && p.attempts == 3 &&
            p.accepted == IndexedPhrase(2).frames && fc.slept_until.size() == 2 &&
            p.result.error.find("refused frame 2") != std::string::npos;
        check(refused,
              "Play: a refusing sink stops the phrase and names the frame");
    }
    {
        FakeClock fc;
        const auto p = RunPlay(IndexedPhrase(5), fc, -1, -1, 2, 0.070);
        check(p.result.complete() && p.result.frames_sent == 5 &&
                  DueTimesAre(fc, 5) && Near(fc.t - fc.t0, 0.11, 1e-9),
              "Play: a late wake-up keeps the absolute schedule (no drift, "
              "no extension)");
    }
    {
        FakeClock fc;
        const auto p = RunPlay(IndexedPhrase(3), fc, -1, -1, -1, 0.0, false);
        check(!p.result.complete() && p.attempts == 0 &&
                  p.result.error.find("needs a frame sink") != std::string::npos,
              "Play: a missing seam is a named failure and nothing is sent");
    }
    {
        FakeClock fc;
        PreparedPhrase broken = IndexedPhrase(3);
        broken.error = "WAV: no data chunk";
        const auto p = RunPlay(broken, fc);
        check(!p.result.complete() && p.attempts == 0 &&
                  p.result.error == broken.error,
              "Play: a phrase that failed to prepare is not played");
    }
    {
        FakeClock fc;
        const auto p = RunPlay(IndexedPhrase(0), fc);
        check(p.result.complete() && p.result.frames_total == 0 &&
                  p.attempts == 0 && fc.slept_until.empty(),
              "Play: an empty phrase returns at once");
    }

    // --- Offline end to end: WAV in, every frame out on the cadence.
    {
        const auto phrase = pipe.Prepare(MakeWav(
            1, 1, 22050, 16, Pcm16Bytes(Sine(22050, 440, 11025, 0.5))));
        FakeClock fc;
        const auto p = RunPlay(phrase, fc);
        check(phrase.ok() && phrase.frames.size() == 25 && p.result.complete() &&
                  p.accepted == phrase.frames && DueTimesAre(fc, 25),
              "Offline end to end: half a second of speech leaves as 25 "
              "frames on the 20 ms cadence");
    }

    if (failures > 0) {
        std::cout << "AUDIO OUT PIPELINE TESTS FAILED (" << failures << ")\n";
        return 1;
    }
    std::cout << "ALL AUDIO OUT PIPELINE TESTS PASSED\n";
    return 0;
}
