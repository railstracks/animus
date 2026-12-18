// Utf8TextTests - a byte-count cut keeps characters whole (issue #389)
//
// Four coverage groups:
//   1. Prefix: 2-, 3- and 4-byte characters at every offset around the cut,
//      including the incident's shape (an em dash at bytes 76-78 under a
//      77-byte limit) and a cut that has to back up the full three bytes.
//   2. Suffix, and the in-place Truncate.
//   3. Input that is not UTF-8 at the cut: the cut stays where it was put.
//   4. Properties, over every limit of ten strings: the result is a prefix
//      (or a suffix) of the input, no longer than the limit, valid UTF-8, and
//      as long as a valid one can be.
//
// UTF-8 validation here is independent of the code under test.
#include "animus_kernel/Utf8Text.h"

#include <algorithm>
#include <iostream>
#include <string>

using namespace animus::kernel;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

bool IsValidUtf8(const std::string& s) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            i += 1;
            continue;
        }
        std::size_t len;
        unsigned int cp;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + len > s.size()) return false;
        for (std::size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (len == 2 && cp < 0x80) return false;
        if (len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return false;
        if (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) return false;
        i += len;
    }
    return true;
}

const std::string kEAcute = "\xC3\xA9";          // U+00E9, 2 bytes
const std::string kEmDash = "\xE2\x80\x94";      // U+2014, 3 bytes
const std::string kEmoji = "\xF0\x9F\x98\x80";   // U+1F600, 4 bytes
const std::string kStray = "\x80";  // a continuation byte with no lead byte: not UTF-8

int TestPrefix() {
    std::cerr << "  [Utf8Text] Prefix...\n";

    Assert(Utf8Text::Prefix("", 5) == "", "empty input stays empty");
    Assert(Utf8Text::Prefix("abc", 0) == "", "a zero limit gives an empty prefix");
    Assert(Utf8Text::Prefix("plain ascii text", 5) == "plain", "ASCII is cut where the limit is");
    Assert(Utf8Text::Prefix("abc", 77) == "abc", "a limit past the end gives the whole string");
    Assert(Utf8Text::PrefixLength("abc", 77) == 3, "PrefixLength: the whole length");

    const std::string s2 = "a" + kEAcute + "b";  // 61 C3 A9 62
    Assert(Utf8Text::Prefix(s2, 0) == "", "2-byte: limit 0");
    Assert(Utf8Text::Prefix(s2, 1) == "a", "2-byte: the limit is the lead byte, a boundary");
    Assert(Utf8Text::Prefix(s2, 2) == "a", "2-byte: the cut falls after the lead byte and backs up");
    Assert(Utf8Text::Prefix(s2, 3) == "a" + kEAcute, "2-byte: the limit is the next character");
    Assert(Utf8Text::Prefix(s2, 4) == s2, "2-byte: at the end");
    Assert(Utf8Text::Prefix(s2, 9) == s2, "2-byte: limit past the end");

    const std::string s4 = "ab" + kEmoji + "cd";  // 61 62 F0 9F 98 80 63 64
    Assert(Utf8Text::Prefix(s4, 3) == "ab", "4-byte: one byte of the character in");
    Assert(Utf8Text::Prefix(s4, 4) == "ab", "4-byte: two bytes in");
    Assert(Utf8Text::Prefix(s4, 5) == "ab", "4-byte: three bytes in, the cut backs up three");
    Assert(Utf8Text::Prefix(s4, 6) == "ab" + kEmoji, "4-byte: the limit is the character's end");
    Assert(Utf8Text::Prefix(s4, 7) == "ab" + kEmoji + "c", "4-byte: one ASCII byte after it");

    // The incident: a diary title over 80 bytes is cut to 77 and given an
    // ellipsis, and the em dash sits at bytes 76 to 78.
    const std::string a76(76, 'a');
    const std::string incident = a76 + kEmDash + "bcd";
    Assert(Utf8Text::Prefix(incident, 76) == a76, "incident: the limit is the lead byte");
    Assert(Utf8Text::Prefix(incident, 77) == a76, "incident: the cut falls one byte in");
    Assert(Utf8Text::Prefix(incident, 78) == a76, "incident: the cut falls two bytes in");
    Assert(Utf8Text::Prefix(incident, 79) == a76 + kEmDash, "incident: the limit is the character's end");
    Assert(Utf8Text::PrefixLength(incident, 77) == 76, "incident: PrefixLength backs up one");
    Assert(IsValidUtf8(Utf8Text::Prefix(incident, 77) + "..."), "incident: the cut title with its ellipsis is valid UTF-8");

    return 0;
}

