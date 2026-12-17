// CallAdapter — Nextcloud Talk calls lane (#336, Calls Tier 1).
// Event-driven channel adapter owning a calls::SignalingClient (NOT a
// poller). v1 lifecycle: ring → join → attend → leave; one live call per
// seat. JoinCall mints seat credentials via the Q9-proven flow (OCS
// signaling/settings → hello-v2 JWT; REST participants/active → Talk room
// session; signaling join pinned to that session). Audio-in/out ride
// later tickets (#295/#325 pipeline); this adapter owns transport,
// verbs, join policy, and truth.
//
// Threading: JoinCall/LeaveCall may be called from any thread (tool
// execution); the signaling client owns its own worker. m_mutex guards
// client/room lifecycle. HttpClient is thread-safe per request.

#include "animus_kernel/ChannelAdapters.h"
#include "animus_kernel/ChannelHelpers.h"
#include "animus_kernel/ChannelState.h"
#include "animus_kernel/Log.h"
#include "animus_kernel/calls/AudioInPipeline.h"
#include "animus_kernel/calls/AudioOutPipeline.h"
#include "animus_kernel/calls/SignalingClient.h"
#include "animus_kernel/calls/SignalingWire.h"
#include "animus_kernel/tools/HttpClient.h"

#include <rtc/rtc.hpp>
#include <fvad.h>
#include <opus.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

namespace animus::kernel {

using calls::SignalingAuthMode;
using calls::SignalingClient;
using namespace channel_detail; // GetString/UrlEncode/Base64EncodeStr/ParseJson

// ============================================================================
// Join policy (decision 2) — pure, offline-testable
// ============================================================================

CallAdapter::JoinDecision CallAdapter::EvaluateJoinPolicy(
    const std::string& policy, bool fromOwner) {
    if (policy == "auto_owner" && fromOwner) return JoinDecision::AutoAccept;
    // Everything else — manual, unknown, empty — fails closed to the
    // tool verb. No self-initiated calls exist in v1: every join needs
    // an invite (this gate) or call.join (the tool verb).
    return JoinDecision::RequireToolCall;
}

namespace {

// A relay entry is only usable with BOTH long-term credentials, and a
// missing one is worse than useless: libnice's long-term-credential hash
// trims each field with an unbounded loop, so a zero-length password
// walks off the heap and the process dies on SIGSEGV at the first TURN
// 401 (nettle_md5_compress; libnice 0.1.21 — seen live on every call
// join after a restart had dropped turn_password, #361).
//
// Returns the names of the missing keys, or "" when the relay config is
// usable (or no relay is configured). Never returns or logs the values.
std::string MissingRelayCredentials(const Json::Value& config) {
    if (GetString(config, "turn_server").empty()) return std::string();
    std::string missing;
    if (GetString(config, "turn_user").empty()) missing = "turn_user";
    if (GetString(config, "turn_password").empty()) {
        if (!missing.empty()) missing += ", ";
        missing += "turn_password";
    }
    return missing;
}

// The one sentence every surface uses for the gap, e.g.
// "turn_server is configured but turn_password is empty".
std::string RelayCredentialGap(const std::string& missing) {
    const bool plural = missing.find(", ") != std::string::npos;
    return "turn_server is configured but " + missing +
           (plural ? " are empty" : " is empty");
}

// A join that found no usable pair for its relay: said once at error
// level, and returned as the join's error. `situation` names the gap as
// the lane saw it, `waysOut` what the channel's operator can do about it.
std::string RefuseRelayJoin(const std::string& situation,
                            const std::string& waysOut) {
    ALOG_ERROR("calls", "Call join refused: "
                << situation << " — a relay with a missing credential "
                   "must never reach libnice (an empty password segfaults "
                   "it at the first TURN 401)");
    return "call join refused: " + situation +
           ". A relay is never used with a missing credential: an empty "
           "password would crash the daemon inside libnice at its first "
           "TURN 401. " + waysOut;
}

// Says where a call's relay pair came from — never the pair itself.
void LogRelaySource(const calls::RelayCredentials& relay) {
    if (relay.source == calls::RelayCredentialSource::Talk) {
        ALOG_INFO("calls", "Relay credentials for this call: minted by Talk");
    } else if (relay.source == calls::RelayCredentialSource::Config) {
        ALOG_INFO("calls", "Relay credentials for this call: from the "
                  "channel config");
    }
}

// turn_server is "host[:port]"; the service defaults to 3478 (eturnal's
// published TURN port in this deployment).
std::pair<std::string, std::string> RelayHostAndService(
    const std::string& turnServer) {
    const auto colon = turnServer.find(':');
    if (colon == std::string::npos) return {turnServer, "3478"};
    return {turnServer.substr(0, colon), turnServer.substr(colon + 1)};
}

// The system resolver behind calls::AddressResolver: one text form per
// address the host resolves to. False when it does not resolve.
bool ResolveAddresses(const std::string& host, std::vector<std::string>* out) {
    out->clear();
    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo* result = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0) {
        return false;
    }
    for (struct addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
        char text[INET6_ADDRSTRLEN] = {};
        const void* address = nullptr;
        if (ai->ai_family == AF_INET) {
            address =
                &reinterpret_cast<struct sockaddr_in*>(ai->ai_addr)->sin_addr;
        } else if (ai->ai_family == AF_INET6) {
            address = &reinterpret_cast<struct sockaddr_in6*>(ai->ai_addr)
                           ->sin6_addr;
        } else {
            continue;
        }
        if (::inet_ntop(ai->ai_family, address, text, sizeof(text))) {
            out->push_back(text);
        }
    }
    ::freeaddrinfo(result);
    return !out->empty();
}

}  // namespace

bool CallAdapter::ValidateConfigShape(const Json::Value& config,
                                      std::string* error) {
    if (GetString(config, "nextcloud_url").empty()) {
        if (error) *error = "Nextcloud server URL is required";
        return false;
    }
    if (GetString(config, "username").empty()) {
        if (error) *error = "Nextcloud username is required";
        return false;
    }
    if (GetString(config, "app_password").empty()) {
        if (error) *error = "Nextcloud app password is required";
        return false;
    }
    static const std::set<std::string> kCallsKeys = {
        "nextcloud_url", "username", "app_password", "owner_users",
        "join_policy", "agent_id", "stt_url", "stun_server",
        // #338: the speak lane. A service URL and a voice name —
        // plain config, neither secret.
        "tts_url", "tts_voice",
        "turn_server", "turn_user", "turn_password",
        // Internal-lane fields (spike leg2): auth_mode "internal"
        // bypasses OCS mint/REST join and HMAC-hellos directly.
        "auth_mode", "server_url", "backend_url", "internal_secret",
        // Ticket 114 queueing knobs: framework-read per-arrival
        // (AgentKernel/MessageQueue); the admin UI writes them on every
        // channel save, so the shape check must accept them.
        "min_response_interval", "aggregation_window_ms",
        "allow_interjection"};
    for (const auto& key : config.getMemberNames()) {
        if (!kCallsKeys.count(key)) {
            if (error) *error = "Unknown calls channel config key: " + key;
            return false;
        }
    }
    return true;
}

// ============================================================================
// Lifecycle
// ============================================================================

CallAdapter::~CallAdapter() { Stop(); }

bool CallAdapter::Start(const ChannelState& state, std::string* error) {
    if (!ValidateConfigShape(state.config, error)) return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_channelName = state.name;
    m_agentId = GetString(state.config, "agent_id", "");
    m_config = state.config;

    // #361 drops turn_password on restart while turn_server and turn_user
    // survive. The public lane takes its relay pair from Talk's settings
    // answer on every join (JoinCall), so an incomplete pair in the config
    // costs nothing there. The internal lane has no such answer: its joins
    // stay refused until the pair is staged or turn_server is removed, and
    // this line is the operator's first sight of that. The channel still
    // arms either way — it must keep signaling and reporting.
    if (GetString(m_config, "auth_mode") == "internal") {
        const std::string missingRelay = MissingRelayCredentials(m_config);
        if (!missingRelay.empty()) {
            ALOG_WARNING("calls", RelayCredentialGap(missingRelay)
                        << " — call joins will be refused until the TURN "
                           "credentials are staged or turn_server is removed");
        }
    }

    // Dispatch identity for ChannelDispatch (utterance events).
    m_dispatchRt.channel_name = state.name;
    m_dispatchRt.channel_type = "calls";
    m_dispatchRt.agent_id = m_agentId;

    // No connection at Start: the signaling client is created per call
    // (join on verb/invite, per the design's lifecycle). IsConnected()
    // reports armed, not in-call — CallStatus() carries the live truth.
    ALOG_INFO("calls", "CallAdapter armed: " << state.name << " (seat "
              << GetString(state.config, "username", "?") << ")");
    return true;
}

void CallAdapter::Stop() {
    std::shared_ptr<SignalingClient> client;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        client = std::move(m_client);
        m_activeRoom.clear();
        m_pubCv.notify_all(); // a `say` waiting on the publisher stops here
    }
    if (client) client->Close(); // graceful bye, joins worker
}

bool CallAdapter::IsConnected() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_channelName.empty(); // armed (one live call per seat, v1)
}

void CallAdapter::SendReply(const ChannelReplyTarget& target,
                            const std::string& text) {
    // v1 calls have no room-chat write path: the seat's chat rides the
    // nextcloud channel adapter; call audio is the only lane here.
    // Transcript visibility is the session's, not the room's.
    (void)target;
    (void)text;
    ALOG_WARNING("calls", "SendReply on calls adapter ignored (no room-chat "
                "surface in v1; use the chat channel)");
}

// ============================================================================
// Credential mint (Q9-proven flow, #335)
// ============================================================================

namespace {

// OCS envelope helper: {"ocs":{"data":...}} — returns data or null.
Json::Value OcsData(const Json::Value& root) {
    return root["ocs"]["data"];
}

const char* PcStateName(rtc::PeerConnection::State s) {
    switch (s) {
        case rtc::PeerConnection::State::New: return "new";
        case rtc::PeerConnection::State::Connecting: return "connecting";
        case rtc::PeerConnection::State::Connected: return "connected";
        case rtc::PeerConnection::State::Disconnected: return "disconnected";
        case rtc::PeerConnection::State::Failed: return "failed";
        case rtc::PeerConnection::State::Closed: return "closed";
    }
    return "?";
}

const char* IceStateName(rtc::PeerConnection::IceState s) {
    switch (s) {
        case rtc::PeerConnection::IceState::New: return "new";
        case rtc::PeerConnection::IceState::Checking: return "checking";
        case rtc::PeerConnection::IceState::Connected: return "connected";
        case rtc::PeerConnection::IceState::Completed: return "completed";
        case rtc::PeerConnection::IceState::Failed: return "failed";
        case rtc::PeerConnection::IceState::Disconnected: return "disconnected";
        case rtc::PeerConnection::IceState::Closed: return "closed";
    }
    return "?";
}

const char* JsonTypeName(Json::ValueType t) {
    switch (t) {
        case Json::nullValue: return "null";
        case Json::intValue: return "int";
        case Json::uintValue: return "uint";
        case Json::realValue: return "real";
        case Json::stringValue: return "string";
        case Json::booleanValue: return "bool";
        case Json::arrayValue: return "array";
        case Json::objectValue: return "object";
    }
    return "?";
}

// The ICE configuration every peer connection of a call is built with:
// the channel's STUN server and the relay pair this call holds. `peer`
// names what is being built, for the two log lines. Callers hold
// m_mutex: the pair lives on the media state.
rtc::Configuration CallRtcConfig(const Json::Value& config,
                                 const calls::RelayCredentials& pair,
                                 const std::string& peer,
                                 std::string* relaySource) {
    rtc::Configuration rtcCfg;
    *relaySource = std::string();
    const std::string stun = GetString(config, "stun_server");
    if (!stun.empty()) {
        rtcCfg.iceServers.emplace_back(stun);
    }
    const std::string turn = GetString(config, "turn_server");
    if (turn.empty()) return rtcCfg;
    const auto [host, service] = RelayHostAndService(turn);
    // #361: the pair for THIS call — minted by Talk at the join, else the
    // config pair — lives on the media state, never in the config.
    // JoinCall lets no call start without a complete pair when
    // turn_server is set, and the frame handlers that lead here are
    // registered by JoinCall alone; this check is the last line of
    // defence, because libnice segfaults on an empty relay password.
    // Keep it if another way into a room is ever added.
    //
    // Leg-2's proven shape: BOTH relay transports. UDP relay preferred;
    // TCP carries media when server→host UDP is filtered (run-9 ICE
    // failure shape — both sides Failed with no working candidate pair).
    // The list is empty for an incomplete pair.
    const std::vector<calls::RelayIceServer> relays =
        calls::RelayIceServers(host, service, pair);
    if (relays.empty()) {
        ALOG_ERROR("calls", "Relay "
                    << host << " is configured but this call holds "
                       "no complete relay pair — the "
                    << peer << " is built WITHOUT the relay (an empty relay "
                       "password would crash the daemon inside libnice)");
        return rtcCfg;
    }
    for (const auto& relay : relays) {
        rtcCfg.iceServers.emplace_back(
            relay.host, relay.service, relay.user, relay.password,
            relay.tcp ? rtc::IceServer::RelayType::TurnTcp
                      : rtc::IceServer::RelayType::TurnUdp);
    }
    *relaySource = pair.source == calls::RelayCredentialSource::Talk
                       ? "minted by Talk for this call"
                       : "from the channel config";
    return rtcCfg;
}

// ---- #338: the publish leg ----

constexpr uint8_t kOpusPayloadType = 111; // Talk's own, from the offer
constexpr uint32_t kOpusClockRate = 48000;
// One 20 ms Opus frame at 48 kHz: the RTP clock advances by this per
// frame sent, cumulatively, so the receiver sees one steady timeline
// across a whole phrase.
constexpr uint32_t kRtpTicksPerFrame = 960;
// How long `say` waits for the audio track to come up: one offer round
// trip through the hub and the media server, then ICE and DTLS.
constexpr int kPublisherWaitS = 20;
// #338: the name of the data channel the publisher carries. The seat
// never sends on it; it exists so the offer has a data section.
constexpr const char* kPublisherDataLabel = "animus";

// One random value in [1, 2^31): an SSRC that is neither zero nor
// guessable.
uint32_t Random31() {
    static thread_local std::mt19937 rng{std::random_device{}()};
    return std::uniform_int_distribution<uint32_t>(1u, 0x7fffffffu)(rng);
}

// Characters, not bytes: the phrase cap is about how long the seat holds
// the floor, and a character is what gets spoken.
size_t Utf8Length(const std::string& s) {
    size_t n = 0;
    for (const char c : s) {
        if ((static_cast<unsigned char>(c) & 0xc0) != 0x80) ++n;
    }
    return n;
}

std::string TrimCopy(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

double SteadyNow() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void SteadySleepUntil(double untilS) {
    const auto target = std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(untilS)));
    // sleep_until can return early; the clock decides when we are done.
    while (std::chrono::steady_clock::now() < target) {
        std::this_thread::sleep_until(target);
    }
}

