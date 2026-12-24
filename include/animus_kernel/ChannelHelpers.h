#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <json/json.h>
#include <json/reader.h>
#include <json/writer.h>

namespace animus::kernel {

namespace channel_detail {

inline Json::Value ParseJson(const std::string& json) {
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::istringstream stream(json);
    std::string errors;
    Json::parseFromStream(builder, stream, &root, &errors);
    return root;
}

inline std::string GetString(const Json::Value& v, const std::string& key,
                             const std::string& def = "") {
    if (v.isMember(key) && v[key].isString()) return v[key].asString();
    return def;
}

inline int64_t GetInt(const Json::Value& v, const std::string& key, int64_t def = 0) {
    if (v.isMember(key) && v[key].isInt64()) return v[key].asInt64();
    if (v.isMember(key) && v[key].isInt()) return v[key].asInt();
    return def;
}

// Secret keys that the admin channel API masks on output and treats as
// "unchanged" when a config update sends them blank or masked.
inline bool IsMaskedChannelSecret(const std::string& key) {
    static const std::set<std::string> kMaskedSecrets = {
        "access_token", "app_password", "server_password", "client_secret",
        "refresh_token", "api_key", "bot_token",
        // Calls relay secrets (#361)
        "turn_password", "internal_secret",
        // Slack app-level token, and the Bluesky session tokens the adapter
        // writes back after every login. The credential scrub vaults all
        // three and the load-time merge-back returns them to the in-memory
        // config in clear.
        "app_token", "access_jwt", "refresh_jwt"};
    return kMaskedSecrets.count(key) != 0;
}

// Config-update semantics of the admin channel route (PATCH
// /api/v1/channels/{name}), #367. The stored config is the base and the
// request is applied on top of it, one top-level key at a time:
//   - a key the request leaves out keeps its stored value, so a form that
//     sends only its own fields no longer removes keys set through the API;
//   - a secret sent blank or as the mask "***" keeps its stored value;
//   - a null removes the key (the way to clear a field).
// A nested object is replaced as a whole, not merged.
inline Json::Value MergeChannelConfigUpdate(const Json::Value& stored,
                                            const Json::Value& request) {
    Json::Value merged = stored.isObject() ? stored : Json::Value(Json::objectValue);
    if (!request.isObject()) return merged;
    for (const auto& key : request.getMemberNames()) {
        const Json::Value& value = request[key];
        if (IsMaskedChannelSecret(key) && value.isString() && merged.isMember(key)
            && (value.asString().empty() || value.asString() == "***")) {
            continue;
        }
        if (value.isNull()) {
            merged.removeMember(key);
            continue;
        }
        merged[key] = value;
    }
    return merged;
}

// The admin form sends null for a field the user left empty. On create
// there is no stored config to merge onto, so a null is simply "not set".
inline Json::Value WithoutNullMembers(const Json::Value& config) {
    if (!config.isObject()) return config;
    Json::Value out = config;
    for (const auto& key : config.getMemberNames()) {
        if (config[key].isNull()) out.removeMember(key);
    }
    return out;
}

inline std::string UrlEncode(const std::string& input) {
    std::string result;
    for (char c : input) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '~') {
            result += c;
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", static_cast<unsigned char>(c));
            result += buf;
        }
    }
    return result;
}

inline std::string Base64EncodeStr(const std::string& input) {
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve(((input.size() + 2) / 3) * 4);
    for (size_t i = 0; i < input.size(); i += 3) {
        uint32_t n = static_cast<uint8_t>(input[i]) << 16;
        if (i + 1 < input.size()) n |= static_cast<uint8_t>(input[i + 1]) << 8;
        if (i + 2 < input.size()) n |= static_cast<uint8_t>(input[i + 2]);
        result += table[(n >> 18) & 0x3F];
        result += table[(n >> 12) & 0x3F];
        result += (i + 1 < input.size()) ? table[(n >> 6) & 0x3F] : '=';
        result += (i + 2 < input.size()) ? table[n & 0x3F] : '=';
    }
    return result;
}

inline std::string JsonCompact(const Json::Value& v) {
    Json::StreamWriterBuilder wb;
    wb.settings_["indentation"] = "";
    return Json::writeString(wb, v);
}

