// Utf8TextTests - a byte-count cut keeps characters whole (issue #389)
//
// Six coverage groups:
//   1. Prefix: 2-, 3- and 4-byte characters at every offset around the cut,
//      including the incident's shape (an em dash at bytes 76-78 under a
//      77-byte limit) and a cut that has to back up the full three bytes.
//   2. Suffix, and the in-place Truncate.
//   3. Input that is not UTF-8 at the cut: the cut stays where it was put.
//   4. Properties, over every limit of ten strings: the result is a prefix
//      (or a suffix) of the input, no longer than the limit, valid UTF-8, and
//      as long as a valid one can be.
//   5. Well-formed UTF-8 (issue #420): IsValid, SequenceAt and Sanitize over
//      every class of damage, including the incident's bytes (a lead byte
//      followed by a newline) and the far side of a split character.
//   6. Pieces: PrefixLength(s, from, maxBytes) walked over a string covers it
//      exactly with a limit of 4 or more, each piece within the limit and
//      ending where a character begins; a narrower limit stops at the first
//      character that does not fit.
//
// UTF-8 validation here is independent of the code under test.
#include "animus_kernel/Utf8Text.h"

#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <string>
#include <utility>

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

// ---------------------------------------------------------------------------
// #420: well-formed UTF-8
//
// The cuts above keep characters whole. These say whether the text is
// well-formed UTF-8 at all, and repair it when it is not. The incident: a
// sender split an em dash across two IRC messages, the receiving side kept
// both with a newline between them, and the bytes E2 0A 5B (lead byte,
// newline, bracket) then failed every model request and every attempt to
// store the turn.
// ---------------------------------------------------------------------------

// Raw bytes with no escape sequences to get wrong: "\303A" is two bytes
// where "\xC3A" would be one out-of-range escape.
std::string Bytes(std::initializer_list<unsigned char> list) {
    std::string out;
    for (unsigned char b : list) out += static_cast<char>(b);
    return out;
}

std::string Hex(const std::string& s) {
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    for (unsigned char b : s) {
        if (!out.empty()) out += ' ';
        out += digits[b >> 4];
        out += digits[b & 0x0F];
    }
    return out;
}

const std::string kReplacement = Bytes({0xEF, 0xBF, 0xBD});  // U+FFFD REPLACEMENT CHARACTER

struct Sample {
    std::string bytes;
    const char* what;
};

const Sample kWellFormed[] = {
    {"", "empty"},
    {"ascii only, with a newline\n", "ASCII"},
    {kEAcute, "a two-byte character"},
    {kEmDash, "a three-byte character"},
    {kEmoji, "a four-byte character"},
    {Bytes({0xC2, 0x80}), "U+0080, the first two-byte code point"},
    {Bytes({0xDF, 0xBF}), "U+07FF, the last two-byte code point"},
    {Bytes({0xE0, 0xA0, 0x80}), "U+0800, the first three-byte code point"},
    {Bytes({0xEF, 0xBF, 0xBF}), "U+FFFF, the last three-byte code point"},
    {Bytes({0xF0, 0x90, 0x80, 0x80}), "U+10000, the first four-byte code point"},
    {Bytes({0xF4, 0x8F, 0xBF, 0xBF}), "U+10FFFF, the last code point"},
    {"caf" + kEAcute + " " + kEmDash + " " + kEmoji, "mixed"},
};

const Sample kIllFormed[] = {
    {Bytes({0x80}), "a stray continuation byte"},
    {Bytes({0xBF}), "a stray last continuation byte"},
    {Bytes({0xC0, 0x80}), "an overlong two-byte form (C0)"},
    {Bytes({0xC1, 0xBF}), "an overlong two-byte form (C1)"},
    {Bytes({0xE0, 0x80, 0x80}), "an overlong three-byte form"},
    {Bytes({0xF0, 0x80, 0x80, 0x80}), "an overlong four-byte form"},
    {Bytes({0xED, 0xA0, 0x80}), "a UTF-16 surrogate (U+D800)"},
    {Bytes({0xED, 0xBF, 0xBF}), "a UTF-16 surrogate (U+DFFF)"},
    {Bytes({0xE0, 0x9F, 0xBF}), "a second byte below its lead byte's range"},
    {Bytes({0xF0, 0x8F, 0x80, 0x80}), "a second byte below its lead byte's range"},
    {Bytes({0xF4, 0x90, 0x80, 0x80}), "above U+10FFFF"},
    {Bytes({0xF5, 0x80, 0x80, 0x80}), "a lead byte UTF-8 never uses (F5)"},
    {Bytes({0xFF}), "a lead byte UTF-8 never uses (FF)"},
    {Bytes({0xC3}), "a two-byte character cut off after its lead byte"},
    {Bytes({0xE2, 0x82}), "a three-byte character one byte short at the end"},
    {Bytes({0xF0, 0x9F, 0x98}), "a four-byte character one byte short at the end"},
    {Bytes({0xC3, 0x41}), "a lead byte followed by ASCII"},
    {Bytes({0xE2, 0x28}), "a three-byte lead byte followed by ASCII"},
    {Bytes({0xE2, 0x80, 0x41}), "a three-byte character interrupted by ASCII at its last byte"},
    {Bytes({0xF0, 0x9F, 0x41}), "a four-byte character interrupted by ASCII at its third byte"},
    {Bytes({0xF0, 0x9F, 0x92, 0x41}), "a four-byte character interrupted by ASCII at its last byte"},
    {Bytes({0xE2, 0x0A, 0x5B}), "the incident: a lead byte, a newline, a bracket"},
    {Bytes({0x80, 0x94}), "the incident: the far side of a split character"},
    {"it " + Bytes({0xE2, 0x0A, 0x5B}) + "peer] then " + kEmDash + " ok",
     "the incident's bytes inside otherwise well-formed text"},
};

