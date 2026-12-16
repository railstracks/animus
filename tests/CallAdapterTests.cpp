// CallAdapterTests — #336 offline unit gates: join-policy decision table
// (decision 2), config-shape validation (A2 allowlist discipline), and the
// verb-surface error paths that need no network. Live join/leave/status
// against production signaling ride the calls probe (animus_calls_probe)
// and the adapter's own live gate — the suite stays network-free by design.

#include "animus_kernel/ChannelAdapters.h"
#include "animus_kernel/ChannelState.h"
#include "animus_kernel/calls/SignalingWire.h"
#include "animus_kernel/calls/SignalingClient.h"

#include <json/json.h>

#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

using animus::kernel::CallAdapter;

namespace {
int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ok] " : "[FAIL] ") << what << "\n";
    if (!ok) ++failures;
}

Json::Value Parse(const std::string& s) {
    Json::CharReaderBuilder rb;
    Json::Value v;
    std::istringstream ss(s);
    std::string err;
    Json::parseFromStream(rb, ss, &v, &err);
    return v;
}
} // namespace

int main() {
    // --- EvaluateJoinPolicy: the decision-2 table
    {
        using JD = CallAdapter::JoinDecision;
        check(CallAdapter::EvaluateJoinPolicy("auto_owner", true) ==
                  JD::AutoAccept,
              "policy auto_owner + owner invite -> auto-accept");
        check(CallAdapter::EvaluateJoinPolicy("auto_owner", false) ==
                  JD::RequireToolCall,
              "policy auto_owner + non-owner invite -> tool call");
        check(CallAdapter::EvaluateJoinPolicy("manual", true) ==
                  JD::RequireToolCall,
              "policy manual + owner invite -> tool call (manual is manual)");
        check(CallAdapter::EvaluateJoinPolicy("manual", false) ==
                  JD::RequireToolCall,
              "policy manual + non-owner -> tool call");
        check(CallAdapter::EvaluateJoinPolicy("", true) == JD::RequireToolCall,
              "empty policy fails closed to tool call");
        check(CallAdapter::EvaluateJoinPolicy("garbage", true) ==
                  JD::RequireToolCall,
              "unknown policy fails closed to tool call");
    }

    // --- ValidateConfigShape: required keys + A2 unknown-key rejection
    {
        std::string err;
        Json::Value good = Parse(
            R"({"nextcloud_url":"https://nextcloud.steadyfort.com",)"
            R"("username":"seat","app_password":"pw",)"
            R"("join_policy":"auto_owner","owner_users":["melvin"]})");
        check(CallAdapter::ValidateConfigShape(good, &err),
              "config shape: valid config accepted");

        Json::Value noUrl = good;
        noUrl.removeMember("nextcloud_url");
        check(!CallAdapter::ValidateConfigShape(noUrl, &err) &&
                  err.find("URL") != std::string::npos,
              "config shape: missing nextcloud_url rejected");

        Json::Value noUser = good;
        noUser.removeMember("username");
        check(!CallAdapter::ValidateConfigShape(noUser, &err) &&
                  err.find("username") != std::string::npos,
              "config shape: missing username rejected");

        Json::Value noPw = good;
        noPw.removeMember("app_password");
        check(!CallAdapter::ValidateConfigShape(noPw, &err) &&
                  err.find("app password") != std::string::npos,
              "config shape: missing app_password rejected");

        Json::Value typo = good;
        typo["join_polciy"] = "auto_owner"; // the typo'd-key bug class
        check(!CallAdapter::ValidateConfigShape(typo, &err) &&
                  err.find("Unknown calls channel config key") !=
                      std::string::npos,
              "config shape: unknown key (typo) fails loudly");

        // agent_id is framework-injected — must be allowed.
        Json::Value withAgent = good;
        withAgent["agent_id"] = "default";
        check(CallAdapter::ValidateConfigShape(withAgent, &err),
              "config shape: agent_id (framework key) accepted");

        // Ticket 114 queueing knobs — framework-read, UI always sends.
        Json::Value withKnobs = good;
        withKnobs["agent_id"] = "default";
        withKnobs["min_response_interval"] = "30";
        withKnobs["aggregation_window_ms"] = "1200";
        withKnobs["allow_interjection"] = "true";
        check(CallAdapter::ValidateConfigShape(withKnobs, &err),
              "config shape: queueing knobs (framework keys) accepted");

        // #338: tts_url opts the seat into speaking; tts_voice names the
        // voice. Optional, and known.
        Json::Value withTts = good;
        withTts["tts_url"] = "http://tts:5000";
        withTts["tts_voice"] = "en_US-lessac-medium";
        check(CallAdapter::ValidateConfigShape(withTts, &err),
              "config shape: tts_url + tts_voice (#338) accepted");
        Json::Value voiceOnly = good;
        voiceOnly["tts_voice"] = "en_US-lessac-medium";
        check(CallAdapter::ValidateConfigShape(voiceOnly, &err),
              "config shape: tts_voice alone is accepted");
        Json::Value ttsTypo = good;
        ttsTypo["tts_voice"] = "en_US-lessac-medium";
        ttsTypo["tts_url"] = "http://tts:5000";
        ttsTypo["tts_voices"] = "x";
        check(!CallAdapter::ValidateConfigShape(ttsTypo, &err),
              "config shape: a typo beside the tts keys is still rejected");
    }

    // --- SignalingWire: the trickle-candidate shapes that blocked runs
    // 11-18 (#337). `hubAccepts` mirrors the deployed hub's parse rule
    // (api/signaling.go CheckValid): payload.candidate must be a nested
    // object holding a string.
    {
        namespace wire = animus::kernel::calls;
        const auto hubAccepts = [](const Json::Value& payload) {
            const Json::Value& c = payload["candidate"];
            return c.isObject() && c["candidate"].isString();
        };
        const std::string text =
            "candidate:1 1 udp 2130706431 10.0.11.4 54321 typ host";

        const Json::Value env = wire::CandidateEnvelope(text, "1", 1);
        check(env.isObject() && env["candidate"].asString() == text,
              "candidate envelope: nested object holding the candidate string");
        check(env["sdpMid"].asString() == "1" &&
                  env["sdpMLineIndex"].asInt() == 1,
              "candidate envelope: carries sdpMid + sdpMLineIndex for the MCU");

        Json::Value payload(Json::objectValue);
        payload["candidate"] = env;
        check(hubAccepts(payload), "hub rule: the envelope is accepted");

        // The media server's rule for a candidate object (Janus 1.4.3,
        // ice.c janus_ice_trickle_parse): it names its section, sdpMid
        // or sdpMLineIndex, or it is Janus's own "completed" form.
        const auto janusAccepts = [](const Json::Value& candidate) {
            if (!candidate.isObject()) return true;
            return candidate.isMember("completed") ||
                   candidate.isMember("sdpMid") ||
                   candidate.isMember("sdpMLineIndex");
        };
        check(janusAccepts(env),
              "media server rule: the candidate envelope names its section");
        Json::Value oldEnd(Json::objectValue);
        oldEnd["candidate"] = "";
        check(!janusAccepts(oldEnd),
              "media server rule: an empty candidate naming no section is "
              "refused — what the seat sent until Dec 15 2026, on both legs");

        // The end of candidates is the hub's own message. The hub takes
        // it and sets it aside for the media server: nothing is left to
        // be refused.
        const Json::Value endMessage =
            wire::SignalingClient::BuildEndOfCandidatesData("pub-1");
        check(endMessage["type"] == "endOfCandidates" &&
                  endMessage["roomType"] == "video" &&
                  endMessage["sid"].asString() == "pub-1" &&
                  !endMessage.isMember("payload"),
              "hub rule: the end of candidates is an endOfCandidates message "
              "for the same stream, carrying no candidate");

        // Regression witness: the shape runs 11-18 actually sent.
        Json::Value bare(Json::objectValue);
        bare["candidate"] = text;
        check(!hubAccepts(bare),
              "hub rule: the bare-string shape of runs 11-18 is rejected");

        wire::RemoteCandidate rc;
        const Json::Value fromMcu = Parse(
            R"({"type":"candidate","payload":{"type":"candidate","candidate":)"
            R"({"sdpMid":"0","sdpMLineIndex":0,)"
            R"("candidate":"candidate:1 1 udp 1 10.0.0.16 50000 typ host"}}})");
        check(wire::ParseRemoteCandidate(fromMcu, &rc) &&
                  !rc.endOfCandidates && rc.mid == "0" &&
                  rc.candidate ==
                      "candidate:1 1 udp 1 10.0.0.16 50000 typ host",
              "inbound: MCU bridge object form is read (dropped unread before)");

        const Json::Value fromPeer = Parse(
            R"({"payload":{"candidate":)"
            R"("candidate:2 1 udp 1 10.0.0.16 50001 typ host",)"
            R"("sdpMid":"1"}})");
        check(wire::ParseRemoteCandidate(fromPeer, &rc) && rc.mid == "1" &&
                  rc.candidate.rfind("candidate:2", 0) == 0,
              "inbound: plain-string peer form is read");

        const Json::Value prefixed = Parse(
            R"({"payload":{"candidate":{"sdpMid":"0",)"
            R"("candidate":" a=candidate:3 1 udp 1 10.0.0.16 50002 typ host "}}})");
        check(wire::ParseRemoteCandidate(prefixed, &rc) &&
                  rc.candidate ==
                      "candidate:3 1 udp 1 10.0.0.16 50002 typ host",
              "inbound: a= prefix and padding are stripped");

        const Json::Value end = Parse(
            R"({"payload":{"type":"candidate","candidate":{"candidate":""}}})");
        check(wire::ParseRemoteCandidate(end, &rc) && rc.endOfCandidates &&
                  rc.candidate.empty(),
              "inbound: empty candidate reads as end-of-candidates");

        const Json::Value none = Parse(R"({"payload":{"type":"candidate"}})");
        check(!wire::ParseRemoteCandidate(none, &rc),
              "inbound: missing candidate reports unusable (logged, not silent)");

        const std::string sdp =
            "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:1\r\n";
        check(wire::MidToMlineIndex(sdp, "0") == 0 &&
                  wire::MidToMlineIndex(sdp, "1") == 1,
              "m-line index: resolved by mid over CRLF SDP");
        check(wire::MidToMlineIndex(sdp, "7") == -1 &&
                  wire::MidToMlineIndex("", "0") == -1,
              "m-line index: unknown mid / empty SDP -> -1");
    }

    // --- SignalingWire: the relay pair for a call (#361). Talk's
    // signaling/settings answer lists the relays in `turnservers`, one
    // entry per relay with the pair minted for that request (username
    // "<expiry>:<session>", credential). The seat reads the pair there
    // once per join. The selection must run offline: the resolver is a
    // scripted table and every host is a documentation name.
    {
        namespace wire = animus::kernel::calls;
        int asked = 0;  // times a rule below consulted the resolver
        const wire::AddressResolver table =
            [&](const std::string& host, std::vector<std::string>* out) {
                ++asked;
                out->clear();
                // Talk names the relay under its own subdomain; a config
                // may name the bare domain. One machine behind both.
                if (host == "relay.example" || host == "turn.relay.example") {
                    *out = {"192.0.2.10"};
                    return true;
                }
                if (host == "far.example") {
                    *out = {"192.0.2.99"};
                    return true;
                }
                return false;  // does not resolve
            };

        // ParseIceServerUrl: the host of a URL as Talk lists it
        {
            std::string host = "stale";
            check(wire::ParseIceServerUrl(
                      "turn:turn.relay.example:3478?transport=udp", &host) &&
                      host == "turn.relay.example",
                  "ice url: turn:host:port?transport -> the host");
            check(wire::ParseIceServerUrl("turns:Relay.Example", &host) &&
                      host == "relay.example",
                  "ice url: turns, upper-case host -> lower-cased host");
            check(wire::ParseIceServerUrl("stun:192.0.2.1:3478", &host) &&
                      host == "192.0.2.1",
                  "ice url: stun with an address");
            check(wire::ParseIceServerUrl("turn:[2001:db8::1]:3478?transport=tcp",
                                          &host) &&
                      host == "2001:db8::1",
                  "ice url: bracketed IPv6 literal -> the address without brackets");
            check(wire::ParseIceServerUrl(" turn:relay.example ", &host) &&
                      host == "relay.example",
                  "ice url: surrounding whitespace is ignored");
            check(wire::ParseIceServerUrl("turn:relay.example/turn", &host) &&
                      host == "relay.example",
                  "ice url: a path ends the host");
            check(!wire::ParseIceServerUrl("https://relay.example", &host) &&
                      host.empty(),
                  "ice url: not an ICE scheme -> rejected, host cleared");
            check(!wire::ParseIceServerUrl("turn:", &host) &&
                      !wire::ParseIceServerUrl(":3478", &host) &&
                      !wire::ParseIceServerUrl("turn:/turn", &host) &&
                      !wire::ParseIceServerUrl("", &host),
                  "ice url: no scheme / no host -> rejected");
            check(wire::ParseIceServerUrl("turn:relay.example", nullptr) &&
                      !wire::ParseIceServerUrl("relay.example", nullptr),
                  "ice url: asks for no host output");
        }

        // TurnServersFromSettings: Talk's list, read without trusting it
        {
            check(wire::TurnServersFromSettings(Json::Value()).empty() &&
                      wire::TurnServersFromSettings(
                          Parse(R"({"server":"ws://x"})"))
                          .empty() &&
                      wire::TurnServersFromSettings(Parse(R"({"turnservers":{}})"))
                          .empty(),
                  "turnservers: no answer / no key / not a list -> no entries");
            const auto list = wire::TurnServersFromSettings(Parse(
                R"({"turnservers":[)"
                R"("skip me",7,)"
                R"({"urls":"turn:not-a-list","username":"u","credential":"c"},)"
                R"({"urls":["turn:a.example",5,"turn:b.example"],)"
                R"("username":3,"credential":"c2"},)"
                R"({}]})"));
            check(list.size() == 3,
                  "turnservers: only object entries are read (got " +
                      std::to_string(list.size()) + ")");
            if (list.size() == 3) {
                check(list[0].urls.empty() && list[0].username == "u" &&
                          list[0].credential == "c",
                      "turnservers: urls that are not a list give no URLs; the pair is read");
                check(list[1].urls.size() == 2 && list[1].urls[0] == "turn:a.example" &&
                          list[1].urls[1] == "turn:b.example" &&
                          list[1].username.empty() && list[1].credential == "c2",
                      "turnservers: non-string URLs and a non-string username are skipped");
                check(list[2].urls.empty() && list[2].username.empty() &&
                          list[2].credential.empty(),
                      "turnservers: an empty entry is empty");
            }
            const auto camel = wire::TurnServersFromSettings(Parse(
                R"({"turnServers":[{"urls":["turn:a.example"],)"
                R"("username":"u","credential":"c"}]})"));
            check(camel.size() == 1 && camel[0].credential == "c",
                  "turnservers: the camelCase spelling of the key is read too");
        }

        // SameRelay: is the host Talk lists the configured relay?
        {
            asked = 0;
            check(wire::SameRelay("Relay.Example", " relay.example ", table) &&
                      asked == 0,
                  "same relay: the same name (case, whitespace aside) asks no resolver");
            check(wire::SameRelay("[2001:db8::1]", "2001:db8::1", table) && asked == 0,
                  "same relay: a bracketed IPv6 literal is the bare address");
            check(wire::SameRelay("relay.example", "turn.relay.example", table) &&
                      asked == 2,
                  "same relay: other name, shared address -> the same relay (both names resolved)");
            check(!wire::SameRelay("relay.example", "far.example", table),
                  "same relay: other name, other address -> not the same relay");
            check(!wire::SameRelay("relay.example", "nope.example", table),
                  "same relay: a host that does not resolve -> not the same relay");
            check(!wire::SameRelay("relay.example", "turn.relay.example", nullptr),
                  "same relay: no resolver -> only the same name counts");
            check(!wire::SameRelay("", "relay.example", table) &&
                      !wire::SameRelay("relay.example", "", table),
                  "same relay: an empty name is never the same relay");
        }

        // SelectRelayCredentials: which pair a call's peer connections use
        {
            using Src = wire::RelayCredentialSource;
            const auto entry = [](const std::string& url, const std::string& user,
                                  const std::string& credential) {
                Json::Value e(Json::objectValue);
                e["urls"].append(url);
                e["username"] = user;
                e["credential"] = credential;
                return e;
            };
            const auto answer = [](std::initializer_list<Json::Value> entries) {
                Json::Value s(Json::objectValue);
                s["turnservers"] = Json::Value(Json::arrayValue);
                for (const auto& e : entries) s["turnservers"].append(e);
                return s;
            };
            // What the internal lane hands in: no settings answer at all.
            const Json::Value noAnswer;

            auto r = wire::SelectRelayCredentials(
                "", "config-user", "config-password",
                answer({entry("turn:relay.example", "talk-user", "talk-password")}),
                table);
            check(r.source == Src::None && r.user.empty() && r.password.empty(),
                  "relay pair: no turn_server -> no pair, whatever Talk lists");

            asked = 0;
            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "config-password",
                answer({entry("turn:relay.example:3478?transport=udp",
                              "talk-user", "talk-password")}),
                table);
            check(r.source == Src::Talk && r.user == "talk-user" &&
                      r.password == "talk-password" && asked == 0,
                  "relay pair: Talk lists the relay -> the pair Talk minted, no lookup");

            asked = 0;
            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "config-password",
                answer({entry("turns:turn.relay.example?transport=tcp",
                              "talk-user", "talk-password")}),
                table);
            check(r.source == Src::Talk && r.user == "talk-user" &&
                      r.password == "talk-password" && asked == 2,
                  "relay pair: Talk names the relay otherwise, same address -> Talk's pair");

            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "config-password",
                answer({entry("turn:far.example", "far-user", "far-password")}),
                table);
            check(r.source == Src::Config && r.user == "config-user" &&
                      r.password == "config-password",
                  "relay pair: Talk lists only another relay -> the config pair");

            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "",
                answer({entry("turn:far.example", "far-user", "far-password")}),
                table);
            check(r.source == Src::None && r.user.empty() && r.password.empty(),
                  "relay pair: another relay listed, config pair incomplete -> none");

            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "config-password", answer({}),
                table);
            check(r.source == Src::Config && r.user == "config-user",
                  "relay pair: Talk lists no relay -> the config pair");

            // A half of a pair is never used, from either side.
            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "config-password",
                answer({entry("turn:relay.example", "talk-user", ""),
                        entry("turn:far.example", "", "orphan-password"),
                        entry("turn:relay.example?transport=tcp", "later-user",
                              "later-password")}),
                table);
            check(r.source == Src::Talk && r.user == "later-user" &&
                      r.password == "later-password",
                  "relay pair: an entry missing a half is skipped; the next one "
                  "for the relay is used");

            r = wire::SelectRelayCredentials(
                "relay.example", "", "",
                answer({entry("turn:relay.example", "talk-user", "")}), table);
            check(r.source == Src::None && r.user.empty() && r.password.empty(),
                  "relay pair: Talk lists the relay with an empty credential and "
                  "the config has no pair -> none (the shape that killed libnice)");

            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "",
                answer({entry("turn:relay.example", "talk-user", "")}), table);
            check(r.source == Src::None,
                  "relay pair: a half on both sides -> none");

            Json::Value twoUrls(Json::objectValue);
            twoUrls["urls"].append("turn:far.example");
            twoUrls["urls"].append("turn:relay.example?transport=udp");
            twoUrls["username"] = "second-url-user";
            twoUrls["credential"] = "second-url-password";
            r = wire::SelectRelayCredentials(
                "relay.example", "config-user", "config-password",
                answer({twoUrls,
                        entry("turn:relay.example", "last-user", "last-password")}),
                table);
            check(r.source == Src::Talk && r.user == "second-url-user" &&
                      r.password == "second-url-password",
                  "relay pair: the match may sit on any URL of an entry, and the "
                  "first matching entry wins");

            r = wire::SelectRelayCredentials("relay.example", "config-user",
                                             "config-password", noAnswer, nullptr);
            check(r.source == Src::Config && r.user == "config-user" &&
                      r.password == "config-password",
                  "relay pair: no settings answer (the internal lane), config pair "
                  "complete -> the config pair");
            r = wire::SelectRelayCredentials("relay.example", "config-user", "",
                                             noAnswer, nullptr);
            check(r.source == Src::None && r.user.empty() && r.password.empty(),
                  "relay pair: no settings answer, config pair incomplete -> none");
        }

        // RelayIceServers: the entries the media stack is handed. A pure
        // rule, so it is proven here: the loopback join suite never
        // delivers an offer, and a real TURN exchange needs a network.
        {
            wire::RelayCredentials pair;
            pair.user = "talk-user";
            pair.password = "talk-password";
            pair.source = wire::RelayCredentialSource::Talk;
            const auto servers =
                wire::RelayIceServers("relay.example", "3478", pair);
            check(servers.size() == 2 &&
                      servers[0].host == "relay.example" &&
                      servers[0].service == "3478" &&
                      servers[0].user == "talk-user" &&
                      servers[0].password == "talk-password" &&
                      !servers[0].tcp && servers[1].tcp &&
                      servers[1].host == "relay.example" &&
                      servers[1].service == "3478" &&
                      servers[1].user == "talk-user" &&
                      servers[1].password == "talk-password",
                  "relay servers: UDP first, then TCP, both carrying the "
                  "call's own pair");
            pair.password.clear();
            check(wire::RelayIceServers("relay.example", "3478", pair).empty(),
                  "relay servers: a pair with no password gives no entry");
            pair.password = "talk-password";
            pair.user.clear();
            check(wire::RelayIceServers("relay.example", "3478", pair).empty(),
                  "relay servers: a pair with no username gives no entry");
            check(wire::RelayIceServers("relay.example", "3478",
                                        wire::RelayCredentials{})
                      .empty(),
                  "relay servers: no pair gives no entry");
        }
    }

    // --- #338 `say` preflight: the refusals, in the order a caller meets
    // them, and the cap counted in characters
    {
        check(CallAdapter::SayPreflight("hello", false, true) ==
                  "not in a call (call.join first)",
              "say preflight: outside a call is refused first");
        check(CallAdapter::SayPreflight("hello", true, false).find(
                  "no tts_url") != std::string::npos,
              "say preflight: a channel without tts_url cannot speak");
        check(CallAdapter::SayPreflight("  \t\n", true, true) ==
                  "say needs text",
              "say preflight: whitespace alone is no phrase");
        std::string twoByte; // U+00E9 is 0xC3 0xA9 in UTF-8
        for (size_t i = 0; i < CallAdapter::kSayCapChars; ++i)
            twoByte += "\xc3\xa9";
        check(twoByte.size() == 2 * CallAdapter::kSayCapChars,
              "fixture: 256 characters are 512 bytes");
        check(CallAdapter::SayPreflight(twoByte, true, true).empty(),
              "say preflight: 256 two-byte characters fit the cap");
        check(CallAdapter::SayPreflight(twoByte + "\xc3\xa9", true, true)
                  .find("257 characters") != std::string::npos,
              "say preflight: 257 characters are refused by count, not bytes");
        std::string fourByte; // U+1F642 is four bytes in UTF-8
        for (size_t i = 0; i < CallAdapter::kSayCapChars; ++i)
            fourByte += "\xf0\x9f\x99\x82";
        check(CallAdapter::SayPreflight(fourByte, true, true).empty(),
              "say preflight: 256 four-byte characters fit the cap");
        check(CallAdapter::SayPreflight("hello", true, true).empty(),
              "say preflight: a short phrase in a call passes");
    }

    // --- #338 frame routing: the seat's own session id carries two lanes
    {
        using FR = CallAdapter::FrameRoute;
        check(CallAdapter::RouteFrame(false, "offer") == FR::SubscribeOffer,
              "route: another session's offer is a subscription");
        check(CallAdapter::RouteFrame(true, "offer") == FR::PublisherReOffer,
              "route: the seat's own offer type is the media server "
              "re-offering to its publisher");
        check(CallAdapter::RouteFrame(false, "candidate") ==
                  FR::SubscribeCandidate,
              "route: another session's candidate belongs to that subscription");
        check(CallAdapter::RouteFrame(true, "candidate") ==
                  FR::PublisherCandidate,
              "route: the seat's own candidate is its publisher's");
        check(CallAdapter::RouteFrame(true, "answer") == FR::PublisherAnswer,
              "route: the hub's answer to the seat's offer arrives from self");
        check(CallAdapter::RouteFrame(false, "answer") == FR::Ignore,
              "route: an inbound answer for a subscription is not acted on");
        check(CallAdapter::RouteFrame(true, "sendoffer") == FR::Ignore,
              "route: sendoffer only ever goes out");
        check(CallAdapter::RouteFrame(false, "mute") == FR::Ignore,
              "route: room events are not for the publish leg");
        check(CallAdapter::RouteFrame(true, "") == FR::Ignore,
              "route: no type is nothing to do");
    }

    // --- #338 publisher stage: the hub's answer is the proof the publisher
    // exists on the hub
    {
        using PS = CallAdapter::PublisherStage;
        check(!CallAdapter::CandidateMayGo(PS::None) &&
                  !CallAdapter::CandidateMayGo(PS::Offering) &&
                  CallAdapter::CandidateMayGo(PS::Answered) &&
                  CallAdapter::CandidateMayGo(PS::Ready) &&
                  !CallAdapter::CandidateMayGo(PS::Failed),
              "candidates: held until the hub answered, then free; never "
              "from a dead publisher");
        check(std::string(CallAdapter::PublisherStageName(PS::None)) == "none" &&
                  std::string(CallAdapter::PublisherStageName(PS::Ready)) ==
                      "ready" &&
                  std::string(CallAdapter::PublisherStageName(PS::Failed)) ==
                      "failed",
              "stage names: the words `call status` reports");
    }

    // --- #338 voice reply instruction
    {
        const std::string can =
            CallAdapter::VoiceReplyInstruction(true, "talk");
        check(can.find("action \"say\"") != std::string::npos &&
                  can.find("platform_id \"talk\"") != std::string::npos &&
                  can.find("256") != std::string::npos &&
                  can.find("heard by no one") != std::string::npos,
              "reply instruction: a seat that can speak is told how");
        const std::string cannot =
            CallAdapter::VoiceReplyInstruction(false, "talk");
        check(cannot.find("cannot speak") != std::string::npos &&
                  cannot.find("\"talk\"") != std::string::npos &&
                  cannot.find("reaches nobody") != std::string::npos &&
                  cannot.find("action \"say\"") == std::string::npos,
              "reply instruction: a seat that cannot speak is not pointed at "
              "`say`");
    }

    // --- #338 the publish leg on the wire, in the shape the hub consumes
    {
        namespace calls = animus::kernel::calls;
        const std::string sid = "animus-1a2b3c-4d5e6f";
        const Json::Value offer =
            calls::SignalingClient::BuildPublisherOfferData("v=0\r\no=- offer", sid);
        check(offer["type"] == "offer" && offer["roomType"] == "video" &&
                  offer["sid"].asString() == sid &&
                  offer["payload"]["type"] == "offer" &&
                  offer["payload"]["sdp"] == "v=0\r\no=- offer",
              "wire: a publisher offer carries type, roomType, sid and its SDP "
              "under payload");
        check(!offer.isMember("to"),
              "wire: the recipient belongs to the envelope, never the data");
        const Json::Value answer = calls::SignalingClient::BuildPublisherAnswerData(
            "v=0\r\no=- answer", sid);
        check(answer["type"] == "answer" &&
                  answer["roomType"] == "video" &&
                  answer["sid"].asString() == sid &&
                  answer["payload"]["sdp"] == "v=0\r\no=- answer",
              "wire: the answer to the media server's re-offer repeats the sid");
        const Json::Value send = calls::SignalingClient::BuildSendOfferData();
        check(send["type"] == "sendoffer" && send["roomType"] == "video" &&
                  send.getMemberNames().size() == 2,
              "wire: sendoffer names a room type and nothing else");
        const Json::Value envelope = calls::CandidateEnvelope(
            "candidate:1 1 udp 192.0.2.1 5000 typ host", "0", 0);
        const Json::Value cand =
            calls::SignalingClient::BuildPublisherCandidateData(sid, envelope);
        check(cand["type"] == "candidate" && cand["roomType"] == "video" &&
                  cand["sid"].asString() == sid &&
                  cand["payload"]["type"] == "candidate" &&
                  cand["payload"]["candidate"] == envelope,
              "wire: a publisher candidate rides under payload.candidate, sid "
              "repeated");
        const Json::Value end =
            calls::SignalingClient::BuildEndOfCandidatesData(sid);
        check(end["type"] == "endOfCandidates" &&
                  end["roomType"] == "video" &&
                  end["sid"].asString() == sid &&
                  !end.isMember("payload"),
              "wire: the end of candidates is the hub's endOfCandidates message "
              "for the seat's stream — not an empty candidate, which the media "
              "server refuses for naming no section");
    }

    if (failures > 0) {
        std::cout << "CALL ADAPTER TESTS FAILED (" << failures << ")\n";
        return 1;
    }
    std::cout << "ALL CALL ADAPTER TESTS PASSED\n";
    return 0;
}
