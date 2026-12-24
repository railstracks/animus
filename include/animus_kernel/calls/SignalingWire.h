// SignalingWire.h — wire shapes of the Nextcloud Talk signaling protocol
// as the deployed hub (nextcloud-spreed-signaling v2) parses them.
//
// Pure and header-only (jsoncpp only) so the offline suite
// (CallAdapterTests) can gate the exact shapes that go on the wire.
//
// Why this exists (ticket #337, runs 11-18, pinned Nov 24 2026 against
// the server source and the run-18 hub log):
//   - every trickle candidate the adapter SENT was rejected by the hub
//     with "Payload does not contain a valid candidate" — it was a bare
//     string — so the MCU never learned where to reach the seat;
//   - every candidate the MCU sent BACK was dropped unread — it is an
//     object and the handler accepted strings only — so the seat's ICE
//     agent never ran a single check.
//
// Server rules (api/signaling.go CheckValid, server/clientsession.go
// sendCandidate, sfu/janus; the media server's side re-read Dec 16 2026
// in Janus 1.4.3, ice.c janus_ice_trickle_parse):
//   - payload.candidate must be a nested object holding "candidate".
//     A bare string fails ConvertStringMap -> invalid_candidate.
//   - the object is handed to the MCU untouched (handle.Trickle), so it
//     is what carries sdpMid / sdpMLineIndex for Janus's m-line lookup;
//   - Janus takes no candidate object that names no section: with
//     neither sdpMid nor sdpMLineIndex it answers "Trickle error:
//     missing mandatory element (sdpMid or sdpMLineIndex)". The seat's
//     end-of-candidates was such an object (an empty candidate string,
//     no name), and the hub logged its refusal for both legs of every
//     call (third real call, Dec 15 2026 21:17:09Z). The end of
//     candidates is the hub's own message now
//     (SignalingClient::BuildEndOfCandidatesData), and every candidate
//     object built here names its section;
//   - inbound from the MCU the object is Janus's own trickle shape
//     {"sdpMid","sdpMLineIndex","candidate"} (janus.go TrickleMsg).

#pragma once

#include <json/json.h>

#include <algorithm>
#include <cctype>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace animus::kernel::calls {

/// Trickle-candidate envelope in the shape the hub accepts. `mid` and
/// `mlineIndex` locate the m-line (Janus matches on them); index < 0
/// means "unknown, omit".
inline Json::Value CandidateEnvelope(const std::string& candidate,
                                     const std::string& mid,
                                     int mlineIndex) {
    Json::Value cand(Json::objectValue);
    cand["candidate"] = candidate;
    if (!mid.empty()) cand["sdpMid"] = mid;
    if (mlineIndex >= 0) cand["sdpMLineIndex"] = mlineIndex;
    return cand;
}

struct RemoteCandidate {
    std::string candidate; // bare "candidate:..." form; empty at end
    std::string mid;       // m-line id, when the sender supplied one
    bool endOfCandidates = false;
};

inline void TrimWhitespace(std::string& s) {
    const auto notSpace = [](unsigned char c) { return std::isspace(c) == 0; };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
}

/// Tolerant reader for an inbound candidate message's `data` node.
/// Accepts the MCU bridge's object form and a peer's plain string (plus
/// the "candiate" typo key some clients emit). Returns false when the
/// payload carries nothing usable, so the caller can log the drop.
inline bool ParseRemoteCandidate(const Json::Value& data,
                                 RemoteCandidate* out) {
    if (out) *out = RemoteCandidate{};
    const Json::Value& payload = data["payload"];
    if (!payload.isObject()) return false;

    const Json::Value& primary = payload["candidate"];
    const Json::Value& legacy = payload["candiate"];
    const Json::Value& node =
        (primary.isObject() || primary.isString()) ? primary : legacy;

    RemoteCandidate rc;
    if (node.isObject()) {
        const Json::Value& inner = node["candidate"];
        if (!inner.isString()) return false;
        rc.candidate = inner.asString();
        const Json::Value& mid = node["sdpMid"];
        if (mid.isString()) rc.mid = mid.asString();
    } else if (node.isString()) {
        rc.candidate = node.asString();
        const Json::Value& mid = payload["sdpMid"];
        if (mid.isString()) rc.mid = mid.asString();
    } else {
        return false;
    }

    TrimWhitespace(rc.candidate);
    TrimWhitespace(rc.mid);
    // The engine tolerates both prefixes; keep the bare form on the wire.
    if (rc.candidate.rfind("a=", 0) == 0) rc.candidate.erase(0, 2);
    if (rc.candidate.empty()) rc.endOfCandidates = true;
    if (out) *out = rc;
    return true;
}