// Split `text` into chunks of at most `limit` bytes, breaking at natural
// boundaries (paragraph > line > word > hard cut). Markdown-aware: when a
// break lands inside an open ``` fence, the chunk closes the fence and the
// next chunk reopens it, so rendered code blocks survive reassembly. Each
// chunk reserves 8 bytes of headroom for that close+reopen surgery.
// Returns {text} unchanged when it already fits. Heuristic note: fences are
// counted as literal ``` occurrences; inline triple backticks are rare
// enough that the trade is worth it (#30).
inline std::vector<std::string> SplitForLimit(const std::string& text, size_t limit) {
    if (limit < 16) limit = 16;  // floor: guarantees the loop always advances
    if (text.size() <= limit) return {text};

    const size_t budget = limit - 8;  // reserve close ("\n```") + reopen ("```\n") room
    std::vector<std::string> chunks;
    size_t pos = 0;
    bool fenceOpen = false;  // true when the previous chunk ended inside a fence

    auto countFences = [](const std::string& s) {
        size_t n = 0;
        for (size_t f = s.find("```"); f != std::string::npos; f = s.find("```", f + 3)) ++n;
        return n;
    };
    auto bodyHasOpenerTail = [&countFences](const std::string& body) {
        const size_t lf = body.rfind("```");
        if (lf == std::string::npos) return false;
        const std::string tail = body.substr(lf + 3);
        return tail.empty()
            || (tail.back() == '\n' && tail.substr(0, tail.size() - 1).find('\n') == std::string::npos);
    };

    while (pos < text.size()) {
        const size_t cap = (fenceOpen ? budget - 4 : budget);
        size_t end = (text.size() - pos <= cap) ? text.size() : pos + cap;

        // Find a natural break point at or before `end`, preferring
        // paragraph, then line, then word boundaries. Falls back to a hard cut.
        // Note: rfind requires the whole match within [0, pos], so multi-byte
        // delimiters get pos+1 to catch boundaries straddling the window edge.
        size_t breakPoint;
        if (end == text.size()) {
            breakPoint = end;
        } else {
            breakPoint = std::string::npos;
            size_t dd = text.rfind("\n\n", end + 1);
            if (dd != std::string::npos && dd >= pos) breakPoint = dd + 2;
            if (breakPoint == std::string::npos) {
                size_t sd = text.rfind('\n', end);
                if (sd != std::string::npos && sd + 1 > pos) breakPoint = sd + 1;
            }
            if (breakPoint == std::string::npos) {
                size_t sp = text.rfind(' ', end);
                if (sp != std::string::npos && sp + 1 > pos) breakPoint = sp + 1;
            }
            if (breakPoint == std::string::npos || breakPoint > end + 2) breakPoint = end;
        }
        if (breakPoint <= pos) breakPoint = pos + 1;  // always advance

        std::string body = text.substr(pos, breakPoint - pos);
        size_t fenceCount = countFences(body);
        bool openAfter = ((fenceCount % 2) == 1) ^ fenceOpen;
        const bool isLast = (breakPoint >= text.size());

        // Opener-straddle guard: if the body ends with a fence opener line
        // (``` plus optional language tag plus newline, no content line after
        // it in this chunk), pull the break back so the fence starts whole in
        // the next chunk instead of forming a degenerate open/close pair. If
        // the opener sits at the body start, extend forward (hard cut)
        // instead — mid-fence surgery handles it.
        if (openAfter && !isLast) {
            const size_t lastFence = body.rfind("```");
            if (lastFence != std::string::npos) {
                const std::string tail = body.substr(lastFence + 3);
                const bool openerTail = tail.empty()
                    || (tail.back() == '\n' && tail.substr(0, tail.size() - 1).find('\n') == std::string::npos);
                if (openerTail) {
                    if (lastFence > 0) {
                        const size_t cut = body.rfind('\n', lastFence - 1);
                        if (cut != std::string::npos) {
                            breakPoint = pos + cut + 1;
                            body = text.substr(pos, breakPoint - pos);
                            fenceCount = countFences(body);
                            openAfter = ((fenceCount % 2) == 1) ^ fenceOpen;
                        }
                    }
                    if (lastFence == 0 || bodyHasOpenerTail(body)) {
                        // Opener at body start: take the full cap instead.
                        const size_t hardEnd = pos + cap;
                        if (hardEnd > breakPoint && hardEnd <= text.size()) {
                            breakPoint = hardEnd;
                            body = text.substr(pos, breakPoint - pos);
                            fenceCount = countFences(body);
                            openAfter = ((fenceCount % 2) == 1) ^ fenceOpen;
                        }
                    }
                }
            }
        }
        pos = breakPoint;

        std::string chunk;
        if (fenceOpen) chunk += "```\n";  // reopen fence carried from previous chunk
        chunk += body;
        if (openAfter && pos < text.size()) {
            chunk += "\n```";  // close the fence; next chunk reopens it
            fenceOpen = true;
        } else {
            fenceOpen = openAfter;  // final chunk keeps the author's bytes verbatim
        }
        chunks.push_back(std::move(chunk));
    }
    return chunks;
}