const char* DirectionName(rtc::Description::Direction d) {
    switch (d) {
        case rtc::Description::Direction::SendOnly: return "sendonly";
        case rtc::Description::Direction::RecvOnly: return "recvonly";
        case rtc::Description::Direction::SendRecv: return "sendrecv";
        case rtc::Description::Direction::Inactive: return "inactive";
    }
    return "?";
}

// Whether the library would put a frame from this track on the wire.
// `say` checks it on every frame: the library drops a frame without a
// word once the negotiated direction stops accepting audio, and a phrase
// reported as spoken that never left the seat is the one failure this
// lane refuses.
bool TrackCanSend(const rtc::Description::Media& desc) {
    const rtc::Description::Direction dir = desc.direction();
    return !desc.isRemoved() &&
           dir != rtc::Description::Direction::RecvOnly &&
           dir != rtc::Description::Direction::Inactive;
}

// Live-gate observability for the audio-in path (#337). Run 19 was the
// first run with media connected and ended at 0 utterances with no line
// saying which stage dropped the speech. Call-wide totals: one human
// speaker is the gate's shape.
struct AudioInCounters {
    std::atomic<uint64_t> vadFrames{0};   // 10 ms frames through the VAD
    std::atomic<uint64_t> vadVoiced{0};   // ... flagged as speech
    std::atomic<uint64_t> packets{0};     // Opus frames handed to a decoder
    std::atomic<uint64_t> decoded{0};
    std::atomic<uint64_t> rejected{0};
    std::atomic<uint64_t> trackPackets{0}; // log-only track path (run 22)
};
AudioInCounters g_audioIn;

// #337 run 20: with a browser speaking in the room, the speech decoder
// was handed exactly one packet per second for the whole call. Before
// blaming the sender, count everything the transport hands to the peer
// connection, grouped by SSRC — the library drops RTP whose SSRC matches
// no track without logging it (PeerConnection::dispatchMedia).
class MediaCensus final : public rtc::MediaHandler {
public:
    // Run 21 verdict: the browser's speech RTP arrives with an SSRC the
    // negotiation never announced, so PeerConnection::dispatchMedia drops
    // every packet before a track can see it — while the audio track only
    // ever delivered the browser's 1/s RTCP sender reports. This hook runs
    // BEFORE that routing: the one place the probe sees every decrypted
    // media packet. Opus payloads feed the speech pipeline from here; the
    // audio track's onMessage is demoted to a drained, log-only counter.
    std::function<void(const uint8_t* payload, size_t len)> onAudioRtp;

    void incoming(rtc::message_vector& messages,
                  const rtc::message_callback& send) override {
        (void)send; // nothing is ever sent back
        for (const auto& m : messages) {
            if (!m) continue;
            Tally(*m);
            if (onAudioRtp && m->type == rtc::Message::Binary) {
                const size_t off = RtpPayloadOffset(*m);
                if (off < m->size()) {
                    onAudioRtp(
                        reinterpret_cast<const uint8_t*>(m->data()) + off,
                        m->size() - off);
                }
            }
        }
    }

private:
    // Byte offset of the opus payload in an audio RTP packet, or the
    // packet size when there is nothing to feed (not RTP, not opus):
    // fixed header + CSRCs + one header extension. Talk/Chrome opus is
    // payload type 111 (from the offer); the census log prints the pt of
    // every SSRC, so a change would be visible in one run.
    static size_t RtpPayloadOffset(const rtc::Message& m) {
        const size_t size = m.size();
        if (size < 12) return size;
        const auto* d = reinterpret_cast<const uint8_t*>(m.data());
        if ((d[0] >> 6) != 2 || (d[1] & 0x7f) != 111) return size;
        size_t off = 12 + 4 * (d[0] & 0x0f);
        if (d[0] & 0x10) { // one header extension: 2B profile, 2B words
            if (size < off + 4) return size;
            off += 4 + 4 * ((uint32_t(d[off + 2]) << 8) | d[off + 3]);
        }
        return off;
    }

    struct Stat {
        uint64_t packets = 0;
        uint64_t bytes = 0;
        bool rtp = false;
        unsigned pt = 0;
        unsigned firstSeq = 0;
        unsigned lastSeq = 0;
    };
    using Key = std::pair<bool, uint32_t>;

    static std::mutex& Mutex() {
        static std::mutex m;
        return m;
    }
    static std::map<Key, Stat>& Table() {
        static std::map<Key, Stat> t;
        return t;
    }
    static std::chrono::steady_clock::time_point& WindowStart() {
        static std::chrono::steady_clock::time_point start{};
        return start;
    }
    static std::string Hex(uint32_t v) {
        static const char* kDigits = "0123456789abcdef";
        std::string out(8, '0');
        for (int i = 7; i >= 0; --i) {
            out[static_cast<size_t>(i)] = kDigits[v & 0xf];
            v >>= 4;
        }
        return out;
    }

    // One line per second of media, e.g.
    //   media-in: ssrc=1a2b3c4d rtp pt=111 n=50 bytes=11230 seq=4012..4061
    //             | rtcp pt=200 n=1 bytes=71
    static void Tally(const rtc::Message& m) {
        const size_t size = m.size();
        const auto* d = reinterpret_cast<const uint8_t*>(m.data());
        const bool rtp = m.type == rtc::Message::Binary;
        uint32_t ssrc = m.stream;
        unsigned pt = 0;
        unsigned seq = 0;
        if (size >= 2) pt = rtp ? unsigned(d[1] & 0x7f) : unsigned(d[1]);
        if (rtp && size >= 12) {
            ssrc = (uint32_t(d[8]) << 24) | (uint32_t(d[9]) << 16) |
                   (uint32_t(d[10]) << 8) | uint32_t(d[11]);
            seq = unsigned((d[2] << 8) | d[3]);
        }
        std::ostringstream line;
        {
            std::lock_guard<std::mutex> lock(Mutex());
            const auto now = std::chrono::steady_clock::now();
            auto& start = WindowStart();
            if (start == std::chrono::steady_clock::time_point{}) start = now;
            Stat& s = Table()[Key(rtp, ssrc)];
            if (s.packets == 0) {
                s.rtp = rtp;
                s.pt = pt;
                s.firstSeq = seq;
            }
            ++s.packets;
            s.bytes += size;
            s.lastSeq = seq;
            if (now - start >= std::chrono::seconds(1)) {
                for (const auto& entry : Table()) {
                    const Stat& v = entry.second;
                    line << (line.tellp() ? " | " : " ")
                         << (v.rtp ? "ssrc=" + Hex(entry.first.second)
                                   : std::string("rtcp"))
                         << " pt=" << v.pt << " n=" << v.packets
                         << " bytes=" << v.bytes;
                    if (v.rtp) {
                        line << " seq=" << v.firstSeq << ".." << v.lastSeq;
                    }
                }
                Table().clear();
                start = now;
            }
        }
        if (line.tellp() > 0) ALOG_INFO("calls", "media-in:" << line.str());
    }
};

} // namespace

// MediaState: one peer connection per publishing session (leg-2 shape),
// one Opus decoder + one AudioInPipeline per publisher. The pipelines'
// callbacks (VAD/STT/utterance) are wired by the adapter, not the state.
// Defined before JoinCall — the first user.
struct CallAdapter::MediaState {
    struct Publisher {
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::Track> track;
        // Per-mid track references: the single-slot assignment in onTrack
        // dropped the audio track's last external reference when the video
        // track arrived, libdatachannel then marked the m-line removed
        // (m=audio 0) and the MCU never sent audio — run-14/15 root cause,
        // reproduced offline in animus-calls-spike/answer_test Nov 23 2026.
        std::map<std::string, std::shared_ptr<rtc::Track>> tracks;
        OpusDecoder* decoder = nullptr; // 48 kHz stereo decode
        std::unique_ptr<calls::AudioInPipeline> pipeline;
        std::string userId; // Tier-0 speaker label
        std::string lastOfferSdp; // replay guard for re-offers
        std::chrono::steady_clock::time_point offerAt{}; // stalled-guard clock
    };
    std::map<std::string, Publisher> pubs; // by signaling session id
    // Offers asked for and not arrived yet (publisher session id -> when
    // asked). `pubs` has no entry for a publisher until its offer is
    // handled, so a request in flight was invisible to the next pass: the
    // join and the first participants event both asked, the second offer
    // replaced a subscription still connecting, and the seat heard
    // nothing for the call (#338 live witness, Dec 15 2026).
    std::map<std::string, std::chrono::steady_clock::time_point> asked;
    std::string stt_url;
    // #361: the relay pair this call's peer connections are built with —
    // minted by Talk for this join, else the config pair. It lives here,
    // for the call only: never in the config, never in a log line.
    calls::RelayCredentials relay;

    // #338: the seat's own publisher — one send-only audio track to the
    // media server, built at join when the channel can speak and rebuilt
    // by `say` whenever it died. One per call; absent until first built.
    struct Out {
        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::Track> track;
        std::shared_ptr<rtc::RtpPacketizationConfig> rtp; // SSRC + RTP clock
        std::shared_ptr<rtc::MediaHandler> packetizer;    // keeps the chain alive
        // #338: kept for the publisher's life, never created and dropped:
        // an offer carries a data section only while the channel is alive
        // (libdatachannel populateLocalDescription).
        std::shared_ptr<rtc::DataChannel> dataChannel;
        std::string sid;        // ours to choose; repeated on every frame
        std::string localSdp;   // our offer: locates a candidate's m-line
        std::string reOfferSdp; // replay guard for the media server's re-offers
        std::chrono::steady_clock::time_point builtAt{};
        uint64_t framesSent = 0; // RTP timestamp = start + framesSent * 960
        // Locally gathered before the hub had answered the offer. The hub
        // refuses a candidate for a publisher it has not built yet
        // (client_not_found), so these go out only after the answer.
        std::vector<std::pair<Json::Value, std::string>> held;
    };
    std::unique_ptr<Out> out;
    PublisherStage stage = PublisherStage::None;
    std::string stageFailure;          // set when the stage is Failed
    std::set<std::string> notified;    // listeners already sent a sendoffer
};

