#pragma once

#include <cstddef>
#include <string>

namespace animus::kernel {

// #389: a cut at a byte count must not split a UTF-8 character.
//
// std::string counts bytes, so `s.substr(0, 77)` lands inside a multi-byte
// character whenever byte 77 is a continuation byte. The text that leaves the
// kernel (system message, tool result, compaction summary, database row) is
// then not valid UTF-8. A strict provider rejects the whole request with
// HTTP 400; PostgreSQL rejects the row.
//
// UTF-8 is self-synchronising. An ASCII byte (0x00..0x7F) never appears inside
// a multi-byte character, and every byte of a multi-byte character after the
// first is a continuation byte (0x80..0xBF). So a cut is safe exactly when the
// byte after it is ASCII or a lead byte. An unsafe cut is made safe by moving
// it back over the continuation bytes to the lead byte of the character it fell
// into; a character is at most 4 bytes, so that is at most 3 steps.
//
// The boundary is a code point boundary, not a grapheme cluster boundary: a
// cut between a base character and a combining mark, or inside an emoji
// sequence, still yields valid UTF-8, which is what a provider checks.
//
// When the input is not valid UTF-8 at the cut (no lead byte within 3 bytes),
// the cut stays where the caller put it. Nothing here repairs bytes that were
// already broken.
struct Utf8Text {
    // True when byte `pos` starts a character, or when `pos` is the end of
    // the string. For a prefix `s.substr(0, pos)`, true means the prefix ends
    // on a character boundary.
    static bool IsCharBoundary(const std::string& s, std::size_t pos) {
        if (pos >= s.size()) return true;
        return (static_cast<unsigned char>(s[pos]) & 0xC0) != 0x80;
    }

    // The length of the longest prefix of `s` that is at most `maxBytes` long
    // and ends on a character boundary.
    static std::size_t PrefixLength(const std::string& s, std::size_t maxBytes) {
        if (maxBytes >= s.size()) return s.size();
        std::size_t pos = maxBytes;
        for (int back = 0; back < 3 && pos > 0 && !IsCharBoundary(s, pos); ++back) {
            --pos;
        }
        return IsCharBoundary(s, pos) ? pos : maxBytes;
    }

    // The start of the longest suffix of `s` that is at most `maxBytes` long
    // and starts on a character boundary.
    static std::size_t SuffixStart(const std::string& s, std::size_t maxBytes) {
        if (maxBytes >= s.size()) return 0;
        const std::size_t start = s.size() - maxBytes;
        std::size_t pos = start;
        for (int fwd = 0; fwd < 3 && !IsCharBoundary(s, pos); ++fwd) {
            ++pos;
        }
        return IsCharBoundary(s, pos) ? pos : start;
    }

    // The first at most `maxBytes` of `s`, ending on a character boundary.
    static std::string Prefix(const std::string& s, std::size_t maxBytes) {
        return s.substr(0, PrefixLength(s, maxBytes));
    }

    // The last at most `maxBytes` of `s`, starting on a character boundary.
    static std::string Suffix(const std::string& s, std::size_t maxBytes) {
        return s.substr(SuffixStart(s, maxBytes));
    }

    // Shortens `s` in place to `Prefix(s, maxBytes)`.
    static void Truncate(std::string& s, std::size_t maxBytes) {
        s.resize(PrefixLength(s, maxBytes));
    }
};

} // namespace animus::kernel