int TestIsValid() {
    std::cerr << "  [Utf8Text] IsValid...\n";
    for (const Sample& s : kWellFormed) {
        Assert(IsValidUtf8(s.bytes),
               "IsValid: the test's own validator accepts " + std::string(s.what));
        Assert(Utf8Text::IsValid(s.bytes),
               "IsValid: accepts " + std::string(s.what) + " (" + Hex(s.bytes) + ")");
    }
    for (const Sample& s : kIllFormed) {
        Assert(!IsValidUtf8(s.bytes),
               "IsValid: the test's own validator rejects " + std::string(s.what));
        Assert(!Utf8Text::IsValid(s.bytes),
               "IsValid: rejects " + std::string(s.what) + " (" + Hex(s.bytes) + ")");
    }
    return 0;
}

int TestSequenceAt() {
    std::cerr << "  [Utf8Text] SequenceAt...\n";
    std::size_t subpart = 99;
    Assert(Utf8Text::SequenceAt("a", 0, &subpart) == 1, "SequenceAt: ASCII is one byte");
    Assert(Utf8Text::SequenceAt(kEAcute, 0, &subpart) == 2, "SequenceAt: a two-byte character");
    Assert(Utf8Text::SequenceAt(kEmDash, 0, &subpart) == 3, "SequenceAt: a three-byte character");
    Assert(Utf8Text::SequenceAt(kEmoji, 0, &subpart) == 4, "SequenceAt: a four-byte character");

    const std::string cut = Bytes({0xE2, 0x0A, 0x5B});  // the incident's bytes
    Assert(Utf8Text::SequenceAt(cut, 0, &subpart) == 0,
           "SequenceAt: a lead byte that nothing continues is ill-formed");
    Assert(subpart == 1, "SequenceAt: that ill-formed subpart is the lead byte alone");
    const std::string shortAtEnd = Bytes({0xE2, 0x82});
    Assert(Utf8Text::SequenceAt(shortAtEnd, 0, &subpart) == 0,
           "SequenceAt: a character cut off at the end is ill-formed");
    Assert(subpart == 2, "SequenceAt: that ill-formed subpart is the bytes that were present");
    Assert(Utf8Text::SequenceAt(kStray, 0, &subpart) == 0,
           "SequenceAt: a stray continuation byte is ill-formed");
    Assert(subpart == 1, "SequenceAt: a stray continuation byte is its own subpart");
    const std::string surrogate = Bytes({0xED, 0xA0, 0x80});
    Assert(Utf8Text::SequenceAt(surrogate, 0, &subpart) == 0, "SequenceAt: a surrogate is ill-formed");
    Assert(subpart == 1, "SequenceAt: the surrogate's subpart is its lead byte (A0 cannot follow ED)");

    // A sequence interrupted after a good continuation byte: the first
    // byte's range check cannot catch this one.
    const std::string interrupted = Bytes({0xE2, 0x80, 0x41});
    Assert(Utf8Text::SequenceAt(interrupted, 0, &subpart) == 0,
           "SequenceAt: a character interrupted by ASCII before its end is ill-formed");
    Assert(subpart == 2,
           "SequenceAt: that subpart is the lead byte and the continuation byte that was present");
    const std::string interrupted4 = Bytes({0xF0, 0x9F, 0x92, 0x41});
    Assert(Utf8Text::SequenceAt(interrupted4, 0, &subpart) == 0,
           "SequenceAt: a four-byte character interrupted at its last byte is ill-formed");
    Assert(subpart == 3, "SequenceAt: that subpart is the three bytes that were present");
    return 0;
}