/// Position of `mid` among the "a=mid:" attributes of an SDP (the m-line
/// index), or -1 when the SDP carries no such mid.
inline int MidToMlineIndex(const std::string& sdp, const std::string& mid) {
    if (mid.empty() || sdp.empty()) return -1;
    int index = -1;
    std::string line;
    std::istringstream iss(sdp);
    static const std::string kPrefix = "a=mid:";
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.compare(0, kPrefix.size(), kPrefix) == 0) {
            ++index;
            if (line.substr(kPrefix.size()) == mid) return index;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Relay credentials (#361)
//
// Talk is the relay's doorman. Every answer to signaling/settings carries
// a fresh short-lived pair in `turnservers` — one entry per relay: its
// URLs plus the username and credential minted for that request — and a
// browser asks on every join, so it never notices that a pair dies after
// a day. A seat that keeps a pair in its config has two ways to lose it:
// the pair expires, and a restart drops the password (#361) — after
// which libnice crashes the whole process on the first TURN 401 (it
// cannot hash an empty relay password). So the seat reads the pair from
// the answer it already fetches, once per join.
// ---------------------------------------------------------------------------

/// One entry of Talk's `turnservers` list (the `ocs.data` node of the
/// signaling/settings answer). `urls` are "turn:host[:port]?transport=udp".
/// Entries that are not objects are skipped; nothing else is validated —
/// the selection below decides what is usable. The key has been seen in
/// one spelling only; the camelCase one is read too, so an old answer
/// cannot read as "no relay".
struct TurnServerEntry {
    std::vector<std::string> urls;
    std::string username;
    std::string credential;
};

inline std::vector<TurnServerEntry> TurnServersFromSettings(
    const Json::Value& settings) {
    std::vector<TurnServerEntry> out;
    if (!settings.isObject()) return out;
    Json::Value list;
    if (settings.isMember("turnservers")) {
        list = settings["turnservers"];
    } else if (settings.isMember("turnServers")) {
        list = settings["turnServers"];
    }
    if (!list.isArray()) return out;
    for (const auto& item : list) {
        if (!item.isObject()) continue;
        TurnServerEntry entry;
        const Json::Value& urls = item["urls"];
        if (urls.isArray()) {
            for (const auto& url : urls) {
                if (url.isString()) entry.urls.push_back(url.asString());
            }
        }
        if (item["username"].isString()) {
            entry.username = item["username"].asString();
        }
        if (item["credential"].isString()) {
            entry.credential = item["credential"].asString();
        }
        out.push_back(std::move(entry));
    }
    return out;
}

/// The host of a TURN/STUN URL as Talk lists it,
/// "turn:host[:port]?transport=udp" — lower-cased, an IPv6 literal
/// without its brackets. False when the URL is not one of the four ICE
/// kinds or carries no host.
inline bool ParseIceServerUrl(const std::string& url, std::string* host) {
    if (host) host->clear();
    std::string rest = url;
    TrimWhitespace(rest);
    const size_t scheme = rest.find(':');
    if (scheme == std::string::npos || scheme == 0) return false;
    std::string kind = rest.substr(0, scheme);
    std::transform(kind.begin(), kind.end(), kind.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    if (kind != "turn" && kind != "turns" && kind != "stun" &&
        kind != "stuns") {
        return false;
    }
    rest.erase(0, scheme + 1);
    if (!rest.empty() && rest.front() == '[') { // IPv6 literal
        // Its colons are part of the address: the host ends at ']'.
        const size_t close = rest.find(']');
        if (close == std::string::npos) return false;
        rest = rest.substr(1, close - 1);
    } else {
        // The host ends at the first port, query, fragment or path.
        size_t end = rest.size();
        for (const char c : {':', '?', '#', '/'}) {
            const size_t at = rest.find(c);
            if (at < end) end = at;
        }
        rest.erase(end);
    }
    std::transform(rest.begin(), rest.end(), rest.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    if (rest.empty()) return false;
    if (host) *host = rest;
    return true;
}

/// The addresses one host resolves to, as text. A seam: the selection
/// rule below must run offline against a scripted table, so the adapter
/// hands in the system resolver and the tests hand in theirs. False when
/// the host does not resolve.
using AddressResolver = std::function<bool(
    const std::string& host, std::vector<std::string>* addresses)>;

/// Whether a host Talk lists is the relay the seat is configured with:
/// the same name, or a name that shares an address with it. The second
/// rule is what a deployment needs where the config names the relay one
/// way and Talk another (the bare domain against a host under it), so
/// the resolver is consulted only when the names differ.
inline bool SameRelay(const std::string& configured,
                      const std::string& listed,
                      const AddressResolver& resolve) {
    const auto normalize = [](std::string s) {
        TrimWhitespace(s);
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        if (s.size() > 2 && s.front() == '[' && s.back() == ']') {
            s = s.substr(1, s.size() - 2);
        }
        return s;
    };
    const std::string a = normalize(configured);
    const std::string b = normalize(listed);
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    if (!resolve) return false;
    std::vector<std::string> left, right;
    if (!resolve(a, &left) || !resolve(b, &right)) return false;
    for (const auto& x : left) {
        for (const auto& y : right) {
            if (x == y) return true;
        }
    }
    return false;
}

enum class RelayCredentialSource { Talk, Config, None };

/// The pair a call's peer connections use for the configured relay.
struct RelayCredentials {
    std::string user;
    std::string password;
    RelayCredentialSource source = RelayCredentialSource::None;
};

/// Which pair the seat uses for its relay, in this order:
///   1. the pair Talk minted for this join, when its list names the relay
///      (by `SameRelay`) with both halves present. It is always fresh, so
///      it wins over a hand-set pair, which can only be an older copy of
///      the same thing;
///   2. the config pair, when both halves are set — the internal lane has
///      no settings answer, and a relay run outside Talk is not listed;
///   3. none. The caller must then refuse the join: an incomplete pair
///      must never reach libnice.
inline RelayCredentials SelectRelayCredentials(
    const std::string& configuredHost, const std::string& configUser,
    const std::string& configPassword, const Json::Value& settings,
    const AddressResolver& resolve) {
    RelayCredentials out;
    if (configuredHost.empty()) return out;
    for (const auto& entry : TurnServersFromSettings(settings)) {
        if (entry.username.empty() || entry.credential.empty()) continue;
        for (const auto& url : entry.urls) {
            std::string host;
            if (!ParseIceServerUrl(url, &host)) continue;
            if (!SameRelay(configuredHost, host, resolve)) continue;
            out.user = entry.username;
            out.password = entry.credential;
            out.source = RelayCredentialSource::Talk;
            return out;
        }
    }
    if (!configUser.empty() && !configPassword.empty()) {
        out.user = configUser;
        out.password = configPassword;
        out.source = RelayCredentialSource::Config;
    }
    return out;
}

/// One relay entry of a peer connection's ICE server list: what the
/// media stack is handed for the configured relay.
struct RelayIceServer {
    std::string host;
    std::string service;
    std::string user;
    std::string password;
    bool tcp = false;  // false: UDP
};

/// The relay entries a peer connection of one call is built with: UDP
/// first (preferred), then TCP (it carries the media when UDP to the
/// host is filtered). Both carry the call's own pair and nothing else.
/// An incomplete pair gives NO entries — the media stack is never
/// handed a relay with a missing credential (libnice cannot hash an
/// empty relay password and crashes the whole process).
inline std::vector<RelayIceServer> RelayIceServers(
    const std::string& host, const std::string& service,
    const RelayCredentials& relay) {
    if (relay.user.empty() || relay.password.empty()) return {};
    return {{host, service, relay.user, relay.password, false},
            {host, service, relay.user, relay.password, true}};
}

} // namespace animus::kernel::calls