bool CallAdapter::JoinCall(const std::string& roomToken, std::string* error) {
    // MediaState (defined above): one peer connection + decoder +
    // pipeline per publishing session; created with the call.
    // Opt-in libdatachannel logging for live gates: ANIMUS_RTC_LOG=debug
    // turns on ICE gathering/STUN/TURN/DTLS visibility on stderr; off by
    // default (run-9 lesson: ICE failures were invisible without it).
    static bool rtcLogArmed = false;
    if (!rtcLogArmed && getenv("ANIMUS_RTC_LOG") != nullptr) {
        rtcLogArmed = true;
        rtc::InitLogger(rtc::LogLevel::Debug);
    }

    std::string authHeader;
    std::string nextcloudUrl;
    // Two auth lanes: "internal" (spike leg2 — HMAC hello, call-capable
    // today) and hello-v2 (Q9 OCS-minted seat). The hello-v2 lane enters
    // the call through Talk's REST joinCall, which resolves the
    // participant from the PHP session store — the session the room join
    // created and its cookies carry (#360).
    const bool internalMode =
        GetString(m_config, "auth_mode") == "internal";
    // The relay pair this call's peer connections are built with (#361).
    // Held for the call by the media state — never written to the config,
    // never logged. Each lane takes it where its data lives: the internal
    // lane from the config (before any request leaves the seat), the
    // public lane from Talk's settings answer (right after it arrives).
    calls::RelayCredentials relay;
    // What is wrong when a lane found no pair: the config keys that are
    // missing, or — pair complete, still nothing — a turn_server with no
    // host in front of its port.
    const auto relayGap = [&] {
        const std::string missing = MissingRelayCredentials(m_config);
        return missing.empty()
                   ? std::string("turn_server names no host")
                   : RelayCredentialGap(missing);
    };
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_client) {
            if (error) *error = "already in a call (one live call per seat in v1; "
                                "call.leave first)";
            return false;
        }
        nextcloudUrl = GetString(m_config, "nextcloud_url");
        if (nextcloudUrl.empty()) {
            if (error) *error = "adapter config incomplete (nextcloud_url)";
            return false;
        }
        if (!internalMode) {
            const std::string user = GetString(m_config, "username");
            const std::string pass = GetString(m_config, "app_password");
            if (user.empty() || pass.empty()) {
                if (error) *error =
                    "adapter config incomplete (username/app_password)";
                return false;
            }
            authHeader = "Basic " + Base64EncodeStr(user + ":" + pass);
        }
        // A relay with a missing credential must never reach the media
        // stack (see MissingRelayCredentials). The internal lane has no
        // settings answer to take a pair from, so its pair is the config's
        // and must be complete before any request leaves the seat. The
        // public lane is gated right after its settings answer, below.
        if (internalMode) {
            const std::string turnServer = GetString(m_config, "turn_server");
            if (!turnServer.empty()) {
                relay = calls::SelectRelayCredentials(
                    RelayHostAndService(turnServer).first,
                    GetString(m_config, "turn_user"),
                    GetString(m_config, "turn_password"), Json::Value(),
                    nullptr);
                if (relay.source == calls::RelayCredentialSource::None) {
                    if (error) *error = RefuseRelayJoin(
                        relayGap(),
                        "The channel's operator needs to stage the TURN "
                        "credentials again or remove turn_server.");
                    return false;
                }
                LogRelaySource(relay);
            }
        }
    }
    if (roomToken.empty()) {
        if (error) *error = "room token required";
        return false;
    }

    std::string server;       // signaling server base (both lanes)
    std::string roomSession;  // v2: REST-pinned Talk room session
    std::string v2Token;      // v2: OCS-minted hello-2.0 JWT
    // v2: the per-call cookie jar — the room join's cookies as a Cookie
    // header value. Local to the join: the only request that needs them
    // is the call join in step 4 (the adapter makes no REST room-leave
    // request), so they never outlive this call, let alone reach the
    // next one. Values are never logged.
    std::string cookieHeader;
    size_t cookieCount = 0;   // v2: Set-Cookie lines the room join sent
    if (!internalMode) {
        // 1) OCS settings → hello-v2 JWT + signaling server URL (v3
        //    route — v1 is gone in Talk 25+, live-proven #335).
        HttpClient::Request settingsReq;
        settingsReq.method = "GET";
        settingsReq.url = nextcloudUrl +
            "/ocs/v2.php/apps/spreed/api/v3/signaling/settings";
        settingsReq.headers["OCS-APIRequest"] = "true";
        settingsReq.headers["Accept"] = "application/json";
        settingsReq.headers["Authorization"] = authHeader;
        auto settingsResp = m_ctx.httpClient.Execute(settingsReq);
        if (settingsResp.status_code != 200) {
            if (error) *error = "OCS settings failed (" +
                                std::to_string(settingsResp.status_code) + ")";
            return false;
        }
        const Json::Value settings = OcsData(ParseJson(settingsResp.body));
        v2Token = settings["helloAuthParams"]["2.0"]["token"].asString();
        server = GetString(settings, "server");
        if (v2Token.empty() || server.empty()) {
            if (error) *error =
                "no hello-v2 token or signaling server in settings";
            return false;
        }

        // The relay pair for this call: Talk minted one in this very
        // answer (calls::SelectRelayCredentials); the config pair stands
        // in when Talk lists no relay of its own. Nothing usable for the
        // configured relay stops the join here, before the room join
        // leaves a session behind — an incomplete pair must never reach
        // libnice.
        const std::string turnServer = GetString(m_config, "turn_server");
        if (!turnServer.empty()) {
            relay = calls::SelectRelayCredentials(
                RelayHostAndService(turnServer).first,
                GetString(m_config, "turn_user"),
                GetString(m_config, "turn_password"), settings,
                ResolveAddresses);
            if (relay.source == calls::RelayCredentialSource::None) {
                if (error) *error = RefuseRelayJoin(
                    relayGap() + ", and Talk's settings carry no relay "
                                  "credentials for this server",
                    "Stage both turn_user and turn_password again, name a "
                    "relay that Talk lists, or remove turn_server.");
                return false;
            }
            LogRelaySource(relay);
        }

        // 2) REST room join → Talk room session (the signaling join pins
        //    THIS; the signaling session id answers no_such_room —
        //    live-proven, Q9).
        HttpClient::Request joinReq;
        joinReq.method = "POST";
        joinReq.url = nextcloudUrl + "/ocs/v2.php/apps/spreed/api/v4/room/" +
                      UrlEncode(roomToken) + "/participants/active";
        joinReq.headers["OCS-APIRequest"] = "true";
        joinReq.headers["Accept"] = "application/json";
        joinReq.headers["Authorization"] = authHeader;
        auto joinResp = m_ctx.httpClient.Execute(joinReq);
        if (joinResp.status_code != 200) {
            if (error) *error = "REST room join failed (" +
                                std::to_string(joinResp.status_code) + ")";
            return false;
        }
        roomSession =
            OcsData(ParseJson(joinResp.body)).get("sessionId", "").asString();
        if (roomSession.empty()) {
            if (error) *error = "no room session from REST join";
            return false;
        }
        // The room join also starts the PHP session that owns that room
        // session, and its id rides back as cookies. Keep them for the
        // call join in step 4: Talk's joinCall looks the participant up
        // by this session and answers 404 without it (#360). Built from
        // every Set-Cookie line; values are never logged.
        cookieHeader = BuildCookieHeader(joinResp.set_cookie_headers);
        cookieCount = joinResp.set_cookie_headers.size();
    } else {
        // Internal lane (spike leg2, live-proven): direct HMAC hello —
        // no OCS mint, no REST join; the backend resolves the seat by
        // its internalsecret identity. server_url carries the base URL
        // (…/standalone-signaling), normalized with the v2 lane below.
        server = GetString(m_config, "server_url");
        if (server.empty() ||
            GetString(m_config, "internal_secret").empty() ||
            GetString(m_config, "backend_url").empty()) {
            if (error) *error =
                "internal auth config incomplete (server_url/"
                "internal_secret/backend_url)";
            return false;
        }
    }

    // 3) Signaling client in seat mode, joined to the room.
    calls::SignalingConfig cfg;
    cfg.server_url = server;
    // Normalize: server base is https://host/standalone-signaling;
    // the WS endpoint appends /spreed (ParseServerUrl maps https→wss).
    while (!server.empty() && server.back() == '/') server.pop_back();
    server += "/spreed";
    cfg.server_url = server;
    cfg.room_id = roomToken;
    cfg.reconnect_base_s = 1.0;
    cfg.reconnect_max_s = 30.0;
    cfg.hello_timeout_s = 10.0;
    if (internalMode) {
        cfg.auth_mode = SignalingAuthMode::Internal;
        cfg.backend_url = GetString(m_config, "backend_url");
        cfg.internal_secret = GetString(m_config, "internal_secret");
    } else {
        cfg.backend_url = nextcloudUrl;
        cfg.hello_v2_token = v2Token;
        cfg.auth_mode = SignalingAuthMode::HelloV2;
        cfg.room_session_id = roomSession;
    }

    auto client = std::make_shared<SignalingClient>(std::move(cfg));

    // Wait for Joined (bounded): the state callback fires on the client's
    // worker thread; a shared wait-state turns that into a synchronous
    // join verb WITHOUT the callback touching JoinCall's stack after it
    // returns (the client outlives this call — shared_ptr, not refs).
    struct JoinWait {
        std::mutex mu;
        std::condition_variable cv;
        bool joined{false};
        bool failed{false};
    };
    auto waitState = std::make_shared<JoinWait>();
    client->SetStateChangedCallback([waitState](SignalingClient::State s) {
        std::lock_guard<std::mutex> lk(waitState->mu);
        if (s == SignalingClient::State::Joined) {
            waitState->joined = true; // stays set across resume cycles
        } else if (s == SignalingClient::State::Closed) {
            waitState->failed = true;
        } else if (s == SignalingClient::State::ReconnectWait &&
                   !waitState->joined) {
            // ReconnectWait BEFORE any Joined = handshake failing;
            // after Joined it is drop-recovery (normal, not failure).
            waitState->failed = true;
        }
        waitState->cv.notify_all();
    });
    client->SetFrameCallback(
        [this](const Json::Value& frame) { HandleSignalFrame(frame); });

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_client) { // raced with another join
            if (error) *error = "already in a call";
            return false;
        }
        // The call's media state exists before the client can deliver a
        // frame, carrying the relay pair from the start: the offer
        // handler may run as soon as the client starts.
        if (!m_media) m_media = std::make_shared<MediaState>();
        m_media->relay = relay;
        m_media->stt_url = GetString(m_config, "stt_url");
        m_client = std::move(client);
        m_activeRoom = roomToken;
    }
    m_client->Start();

    std::unique_lock<std::mutex> lk(waitState->mu);
    const bool ok = waitState->cv.wait_for(
        lk, std::chrono::seconds(15),
        [&] { return waitState->joined || waitState->failed; });
    if (!ok || !waitState->joined) {
        std::string reason = !ok ? "timeout" : "handshake failed";
        LeaveCall(nullptr);
        if (error) *error = "signaling join failed: " + reason;
        return false;
    }

    // 4) Enter the CALL partition — lane-dependent.
    //    Internal (spike leg2, live-proven): the internal incall WS
    //    message IS honored for HelloClientTypeInternal sessions
    //    (hub.go:2995 session.SetInCall); flags 3 = IN_CALL|WITH_AUDIO.
    //    Internal sessions also auto-enter in-call at hello time
    //    (clientsession.go:195) unless they declare internal-incall.
    //    Hello-v2: REST joinCall — the browser's own path, flags 3.
    //    Talk resolves the participant from its PHP session store
    //    (InjectionMiddleware -> TalkSession::getSessionForRoom). That
    //    session is the one the room join created and the session cookie
    //    carries: with those cookies resent the call join answers 200
    //    (Dec 3 2026 probe: participantFlags 1, hasCall true); without
    //    them it is 404 at the !Session check (Dec 2 2026). A seat that
    //    is in the room but not in the call gets no media, so any other
    //    status fails the join (#360) instead of degrading to room-only.
    if (internalMode) {
        m_client->SetInCall(3);
    } else {
        HttpClient::Request callReq;
        callReq.method = "POST";
        callReq.url = nextcloudUrl +
            "/ocs/v2.php/apps/spreed/api/v4/call/" + UrlEncode(roomToken);
        callReq.headers["OCS-APIRequest"] = "true";
        callReq.headers["Accept"] = "application/json";
        callReq.headers["Authorization"] = authHeader;
        callReq.headers["Content-Type"] = "application/json";
        if (!cookieHeader.empty()) callReq.headers["Cookie"] = cookieHeader;
        callReq.body = "{\"flags\":3}";
        auto callResp = m_ctx.httpClient.Execute(callReq);
        if (callResp.status_code != 200) {
            // Status 0 is a transport verdict, not Talk's answer; the
            // named cause rides callResp.error.
            const std::string why =
                callResp.status_code == 0 && !callResp.error.empty()
                    ? " - " + callResp.error
                    : std::string();
            ALOG_ERROR("calls", "REST joinCall failed (HTTP "
                        << callResp.status_code << why << ") — leaving "
                        << roomToken << " (" << cookieCount
                        << " cookies from the room join)");
            // The undo is the adapter's own leave path — the #357 close
            // order (media flush, in-call 0, close) — as after a failed
            // signaling join.
            LeaveCall(nullptr);
            if (error) *error =
                "call join failed: Talk REST joinCall returned HTTP " +
                std::to_string(callResp.status_code) + why;
            return false;
        }
        ALOG_INFO("calls", "Call entered via REST joinCall (flags=3, "
                  << cookieCount << " cookies)");
    }
    // Ask every in-call publisher for its offer (leg-2: requestoffer is
    // the listen-only entry — publishers don't push offers to new seats).
    RequestOffersFromInCall();
    ALOG_INFO("calls", "Call joined: " << roomToken << " (seat "
              << GetString(m_config, "username", "?") << ")");
    // #338: a seat that can speak builds its publisher now, so the
    // room's listeners are subscribed before the first word. This never
    // fails the join: `say` is where a publisher that will not come up
    // is reported.
    {
        std::string ttsUrl;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ttsUrl = GetString(m_config, "tts_url");
        }
        if (!ttsUrl.empty()) {
            std::string why;
            if (!EnsurePublisher(&why))
                ALOG_WARNING("calls", "Publisher not started at join: " << why);
        }
    }
    return true;
}