int TestSanitize() {
    std::cerr << "  [Utf8Text] Sanitize...\n";

    Assert(Utf8Text::Sanitize("") == "", "Sanitize: empty input stays empty");
    for (const Sample& s : kWellFormed) {
        std::size_t replaced = 1;
        const std::string out = Utf8Text::Sanitize(s.bytes, &replaced);
        Assert(out == s.bytes && replaced == 0,
               "Sanitize: leaves well-formed input alone (" + std::string(s.what) + ")");
    }

    struct Case {
        std::string in;
        std::string out;
        std::size_t count;
        const char* what;
    };
    const Case cases[] = {
        {Bytes({0xE2, 0x0A, 0x5B}), kReplacement + "\n[", 1,
         "the incident: lead byte, newline, bracket"},
        {Bytes({0x80, 0x94}), kReplacement + kReplacement, 2,
         "the incident: a split character's far side (two stray bytes, two replacements)"},
        {"caf" + Bytes({0xE9}), "caf" + kReplacement, 1, "Latin-1 read as UTF-8"},
        {Bytes({0xC3}), kReplacement, 1, "cut off after the lead byte"},
        {Bytes({0xE2, 0x82}), kReplacement, 1, "three-byte character one byte short at the end"},
        {Bytes({0xE2, 0x80, 0x41}), kReplacement + "A", 1,
         "three-byte character interrupted by ASCII at its last byte"},
        {Bytes({0xF0, 0x9F, 0x92, 0x41}), kReplacement + "A", 1,
         "four-byte character interrupted by ASCII at its last byte"},
        {Bytes({0xF0, 0x9F, 0x98}), kReplacement, 1, "four-byte character one byte short at the end"},
        {Bytes({0xC3, 0x41}), kReplacement + "A", 1, "lead byte followed by ASCII"},
        {Bytes({0xC0, 0x80}), kReplacement + kReplacement, 2,
         "overlong C0 80: neither byte can start a character"},
        {Bytes({0xED, 0xA0, 0x80}), kReplacement + kReplacement + kReplacement, 3,
         "surrogate ED A0 80: each byte is its own subpart"},
        {Bytes({0xF4, 0x90, 0x80, 0x80}), kReplacement + kReplacement + kReplacement + kReplacement, 4,
         "above U+10FFFF: each byte is its own subpart"},
        {kStray, kReplacement, 1, "one stray byte"},
    };
    for (const Case& c : cases) {
        std::size_t replaced = 99;
        const std::string got = Utf8Text::Sanitize(c.in, &replaced);
        Assert(got == c.out, std::string("Sanitize: ") + c.what + " -> expected " + Hex(c.out) +
                                     ", got " + Hex(got));
        Assert(replaced == c.count, std::string("Sanitize: ") + c.what + " -> expected " +
                                         std::to_string(c.count) + " replacement(s), got " +
                                         std::to_string(replaced));
        Assert(IsValidUtf8(got), std::string("Sanitize: ") + c.what + " -> the result is well-formed");
    }

    // Damage in more than one place, around well-formed text.
    std::size_t replaced = 0;
    const std::string mixed =
        "it " + Bytes({0xE2, 0x0A, 0x5B}) + "peer] then " + kEmDash + " and " + Bytes({0x80, 0x94}) + " end";
    const std::string repaired = Utf8Text::Sanitize(mixed, &replaced);
    Assert(repaired == "it " + kReplacement + "\n[peer] then " + kEmDash + " and " +
                            kReplacement + kReplacement + " end",
           "Sanitize: repairs every damaged place and nothing else, got " + Hex(repaired));
    Assert(replaced == 3, "Sanitize: counts three replacements, got " + std::to_string(replaced));

    // No counter given: still repaired.
    Assert(Utf8Text::Sanitize("a" + kStray + "b") == "a" + kReplacement + "b",
           "Sanitize: repairs without a counter");

    // Every ill-formed sample comes back well-formed, with something replaced.
    for (const Sample& s : kIllFormed) {
        std::size_t n = 0;
        const std::string out = Utf8Text::Sanitize(s.bytes, &n);
        Assert(IsValidUtf8(out),
               "Sanitize: the result is well-formed (" + std::string(s.what) + "), got " + Hex(out));
        Assert(n > 0, "Sanitize: something was replaced (" + std::string(s.what) + ")");
    }
    return 0;
}

