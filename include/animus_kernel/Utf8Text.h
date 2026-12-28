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

    // The same cut for a piece that starts at byte `from`: the length of the
    // longest prefix of `s.substr(from)` that is at most `maxBytes` long and
    // ends on a character boundary. With `maxBytes` of 4 or more it is always
    // at least 1 when `from` names a byte, so a loop that advances by it ends.
    static std::size_t PrefixLength(const std::string& s, std::size_t from, std::size_t maxBytes) {
        if (from >= s.size()) return 0;
        const std::size_t rest = s.size() - from;
        if (maxBytes >= rest) return rest;
        std::size_t pos = from + maxBytes;
        for (int back = 0; back < 3 && pos > from && !IsCharBoundary(s, pos); ++back) {
            --pos;
        }
        return IsCharBoundary(s, pos) ? pos - from : maxBytes;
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

    // --- Well-formed UTF-8 (#420) ---
    //
    // The functions above place a cut. These say whether the text between cuts
    // is well-formed UTF-8, and repair it when it is not. Text can arrive
    // ill-formed from a peer (a client on a legacy encoding, an older build
    // that split a character), and it must not travel on: a strict provider
    // rejects the whole request that carries it, PostgreSQL rejects the row.

    // Length of the well-formed UTF-8 sequence that starts at byte `i` (1 for
    // ASCII, 2 to 4 otherwise). Returns 0 when the bytes at `i` do not form
    // one; `*subpart` then receives the length of the ill-formed subsequence
    // there, which is at least 1: the lead byte alone when the next byte
    // cannot continue it, or the lead byte plus the continuation bytes that
    // were present when the sequence is cut short.
    static std::size_t SequenceAt(const std::string& s, std::size_t i, std::size_t* subpart) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        std::size_t need = 0;
        if (b0 < 0x80) return 1;
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            need = 1;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            need = 2;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            need = 3;
        } else {
            // A stray continuation byte, or a lead byte UTF-8 never uses: C0
            // and C1 are the overlong two-byte forms, F5 upward is above
            // U+10FFFF.
            *subpart = 1;
            return 0;
        }
        // The first continuation byte carries the range that rejects overlong
        // forms and surrogates (U+D800..U+DFFF).
        unsigned char lo = 0x80;
        unsigned char hi = 0xBF;
        if (b0 == 0xE0) lo = 0xA0;
        else if (b0 == 0xED) hi = 0x9F;
        else if (b0 == 0xF0) lo = 0x90;
        else if (b0 == 0xF4) hi = 0x8F;
        std::size_t have = 1;  // bytes of this sequence read so far
        while (have <= need && i + have < s.size()) {
            const unsigned char b = static_cast<unsigned char>(s[i + have]);
            if ((b & 0xC0) != 0x80) break;                 // not a continuation byte
            if (have == 1 && (b < lo || b > hi)) break;    // out of range for this lead
            ++have;
        }
        if (have == need + 1) return have;
        *subpart = have;
        return 0;
    }

    // True when every byte of `s` belongs to a well-formed sequence.
    static bool IsValid(const std::string& s) {
        for (std::size_t i = 0; i < s.size();) {
            std::size_t subpart = 0;
            const std::size_t len = SequenceAt(s, i, &subpart);
            if (len == 0) return false;
            i += len;
        }
        return true;
    }

    // `s` with every ill-formed subsequence replaced by U+FFFD REPLACEMENT
    // CHARACTER, one replacement per subpart (the practice the Unicode
    // standard recommends). Well-formed input comes back unchanged, byte for
    // byte. `replacements`, when given, receives the number written.
    static std::string Sanitize(const std::string& s, std::size_t* replacements = nullptr) {
        std::size_t replaced = 0;
        std::string out;
        bool repairing = false;
        for (std::size_t i = 0; i < s.size();) {
            std::size_t subpart = 0;
            const std::size_t len = SequenceAt(s, i, &subpart);
            if (len > 0) {
                if (repairing) out.append(s, i, len);
                i += len;
                continue;
            }
            if (!repairing) {
                out.assign(s, 0, i);
                repairing = true;
            }
            out += "\357\277\275";  // U+FFFD, three bytes
            ++replaced;
            i += subpart;
        }
        if (replacements) *replacements = replaced;
        return repairing ? out : s;
    }
};

} // namespace animus::kernel