bool CallAdapter::LeaveCall(std::string* error) {
    std::shared_ptr<SignalingClient> client;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client) {
            if (error) *error = "not in a call";
            return false;
        }
        client = std::move(m_client);
        m_activeRoom.clear();
        m_pubCv.notify_all(); // a `say` waiting on the publisher stops here
    }
    TearDownMedia(); // flush pipelines first — trailing speech emits
    client->SetInCall(0);
    client->Close(); // graceful bye, joins worker
    ALOG_INFO("calls", "Call left");
    return true;
}

Json::Value CallAdapter::CallStatus() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    Json::Value out(Json::objectValue);
    out["in_call"] = m_client != nullptr;
    out["room"] = m_activeRoom;
    if (m_client) {
        out["state"] = SignalingClient::StateName(m_client->state());
        out["session_id"] = m_client->session_id();
        Json::Value ps(Json::arrayValue);
        for (const auto& p : m_client->participants()) {
            Json::Value pj(Json::objectValue);
            pj["session_id"] = p.session_id;
            pj["user_id"] = p.user_id;
            pj["in_call"] = static_cast<Json::Int64>(p.in_call);
            ps.append(pj);
        }
        out["participants"] = ps;
        // #338: where the seat's own audio stands, in the stage names
        // `say` reports.
        if (m_media) {
            out["publisher"] = PublisherStageName(m_media->stage);
            if (m_media->stage == PublisherStage::Failed &&
                !m_media->stageFailure.empty())
                out["publisher_error"] = m_media->stageFailure;
        }
    }
    // #336: whether `say` would be accepted now, and whether a phrase is
    // in flight. Decided on the state the refusal is decided on: until
    // Dec 17 this was the configuration alone, and a live call reported
    // true while say after say was refused.
    bool inCall = false;
    bool ttsConfigured = false;
    SayStateLocked(&inCall, &ttsConfigured);
    const bool speaking = m_saying.load();
    out["speaking"] = speaking;
    out["can_say"] = !speaking && inCall && ttsConfigured;
    return out;
}

bool CallAdapter::TryAutoJoin(const std::string& roomToken,
                              const std::string& fromUser) {
    const std::string policy = [&] {
        std::lock_guard<std::mutex> lock(m_mutex);
        // #369: a channel that sets no join policy exposes nothing until
        // someone sets one. "manual" fails closed to the tool verb.
        return GetString(m_config, "join_policy", "manual");
    }();
    bool fromOwner = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Json::Value owners = m_config.get("owner_users", Json::Value());
        if (owners.isArray()) {
            for (const auto& o : owners) {
                if (o.asString() == fromUser) { fromOwner = true; break; }
            }
        }
    }
    if (EvaluateJoinPolicy(policy, fromOwner) != JoinDecision::AutoAccept) {
        // The owner's ring lands here too when the policy is manual, which
        // is the default — so the line says who rang.
        ALOG_INFO("calls", "Ring from "
                  << (fromOwner ? "the owner" : "a non-owner") << " ("
                  << fromUser << ") — policy " << policy
                  << " requires call.join");
        return false;
    }
    std::string err;
    return JoinCall(roomToken, &err);
}

// ============================================================================
// #337 media wiring — signaling-frame router and media handling
// ============================================================================

void CallAdapter::HandleSignalFrame(const Json::Value& frame) {
    const std::string type = frame.get("type", "").asString();
    if (type == "event") {
        // Participants changed under us (publisher joined/toggled after
        // our join snapshot): re-request offers from in-call seats.
        RequestOffersFromInCall();
        // #338: and a publisher that is up tells whoever is new.
        NotifyListeners();
        return;
    }
    if (type == "error") {
        // The hub's refusal of a request, named by its id.
        HandleHubError(frame);
        return;
    }
    if (type != "message") return; // offers/candidates arrive as messages
    const Json::Value& msg = frame["message"];
    const Json::Value& sidNode = msg["sender"]["sessionid"];
    const std::string senderSid = sidNode.isString() ? sidNode.asString() : "";
    const Json::Value& data = msg["data"];
    const std::string dtype = data.get("type", "").asString();
    // #338: the hub speaks for the seat's own publisher under the seat's
    // own session id, so a frame "from self" is ours to answer — not a
    // room publisher's stream to subscribe to.
    bool fromSelf = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        fromSelf = m_client && !senderSid.empty() &&
                   senderSid == m_client->session_id();
    }
    switch (RouteFrame(fromSelf, dtype)) {
        case FrameRoute::SubscribeOffer:
            HandleOffer(senderSid, data);
            break;
        case FrameRoute::SubscribeCandidate:
            HandleCandidate(senderSid, data);
            break;
        case FrameRoute::PublisherAnswer:
            HandlePublisherAnswer(data);
            break;
        case FrameRoute::PublisherReOffer:
            HandlePublisherReOffer(data);
            break;
        case FrameRoute::PublisherCandidate:
            HandlePublisherCandidate(data);
            break;
        case FrameRoute::Ignore:
            break;
    }
}