// PrefixLength(s, from, maxBytes) is what an outgoing message is cut with.
int TestPieces() {
    std::cerr << "  [Utf8Text] pieces...\n";

    Assert(Utf8Text::PrefixLength("", 0, 2) == 0, "pieces: an empty string");
    Assert(Utf8Text::PrefixLength("abc", 0, 2) == 2, "pieces: the limit is relative to from");
    Assert(Utf8Text::PrefixLength("abc", 1, 2) == 2, "pieces: from inside the string");
    Assert(Utf8Text::PrefixLength("abc", 2, 2) == 1, "pieces: the rest of the string");
    Assert(Utf8Text::PrefixLength("abc", 3, 2) == 0, "pieces: from at the end leaves nothing");
    Assert(Utf8Text::PrefixLength("abc", 4, 2) == 0, "pieces: from past the end leaves nothing");

    // The incident (#420): an em dash occupies bytes 1139 to 1141 of a
    // 1,643-byte message cut every 380 bytes. The third cut falls at 1140.
    const std::string incident = std::string(1139, 'a') + kEmDash + std::string(501, 'b');
    Assert(incident.size() == 1643, "incident: the sample is 1,643 bytes");
    Assert(Utf8Text::PrefixLength(incident, 760, 380) == 379,
           "incident: the cut at byte 1140 backs up to the lead byte");
    Assert(Utf8Text::PrefixLength(incident, 1139, 380) == 380, "incident: from the lead byte, a full piece");
    Assert(Utf8Text::PrefixLength(incident, 1519, 380) == 124, "incident: the last piece is the rest");

    // Walk each sample with every limit: each piece is within the limit and,
    // for well-formed input, ends where a character begins with no room for
    // one more. A limit of 4 or more covers the whole string. A narrower
    // limit covers it up to the first character that does not fit and stops
    // there: the function returns 0 rather than a cut inside a character.
    struct Walk {
        std::string s;
        bool wellFormed;
        const char* what;
    };
    const Walk walks[] = {
        {"", true, "empty"},
        {"ascii only", true, "ASCII"},
        {kEAcute, true, "two-byte characters only"},
        {kEmDash, true, "three-byte characters only"},
        {kEmoji, true, "four-byte characters only"},
        {"a" + kEAcute + kEmDash + kEmoji + "b", true, "mixed"},
        {incident, true, "the incident's layout"},
        {kStray + kStray + kStray + kStray + "cd", false, "stray continuation bytes"},
    };
    // The width of the character at `i`, read from its lead byte: the test's
    // own oracle for the well-formed samples, independent of the header.
    auto charWidth = [](const std::string& s, std::size_t i) {
        const unsigned char lead = static_cast<unsigned char>(s[i]);
        if (lead < 0x80U) return std::size_t(1);
        if (lead < 0xE0U) return std::size_t(2);
        if (lead < 0xF0U) return std::size_t(3);
        return std::size_t(4);
    };
    std::size_t checked = 0;
    std::size_t narrow = 0;  // walks that stopped at a character too wide for the limit
    for (const Walk& w : walks) {
        for (std::size_t maxBytes = 1; maxBytes <= 12; ++maxBytes) {
            const std::string label = std::string(w.what) + ", limit " + std::to_string(maxBytes);
            std::string joined;
            std::size_t from = 0;
            for (;;) {
                const std::size_t len = Utf8Text::PrefixLength(w.s, from, maxBytes);
                if (len == 0) break;
                Assert(len <= maxBytes, label + ": a piece is within the limit");
                Assert(from + len <= w.s.size(), label + ": a piece stays inside the string");
                if (w.wellFormed && from + len < w.s.size()) {
                    Assert(Utf8Text::IsCharBoundary(w.s, from + len),
                           label + ": a piece ends where a character begins");
                    Assert(len + charWidth(w.s, from + len) > maxBytes,
                           label + ": the next character does not fit");
                }
                joined += w.s.substr(from, len);
                from += len;
            }
            Assert(joined == w.s.substr(0, from),
                   label + ": the pieces join back to what they cover");
            if (from < w.s.size()) {
                Assert(w.wellFormed && charWidth(w.s, from) > maxBytes,
                       label + ": it stopped only where the next character is wider than the limit");
                ++narrow;
            }
            if (w.wellFormed && maxBytes >= 4) {
                Assert(from == w.s.size(), label + ": a limit of 4 or more covers the whole string");
            }
            ++checked;
        }
    }
    std::cerr << "  [Utf8Text] " << checked << " walks checked, " << narrow
              << " stopped at a character wider than the limit\n";
    return 0;
}

} // namespace

int main() {
    TestPrefix();
    TestSuffixAndTruncate();
    TestInvalidInputKeepsTheCut();
    TestProperties();
    TestIsValid();
    TestSequenceAt();
    TestSanitize();
    TestPieces();
    if (g_failures == 0) {
        std::cerr << "Utf8TextTests: all assertions passed\n";
        return 0;
    }
    std::cerr << "Utf8TextTests: " << g_failures << " assertion(s) failed\n";
    return 1;
}