inline std::string StripHtmlSimple(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    bool inTag = false;
    bool lastWasSpace = true;
    for (char c : html) {
        if (inTag) { if (c == '>') inTag = false; continue; }
        if (c == '<') { inTag = true; continue; }
        if (c == '\n') { if (!lastWasSpace) { out += '\n'; lastWasSpace = true; } continue; }
        if (c == ' ' || c == '\t' || c == '\r') { if (!lastWasSpace) { out += ' '; lastWasSpace = true; } continue; }
        out += c; lastWasSpace = false;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    return out;
}

// ---------------------------------------------------------------------------
// Email poll cursor (2026-12-04 replay incident).
//
// The email adapter's poll path — the #60 fallback bridge and the explicit
// transport=poll mode — reads the inbox LISTING, which carries no cursor of
// its own. On 2026-12-04 a single fallback pass on a deployed instance
// dispatched 117 of the agent's own sent messages as inbound across 73
// threads: nothing bounded the listing, the self-send guard compared against
// an address field that does not exist (every `from` is display-name form),
// and the seen-id cache dies with the process.
//
// One persisted position per channel replaces all of that:
//
//   cursor = the newest message that has been ACCOUNTED FOR, as the exact
//            key (created_at, message_id)
//
// Both transports move it forward before they dispatch; the poll path
// dispatches only what is strictly newer than it. Nothing at or below the
// cursor is therefore dispatched twice — in-process or after a restart. A
// channel with no stored cursor ENROLLS on its first poll pass: the cursor
// is placed at the newest existing message, so an absent cursor means "skip
// what exists", never "process everything".
//
// Everything here is pure (no I/O) so the walk logic is unit-testable.
// ---------------------------------------------------------------------------

inline bool IEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

/// Bare, lower-cased mailbox address from a From value: `Name <a@B.C>` and
/// `a@B.C` both give `a@b.c`; an unclosed `<` still yields the tail;
/// surrounding whitespace is trimmed. Empty when nothing remains. Best
/// effort rather than RFC-perfect: the only caller compares the result
/// against the inbox's own addresses, and any mismatch degrades toward
/// "treat as foreign" — which the `sent` label still catches for own mail.
inline std::string BareAddress(const std::string& from) {
    const auto lt = std::find(from.begin(), from.end(), '<');
    const auto gt = std::find(from.begin(), from.end(), '>');
    std::string s;
    if (lt != from.end()) {
        s.assign(lt + 1, gt != from.end() ? gt : from.end());
    } else {
        s = from;
    }
    const auto first = std::find_if_not(s.begin(), s.end(),
        [](unsigned char c) { return std::isspace(c) != 0; });
    if (first == s.end()) return {};
    const auto last = std::find_if_not(s.rbegin(), s.rend(),
        [](unsigned char c) { return std::isspace(c) != 0; }).base();
    s.assign(first, last);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

/// True when the message carries `label`. Handles the server's array form
/// (`["sent","unread"]`), an object-with-counts form, and a bare string;
/// comparison is case-insensitive.
inline bool HasLabel(const Json::Value& msg, const std::string& label) {
    if (!msg.isObject()) return false;
    const Json::Value& labels = msg["labels"];
    if (labels.isArray()) {
        for (const auto& l : labels)
            if (l.isString() && IEquals(l.asString(), label)) return true;
        return false;
    }
    if (labels.isObject()) return labels.isMember(label);
    return labels.isString() && IEquals(labels.asString(), label);
}

/// Strict ISO-8601 parse to epoch seconds + nanoseconds:
/// "YYYY-MM-DDTHH:MM:SS[.frac](Z|(+|-)HH[:mm])". AgentMail's listing stamps
/// ("2026-12-04T16:09:20.630Z") are the contract; the fraction's width may
/// vary (.63Z == .630Z == .630000Z). Anything else fails, and the poll path
/// treats a message it cannot stamp as not dispatchable. No mktime or
/// localtime anywhere: no locale or timezone dependence. On failure both
/// outputs are zeroed.
inline bool ParseIso8601Utc(const std::string& s, long long& outSecs, long long& outNanos) {
    outSecs = 0;
    outNanos = 0;
    auto digits = [](char c) { return c >= '0' && c <= '9'; };
    if (s.size() < 20) return false;
    if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':')
        return false;
    static constexpr size_t kReq[14] = {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18};
    for (size_t k = 0; k < 14; ++k)
        if (!digits(s[kReq[k]])) return false;
    const int year   = (s[0]-'0')*1000 + (s[1]-'0')*100 + (s[2]-'0')*10 + (s[3]-'0');
    const int month  = (s[5]-'0')*10 + (s[6]-'0');
    const int day    = (s[8]-'0')*10 + (s[9]-'0');
    const int hour   = (s[11]-'0')*10 + (s[12]-'0');
    const int minute = (s[14]-'0')*10 + (s[15]-'0');
    const int second = (s[17]-'0')*10 + (s[18]-'0');
    if (month < 1 || month > 12 || day < 1 || day > 31 ||
        hour > 23 || minute > 59 || second > 60) return false;

    size_t i = 19;
    long long fracDigits = 0;
    size_t fracCount = 0;   // digits taken (capped at nanosecond width)
    if (i < s.size() && s[i] == '.') {
        ++i;
        const size_t firstDigit = i;
        while (i < s.size() && digits(s[i])) {
            if (fracCount < 9) { fracDigits = fracDigits * 10 + (s[i] - '0'); ++fracCount; }
            ++i;
        }
        if (i == firstDigit) return false;  // "." with no digits
    }
    while (fracCount > 0 && fracCount < 9) { fracDigits *= 10; ++fracCount; }

    if (i >= s.size()) return false;  // a zone designator is required
    long long offsetSecs = 0;
    if (s[i] == 'Z' || s[i] == 'z') {
        if (i + 1 != s.size()) return false;
    } else if (s[i] == '+' || s[i] == '-') {
        const bool negative = (s[i] == '-');
        ++i;
        auto twoDigitsAt = [&](int& v) -> bool {
            if (i + 2 > s.size() || !digits(s[i]) || !digits(s[i + 1])) return false;
            v = (s[i] - '0') * 10 + (s[i + 1] - '0');
            i += 2;
            return true;
        };
        int hh = 0, mm = 0;
        if (!twoDigitsAt(hh)) return false;
        if (i < s.size() && s[i] == ':') {
            ++i;
            if (!twoDigitsAt(mm)) return false;
        } else if (i + 2 == s.size()) {       // "+HHMM"
            if (!twoDigitsAt(mm)) return false;
        } else if (i != s.size()) {           // only "+HH" may end here
            return false;
        }
        if (hh > 14 || mm > 59) return false;
        offsetSecs = (negative ? -1 : 1) * (static_cast<long long>(hh) * 3600LL +
                                            static_cast<long long>(mm) * 60LL);
        if (i != s.size()) return false;
    } else {
        return false;
    }

    // Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm).
    long long y = year;
    const unsigned m = static_cast<unsigned>(month);
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + static_cast<unsigned>(day) - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + static_cast<long long>(doe) - 719468;

    outSecs = days * 86400LL + static_cast<long long>(hour) * 3600LL +
              static_cast<long long>(minute) * 60LL + second - offsetSecs;
    outNanos = fracDigits;
    return true;
}

/// A message's position in the inbox's temporal order.
struct EmailMessageKey {
    long long secs{0};       ///< created_at as epoch seconds
    long long nanos{0};      ///< created_at's fractional part
    std::string createdAt;   ///< the server's stamp, verbatim (persisted, logged)
    std::string messageId;   ///< the server's id, verbatim (persisted, logged)
};

/// A message the poll path cannot position — no message_id, or a created_at
/// that does not parse — can never be marked accounted, so the poll path
/// never dispatches it. (The WS path is not position-dependent and still
/// delivers it.)
inline bool EmailKeyFromMessage(const Json::Value& msg, EmailMessageKey& out) {
    if (!msg.isObject()) return false;
    const std::string id = GetString(msg, "message_id");
    const std::string stamp = GetString(msg, "created_at");
    long long secs = 0, nanos = 0;
    if (id.empty() || stamp.empty() || !ParseIso8601Utc(stamp, secs, nanos)) return false;
    out.secs = secs;
    out.nanos = nanos;
    out.createdAt = stamp;
    out.messageId = id;
    return true;
}

/// Stamp-only comparison (seconds, then nanoseconds): two messages that
/// share a millisecond compare equal.
inline int CompareEmailStamps(const EmailMessageKey& a, const EmailMessageKey& b) {
    if (a.secs != b.secs) return a.secs < b.secs ? -1 : 1;
    if (a.nanos != b.nanos) return a.nanos < b.nanos ? -1 : 1;
    return 0;
}

/// Total order: time first, then the id's bytes. This is NOT the server's
/// order inside a same-millisecond tie (that is unknown) — it only has to be
/// stable, so that "newer than the cursor" is a fixed predicate.
inline int CompareEmailKeys(const EmailMessageKey& a, const EmailMessageKey& b) {
    const int byStamp = CompareEmailStamps(a, b);
    if (byStamp != 0) return byStamp;
    if (a.messageId != b.messageId) return a.messageId < b.messageId ? -1 : 1;
    return 0;
}

/// The persisted position of one channel.
struct EmailCursor {
    bool enrolled{false};   ///< false: no stored cursor; the poll path dispatches nothing
    EmailMessageKey key;    ///< newest accounted message; an empty id = enrolled on an empty inbox
};

/// May the poll path dispatch `key`? Only what is strictly newer than the
/// cursor. The cursor message itself — and anything with an equal stamp and
/// a smaller id — is refused: that refusal is the no-reprocessing rule.
inline bool EmailCursorAllows(const EmailCursor& cursor, const EmailMessageKey& key) {
    if (!cursor.enrolled) return false;
    return CompareEmailKeys(key, cursor.key) > 0;
}

/// Persisted form: {"created_at":"...","message_id":"..."}; an enrolled
/// cursor on an empty inbox persists with both fields empty. Only an
/// enrolled cursor is ever encoded (an un-enrolled one is an absent row).
inline std::string EncodeEmailCursor(const EmailCursor& cursor) {
    Json::Value v(Json::objectValue);
    v["created_at"] = cursor.key.createdAt;
    v["message_id"] = cursor.key.messageId;
    return JsonCompact(v);
}

/// Inverse of EncodeEmailCursor. False for anything that is not exactly the
/// encoded shape — both fields present as strings — so a corrupt or foreign
/// row can never read as "enrolled on an empty inbox" (which would release
/// the whole inbox). The caller then re-enrolls: the safe direction.
inline bool DecodeEmailCursor(const std::string& stored, EmailCursor& out) {
    out = EmailCursor{};
    if (stored.empty()) return false;
    const Json::Value v = ParseJson(stored);
    if (!v.isObject()) return false;
    if (!v.isMember("created_at") || !v.isMember("message_id")) return false;
    const Json::Value& c = v["created_at"];
    const Json::Value& m = v["message_id"];
    if (!c.isString() || !m.isString()) return false;
    const std::string createdAt = c.asString();
    const std::string messageId = m.asString();
    if (createdAt.empty() && messageId.empty()) {
        out.enrolled = true;   // enrolled on an empty inbox: everything is newer
        return true;
    }
    long long secs = 0, nanos = 0;
    if (createdAt.empty() || messageId.empty() || !ParseIso8601Utc(createdAt, secs, nanos))
        return false;
    out.enrolled = true;
    out.key = EmailMessageKey{secs, nanos, createdAt, messageId};
    return true;
}

/// Own sent mail: the listing includes what this inbox sent itself. The WS
/// never sees it (label=sent fires no message.received); the poll path
/// would loop on it. Either signal is enough — the `sent` label, or a
/// sender address equal to one of the inbox's own addresses.
inline bool IsOwnEmail(const Json::Value& msg, const std::set<std::string>& ownAddresses) {
    if (HasLabel(msg, "sent")) return true;
    if (!msg.isObject()) return false;
    const std::string from = BareAddress(GetString(msg, "from"));
    return !from.empty() && ownAddresses.count(from) > 0;
}

// --- The listing walk ------------------------------------------------------

/// Listing pages are requested with an explicit limit and followed through
/// the server's opaque `next_page_token`. The bound is a runaway guard on
/// REQUESTS (a server that mints tokens forever), not a cap on dispatches:
/// a walk that hits it is reported loudly and still hands back what it saw.
constexpr int kEmailPollPageSize = 100;
constexpr size_t kEmailPollMaxPages = 200;

/// One listing page as the walk sees it.
struct EmailListingPage {
    bool ok{false};                      ///< HTTP 200, JSON object, `messages` is an array
    std::vector<Json::Value> messages;   ///< server order: newest first
    std::string nextPageToken;           ///< empty = the server offers no further page
};

enum class EmailWalkStop {
    ReachedCursor,   ///< the page's oldest entry is older than the cursor: older pages hold nothing newer
    PassedNewest,    ///< (enrollment) a page held an entry older than the newest stamp: the top tie group is complete
    NoFurtherPage,   ///< the server offered no further page
    TokenRepeated,   ///< the server handed back a page token this walk already used
    PageLimit,       ///< the page bound was hit before the cursor was reached
    FetchFailed,     ///< a page request returned no usable listing
};

inline const char* EmailWalkStopName(EmailWalkStop s) {
    switch (s) {
    case EmailWalkStop::ReachedCursor: return "reached-cursor";
    case EmailWalkStop::PassedNewest: return "passed-newest";
    case EmailWalkStop::NoFurtherPage: return "no-further-page";
    case EmailWalkStop::TokenRepeated: return "token-repeated";
    case EmailWalkStop::PageLimit: return "page-limit";
    case EmailWalkStop::FetchFailed: return "fetch-failed";
    }
    return "?";
}

struct EmailWalkResult {
    /// Not older than the cursor's TIMESTAMP, newest first, unique by
    /// message_id. Entries equal to the cursor's stamp still need the exact
    /// predicate (EmailCursorAllows) at dispatch time.
    std::vector<Json::Value> candidates;
    EmailWalkStop stop{EmailWalkStop::NoFurtherPage};
    size_t pages{0};                 ///< usable pages read
    size_t skippedUnpositionable{0}; ///< entries with no usable created_at/message_id
};

/// Walk the listing backwards (newest first) until the cursor's position is
/// passed. `fetchPage` takes a page token (empty = first page) and returns an
/// EmailListingPage.
///
/// The walk stops on a page whose oldest positionable entry is OLDER than
/// the cursor — by timestamp alone, never by id: a same-millisecond group
/// can straddle a page boundary, and its continuation may still hold
/// entries the exact predicate would release. Every other ending keeps what
/// was collected; the caller decides what an abnormal stop means. The walk
/// never claims anything is dispatchable — that is EmailCursorAllows' job.
template <typename FetchPage>
inline EmailWalkResult WalkEmailListing(const EmailCursor& cursor, FetchPage&& fetchPage) {
    EmailWalkResult r;
    std::set<std::string> seenIds;
    std::set<std::string> usedTokens;
    std::string token;  // empty = first page
    while (true) {
        if (r.pages >= kEmailPollMaxPages) { r.stop = EmailWalkStop::PageLimit; break; }
        if (!usedTokens.insert(token).second) { r.stop = EmailWalkStop::TokenRepeated; break; }
        EmailListingPage page = fetchPage(token);
        if (!page.ok) { r.stop = EmailWalkStop::FetchFailed; break; }
        ++r.pages;
        bool reachedCursor = false;
        for (const auto& msg : page.messages) {
            EmailMessageKey key;
            if (!EmailKeyFromMessage(msg, key)) { ++r.skippedUnpositionable; continue; }
            if (cursor.enrolled && !cursor.key.messageId.empty() &&
                CompareEmailStamps(key, cursor.key) < 0) {
                reachedCursor = true;
                break;
            }
            if (seenIds.insert(key.messageId).second) r.candidates.push_back(msg);
        }
        if (reachedCursor) { r.stop = EmailWalkStop::ReachedCursor; break; }
        if (page.nextPageToken.empty()) { r.stop = EmailWalkStop::NoFurtherPage; break; }
        token = page.nextPageToken;
    }
    return r;
}

// --- Enrollment: where an absent cursor is placed -------------------------

/// Result of reading the listing to find its newest message.
struct EmailEnrollResult {
    /// True only when the newest position is KNOWN: every page up to and
    /// including the one that closed the top tie group was read (or every
    /// page of the listing, when nothing positionable was ever seen). An
    /// abnormal ending leaves it false — the caller enrolls nothing and
    /// retries.
    bool ok{false};
    EmailMessageKey newest;   ///< valid when ok; an empty id = the listing holds nothing positionable
    EmailWalkStop stop{EmailWalkStop::NoFurtherPage};
    size_t pages{0};
    size_t seen{0};                  ///< positionable entries inspected
    size_t skippedUnpositionable{0}; ///< entries with no usable created_at/message_id
};

/// The enrollment watermark: the newest message the listing holds, by the
/// same total order the cursor uses (stamp, then id). It is the MAX over the
/// top tie group, not simply the first entry — the cursor must not compare
/// smaller than any message that already exists, or that message would be
/// released on the next pass.
///
/// Reads newest-first pages and stops as soon as one holds an entry older
/// than the newest STAMP seen: on a newest-first listing that means the
/// newest stamp's whole tie group is behind us. The common inbox costs one
/// request; a tie group that fills a page costs one more.
template <typename FetchPage>
inline EmailEnrollResult FindNewestEmail(FetchPage&& fetchPage) {
    EmailEnrollResult r;
    std::set<std::string> usedTokens;
    std::string token;  // empty = first page
    // Kept out of `r` on purpose: `r.ok` must stay false on every return
    // that is not a clean ending, so the position is only ever published
    // once it is known.
    bool seenAny = false;      // a positionable entry was inspected
    EmailMessageKey newest;   // the largest position seen so far
    while (true) {
        if (r.pages >= kEmailPollMaxPages) { r.stop = EmailWalkStop::PageLimit; return r; }
        if (!usedTokens.insert(token).second) { r.stop = EmailWalkStop::TokenRepeated; return r; }
        EmailListingPage page = fetchPage(token);
        if (!page.ok) { r.stop = EmailWalkStop::FetchFailed; return r; }
        ++r.pages;
        std::vector<EmailMessageKey> keys;
        for (const auto& msg : page.messages) {
            EmailMessageKey key;
            if (!EmailKeyFromMessage(msg, key)) { ++r.skippedUnpositionable; continue; }
            keys.push_back(key);
            ++r.seen;
            if (!seenAny || CompareEmailKeys(key, newest) > 0) {
                newest = key;
                seenAny = true;
            }
        }
        bool passedNewest = false;
        for (const auto& key : keys) {
            if (CompareEmailStamps(key, newest) < 0) { passedNewest = true; break; }
        }
        if (passedNewest) { r.stop = EmailWalkStop::PassedNewest; break; }
        if (page.nextPageToken.empty()) { r.stop = EmailWalkStop::NoFurtherPage; break; }
        token = page.nextPageToken;
    }
    // A clean ending only, so the newest position is KNOWN — and an empty id
    // then means the listing holds nothing positionable. (Only positionable
    // entries set seenAny. Without this an empty inbox would never enroll,
    // and the first incoming message would then be enrolled over, i.e.
    // skipped.)
    r.newest = newest;
    r.ok = true;
    return r;
}

} // namespace channel_detail

} // namespace animus::kernel