void CallAdapter::HandleOffer(const std::string& senderSid,
                               const Json::Value& data) {
    const Json::Value& sdpNode = data["payload"]["sdp"];
    const std::string sdp = sdpNode.isString() ? sdpNode.asString() : "";
    if (sdp.empty() || senderSid.empty()) {
        ALOG_WARNING("calls", "Offer without sdp/sender dropped (sender="
                    << senderSid.substr(0, 8) << ")");
        return;
    }

    // Offer for a subscription we already hold? (run-18 lesson, Nov 24
    // 2026: the old guard keyed on "a track exists", but onTrack fires
    // at SDP-apply time — before ICE — so a negotiation that never
    // connected looked "up", the MCU's retry offer was discarded as a
    // "duplicate", and the seat stayed wedged on a peer connection that
    // could not even fail: with no remote candidates its ICE agent
    // never started a check.)
    //   identical SDP -> replay of what is already applied: ignore
    //   any other SDP  -> replace: the MCU re-offers only when the old
    //                     negotiation is dead or was superseded
    std::shared_ptr<rtc::PeerConnection> stalePc;
    std::string staleState;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_media) {
            auto it = m_media->pubs.find(senderSid);
            if (it != m_media->pubs.end() && it->second.pc) {
                if (it->second.lastOfferSdp == sdp) {
                    ALOG_INFO("calls", "Duplicate offer (identical SDP) from "
                              << senderSid.substr(0, 8) << " ignored");
                    return;
                }
                staleState = PcStateName(it->second.pc->state());
                stalePc = std::move(it->second.pc);
                it->second.pc.reset();
                it->second.track.reset();
                it->second.tracks.clear();
            }
        }
    }
    if (stalePc) {
        ALOG_WARNING("calls", "Replacing subscription to "
                    << senderSid.substr(0, 8) << " (old state "
                    << staleState << ")");
        try { stalePc->close(); } catch (...) {}
    }

    std::string mySid;
    std::string roomType = data.get("roomType", "video").asString();
    std::string recvSid = data.get("sid", "").asString();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        mySid = m_client ? m_client->session_id() : "";
        // JoinCall creates the call's media state before the client
        // starts, so an offer finds it here with the relay pair and the
        // STT endpoint from the start. A state that is missing (a frame
        // still delivered while the seat is leaving) is still created:
        // the pipeline built below captures the STT endpoint once, for
        // the call, and an empty capture would silence every utterance
        // from this publisher.
        if (!m_media) m_media = std::make_shared<MediaState>();
        m_media->stt_url = GetString(m_config, "stt_url");
    }

    rtc::Configuration rtcCfg;
    std::string relaySource; // said in the subscription line below
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        rtcCfg = CallRtcConfig(
            m_config,
            m_media ? m_media->relay : calls::RelayCredentials{},
            "subscription to " + senderSid.substr(0, 8), &relaySource);
    }
    if (!relaySource.empty()) {
        ALOG_INFO("calls", "Subscription to " << senderSid.substr(0, 8)
                  << ": relay over UDP and TCP, credentials " << relaySource);
    }

    auto pc = std::make_shared<rtc::PeerConnection>(rtcCfg);
    const std::string publisherUserId = [&] {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& p : m_client ? m_client->participants()
                                     : std::vector<calls::SignalingClient::Participant>{}) {
            if (p.session_id == senderSid) return p.user_id;
        }
        return std::string();
    }();

    MediaState::Publisher* pubPtr = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pubPtr = &m_media->pubs[senderSid]; // map::operator[] creates the entry
        m_media->asked.erase(senderSid); // the asked-for offer has arrived
    }
    MediaState::Publisher& pub = *pubPtr;
    pub.pc = pc;
    pub.lastOfferSdp = sdp;
    pub.offerAt = std::chrono::steady_clock::now();
    pub.userId = publisherUserId.empty() ? senderSid : publisherUserId;

    // The decoder is created stereo (Talk publishes Opus 48k stereo).
    // It and the pipeline outlive a replaced peer connection: a re-offer
    // must not drop an utterance in flight, and building a fresh decoder
    // here would leak the old one.
    if (!pub.decoder) {
        int opusErr = 0;
        pub.decoder = opus_decoder_create(48000, 2, &opusErr);
        if (!pub.decoder) {
            ALOG_WARNING("calls", "Opus decoder create failed (err="
                        << opusErr << ")");
        }
    }
    if (!pub.pipeline) {
        calls::AudioInConfig pipeCfg; // decision-3 defaults
        std::string speaker = pub.userId;
        // The STT endpoint and the room are fixed for the call's lifetime,
        // and the pipeline's callbacks carry them from here. A flush that
        // looked them up on the adapter found neither: TearDownMedia
        // detaches the media state before it flushes, and LeaveCall clears
        // the room before it calls TearDownMedia — so trailing speech was
        // dropped twice over (no STT endpoint, then no room to dispatch to).
        std::string sttUrl;
        std::string room;
        bool canSpeak = false;
        std::string platformId;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sttUrl = m_media->stt_url;
            room = m_activeRoom;
            // #338: how an answer reaches the room, captured with them.
            canSpeak = !GetString(m_config, "tts_url").empty();
            platformId = m_channelName;
        }
        const std::string replyInstructions =
            VoiceReplyInstruction(canSpeak, platformId);
        CallAdapter* self = this;
        pub.pipeline = std::make_unique<calls::AudioInPipeline>(
            pipeCfg, speaker,
            [](const int16_t* frame, int samples) -> bool {
                static thread_local Fvad* v = nullptr;
                if (!v) {
                    v = fvad_new();
                    fvad_set_sample_rate(v, 16000);
                    fvad_set_mode(v, 2); // leg-3: use 2
                }
                const bool voiced = fvad_process(v, frame, samples) == 1;
                if (voiced) ++g_audioIn.vadVoiced;
                const uint64_t frames = ++g_audioIn.vadFrames;
                if (frames % 500 == 0) { // one line per 5 s of timeline
                    ALOG_INFO("calls", "audio-in: " << frames / 100
                              << " s through the VAD, voiced "
                              << g_audioIn.vadVoiced.load() * 100 / frames
                              << "%");
                }
                return voiced;
            },
            [self, sttUrl](const std::vector<int16_t>& pcm) -> std::string {
                return self->TranscribePcm16k(pcm, sttUrl);
            },
            [self, room, replyInstructions](const calls::Utterance& u) {
                self->OnUtterance(u, room, replyInstructions);
            });
    }

    const std::weak_ptr<rtc::PeerConnection> selfRef = pc;
    // A callback acts only while its peer connection is still the live
    // subscription for this sender; events from a replaced connection
    // (a late candidate, its own teardown, a stale track) stop here.
    auto isLive = [this, senderSid, selfRef]() {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media) return false;
        auto it = m_media->pubs.find(senderSid);
        return it != m_media->pubs.end() && it->second.pc &&
               it->second.pc == selfRef.lock();
    };

    // One trickle message in the shape the hub accepts (SignalingWire.h:
    // a bare candidate string is rejected before it reaches the MCU —
    // the runs-11-18 failure).
    auto sendTrickle = [this, senderSid, recvSid, roomType](
                           const Json::Value& envelope) -> bool {
        Json::Value payload;
        payload["type"] = "candidate";
        payload["sid"] = recvSid;
        payload["roomType"] = roomType;
        payload["payload"]["type"] = "candidate";
        payload["payload"]["candidate"] = envelope;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_client ? m_client->SendToSession(senderSid, payload) : false;
    };

    // Sees every incoming media packet before the library routes it to a
    // track (or silently drops it): see MediaCensus.
    auto census = std::make_shared<MediaCensus>();
    census->onAudioRtp = [this, senderSid](const uint8_t* payload, size_t len) {
        FeedOpusFrame(senderSid, payload, len);
    };
    pc->setMediaHandler(census);
    pc->onTrack([this, senderSid, isLive](std::shared_ptr<rtc::Track> track) {
        if (!isLive()) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media) return;
        auto it = m_media->pubs.find(senderSid);
        if (it == m_media->pubs.end() || !track) return;
        it->second.tracks[track->mid()] = track; // keep every m-line alive
        const std::string kind = track->description().type();
        ALOG_INFO("calls", "Media track up from " << senderSid.substr(0, 8)
                  << " mid=" << track->mid() << " kind=" << kind);
        // Only the audio m-line carries speech. The audio depacketizer
        // does no more than strip the RTP header, so wiring it to the
        // video m-line handed video bytes to the speaker's Opus decoder;
        // some parse as valid frames and decode to noise spliced into the
        // speech timeline (run 19: media connected, 0 utterances). Video
        // is held in `tracks` and decoded nowhere. It is still read and
        // discarded: an unread track fills its 1024-message receive queue
        // and the library logs a drop warning every second (run 20).
        if (kind != "audio") {
            track->onMessage([](rtc::binary) {}, nullptr);
            return;
        }
        it->second.track = track; // legacy slot (audio ref survives in tracks)
        // Run 21: keep the depacketizer (the queue must still be drained)
        // but feed nothing from here — the SSRC-unregistered speech RTP
        // never reaches this track, and what it did deliver was the
        // browser's 1/s RTCP sender reports decoded as Opus. Speech feeds
        // from MediaCensus::onAudioRtp; this path only counts what the
        // library routes to the track (log-only, drained).
        track->setMediaHandler(std::make_shared<rtc::OpusRtpDepacketizer>());
        track->onMessage(
            [senderSid](rtc::binary b) {
                (void)b;
                const uint64_t n = ++g_audioIn.trackPackets;
                if (n <= 3 || n % 250 == 0) {
                    ALOG_INFO("calls", "audio-in: track path log-only, "
                              << n << " packets from "
                              << senderSid.substr(0, 8));
                }
            },
            nullptr);
    });

    pc->onLocalCandidate([this, senderSid, sdp, isLive, sendTrickle](
                             rtc::Candidate cand) {
        if (!isLive()) return;
        const std::string text = cand.candidate();
        if (text.empty()) return;
        // The answer mirrors the offer's mids in order, so the offer
        // locates the m-line this candidate belongs to.
        const int idx = calls::MidToMlineIndex(sdp, cand.mid());
        ALOG_INFO("calls", "Trickle -> " << senderSid.substr(0, 8)
                  << " mid=" << cand.mid() << " idx=" << idx << ' ' << text);
        if (!sendTrickle(calls::CandidateEnvelope(text, cand.mid(), idx))) {
            ALOG_WARNING("calls", "Trickle to " << senderSid.substr(0, 8)
                        << " not queued (signaling not joined)");
        }
    });

    // The end of candidates goes out in the hub's own message, never as
    // a candidate with an empty string: Janus refuses a candidate that
    // names no section (SignalingWire.h).
    pc->onGatheringStateChange([this, senderSid, recvSid, isLive](
                                   rtc::PeerConnection::GatheringState g) {
        if (g != rtc::PeerConnection::GatheringState::Complete) return;
        if (!isLive()) return;
        bool sent = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            sent = m_client &&
                   m_client->SendToSession(
                       senderSid,
                       SignalingClient::BuildEndOfCandidatesData(recvSid));
        }
        ALOG_INFO("calls", "Gathering complete for "
                  << senderSid.substr(0, 8) << " — end-of-candidates "
                  << (sent ? "sent" : "not sent: signaling is not joined"));
    });

    pc->onIceStateChange([this, senderSid, isLive](
                             rtc::PeerConnection::IceState s) {
        if (!isLive()) return;
        ALOG_INFO("calls", "ICE state for " << senderSid.substr(0, 8)
                  << ": " << IceStateName(s));
    });

    pc->onStateChange([this, senderSid, isLive](rtc::PeerConnection::State s) {
        if (!isLive()) return; // a replaced connection's own end is expected
        ALOG_INFO("calls", "Peer connection to " << senderSid.substr(0, 8)
                  << " state " << PcStateName(s));
        // A dead pc must not wedge the seat: the subscription guard
        // keys on the pub entry, so drop it on failure — event-driven
        // re-requests can then rebuild from a fresh offer (run-9
        // witness: 23:46:17 re-request blocked by the stale entry).
        if (s != rtc::PeerConnection::State::Failed) return;
        std::shared_ptr<rtc::PeerConnection> dead;
        std::unique_ptr<calls::AudioInPipeline> pipeline;
        OpusDecoder* decoder = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_media) return;
            auto it = m_media->pubs.find(senderSid);
            if (it == m_media->pubs.end()) return;
            pipeline = std::move(it->second.pipeline);
            decoder = it->second.decoder;
            it->second.decoder = nullptr;
            dead = std::move(it->second.pc);
            m_media->pubs.erase(it);
        }
        // Outside the mutex: Flush() runs the utterance callback, which
        // does network I/O (STT) and dispatches - never under m_mutex. It
        // does not re-enter this adapter: the pipeline carries the call's
        // STT endpoint and room itself.
        if (pipeline) pipeline->Flush();
        if (decoder) opus_decoder_destroy(decoder);
    });

    pc->onLocalDescription(
        [this, senderSid, mySid, roomType, recvSid, isLive](rtc::Description desc) {
            if (!isLive()) return;
            if (desc.type() != rtc::Description::Type::Answer) {
                // Anything but the answer here is an internal re-offer;
                // the MCU silently rejects offers from a subscriber and
                // re-offers forever (runs 14-17).
                ALOG_WARNING("calls", "Local description of unexpected type "
                            << static_cast<int>(desc.type()) << " for "
                            << senderSid.substr(0, 8) << " not sent");
                return;
            }
            Json::Value payload;
            payload["type"] = "answer";
            payload["to"] = senderSid;
            payload["from"] = mySid;
            payload["sid"] = recvSid;
            payload["roomType"] = roomType;
            payload["payload"]["type"] = "answer";
            payload["payload"]["nick"] =
                GetString(m_config, "username", "animus");
            const std::string answerSdp(desc);
            payload["payload"]["sdp"] = answerSdp;
            std::lock_guard<std::mutex> lock(m_mutex);
            const bool queued =
                m_client ? m_client->SendToSession(senderSid, payload) : false;
            ALOG_INFO("calls", "Answer " << (queued ? "sent" : "NOT queued")
                      << " to " << senderSid.substr(0, 8) << " ("
                      << answerSdp.size()
                      << " bytes; candidates follow on the trickle path)");
    });

    try {
        // setRemoteDescription(offer) generates and applies the answer
        // itself and fires onLocalDescription with it (libdatachannel
        // v0.24.6 auto-negotiation). The explicit setLocalDescription()
        // that used to follow produced a SECOND local description — an
        // offer, parked on the connection and never sent (run-18
        // finding, Nov 24 2026).
        pc->setRemoteDescription(rtc::Description(sdp, "offer"));
    } catch (const std::exception& e) {
        ALOG_WARNING("calls", "Offer handling failed: " << e.what());
    }
}

void CallAdapter::HandleCandidate(const std::string& senderSid,
                                   const Json::Value& data) {
    calls::RemoteCandidate rc;
    if (!calls::ParseRemoteCandidate(data, &rc)) {
        // Every drop is logged: the runs-11-18 handler returned here
        // silently for every candidate the MCU sent.
        ALOG_WARNING("calls", "Candidate from " << senderSid.substr(0, 8)
                    << " dropped: no usable payload.candidate (json type "
                    << JsonTypeName(data["payload"]["candidate"].type())
                    << ")");
        return;
    }
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media) return;
        auto it = m_media->pubs.find(senderSid);
        if (it == m_media->pubs.end() || !it->second.pc) {
            ALOG_WARNING("calls", "Candidate from "
                        << senderSid.substr(0, 8)
                        << " dropped: no subscription (end-of-candidates="
                        << rc.endOfCandidates << ")");
            return;
        }
        pc = it->second.pc;
    }
    if (rc.endOfCandidates) {
        ALOG_INFO("calls", "Trickle <- " << senderSid.substr(0, 8)
                  << " end-of-candidates");
        return;
    }
    try {
        pc->addRemoteCandidate(rtc::Candidate(rc.candidate, rc.mid));
        ALOG_INFO("calls", "Trickle <- " << senderSid.substr(0, 8)
                  << " mid=" << rc.mid << ' ' << rc.candidate);
    } catch (const std::exception& e) {
        ALOG_WARNING("calls", "Candidate add failed (" << rc.candidate
                    << "): " << e.what());
    }
}

void CallAdapter::RequestOffersFromInCall() {
    std::vector<std::string> publishers;
    std::string mySid;
    int held = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client) return;
        mySid = m_client->session_id();
        const auto now = std::chrono::steady_clock::now();
        for (const auto& p : m_client->participants()) {
            if (p.session_id == mySid || p.in_call == 0) continue;
            // Ask only for subscriptions we do not already hold. Each
            // request makes the MCU build a fresh subscriber handle and
            // offer, so re-asking for a live one tears working media
            // down (every participants-changed event used to re-ask for
            // all of them). A subscription that never left "New" is not
            // one we hold: re-ask after a grace period.
            if (m_media) {
                auto it = m_media->pubs.find(p.session_id);
                if (it != m_media->pubs.end() && it->second.pc) {
                    const auto st = it->second.pc->state();
                    const bool live =
                        st != rtc::PeerConnection::State::Failed &&
                        st != rtc::PeerConnection::State::Closed;
                    const bool stalled =
                        st == rtc::PeerConnection::State::New &&
                        now - it->second.offerAt > std::chrono::seconds(15);
                    if (live && !stalled) {
                        ++held;
                        continue;
                    }
                }
                // An offer asked for and not arrived yet is on its way.
                // Asking again makes the publisher build a second offer
                // that replaces the first subscription mid-setup. A
                // request nothing answered for the grace period counts as
                // lost, like a subscription that never left "New".
                const auto asked = m_media->asked.find(p.session_id);
                if (asked != m_media->asked.end() &&
                    now - asked->second <= std::chrono::seconds(15)) {
                    ++held;
                    continue;
                }
            }
            publishers.push_back(p.session_id);
        }
    }
    if (publishers.empty()) {
        if (held > 0) {
            ALOG_INFO("calls", "Offers already held for " << held
                      << " participant(s) — none requested");
        }
        return;
    }
    for (const auto& sid : publishers) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client) continue;
        if (m_media) {
            // Read again under the lock that sends: a pass that was
            // still building its list when another pass asked must not
            // ask a second time.
            const auto asked = m_media->asked.find(sid);
            if (asked != m_media->asked.end() &&
                std::chrono::steady_clock::now() - asked->second <=
                    std::chrono::seconds(15)) {
                continue;
            }
        }
        ALOG_INFO("calls", "Requesting offer from " << sid.substr(0, 8));
        // Remembered only once the request is on its way: a send that
        // failed leaves the next pass free to ask again.
        if (m_client->RequestOffer(sid) && m_media) {
            m_media->asked[sid] = std::chrono::steady_clock::now();
        }
    }
}