int TestSuffixAndTruncate() {
    std::cerr << "  [Utf8Text] Suffix and Truncate...\n";

    Assert(Utf8Text::Suffix("", 5) == "", "empty input stays empty");
    Assert(Utf8Text::Suffix("abc", 0) == "", "a zero limit gives an empty suffix");
    Assert(Utf8Text::Suffix("plain ascii text", 5) == " text", "ASCII is cut where the limit is");
    Assert(Utf8Text::Suffix("abc", 77) == "abc", "a limit past the end gives the whole string");

    const std::string s2 = "a" + kEAcute + "b";  // 61 C3 A9 62
    Assert(Utf8Text::Suffix(s2, 1) == "b", "2-byte: the limit is the character's end, a boundary");
    Assert(Utf8Text::Suffix(s2, 2) == "b", "2-byte: the cut falls on the lead byte and moves on");
    Assert(Utf8Text::Suffix(s2, 3) == kEAcute + "b", "2-byte: the limit is the character's start");
    Assert(Utf8Text::SuffixStart(s2, 2) == 3, "SuffixStart: past the lead byte");

    const std::string s4 = "ab" + kEmoji + "cd";  // 61 62 F0 9F 98 80 63 64
    Assert(Utf8Text::Suffix(s4, 2) == "cd", "4-byte: the limit is the character's end");
    Assert(Utf8Text::Suffix(s4, 3) == "cd", "4-byte: one byte in");
    Assert(Utf8Text::Suffix(s4, 4) == "cd", "4-byte: two bytes in");
    Assert(Utf8Text::Suffix(s4, 5) == "cd", "4-byte: three bytes in, the cut moves on three");
    Assert(Utf8Text::SuffixStart(s4, 5) == 6, "SuffixStart: three steps on");
    Assert(Utf8Text::Suffix(s4, 6) == kEmoji + "cd", "4-byte: the limit is the character's start");

    std::string s = std::string(76, 'a') + kEmDash + "bcd";
    Utf8Text::Truncate(s, 77);
    Assert(s == std::string(76, 'a'), "Truncate: the cut keeps the whole character out");
    Assert(IsValidUtf8(s + "..."), "Truncate: the result with its ellipsis is valid UTF-8");

    std::string under = "abc";
    Utf8Text::Truncate(under, 50000);
    Assert(under == "abc", "Truncate: a string under the limit is left alone");

    std::string four = "ab" + kEmoji + "cd";
    Utf8Text::Truncate(four, 5);
    Assert(four == "ab", "Truncate: backs up three bytes");

    return 0;
}

int TestInvalidInputKeepsTheCut() {
    std::cerr << "  [Utf8Text] input that is not UTF-8 at the cut...\n";

    // Four stray continuation bytes: from a cut inside them, no lead byte is
    // within reach.
    const std::string run = "ab" + kStray + kStray + kStray + kStray + "cd";  // 61 62 80 80 80 80 63 64
    Assert(Utf8Text::Prefix(run, 5) == run.substr(0, 5), "Prefix: the cut stays where it was put");
    Assert(Utf8Text::PrefixLength(run, 5) == 5, "PrefixLength: reports the caller's cut");
    Assert(Utf8Text::Prefix(run, 6) == run.substr(0, 6), "Prefix: a boundary within reach is still honoured");

    // Five stray continuation bytes at the end of the string.
    const std::string tail = "ab" + kStray + kStray + kStray + kStray + kStray;  // 61 62 80 80 80 80 80
    Assert(Utf8Text::Suffix(tail, 5) == tail.substr(2), "Suffix: the cut stays where it was put");
    Assert(Utf8Text::SuffixStart(tail, 5) == 2, "SuffixStart: reports the caller's cut");

    return 0;
}

// Over every limit: the result is a prefix (or suffix) of the input, no longer
// than the limit, valid UTF-8, and as long as a valid one can be (one more byte
// would not be valid UTF-8).
int TestProperties() {
    std::cerr << "  [Utf8Text] properties over every limit...\n";
    const std::string samples[] = {
        "",
        "ascii only",
        kEAcute,
        kEmDash,
        kEmoji,
        "a" + kEAcute + kEmDash + kEmoji + "b",
        std::string(76, 'a') + kEmDash + "bcd",
        "ab" + kEmoji + "cd",
        kEmoji + kEmoji,
        std::string(3, 'z') + kEAcute,
    };
    const std::size_t sampleCount = sizeof(samples) / sizeof(samples[0]);

    std::size_t checks = 0;
    for (std::size_t n = 0; n < sampleCount; ++n) {
        const std::string& s = samples[n];
        for (std::size_t limit = 0; limit <= s.size() + 2; ++limit) {
            const std::string label = "string " + std::to_string(n) + ", limit " + std::to_string(limit);
            const std::size_t cap = std::min(limit, s.size());
            const std::string p = Utf8Text::Prefix(s, limit);
            const std::string q = Utf8Text::Suffix(s, limit);

            Assert(p == s.substr(0, p.size()), label + ": the prefix is a prefix of the input");
            Assert(p.size() <= limit, label + ": the prefix is within the limit");
            Assert(IsValidUtf8(p), label + ": the prefix is valid UTF-8");
            Assert(p.size() == cap || !IsValidUtf8(p + s.substr(p.size(), 1)),
                   label + ": no longer prefix within the limit is valid UTF-8");

            Assert(q == s.substr(s.size() - q.size()), label + ": the suffix is a suffix of the input");
            Assert(q.size() <= limit, label + ": the suffix is within the limit");
            Assert(IsValidUtf8(q), label + ": the suffix is valid UTF-8");
            Assert(q.size() == cap || !IsValidUtf8(s.substr(s.size() - q.size() - 1, 1) + q),
                   label + ": no longer suffix within the limit is valid UTF-8");
            ++checks;
        }
    }
    std::cerr << "  [Utf8Text] " << checks << " limits checked across " << sampleCount << " strings\n";
    return 0;
}

} // namespace

int main() {
    TestPrefix();
    TestSuffixAndTruncate();
    TestInvalidInputKeepsTheCut();
    TestProperties();
    if (g_failures == 0) {
        std::cerr << "Utf8TextTests: all assertions passed\n";
        return 0;
    }
    std::cerr << "Utf8TextTests: " << g_failures << " assertion(s) failed\n";
    return 1;
}