void CallAdapter::FeedOpusFrame(const std::string& senderSid,
                                const uint8_t* data, size_t len) {
    MediaState::Publisher* pub = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media) return;
        auto it = m_media->pubs.find(senderSid);
        if (it == m_media->pubs.end() || !it->second.pipeline ||
            !it->second.decoder) {
            return;
        }
        pub = &it->second;
    }
    // Decode stereo 48k (leg-2: 3,840 B/20ms = 2ch x 960) → pipeline
    // intake deinterleaves + decimates to 16k mono + VAD-segments.
    // frame_size is samples PER CHANNEL of capacity: the buffer holds
    // 2x960 interleaved samples, so the honest capacity is 960. Passing
    // 2x960 let a >20 ms frame write up to twice the buffer — the
    // leading suspect for the teardown heap-corruption family (run 19
    // decoded video bytes here; a 40/60 ms TOC overflows). Larger frames
    // now return BUFFER_TOO_SMALL and land in the rejected counter.
    std::vector<opus_int16> pcm(2 * 960);
    const uint64_t packet = ++g_audioIn.packets;
    const int n = opus_decode(pub->decoder, data,
                              static_cast<opus_int32>(len), pcm.data(),
                              960, 0);
    if (n <= 0) { // DTX/comfort-noise frames decode to nothing
        const uint64_t rejected = ++g_audioIn.rejected;
        if (rejected <= 3) { // a rejected frame is not speech: log the shape
            ALOG_INFO("calls", "audio-in: frame rejected by the Opus "
                      "decoder, code=" << n << " bytes=" << len);
        }
        return;
    }
    ++g_audioIn.decoded;
    if (packet <= 3) { // the shape of what the audio track really delivers
        ALOG_INFO("calls", "audio-in: packet " << packet << " bytes=" << len
                  << " toc=" << static_cast<int>(data[0])
                  << " decoded_samples=" << n);
    }
    // opus_decode returns samples PER CHANNEL (the interleaved buffer
    // holds 2n) and the intake takes samples per channel — the replay
    // tool passes 960 for 20 ms. n/2 fed it half of every packet.
    pub->pipeline->FeedStereo48k(pcm.data(),
                                 static_cast<size_t>(n));
    if (packet % 250 == 0) { // one line per 5 s of audio
        ALOG_INFO("calls", "audio-in: " << packet
                  << " frames to the decoder, decoded="
                  << g_audioIn.decoded.load() << " rejected="
                  << g_audioIn.rejected.load());
    }
}

void CallAdapter::OnUtterance(const calls::Utterance& u,
                              const std::string& room,
                              const std::string& replyInstructions) {
    // Decision 5: every utterance lands as its own thread message —
    // a call segment and a chat message are indistinguishable to the
    // session (one wake path). The room is the call's own, captured when
    // the pipeline was built: trailing speech flushed at leave still lands
    // in the room it was spoken in.
    if (room.empty()) return;
    // #338: every utterance carries how an answer reaches the room. A
    // text reply is heard by no one in a call — the answer is a `say`.
    const std::string prompt =
        "[Call speech from " + u.speaker +
        (u.split_bound ? "] (continuation)\n" : "]\n") + u.text +
        (replyInstructions.empty() ? "" : "\n\n" + replyInstructions);
    Json::Value meta;
    Json::Value origin;
    origin["user"] = u.speaker;
    origin["modality"] = "voice";
    meta["origin"] = origin;
    meta["room_token"] = room;
    meta["call"] = true;
    meta["utterance_start_s"] = u.start_s;
    meta["utterance_end_s"] = u.end_s;
    meta["delivery"] = "auto"; // voice events carry no tool-reply surface
    ChannelDispatch::Dispatch(m_ctx, &m_dispatchRt, "peer:" + room,
                               prompt, "default", JsonCompact(meta));
}

std::string CallAdapter::TranscribePcm16k(const std::vector<int16_t>& pcm,
                                          const std::string& sttUrl) {
    // The endpoint is the one the pipeline captured at build time, not a
    // lookup on the media state: the leave-time flush runs after
    // TearDownMedia has detached it.
    if (sttUrl.empty()) return ""; // no STT configured: audio drops here

    // WAV-wrap the 16k mono PCM (whisper's multipart contract — the
    // server converts via ffmpeg; the vault/attachment path is not
    // involved in the media lane).
    std::string wav;
    wav.reserve(44 + pcm.size() * 2);
    const uint32_t dataLen = static_cast<uint32_t>(pcm.size() * 2);
    const auto le32 = [](uint32_t v) {
        return std::string(reinterpret_cast<const char*>(&v), 4);
    };
    const auto le16 = [](uint16_t v) {
        return std::string(reinterpret_cast<const char*>(&v), 2);
    };
    wav += "RIFF" + le32(36 + dataLen) + "WAVE";
    wav += "fmt " + le32(16) + le16(1) + le16(1) + le32(16000) +
           le32(32000) + le16(2) + le16(16);
    wav += "data" + le32(dataLen);
    wav.append(reinterpret_cast<const char*>(pcm.data()), dataLen);

    const std::string boundary = "----animus-kernel-7b3d324";
    std::string body;
    body.reserve(wav.size() + 256);
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; "
            "filename=\"utterance.wav\"\r\n";
    body += "Content-Type: audio/wav\r\n\r\n";
    body += wav;
    body += "\r\n--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; "
            "name=\"response_format\"\r\n\r\njson\r\n";
    body += "--" + boundary + "--\r\n";

    HttpClient::Request req;
    req.method = "POST";
    req.url = sttUrl + "/inference";
    req.headers["Content-Type"] =
        "multipart/form-data; boundary=" + boundary;
    req.body = std::move(body);
    const auto resp = m_ctx.httpClient.Execute(req);
    if (resp.status_code != 200) {
        // Status 0 is a transport verdict, not a server answer, and the
        // named cause rides resp.error — the SSRF guard that silenced
        // every transcription in run 22 reads "URL blocked by security
        // policy" here. Logging the status alone says only "HTTP 0".
        const std::string why =
            resp.error.empty() ? std::string() : " - " + resp.error;
        ALOG_WARNING("calls", "audio-in: STT refused a "
                    << (pcm.size() / 1600) / 10.0 << " s utterance (HTTP "
                    << resp.status_code << why << ")");
        return "";
    }
    const Json::Value j = ParseJson(resp.body);
    return j.get("text", "").asString();
}

void CallAdapter::TearDownMedia() {
    std::shared_ptr<MediaState> media;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        media = std::move(m_media);
        m_pubCv.notify_all(); // a `say` waiting on the publisher stops here
    }
    if (!media) return;
    // #338: the publisher goes with the call. Closed after the detach:
    // its callbacks find no media state and stop.
    if (media->out && media->out->pc) {
        try { media->out->pc->close(); } catch (...) {}
    }
    // Flush pipelines first — trailing speech emits before teardown. The
    // media state is detached BEFORE this flush on purpose: packet
    // callbacks that start after the detach bail (FeedOpusFrame). One
    // already past that check still holds its publisher and can feed a
    // frame into this flush (pre-existing). The flush must therefore not
    // read the adapter's call state; it runs on what its pipeline
    // captured (STT endpoint, room).
    for (auto& [sid, pub] : media->pubs) {
        if (pub.pipeline) pub.pipeline->Flush();
        if (pub.pc) {
            try { pub.pc->close(); } catch (...) {}
        }
        if (pub.decoder) opus_decoder_destroy(pub.decoder);
    }
}

// ============================================================================
// #338 — the publish leg and `say`
//
// The seat's own audio reaches a room through a publisher: a second peer
// connection whose one send-only audio track carries TTS speech to the
// media server. Every other seat subscribes to it like to any publisher.
// The hub builds that publisher when it handles an `offer` addressed to
// the seat's own session, and then speaks for it under the seat's own
// session id — its answer, re-offers and candidates all arrive "from
// self".
// ============================================================================

const char* CallAdapter::PublisherStageName(PublisherStage s) {
    switch (s) {
        case PublisherStage::None: return "none";
        case PublisherStage::Offering: return "offering";
        case PublisherStage::Answered: return "answered";
        case PublisherStage::Ready: return "ready";
        case PublisherStage::Failed: return "failed";
    }
    return "?";
}

bool CallAdapter::CandidateMayGo(PublisherStage stage) {
    return stage == PublisherStage::Answered ||
           stage == PublisherStage::Ready;
}

CallAdapter::FrameRoute CallAdapter::RouteFrame(bool fromSelf,
                                                const std::string& dataType) {
    if (dataType == "offer") {
        return fromSelf ? FrameRoute::PublisherReOffer
                        : FrameRoute::SubscribeOffer;
    }
    if (dataType == "candidate") {
        return fromSelf ? FrameRoute::PublisherCandidate
                        : FrameRoute::SubscribeCandidate;
    }
    if (fromSelf && dataType == "answer") return FrameRoute::PublisherAnswer;
    return FrameRoute::Ignore;
}

std::string CallAdapter::SayPreflight(const std::string& text, bool inCall,
                                      bool ttsConfigured) {
    if (!inCall) return "not in a call (call.join first)";
    if (!ttsConfigured) {
        return "this calls channel has no tts_url, so the seat cannot speak";
    }
    bool blank = true;
    for (const char c : text) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            blank = false;
            break;
        }
    }
    if (blank) return "say needs text";
    const size_t chars = Utf8Length(text);
    if (chars > kSayCapChars) {
        return "the phrase is " + std::to_string(chars) +
               " characters and the cap is " +
               std::to_string(kSayCapChars) +
               " (compose in shorter phrases; never slice one)";
    }
    return "";
}

std::string CallAdapter::VoiceReplyInstruction(bool canSpeak,
                                               const std::string& platformId) {
    if (canSpeak) {
        return "Reply by speaking: call the channels tool with action "
               "\"say\", platform_id \"" +
               platformId + "\" and the text of one phrase (at most " +
               std::to_string(kSayCapChars) +
               " characters). Plain text is heard by no one in a call.";
    }
    return "This seat cannot speak in the call (channel \"" + platformId +
           "\" has no tts_url) and plain text is heard by no one: a reply "
           "written here reaches nobody.";
}

bool CallAdapter::CallLive() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_client && m_media;
}

void CallAdapter::SetPublisherStage(PublisherStage stage,
                                    const std::string& failure) {
    PublisherStage was = PublisherStage::None;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media) return; // the call ended; nobody waits on this build
        was = m_media->stage;
        if (was == stage && m_media->stageFailure == failure) return;
        m_media->stage = stage;
        m_media->stageFailure = failure;
    }
    m_pubCv.notify_all(); // a `say` waiting on Ready or Failed wakes here
    ALOG_INFO("calls", "Publisher " << PublisherStageName(was) << " -> "
              << PublisherStageName(stage)
              << (failure.empty() ? std::string() : ": " + failure));
}

namespace {

// Records what a signaling request was for, so the hub's refusal of it can
// be read (HandleHubError reads the map under the adapter's mutex, which
// the caller holds). A request the hub never refuses leaves its tag
// behind. Clearing at this size loses routing for the few in flight, and
// an unrouted refusal is still logged.
void TagRequestIn(std::map<std::string, std::string>& tags,
                 const std::string& id, const std::string& what) {
    if (id.empty()) return;
    if (tags.size() >= 256) tags.clear();
    tags[id] = what;
}

} // namespace

bool CallAdapter::SendToPublisher(const Json::Value& data,
                                  const std::string& what) {
    std::string id;
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_client) {
            queued = m_client->SendToSession(m_client->session_id(), data, &id);
            // Tagged under the same lock the hub's refusal is read with,
            // before that lock is let go: a refusal can never be read
            // ahead of the tag it belongs to.
            if (queued) TagRequestIn(m_requestTags, id, what);
        }
    }
    if (!queued) {
        ALOG_WARNING("calls", "Publisher " << what
                                     << " not sent: signaling is not joined");
    }
    return queued;
}

void CallAdapter::SendPublisherCandidate(const Json::Value& data,
                                         const std::string& what) {
    size_t heldNow = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media || !m_media->out) return;
        if (!CandidateMayGo(m_media->stage)) {
            m_media->out->held.emplace_back(data, what);
            heldNow = m_media->out->held.size();
        }
    }
    if (heldNow == 0) {
        SendToPublisher(data, what);
        return;
    }
    ALOG_INFO("calls", "Publisher " << what
              << " held until the hub has answered the offer (" << heldNow
              << " held)");
}

void CallAdapter::HandleHubError(const Json::Value& frame) {
    const std::string code = frame["error"]["code"].asString();
    const std::string message = frame["error"]["message"].asString();
    const std::string id = frame.get("id", "").asString();
    std::string what;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_requestTags.find(id);
        if (it != m_requestTags.end()) {
            what = it->second;
            m_requestTags.erase(it);
        }
    }
    if (what.empty()) {
        // Not the publish leg's: a refused requestoffer, a room error, a
        // candidate for a publisher that left. Said, then dropped.
        ALOG_INFO("calls", "Signaling error not tied to the publish leg: "
                  << code << " - " << message);
        return;
    }
    ALOG_WARNING("calls", "The hub refused the publisher's " << what << ": "
                << code << " - " << message);
    if (what == "offer") {
        SetPublisherStage(PublisherStage::Failed,
                          "the hub refused the seat's offer (" + code + ": " +
                              message + ")");
    } else if (what == "answer") {
        SetPublisherStage(PublisherStage::Failed,
                          "the hub refused the seat's answer to the media "
                          "server's re-offer (" + code + ")");
    } else if (what != "sendoffer" && code != "processing_failed") {
        // A candidate the hub would not take at all: its publisher is
        // gone, or the seat may no longer publish. (processing_failed on
        // one candidate is the media server's to log.)
        SetPublisherStage(PublisherStage::Failed,
                          "the hub refused the publisher's candidates (" +
                              code + ")");
    }
}

void CallAdapter::NotifyListeners() {
    std::vector<std::string> toTell;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client || !m_media ||
            m_media->stage != PublisherStage::Ready) {
            return;
        }
        const std::string mySid = m_client->session_id();
        for (const auto& p : m_client->participants()) {
            if (p.in_call == 0 || p.session_id == mySid ||
                m_media->notified.count(p.session_id)) {
                continue;
            }
            toTell.push_back(p.session_id);
        }
    }
    for (const auto& listener : toTell) {
        std::string id;
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_client) return;
            queued = m_client->SendOffer(listener, &id);
            // Tagged under the same lock the hub's refusal is read with,
            // as the publish leg's own requests are.
            if (queued) TagRequestIn(m_requestTags, id, "sendoffer");
        }
        if (!queued) {
            ALOG_WARNING("calls", "sendoffer to a listener not sent (signaling "
                                     "is not joined)");
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_media) m_media->notified.insert(listener);
        }
        ALOG_INFO("calls", "sendoffer to " << listener.substr(0, 8)
                  << ": the seat's audio is being published");
    }
}

void CallAdapter::HandlePublisherAnswer(const Json::Value& data) {
    const Json::Value& sdpNode = data["payload"]["sdp"];
    const std::string sdp = sdpNode.isString() ? sdpNode.asString() : "";
    const std::string sid = data.get("sid", "").asString();
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media || !m_media->out || !m_media->out->pc) {
            ALOG_INFO("calls", "Publisher answer with no publisher build ignored "
                              "(late, or after a rebuild)");
            return;
        }
        if (!sid.empty() && sid != m_media->out->sid) {
            ALOG_WARNING("calls", "Publisher answer names another publisher — "
                                  "ignored");
            return;
        }
        if (CandidateMayGo(m_media->stage)) {
            // The run-18 lesson, on the publish side: the hub redelivers;
            // the first answer stands.
            ALOG_INFO("calls", "Duplicate publisher answer ignored (stage "
                              << PublisherStageName(m_media->stage) << ")");
            return;
        }
        pc = m_media->out->pc;
    }
    try {
        pc->setRemoteDescription(rtc::Description(sdp, "answer"));
    } catch (const std::exception& e) {
        SetPublisherStage(PublisherStage::Failed,
                          std::string("the media server's answer could not be "
                                      "applied (") +
                              e.what() + ")");
        return;
    }
    // What the answer kept of the offer is what the track can send. A
    // track that cannot send is the one way `say` could report a phrase
    // as spoken that never left the seat.
    std::string why;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_media && m_media->out && m_media->out->pc == pc &&
            m_media->out->track) {
            const rtc::Description::Media neg = m_media->out->track->description();
            const auto pts = neg.payloadTypes();
            if (!TrackCanSend(neg)) {
                why = std::string("the media server's answer does not accept "
                                  "audio from this seat (m-line ") +
                      (neg.isRemoved() ? "removed"
                                       : DirectionName(neg.direction())) +
                      ")";
            } else if (std::find(pts.begin(), pts.end(),
                                 static_cast<int>(kOpusPayloadType)) ==
                       pts.end()) {
                why = "the media server's answer dropped the Opus format the "
                      "seat offered (payload type 111)";
            }
        }
    }
    if (!why.empty()) {
        SetPublisherStage(PublisherStage::Failed, why);
        return;
    }
    SetPublisherStage(PublisherStage::Answered, "");
    // Candidates gathered while the hub held the offer go out now, in
    // the order gathered. The stage was set first, so nothing can land
    // in the holding area after this take.
    std::vector<std::pair<Json::Value, std::string>> toSend;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_media && m_media->out) toSend.swap(m_media->out->held);
    }
    if (!toSend.empty()) {
        ALOG_INFO("calls", "Releasing " << toSend.size()
                  << " publisher candidate(s) held for the hub's answer");
    }
    for (const auto& h : toSend) SendToPublisher(h.first, h.second);
}

void CallAdapter::HandlePublisherReOffer(const Json::Value& data) {
    const Json::Value& sdpNode = data["payload"]["sdp"];
    const std::string sdp = sdpNode.isString() ? sdpNode.asString() : "";
    if (sdp.empty()) {
        ALOG_WARNING("calls", "Publisher re-offer with no SDP ignored");
        return;
    }
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media || !m_media->out || !m_media->out->pc) {
            ALOG_INFO("calls", "Publisher re-offer with no publisher build "
                              "ignored");
            return;
        }
        if (m_media->out->reOfferSdp == sdp) {
            ALOG_INFO("calls", "Duplicate publisher re-offer ignored "
                              "(identical SDP)");
            return;
        }
        m_media->out->reOfferSdp = sdp;
        pc = m_media->out->pc;
    }
    try {
        // The answer is asked for here, not by the library: the publisher
        // negotiates only when the adapter says so (EnsurePublisher sets
        // disableAutoNegotiation). The type is read from the signaling
        // state, so this is an answer; it leaves through
        // onLocalDescription, which sends it.
        pc->setRemoteDescription(rtc::Description(sdp, "offer"));
        pc->setLocalDescription();
    } catch (const std::exception& e) {
        ALOG_WARNING("calls", "Publisher re-offer could not be applied or "
                                  "answered: "
                                  << e.what());
    }
    std::string why;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_media && m_media->out && m_media->out->pc == pc &&
            m_media->out->track &&
            !TrackCanSend(m_media->out->track->description())) {
            why = "the media server's re-offer took the audio track away";
        }
    }
    if (!why.empty()) SetPublisherStage(PublisherStage::Failed, why);
}

void CallAdapter::HandlePublisherCandidate(const Json::Value& data) {
    calls::RemoteCandidate rc;
    if (!calls::ParseRemoteCandidate(data, &rc)) {
        ALOG_WARNING("calls", "Publisher candidate that does not parse ignored");
        return;
    }
    if (rc.endOfCandidates) {
        ALOG_INFO("calls", "Publisher: the media server's candidates are "
                          "complete");
        return;
    }
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_media || !m_media->out || !m_media->out->pc) {
            ALOG_INFO("calls", "Publisher candidate with no publisher build "
                              "ignored");
            return;
        }
        const std::string sid = data.get("sid", "").asString();
        if (!sid.empty() && sid != m_media->out->sid) {
            ALOG_WARNING("calls", "Publisher candidate names another publisher "
                                  "— ignored");
            return;
        }
        if (!CandidateMayGo(m_media->stage)) {
            // Frames arrive in order on one socket, so the answer came
            // first and was not applied: nothing here can be used.
            ALOG_WARNING("calls", "Publisher candidate arrived before the "
                                  "answer was applied — dropped");
            return;
        }
        pc = m_media->out->pc;
    }
    try {
        pc->addRemoteCandidate(rtc::Candidate(rc.candidate, rc.mid));
        ALOG_INFO("calls", "Publisher trickle candidate from the media server, "
                          "mid=" << rc.mid);
    } catch (const std::exception& e) {
        ALOG_WARNING("calls", "Publisher candidate not applied (" << rc.candidate
                                  << "): " << e.what());
    }
}

bool CallAdapter::EnsurePublisher(std::string* error) {
    // One build at a time. The lock covers the decision and the start of
    // a build — never a wait.
    std::lock_guard<std::mutex> buildLock(m_publishMutex);
    std::shared_ptr<rtc::PeerConnection> old;
    rtc::Configuration rtcCfg;
    std::string relaySource;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client || !m_media) {
            if (error) *error = "not in a call";
            return false;
        }
        if (m_media->out && m_media->out->pc) {
            const rtc::PeerConnection::State st = m_media->out->pc->state();
            const bool alive = st != rtc::PeerConnection::State::Failed &&
                               st != rtc::PeerConnection::State::Closed;
            const auto age =
                std::chrono::steady_clock::now() - m_media->out->builtAt;
            // A build that never reached Ready is given up once `say` has
            // had a whole wait for it: the next `say` rebuilds.
            const bool stalled =
                m_media->stage != PublisherStage::Ready &&
                m_media->stage != PublisherStage::Failed &&
                age > std::chrono::seconds(kPublisherWaitS + 5);
            if (alive && m_media->stage != PublisherStage::Failed && !stalled) {
                return true; // up, or coming: the caller waits on it
            }
            old = m_media->out->pc;
        }
        rtcCfg = CallRtcConfig(m_config, m_media->relay,
                               "publisher connection", &relaySource);
    }
    // #338: this connection negotiates when the adapter says so, and only
    // then. With the library's auto-negotiation on, creating the data
    // channel below is itself what starts the offer — from inside that
    // call, before the callbacks exist and before this build is the
    // call's publisher: the offer would be lost, and the
    // setLocalDescription() at the end ignored, the connection already
    // being in state HaveLocalOffer. For the same reason the media
    // server's re-offers are answered explicitly (HandlePublisherReOffer).
    rtcCfg.disableAutoNegotiation = true;
    // The old build stops mattering before it is closed, so its callbacks
    // end on "not live" and can never mark the new one.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client || !m_media) {
            if (error) *error = "not in a call";
            return false;
        }
        m_media->out.reset();
        m_media->stage = PublisherStage::None;
        m_media->stageFailure.clear();
        // A late refusal of the old build's offer is not the new one's.
        m_requestTags.clear();
    }
    if (old) {
        try {
            old->close();
        } catch (...) {
        }
    }
    if (!relaySource.empty()) {
        ALOG_INFO("calls", "Publisher connection: relay over UDP and TCP, "
                           "credentials "
                           << relaySource);
    }

    // The track. A new libdatachannel track has no SSRC and no packetizer
    // of its own: both are set here, and without the packetizer the track
    // would put raw Opus bytes on the wire.
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<rtc::RtpPacketizationConfig> rtp;
    std::shared_ptr<rtc::MediaHandler> packetizer;
    std::shared_ptr<rtc::DataChannel> dataChannel;
    try {
        pc = std::make_shared<rtc::PeerConnection>(rtcCfg);
        const uint32_t ssrc = Random31();
        rtc::Description::Audio audio("audio",
                                      rtc::Description::Direction::SendOnly);
        audio.addOpusCodec(kOpusPayloadType);
        audio.addSSRC(ssrc, "animus");
        track = pc->addTrack(audio);
        // #338 (third real call, Dec 15 2026): a data channel on the
        // publisher, so the offer carries a data section. Talk's browser
        // client opens a data channel on every receiving connection it
        // builds from an offer, and for a publisher without one that is,
        // in the client's own comment, "an endless loop of
        // renegotiations": it asks the hub for an update, the media
        // server builds an offer with no data line, the browser answers
        // and asks again — the card that never leaves "Connection could
        // not be established". After the track, so the audio line comes
        // first. The media server answers the line and gives every
        // listener one of their own (Janus videoroom, publisher answer).
        dataChannel = pc->createDataChannel(kPublisherDataLabel);
        // The config picks the first sequence number and timestamp at
        // random (RFC 3550); the timestamp then advances 960 ticks a
        // frame.
        rtp = std::make_shared<rtc::RtpPacketizationConfig>(
            ssrc, "animus", kOpusPayloadType, kOpusClockRate);
        packetizer = std::make_shared<rtc::OpusRtpPacketizer>(rtp);
        packetizer->addToChain(std::make_shared<rtc::RtcpSrReporter>(rtp));
        track->setMediaHandler(packetizer);
    } catch (const std::exception& e) {
        const std::string why =
            std::string("the audio track could not be built (") + e.what() +
            ")";
        SetPublisherStage(PublisherStage::Failed, why);
        if (error) *error = "the audio track could not be published: " + why;
        return false;
    }

    // The publisher's id is ours to choose; the hub and the media server
    // keep it verbatim and name it on everything they send back.
    std::ostringstream sidStream;
    sidStream << "animus-" << std::hex << Random31() << '-' << Random31();
    const std::string sid = sidStream.str();
    const std::weak_ptr<rtc::PeerConnection> selfRef = pc;
    auto isLive = [this, selfRef]() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_media && m_media->out && m_media->out->pc &&
               m_media->out->pc == selfRef.lock();
    };

    // The seat never sends on the channel. Its state is logged because
    // "open" is the receipt, in a live call, that the data path really
    // came up between the seat and the media server; anything that
    // arrives on it is dropped here instead of sitting in the library's
    // receive queue.
    dataChannel->onOpen([isLive]() {
        if (isLive()) ALOG_INFO("calls", "Publisher data channel open");
    });
    dataChannel->onClosed([isLive]() {
        if (isLive()) ALOG_INFO("calls", "Publisher data channel closed");
    });
    dataChannel->onMessage([isLive](rtc::message_variant data) {
        if (!isLive()) return;
        const size_t size =
            std::visit([](const auto& bytes) { return bytes.size(); }, data);
        ALOG_INFO("calls", "Publisher data channel note of "
                              << size << " bytes — dropped");
    });

    pc->onLocalDescription([this, isLive, sid](rtc::Description desc) {
        if (!isLive()) return;
        const std::string sdp(desc);
        if (desc.type() == rtc::Description::Type::Offer) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_media && m_media->out) m_media->out->localSdp = sdp;
            }
            ALOG_INFO("calls", "Publisher offer built ("
                                    << sdp.size() << " bytes of SDP)");
            // Offering before the offer goes out, not after: the hub's
            // refusal is read on another thread, and one handled between
            // the send and a later move to Offering would be overwritten
            // by it — the seat would then wait out a publisher the hub
            // had already refused.
            SetPublisherStage(PublisherStage::Offering, "");
            if (!SendToPublisher(
                    SignalingClient::BuildPublisherOfferData(sdp, sid),
                    "offer")) {
                SetPublisherStage(PublisherStage::Failed,
                                  "the offer could not be sent (signaling is "
                                  "not joined)");
            }
        } else if (desc.type() == rtc::Description::Type::Answer) {
            ALOG_INFO("calls", "Publisher answer sent ("
                                    << sdp.size() << " bytes of SDP)");
            SendToPublisher(
                SignalingClient::BuildPublisherAnswerData(sdp, sid),
                "answer");
        }
    });
    pc->onLocalCandidate([this, isLive](rtc::Candidate cand) {
        if (!isLive()) return;
        const std::string text = cand.candidate();
        if (text.empty()) return;
        Json::Value node;
        int line = -1;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_media || !m_media->out) return;
            line = calls::MidToMlineIndex(m_media->out->localSdp, cand.mid());
            node = SignalingClient::BuildPublisherCandidateData(
                m_media->out->sid,
                calls::CandidateEnvelope(text, cand.mid(), line));
        }
        ALOG_INFO("calls", "Publisher trickle candidate mid="
                                    << cand.mid() << " line=" << line);
        SendPublisherCandidate(node, "candidate");
    });
    pc->onGatheringStateChange(
        [this, isLive](rtc::PeerConnection::GatheringState g) {
            if (g != rtc::PeerConnection::GatheringState::Complete ||
                !isLive()) {
                return;
            }
            Json::Value node;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_media || !m_media->out) return;
                // The hub's own message, as on the receiving side.
                node = SignalingClient::BuildEndOfCandidatesData(
                    m_media->out->sid);
            }
            ALOG_INFO("calls", "Publisher gathering complete");
            SendPublisherCandidate(node, "end-of-candidates");
        });
    pc->onIceStateChange([isLive](rtc::PeerConnection::IceState s) {
        if (isLive()) ALOG_INFO("calls", "Publisher ICE " << IceStateName(s));
    });
    pc->onStateChange([this, isLive](rtc::PeerConnection::State s) {
        if (!isLive()) return;
        ALOG_INFO("calls", "Publisher connection " << PcStateName(s));
        if (s == rtc::PeerConnection::State::Connected) {
            SetPublisherStage(PublisherStage::Ready, "");
            NotifyListeners();
        } else if (s == rtc::PeerConnection::State::Failed) {
            SetPublisherStage(PublisherStage::Failed,
                              "the publisher's transport failed (ICE)");
        } else if (s == rtc::PeerConnection::State::Closed) {
            SetPublisherStage(PublisherStage::Failed,
                              "the publisher's connection closed");
        }
    });

    // Live before anything can fire: the callbacks answer "is this the
    // call's publisher?" by comparing against this.
    auto out = std::make_unique<MediaState::Out>();
    out->pc = pc;
    out->track = track;
    out->rtp = rtp;
    out->packetizer = packetizer;
    out->dataChannel = dataChannel;
    out->sid = sid;
    out->builtAt = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client || !m_media) { // the call ended while this was built
            if (error) *error = "not in a call";
            return false;
        }
        m_media->out = std::move(out);
    }
    try {
        pc->setLocalDescription(); // the offer leaves through onLocalDescription
    } catch (const std::exception& e) {
        const std::string why =
            std::string("the offer could not be built (") + e.what() + ")";
        SetPublisherStage(PublisherStage::Failed, why);
        if (error) *error = "the audio track could not be published: " + why;
        return false;
    }
    return true;
}

bool CallAdapter::WaitForPublisher(std::string* error) {
    const double deadline = SteadyNow() + kPublisherWaitS;
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        if (!m_client || !m_media) {
            if (error) *error = "the call ended while the publisher was coming up";
            return false;
        }
        if (m_media->stage == PublisherStage::Ready) return true;
        if (m_media->stage == PublisherStage::Failed) {
            if (error) *error = "the seat's publisher is down: " + m_media->stageFailure;
            return false;
        }
        const double now = SteadyNow();
        if (now >= deadline) {
            if (error)
                *error = "the seat's publisher did not come up within " +
                         std::to_string(kPublisherWaitS) + " s (last stage: " +
                         PublisherStageName(m_media->stage) + ")";
            return false;
        }
        const auto wake = std::chrono::steady_clock::time_point() +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(deadline));
        m_pubCv.wait_until(lock, wake); // woken by a stage change or the end
    }
}

bool CallAdapter::SendVoiceFrame(const std::vector<uint8_t>& packet) {
    std::shared_ptr<rtc::Track> track;
    uint32_t ts = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_client || !m_media || !m_media->out || !m_media->out->track ||
            !m_media->out->rtp ||
            m_media->stage != PublisherStage::Ready) {
            return false;
        }
        MediaState::Out& out = *m_media->out;
        // 20 ms of Opus at 48 kHz is 960 ticks (RFC 7587): one frame, one
        // step from the randomized first timestamp the config picked.
        ts = out.rtp->timestamp +
             static_cast<uint32_t>(out.framesSent) * kRtpTicksPerFrame;
        out.framesSent++;
        track = out.track;
    }
    try {
        if (!track->isOpen()) return false;
        // rtc::byte is std::byte; the pipeline hands out uint8_t.
        track->sendFrame(reinterpret_cast<const rtc::byte*>(packet.data()),
                         packet.size(), rtc::FrameInfo(ts));
    } catch (const std::exception& e) {
        ALOG_WARNING("calls", "Voice frame not sent: " << e.what());
        return false;
    }
    return true;
}

void CallAdapter::SayStateLocked(bool* inCall, bool* ttsConfigured) const {
    *inCall = m_client && m_media;
    *ttsConfigured = !GetString(m_config, "tts_url").empty();
}

bool CallAdapter::SayCall(const std::string& text, std::string* error) {
    // One phrase at a time, and none queued: a second caller is told no.
    bool expected = false;
    if (!m_saying.compare_exchange_strong(expected, true)) {
        if (error) *error = "the seat is already speaking; nothing is queued";
        return false;
    }
    struct Release {
        std::atomic<bool>& flag;
        ~Release() { flag.store(false); }
    } release{m_saying};

    bool inCall = false;
    bool ttsConfigured = false;
    std::string ttsUrl;
    std::string voice;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        SayStateLocked(&inCall, &ttsConfigured);
        ttsUrl = GetString(m_config, "tts_url");
        voice = GetString(m_config, "tts_voice");
    }
    const std::string phrase = TrimCopy(text);
    std::string why = SayPreflight(phrase, inCall, ttsConfigured);
    if (!why.empty()) {
        if (error) *error = why;
        return false;
    }
    ALOG_INFO("calls", "say: " << Utf8Length(phrase) << " characters");

    // The publisher comes first: text that is synthesized before there is
    // a track to carry it is audio nobody hears.
    if (!EnsurePublisher(&why) || !WaitForPublisher(&why)) {
        if (error) *error = why;
        return false;
    }

    while (!ttsUrl.empty() && ttsUrl.back() == '/') ttsUrl.pop_back();
    if (voice.empty()) voice = "en_US-lessac-medium";
    Json::Value body;
    body["text"] = phrase;
    body["voice"] = voice;
    HttpClient::Request req;
    req.method = "POST";
    req.url = ttsUrl + "/synthesize";
    req.headers["Content-Type"] = "application/json";
    Json::StreamWriterBuilder writer;
    req.body = Json::writeString(writer, body);
    const auto resp = m_ctx.httpClient.Execute(req);
    if (resp.status_code != 200) {
        // Status 0 is a transport verdict; the named cause rides
        // resp.error (same shape as the STT path).
        const std::string cause =
            resp.error.empty() ? std::string() : " - " + resp.error;
        ALOG_WARNING("calls", "audio-out: TTS refused a "
                                    << Utf8Length(phrase) << "-character "
                                       "phrase (HTTP "
                                    << resp.status_code << cause << ")");
        if (error)
            *error = "text-to-speech did not synthesize the phrase (HTTP " +
                     std::to_string(resp.status_code) + cause + ")";
        return false;
    }
    const std::vector<uint8_t> wav(resp.body.begin(), resp.body.end());
    const bool isWav = wav.size() >= 12 && wav[0] == 'R' && wav[1] == 'I' &&
                       wav[2] == 'F' && wav[3] == 'F' && wav[8] == 'W' &&
                       wav[9] == 'A' && wav[10] == 'V' && wav[11] == 'E';
    if (!isWav) {
        if (error)
            *error = "text-to-speech did not return WAV audio (" +
                     std::to_string(wav.size()) + " bytes, no RIFF/WAVE "
                                            "header): nothing was said";
        return false;
    }
    const calls::AudioOutPipeline pipeline;
    const calls::PreparedPhrase prepared = pipeline.Prepare(wav);
    if (!prepared.ok()) {
        if (error)
            *error = "the synthesized audio could not be prepared: " +
                     prepared.error;
        return false;
    }

    size_t sent = 0;
    const calls::PlayResult played = calls::AudioOutPipeline::Play(
        prepared,
        [this, &sent](const std::vector<uint8_t>& packet) {
            if (!SendVoiceFrame(packet)) return false;
            ++sent;
            return true;
        },
        SteadyNow, SteadySleepUntil,
        [this]() { return !CallLive(); }); // the abort check: the call ended
    const size_t total = prepared.frames.size();
    if (played.aborted) {
        if (error)
            *error = "the call ended after " + std::to_string(sent) + " of " +
                     std::to_string(total) +
                     " audio frames: the phrase was not fully spoken";
        return false;
    }
    if (!played.error.empty() || sent != total) {
        if (error)
            *error = "the seat stopped sending audio after " +
                     std::to_string(sent) + " of " + std::to_string(total) +
                     " frames: " +
                     (played.error.empty()
                          ? std::string("the track refused a frame")
                          : played.error);
        return false;
    }
    ALOG_INFO("calls", "Said " << Utf8Length(phrase) << " characters in "
                                << sent << " frames ("
                                << sent * kRtpTicksPerFrame / kOpusClockRate
                                << " s of audio)");
    return true;
}

} // namespace animus::kernel
