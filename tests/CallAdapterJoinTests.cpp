// CallAdapterJoinTests — #360 offline gates for the public-lane
// (hello-v2) call join: the seat enters Talk's CALL partition, or the
// join fails. A seat that is only in the room is never reported joined.
//
// Loopback only. The adapter's real HttpClient and SignalingClient run
// against two fakes on 127.0.0.1: a tiny Talk OCS server (signaling
// settings, room join answering four Set-Cookie lines, call join) and a
// hand-rolled signaling WebSocket (HTTP upgrade + frame codec, the
// ConnectionSupervisorTests pattern) that answers hello -> room and, when
// a scenario asks for it, delivers a publisher's offer after it (#361).
// The wire is what gets asserted: request order, where the Cookie header is
// and is not, flags, Basic auth, and the teardown after a refused call
// join.
//
// No credentials: the seat's user/app password and every cookie value
// below are invented strings.
//
// Run: ctest -R CallAdapterJoinTests --output-on-failure

#include "animus_kernel/ChannelAdapters.h"
#include "animus_kernel/ChannelContext.h"
#include "animus_kernel/ChannelHelpers.h"  // Base64EncodeStr
#include "animus_kernel/ChannelManager.h"  // ChannelRouter
#include "animus_kernel/ChannelState.h"
#include "animus_kernel/tools/HttpClient.h"

#include <json/json.h>
#include <openssl/sha.h>
#include <rtc/rtc.hpp>  // #387: the media server's side of the publisher

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

using animus::kernel::CallAdapter;
using animus::kernel::ChannelContext;
using animus::kernel::ChannelRouter;
using animus::kernel::ChannelState;
using animus::kernel::HttpClient;
using namespace std::chrono_literals;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "[ok] " : "[FAIL] ") << what << "\n";
    if (!ok) ++failures;
}

bool Has(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// The publisher's stage lines in a log, each up to its reason — what a
// check prints when the move it expected is not among them.
std::string StageLines(const std::string& log) {
    std::string out;
    size_t pos = 0;
    while (pos < log.size()) {
        const size_t at = log.find("Publisher ", pos);
        if (at == std::string::npos) break;
        const size_t end = log.find('\n', at);
        const size_t stop = (end == std::string::npos) ? log.size() : end;
        const std::string line = log.substr(at, stop - at);
        if (line.find(" -> ") != std::string::npos) {
            const size_t colon = line.find(": ");
            if (!out.empty()) out += " | ";
            out += line.substr(0, (colon == std::string::npos) ? line.size()
                                                              : colon);
        }
        pos = stop + 1;
    }
    return out;
}

bool StartsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string ToJson(const Json::Value& v) {
    Json::StreamWriterBuilder w;
    w.settings_["indentation"] = "";
    return Json::writeString(w, v);
}

Json::Value Parse(const std::string& s) {
    Json::CharReaderBuilder rb;
    Json::Value v;
    std::istringstream ss(s);
    std::string err;
    Json::parseFromStream(rb, ss, &v, &err);
    return v;
}

// Reads that answer "missing" instead of throwing: a malformed frame must
// fail its check, not the run.
std::string StrAt(const Json::Value& v, const char* key) {
    if (!v.isObject() || !v.isMember(key) || !v[key].isString()) return std::string();
    return v[key].asString();
}

int IntAt(const Json::Value& v, const char* key, int def) {
    if (!v.isObject() || !v.isMember(key) || !v[key].isIntegral()) return def;
    return v[key].asInt();
}

template <typename Pred>
bool WaitUntil(Pred pred, std::chrono::milliseconds timeout = 5000ms,
               std::chrono::milliseconds step = 10ms) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < timeout) {
        if (pred()) return true;
        std::this_thread::sleep_for(step);
    }
    return pred();
}

// ALOG writes to std::cerr; capture it for one join so the lines an
// operator would see can be asserted.
class LogCapture {
public:
    LogCapture() : saved_(std::cerr.rdbuf(buf_.rdbuf())) {}
    ~LogCapture() { std::cerr.rdbuf(saved_); }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;
    std::string str() const { return buf_.str(); }

private:
    std::ostringstream buf_;
    std::streambuf* saved_;
};

// A log capture for lines other threads keep writing while the test
// reads them (the offer handler runs on the signaling thread): every
// write and every read takes the same lock.
class SharedLogCapture : public std::streambuf {
public:
    SharedLogCapture() : saved_(std::cerr.rdbuf(this)) {}
    ~SharedLogCapture() override { std::cerr.rdbuf(saved_); }
    SharedLogCapture(const SharedLogCapture&) = delete;
    SharedLogCapture& operator=(const SharedLogCapture&) = delete;
    std::string str() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return text_;
    }

protected:
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        std::lock_guard<std::mutex> lock(mutex_);
        text_.append(s, static_cast<size_t>(n));
        return n;
    }
    int_type overflow(int_type c) override {
        if (!traits_type::eq_int_type(c, traits_type::eof())) {
            std::lock_guard<std::mutex> lock(mutex_);
            text_ += traits_type::to_char_type(c);
        }
        return traits_type::not_eof(c);
    }

private:
    mutable std::mutex mutex_;
    std::string text_;
    std::streambuf* saved_;
};

const std::string kUser = "seat-test";
const std::string kPassword = "not-a-real-app-password";
// base64("seat-test:not-a-real-app-password"), spelled out so the check
// shares no code with the adapter.
const std::string kBasicAuth = "Basic c2VhdC10ZXN0Om5vdC1hLXJlYWwtYXBwLXBhc3N3b3Jk";
const std::string kHelloToken = "fixture-hello-token";
// Marker in every fake cookie value: none of them may reach a log line.
const std::string kSecret = "SECRET";

const std::string kSettingsPath =
    "/ocs/v2.php/apps/spreed/api/v3/signaling/settings";
const std::string kRoomPrefix = "/ocs/v2.php/apps/spreed/api/v4/room/";
const std::string kRoomJoinSuffix = "/participants/active";
const std::string kCallPrefix = "/ocs/v2.php/apps/spreed/api/v4/call/";

// Talk's room-join shape: the four cookie names seen live on Dec 3 2026
// (the instance-id-named PHP session cookie excepted), values invented.
// `n` is the room-join counter, so every join has its own values.
std::string RoomJoinCookies(int n) {
    const std::string s = std::to_string(n);
    std::string out;
    out += "Set-Cookie: oc_sessionPassphrase=" + kSecret + "passphrase" + s +
           "; path=/; secure; HttpOnly\r\n";
    out += "Set-Cookie: __Host-nc_sameSiteCookielax=" + kSecret + "lax" + s +
           "; path=/; secure; SameSite=lax\r\n";
    out += "Set-Cookie: __Host-nc_sameSiteCookiestrict=" + kSecret + "strict" + s +
           "; path=/; secure; SameSite=strict\r\n";
    out += "Set-Cookie: ocinstTest0001=" + kSecret + "session" + s +
           "; path=/; secure; HttpOnly\r\n";
    return out;
}

// What the adapter must send after room join `n`: the four name=value
// pairs, attributes dropped, wire order kept. Spelled out by hand.
std::string ExpectedCookieHeader(int n) {
    const std::string s = std::to_string(n);
    return "oc_sessionPassphrase=" + kSecret + "passphrase" + s +
           "; __Host-nc_sameSiteCookielax=" + kSecret + "lax" + s +
           "; __Host-nc_sameSiteCookiestrict=" + kSecret + "strict" + s +
           "; ocinstTest0001=" + kSecret + "session" + s;
}

std::string RoomSession(int n) { return "roomsess-" + std::to_string(n); }

// Binds a loopback listener on an ephemeral port (nothing to pick, no
// collisions). Returns the port, 0 on failure; *fd receives the socket.
uint16_t ListenLoopback(int* fd) {
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    socklen_t len = sizeof(addr);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
        getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0 ||
        listen(s, 8) != 0) {
        close(s);
        return 0;
    }
    *fd = s;
    return ntohs(addr.sin_port);
}

// Header value of a raw request by lower-cased name ("" when absent).
std::string HeaderValue(const std::string& raw, const std::string& lowerName) {
    size_t pos = raw.find("\r\n");
    if (pos == std::string::npos) return std::string();
    pos += 2;  // past the request line
    for (;;) {
        const size_t eol = raw.find("\r\n", pos);
        if (eol == std::string::npos || eol == pos) break;  // end of headers
        const std::string line = raw.substr(pos, eol - pos);
        pos = eol + 2;
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        if (Lower(line.substr(0, colon)) != lowerName) continue;
        size_t v = colon + 1;
        while (v < line.size() && line[v] == ' ') ++v;
        return line.substr(v);
    }
    return std::string();
}

// ---------------------------------------------------------------------------
// Fake Talk (OCS): one request at a time, every request recorded
// ---------------------------------------------------------------------------

struct SeenRequest {
    std::string method;
    std::string path;   // request target
    std::string body;
    std::map<std::string, std::string> headers;  // names lower-cased
};

std::string Header(const SeenRequest& r, const std::string& lowerName) {
    const auto it = r.headers.find(lowerName);
    return it == r.headers.end() ? std::string() : it->second;
}

struct OcsServer {
    std::atomic<int> callJoinStatus{200};         // answer to POST .../call/<room>
    std::atomic<bool> dropCallJoin{false};        // hang up on it instead: transport failure
    std::atomic<bool> roomJoinSetsCookies{true};  // the four Set-Cookie lines
    std::atomic<int> roomJoins{0};
    std::atomic<int> wsPort{0};

    ~OcsServer() { Stop(); }

    bool Start() {
        int fd = -1;
        port_ = ListenLoopback(&fd);
        if (port_ == 0) return false;
        listenFd_ = fd;
        running_ = true;
        thread_ = std::thread([this] { Loop(); });
        return true;
    }

    void Stop() {
        if (!running_.exchange(false)) return;
        const int fd = listenFd_.exchange(-1);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
            close(fd);
        }
        if (thread_.joinable()) thread_.join();
    }

    uint16_t Port() const { return port_; }

    std::vector<SeenRequest> Requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }
    // #361: what Talk's settings answer lists under `turnservers` — one
    // entry per relay with the pair minted for that request. Not an
    // array: the key is left out, as from a Talk that lists no relay.
    void SetTurnServers(const Json::Value& list) {
        std::lock_guard<std::mutex> lock(mutex_);
        turnServers_ = list;
    }

private:
    void Loop() {
        while (running_) {
            const int c = accept(listenFd_, nullptr, nullptr);
            if (c < 0) break;
            Handle(c);
            close(c);
        }
    }

    static std::string OcsBody(int statuscode, const char* status,
                               const Json::Value& data, const char* message) {
        Json::Value root;
        root["ocs"]["meta"]["status"] = status;
        root["ocs"]["meta"]["statuscode"] = statuscode;
        root["ocs"]["meta"]["message"] = message;
        root["ocs"]["data"] = data;
        return ToJson(root);
    }

    std::string Answer(const SeenRequest& req, int* status,
                       std::string* setCookies) const {
        if (req.path == kSettingsPath) {
            // A cookie ONLY this response sets: the jar is built from the
            // room join, so this one must not travel.
            *setCookies =
                "Set-Cookie: oc_settingsOnly=" + kSecret + "settingsOnly; path=/\r\n";
            Json::Value data;
            data["server"] = "ws://127.0.0.1:" + std::to_string(wsPort.load()) +
                             "/standalone-signaling";
            data["helloAuthParams"]["2.0"]["token"] = kHelloToken;
            {   // #361: the relays Talk lists, when a test set them
                std::lock_guard<std::mutex> lock(mutex_);
                if (turnServers_.isArray()) data["turnservers"] = turnServers_;
            }
            return OcsBody(200, "ok", data, "OK");
        }
        if (StartsWith(req.path, kRoomPrefix) && EndsWith(req.path, kRoomJoinSuffix)) {
            const int n = roomJoins.load();
            if (roomJoinSetsCookies) *setCookies = RoomJoinCookies(n);
            Json::Value data;
            data["participantType"] = 1;
            data["sessionId"] = RoomSession(n);
            return OcsBody(200, "ok", data, "OK");
        }
        if (StartsWith(req.path, kCallPrefix)) {
            *status = callJoinStatus.load();
            if (*status == 200) return OcsBody(200, "ok", Json::Value(), "OK");
            return OcsBody(*status, "failure", Json::Value(), "Not found");
        }
        *status = 404;
        return OcsBody(404, "failure", Json::Value(), "Not found");
    }

    void Handle(int fd) {
        char buf[8192];
        std::string raw;
        while (raw.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return;  // client vanished
            raw.append(buf, static_cast<size_t>(n));
        }
        const size_t lineEnd = raw.find("\r\n");
        const size_t headerEnd = raw.find("\r\n\r\n") + 4;

        SeenRequest req;
        const std::string requestLine = raw.substr(0, lineEnd);
        const size_t sp1 = requestLine.find(' ');
        const size_t sp2 = requestLine.find(' ', sp1 + 1);
        req.method = requestLine.substr(0, sp1);
        req.path = requestLine.substr(sp1 + 1, sp2 - sp1 - 1);

        size_t contentLength = 0;
        size_t pos = lineEnd + 2;
        while (pos + 1 < headerEnd) {
            const size_t eol = raw.find("\r\n", pos);
            const std::string h = raw.substr(pos, eol - pos);
            pos = eol + 2;
            const size_t colon = h.find(':');
            if (colon == std::string::npos) continue;
            const std::string name = Lower(h.substr(0, colon));
            size_t v = colon + 1;
            while (v < h.size() && h[v] == ' ') ++v;
            req.headers[name] = h.substr(v);
            if (name == "content-length") {
                contentLength =
                    static_cast<size_t>(std::strtoull(h.c_str() + v, nullptr, 10));
            }
        }
        while (raw.size() < headerEnd + contentLength) {
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            raw.append(buf, static_cast<size_t>(n));
        }
        req.body = raw.substr(headerEnd, contentLength);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requests_.push_back(req);
        }

        if (dropCallJoin && StartsWith(req.path, kCallPrefix)) return;  // no answer at all
        if (StartsWith(req.path, kRoomPrefix) && EndsWith(req.path, kRoomJoinSuffix)) {
            ++roomJoins;
        }
        int status = 200;
        std::string setCookies;
        const std::string body = Answer(req, &status, &setCookies);
        const char* reason = status == 200 ? "OK" : status == 404 ? "Not Found" : "Status";
        const std::string resp =
            "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n"
            "Content-Type: application/json\r\n" + setCookies +
            "Content-Length: " + std::to_string(body.size()) + "\r\n"
            "Connection: close\r\n\r\n" + body;
        send(fd, resp.data(), resp.size(), 0);
    }

    mutable std::mutex mutex_;
    std::vector<SeenRequest> requests_;
    Json::Value turnServers_;  // set by SetTurnServers; guarded by mutex_
    std::atomic<bool> running_{false};
    std::atomic<int> listenFd_{-1};
    std::thread thread_;
    uint16_t port_{0};
};

// ---------------------------------------------------------------------------
// Fake signaling server: HTTP upgrade + a minimal frame codec. Records the
// upgrade request, every text frame, and how the connection ended.
// ---------------------------------------------------------------------------

std::string Sha1Base64(const std::string& in) {
    unsigned char digest[20];
    SHA1(reinterpret_cast<const unsigned char*>(in.data()), in.size(), digest);
    return animus::kernel::channel_detail::Base64EncodeStr(
        std::string(reinterpret_cast<char*>(digest), 20));
}

// A publisher whose offer the fake signaling server delivers after the
// room answer (#361), and the first 8 characters the seat prints of it.
const std::string kPublisherSid = "speaker-one-session";
const std::string kPublisherShort = "speaker-";
// The marker sent after that offer: an offer with no SDP is dropped with
// one warning line. Frames are handled in order on one thread, so this
// line in the log says the offer before it has been handled to the end.
const std::string kMarkerSid = "marker-session";
const std::string kMarkerLine =
    "Offer without sdp/sender dropped (sender=marker-s)";

// #338: what the hub says when it refuses the seat's own publisher offer.
const std::string kRefusalCode = "not_allowed";
const std::string kRefusalMessage = "the seat may not publish in this room";

// A `message` as the standalone signaling server delivers it — the shape
// CallAdapter::HandleSignalFrame reads: the sender's session id, and the
// data under `message`.
Json::Value MessageFrame(const std::string& senderSid, const Json::Value& data) {
    Json::Value frame(Json::objectValue);
    frame["type"] = "message";
    frame["message"]["sender"]["sessionid"] = senderSid;
    frame["message"]["sender"]["user"] = "publisher";
    frame["message"]["data"] = data;
    return frame;
}

// An audio-only offer a browser could have made: one m-line, ICE and
// DTLS in place. Nothing is sent to the address fields.
Json::Value OfferData() {
    const std::string sdp =
        "v=0\r\n"
        "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:pubufrag\r\n"
        "a=ice-pwd:pubpasswordpubpassword12\r\n"
        "a=ice-options:trickle\r\n"
        "a=fingerprint:sha-256 "
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=sendonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=fmtp:111 minptime=10;useinbandfec=1\r\n"
        "a=ssrc:1001 cname:publisher\r\n";
    Json::Value data(Json::objectValue);
    data["type"] = "offer";
    data["roomType"] = "video";
    data["sid"] = "room-session";
    data["payload"]["type"] = "offer";
    data["payload"]["sdp"] = sdp;
    return data;
}

// One m-line of an SDP: the line itself, the mid that names it, and
// the attributes that follow it.
struct SdpSection {
    std::string mline;
    std::string mid;
    bool audio = false; // m=audio
    bool data = false;  // m=application, a data channel
    std::vector<std::string> attrs;
};

// The m-lines of an SDP, in their order.
std::vector<SdpSection> SdpSections(const std::string& sdp) {
    std::vector<SdpSection> sections;
    std::string line;
    std::istringstream iss(sdp);
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.compare(0, 2, "m=") == 0) {
            SdpSection s;
            s.mline = line;
            s.audio = line.compare(0, 8, "m=audio ") == 0;
            s.data = line.compare(0, 14, "m=application ") == 0;
            sections.push_back(s);
        } else if (!sections.empty() && line.compare(0, 2, "a=") == 0) {
            if (line.compare(0, 6, "a=mid:") == 0) {
                sections.back().mid = line.substr(6);
            }
            sections.back().attrs.push_back(line);
        }
    }
    return sections;
}

// Whether a section carries an attribute that starts with this.
bool SdpHas(const SdpSection& section, const char* prefix) {
    const size_t n = std::string(prefix).size();
    for (const auto& a : section.attrs) {
        if (a.compare(0, n, prefix) == 0) return true;
    }
    return false;
}

// The mids an SDP bundles, as its a=group:BUNDLE line lists them.
std::vector<std::string> SdpBundleMids(const std::string& sdp) {
    std::vector<std::string> mids;
    const std::string prefix = "a=group:BUNDLE ";
    std::string line;
    std::istringstream iss(sdp);
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.compare(0, prefix.size(), prefix) != 0) continue;
        std::istringstream group(line.substr(prefix.size()));
        std::string mid;
        while (group >> mid) mids.push_back(mid);
    }
    return mids;
}

// The server's side of the transport under one m-line of the fake's
// SDP: its own ICE and DTLS lines. `setup` is its DTLS role.
std::string ServerTransport(const char* setup) {
    return std::string(
               "c=IN IP4 0.0.0.0\r\n"
               "a=ice-ufrag:hubufrag\r\n"
               "a=ice-pwd:hubpasswordhubpassword12\r\n"
               "a=ice-options:trickle\r\n"
               "a=fingerprint:sha-256 "
               "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
               "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n") +
           setup;
}

// What the audio line and the data line of the fake's SDP carry.
std::string SectionMedia(const SdpSection& s) {
    if (s.audio) {
        return "a=recvonly\r\n"
               "a=rtcp-mux\r\n"
               "a=rtpmap:111 opus/48000/2\r\n"
               "a=fmtp:111 minptime=10;useinbandfec=1\r\n";
    }
    return "a=sctp-port:5000\r\n"
           "a=max-message-size:262144\r\n";
}

std::string Joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) {
        if (!out.empty()) out += " ";
        out += p;
    }
    return out;
}

std::string JoinMids(const std::vector<SdpSection>& sections) {
    std::vector<std::string> mids;
    for (const auto& s : sections) mids.push_back(s.mid);
    return Joined(mids);
}

// Every SDP the fake sends: the same head, with the bundle line last.
std::string SdpHead(const std::vector<SdpSection>& sections) {
    return "v=0\r\n"
           "o=- 0 0 IN IP4 127.0.0.1\r\n"
           "s=-\r\n"
           "t=0 0\r\n"
           "a=group:BUNDLE " +
           JoinMids(sections) + "\r\n";
}

// The media server's answer to an offer, as the fake sends it for the
// seat's publisher: every section of the offer back, in its order and
// under its own mid, each taking what the offer sends. The ICE and DTLS
// lines are the server's own and no candidates follow, so the seat's
// connection never completes — none of these tests need it to.
std::string AnswerSdp(const std::string& offerSdp) {
    const auto sections = SdpSections(offerSdp);
    std::string out = SdpHead(sections);
    for (const auto& s : sections) {
        out += s.mline + "\r\n" + ServerTransport("a=setup:passive\r\n");
        out += "a=mid:" + s.mid + "\r\n" + SectionMedia(s);
    }
    return out;
}

// The media server's re-offer of the seat's publisher, as the fake sends
// it: the seat's own lines back under their mids, the server on the
// receiving end of the audio, the data line kept. The ICE credentials
// are the ones its answer carried, so nothing restarts.
std::string ReOfferSdp(const std::string& offerSdp) {
    const auto sections = SdpSections(offerSdp);
    std::string out = SdpHead(sections);
    for (const auto& s : sections) {
        out += s.mline + "\r\n" + ServerTransport("a=setup:actpass\r\n");
        out += "a=mid:" + s.mid + "\r\n" + SectionMedia(s);
    }
    return out;
}

// The marker: an offer that carries no SDP.
Json::Value MarkerData() {
    Json::Value data(Json::objectValue);
    data["type"] = "offer";
    return data;
}

// What the signaling server sends when the room's in-call list changes
// (#338) — the shape SignalingClient reads: one user, `sid`, in call.
Json::Value ParticipantsEvent(const std::string& sid = kPublisherSid) {
    Json::Value frame(Json::objectValue);
    frame["type"] = "event";
    frame["event"]["target"] = "participants";
    Json::Value user(Json::objectValue);
    user["sessionId"] = sid;
    user["userId"] = "publisher";
    user["inCall"] = 1;
    frame["event"]["update"]["users"].append(user);
    return frame;
}

struct SignalingFake {
    // One signaling connection, as the server saw it.
    struct Conn {
        std::string upgrade;             // the raw HTTP upgrade request
        std::vector<std::string> texts;  // client text frames, in order
        std::vector<std::string> tail;   // how it ended, in order: "close" (WS close frame), "eof"
    };

    ~SignalingFake() { Stop(); }

    bool Start() {
        int fd = -1;
        port_ = ListenLoopback(&fd);
        if (port_ == 0) return false;
        listenFd_ = fd;
        running_ = true;
        acceptThread_ = std::thread([this] { AcceptLoop(); });
        return true;
    }

    void Stop() {
        if (!running_.exchange(false)) return;
        const int fd = listenFd_.exchange(-1);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
            close(fd);
        }
        // The accept thread owns clientThread_ while it runs: join it first.
        if (acceptThread_.joinable()) acceptThread_.join();
        JoinClient();
    }

    uint16_t Port() const { return port_; }

    // Deliver a publisher's offer right after the room answer, then the
    // marker frame (see kMarkerLine).
    void OfferAfterRoom() { offerAfterRoom_ = true; }

    // #338: refuse the seat's own publisher offer with kRefusalCode, then
    // send the marker.
    void RefuseOffers() { refuseOffers_ = true; }
    // Answer the seat's own publisher offer the way the media server
    // does, from the seat's own session, then the marker: the seat then
    // lets go of what it held for the answer.
    void AnswerOffers() { answerOffers_ = true; }

    // #338: say twice that a publisher is in the call (participants
    // events), then the marker, and never deliver that publisher's
    // offer. Twice, because which of the seat's two triggers asks first
    // (the join, or the event) is a race: with one event a seat that
    // forgets its first ask may pass, with two it cannot.
    void PublisherEventsAfterRoom() { publisherEvents_ = true; }

    // #387: what the seat sends for its own publisher — its offer, its
    // candidates, the end of them — is handed to `onData` (the frame's
    // `data` node) instead of being answered by hand. What answers is
    // then the scenario's to play: a peer connection taking the offer
    // connects with the seat's, and the publisher comes up. A nullptr
    // hands nothing over.
    void PublisherLegTo(std::function<void(const Json::Value&)> onData) {
        std::lock_guard<std::mutex> lock(mutex_);
        publisherLegTo_ = std::move(onData);
    }

    // A frame the server sends later on the seat's current connection,
    // the way the real hub delivers a media server's re-offer to the
    // seat's own session. False when no connection is open.
    bool SendToClient(const Json::Value& frame) {
        const int fd = clientFd_.load();
        if (fd < 0) return false;
        // #387: a frame now leaves from more than one thread (a
        // scenario's own, and a peer connection's callbacks): one at a
        // time, or two frames could interleave on the socket.
        std::lock_guard<std::mutex> lock(sendMutex_);
        SendFrame(fd, ToJson(frame));
        return true;
    }

    std::vector<Conn> Conns() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return conns_;
    }

private:
    void Mark(size_t index, const char* what) {
        std::lock_guard<std::mutex> lock(mutex_);
        conns_[index].tail.push_back(what);
    }

    // One client at a time: closes the previous socket and joins its thread.
    void JoinClient() {
        const int fd = clientFd_.exchange(-1);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
            close(fd);
        }
        if (clientThread_.joinable()) clientThread_.join();
    }

    void AcceptLoop() {
        while (running_) {
            const int fd = accept(listenFd_, nullptr, nullptr);
            if (fd < 0) break;
            JoinClient();
            size_t index;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                index = conns_.size();
                conns_.emplace_back();
            }
            clientFd_ = fd;
            clientThread_ = std::thread([this, fd, index] { ClientLoop(fd, index); });
        }
    }

    static void SendFrame(int fd, const std::string& text) {
        std::string frame;
        frame += static_cast<char>(0x81);
        if (text.size() < 126) {
            frame += static_cast<char>(text.size());
        } else if (text.size() < 65536) {
            frame += static_cast<char>(126);
            frame += static_cast<char>((text.size() >> 8) & 0xFF);
            frame += static_cast<char>(text.size() & 0xFF);
        } else {
            frame += static_cast<char>(127);
            for (int i = 7; i >= 0; --i) {
                frame += static_cast<char>((text.size() >> (8 * i)) & 0xFF);
            }
        }
        frame += text;
        send(fd, frame.data(), frame.size(), 0);
    }

    // Server side of the standalone-signaling handshake: hello -> hello
    // (session id), room -> room — and, when asked, a publisher's offer
    // followed by the marker; and, when asked, the hub's refusal of the
    // seat's own publisher offer, followed by the marker too; and, when
    // asked, two participants events, followed by the marker. Anything
    // else is left alone.
    static void Script(int fd, const std::string& payload, int connNumber,
                       bool offerAfterRoom, bool refuseOffers,
                       bool publisherEvents, bool answerOffers) {
        const Json::Value f = Parse(payload);
        if (!f.isObject() || !f["id"].isString()) return;
        const std::string type = StrAt(f, "type");
        Json::Value reply;
        reply["id"] = f["id"];
        if (type == "hello") {
            reply["type"] = "hello";
            reply["hello"]["version"] = "2.0";
            reply["hello"]["sessionid"] = "sigsess-" + std::to_string(connNumber);
            reply["hello"]["resumeid"] = "resume-" + std::to_string(connNumber);
            SendFrame(fd, ToJson(reply));
        } else if (type == "room") {
            reply["type"] = "room";
            reply["room"]["roomid"] = f["room"]["roomid"];
            SendFrame(fd, ToJson(reply));
            if (offerAfterRoom) {
                SendFrame(fd, ToJson(MessageFrame(kPublisherSid, OfferData())));
                SendFrame(fd, ToJson(MessageFrame(kMarkerSid, MarkerData())));
            } else if (publisherEvents) {
                SendFrame(fd, ToJson(ParticipantsEvent()));
                SendFrame(fd, ToJson(ParticipantsEvent()));
                SendFrame(fd, ToJson(MessageFrame(kMarkerSid, MarkerData())));
            }
        } else if (refuseOffers && type == "message" &&
                   f["message"].isObject() &&
                   StrAt(f["message"]["data"], "type") == "offer") {
            // #338: what the hub says when it will not have the seat's
            // publisher — an error carrying the request's own id — and
            // then the marker, so a test can tell the refusal was handled
            // to the end.
            reply["type"] = "error";
            reply["error"]["code"] = kRefusalCode;
            reply["error"]["message"] = kRefusalMessage;
            SendFrame(fd, ToJson(reply));
            SendFrame(fd, ToJson(MessageFrame(kMarkerSid, MarkerData())));
        } else if (answerOffers && type == "message" &&
                   f["message"].isObject() &&
                   StrAt(f["message"]["data"], "type") == "offer" &&
                   StrAt(f["message"]["data"], "roomType") == "video") {
            // The media server's answer to the seat's publisher comes
            // from the seat's own session, as the real hub sends it, and
            // repeats the publisher id the seat chose.
            Json::Value answer(Json::objectValue);
            answer["type"] = "answer";
            answer["roomType"] = "video";
            answer["sid"] = StrAt(f["message"]["data"], "sid");
            answer["payload"]["type"] = "answer";
            answer["payload"]["sdp"] =
                AnswerSdp(StrAt(f["message"]["data"]["payload"], "sdp"));
            SendFrame(fd, ToJson(MessageFrame(
                           "sigsess-" + std::to_string(connNumber), answer)));
            SendFrame(fd, ToJson(MessageFrame(kMarkerSid, MarkerData())));
        }
    }

    // #387: `payload` is a text frame the seat sent. For its own
    // publisher — an offer, a candidate or the end of them — it goes on
    // to the scenario's media server, when there is one, and outside
    // mutex_: what that side sends back is read by this very loop. An
    // ask for another session's offer names the same room type and is
    // not the publisher's: it stays here.
    void HandToMediaSide(const std::string& payload) {
        std::function<void(const Json::Value&)> to;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            to = publisherLegTo_;
        }
        if (!to) return;
        const Json::Value frame = Parse(payload);
        if (!frame.isObject() || StrAt(frame, "type") != "message" ||
            !frame["message"].isObject()) {
            return;
        }
        const Json::Value& data = frame["message"]["data"];
        const std::string type = StrAt(data, "type");
        if (StrAt(data, "roomType") != "video") return;
        if (type != "offer" && type != "candidate" &&
            type != "endOfCandidates") {
            return;
        }
        to(data);
    }

    void ClientLoop(int fd, size_t index) {
        // Close exactly once: whoever wins the compare-and-exchange closes.
        auto drop = [this, fd] {
            int expected = fd;
            if (clientFd_.compare_exchange_strong(expected, -1)) close(fd);
        };

        // --- the HTTP upgrade request, answered 101 ---
        std::string req;
        char buf[4096];
        size_t headerEnd = std::string::npos;
        while ((headerEnd = req.find("\r\n\r\n")) == std::string::npos) {
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) return drop();
            req.append(buf, static_cast<size_t>(n));
        }
        headerEnd += 4;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            conns_[index].upgrade = req.substr(0, headerEnd);
        }
        const std::string accept =
            Sha1Base64(HeaderValue(req, "sec-websocket-key") +
                       "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        if (send(fd, resp.data(), resp.size(), 0) < 0) return drop();
        SendFrame(fd, R"({"type":"welcome","welcome":{"version":"1.0"}})");

        // --- frame loop: decode the client's (masked) frames ---
        std::string pending = req.substr(headerEnd);
        for (;;) {
            bool closed = false;
            while (pending.size() >= 2 && !closed) {
                const unsigned char b0 = static_cast<unsigned char>(pending[0]);
                const unsigned char b1 = static_cast<unsigned char>(pending[1]);
                const bool masked = (b1 & 0x80) != 0;
                uint64_t len = b1 & 0x7F;
                size_t headerLen = 2;
                if (len == 126) {
                    if (pending.size() < 4) break;
                    len = (static_cast<uint64_t>(static_cast<unsigned char>(pending[2])) << 8) |
                          static_cast<unsigned char>(pending[3]);
                    headerLen = 4;
                } else if (len == 127) {
                    if (pending.size() < 10) break;
                    len = 0;
                    for (int i = 0; i < 8; ++i) {
                        len = (len << 8) | static_cast<unsigned char>(pending[2 + i]);
                    }
                    headerLen = 10;
                }
                const size_t maskLen = masked ? 4 : 0;
                if (pending.size() < headerLen + maskLen + len) break;  // rest still coming
                std::string payload =
                    pending.substr(headerLen + maskLen, static_cast<size_t>(len));
                if (masked) {
                    for (size_t i = 0; i < payload.size(); ++i) {
                        payload[i] = static_cast<char>(
                            payload[i] ^ pending[headerLen + (i % 4)]);
                    }
                }
                pending.erase(0, headerLen + maskLen + static_cast<size_t>(len));

                const unsigned char opcode = b0 & 0x0F;
                if (opcode == 0x8) {  // close
                    Mark(index, "close");
                    closed = true;
                } else if (opcode == 0x9) {  // ping -> pong
                    std::string pong;
                    pong += static_cast<char>(0x8A);
                    pong += static_cast<char>(payload.size());
                    pong += payload;
                    send(fd, pong.data(), pong.size(), 0);
                } else if (opcode == 0x1) {  // text
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        conns_[index].texts.push_back(payload);
                    }
                    Script(fd, payload, static_cast<int>(index),
                           offerAfterRoom_.load(), refuseOffers_.load(),
                           publisherEvents_.load(), answerOffers_.load());
                    HandToMediaSide(payload);
                }
            }
            if (closed) break;
            const ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                Mark(index, "eof");
                break;
            }
            pending.append(buf, static_cast<size_t>(n));
        }
        drop();
    }

    mutable std::mutex mutex_;
    std::vector<Conn> conns_;
    std::atomic<bool> running_{false};
    std::atomic<int> listenFd_{-1};
    std::atomic<int> clientFd_{-1};
    std::thread acceptThread_;
    std::thread clientThread_;
    uint16_t port_{0};
    std::atomic<bool> offerAfterRoom_{false};
    std::atomic<bool> refuseOffers_{false};
    std::atomic<bool> publisherEvents_{false};
    std::atomic<bool> answerOffers_{false};
    // #387: read under mutex_, called without it, on the reading thread.
    std::function<void(const Json::Value&)> publisherLegTo_;
    std::mutex sendMutex_; // one frame at a time on the seat's socket
};

// ---------------------------------------------------------------------------
// Fixture: both fakes + the real adapter, armed on the public lane
// ---------------------------------------------------------------------------

struct Fixture {
    SignalingFake ws;
    OcsServer ocs;
    HttpClient http;
    ChannelRouter router;
    ChannelContext ctx{http, nullptr, router};
    CallAdapter adapter{ctx};

    bool started = false;
    std::string startError;
    std::string baseUrl;

    // #369: joinPolicy is the stored policy, or nullptr for a channel that
    // sets no join_policy key, which is the default case. owners, when
    // given, is the channel's owner_users. extraConfig, when given, is
    // merged over the defaults last (optional keys such as the relay). A
    // string value may name the fake with "{base}": the internal lane
    // names its signaling server itself.
    explicit Fixture(const char* joinPolicy = "manual",
                     const std::vector<std::string>& owners = {},
                     const Json::Value& extraConfig = Json::Value()) {
        // Both fakes are loopback, which HttpClient refuses by default.
        http.SetAllowPrivateAddresses(true);
        if (!ws.Start() || !ocs.Start()) {
            startError = "a loopback fake could not bind";
            return;
        }
        ocs.wsPort = ws.Port();
        baseUrl = "http://127.0.0.1:" + std::to_string(ocs.Port());

        ChannelState state;
        state.name = "test-calls";
        state.type = "calls";
        state.config = Json::Value(Json::objectValue);
        state.config["nextcloud_url"] = baseUrl;
        state.config["username"] = kUser;
        state.config["app_password"] = kPassword;
        if (joinPolicy) state.config["join_policy"] = joinPolicy;
        if (!owners.empty()) {
            state.config["owner_users"] = Json::Value(Json::arrayValue);
            for (const auto& owner : owners)
                state.config["owner_users"].append(owner);
        }
        if (extraConfig.isObject()) {
            for (const auto& key : extraConfig.getMemberNames()) {
                state.config[key] = extraConfig[key];
                if (extraConfig[key].isString()) {
                    std::string value = extraConfig[key].asString();
                    size_t at;
                    while ((at = value.find("{base}")) != std::string::npos)
                        value.replace(at, 6, baseUrl);
                    state.config[key] = value;
                }
            }
        }
        started = adapter.Start(state, &startError);
    }
};

struct JoinOutcome {
    bool joined = false;
    std::string error;
    std::string log;
};

JoinOutcome RunJoin(Fixture& f, const std::string& room) {
    JoinOutcome out;
    LogCapture capture;
    out.joined = f.adapter.JoinCall(room, &out.error);
    out.log = capture.str();
    return out;
}

// #369: one ring handed to the invite hook, under log capture. The hook
// drops the join error it gets, so out.error stays empty.
JoinOutcome RunAutoJoin(Fixture& f, const std::string& room,
                       const std::string& from) {
    JoinOutcome out;
    LogCapture capture;
    out.joined = f.adapter.TryAutoJoin(room, from);
    out.log = capture.str();
    return out;
}

std::vector<SeenRequest> Since(const Fixture& f, size_t base) {
    const auto all = f.ocs.Requests();
    return std::vector<SeenRequest>(all.begin() + std::min(base, all.size()),
                                    all.end());
}

// The teardown is synchronous on the seat; the fake sees the close on its
// own thread.
bool WaitForClose(const Fixture& f, size_t connIndex) {
    return WaitUntil([&] {
        const auto conns = f.ws.Conns();
        return conns.size() > connIndex && !conns[connIndex].tail.empty();
    });
}

void CheckShape(const SeenRequest& r, const std::string& method,
                const std::string& path, const std::string& label) {
    check(r.method == method && r.path == path,
          label + " is " + method + " " + path +
              " (got " + r.method + " " + r.path + ")");
    check(Header(r, "authorization") == kBasicAuth,
          label + " carries Basic auth (the seat's app password)");
    check(Header(r, "ocs-apirequest") == "true",
          label + " carries OCS-APIRequest: true");
}

// The public lane's REST shape: settings, room join, call join — in that
// order and nothing else. False when the triple is not there.
bool CheckRestTriple(const std::vector<SeenRequest>& reqs, const std::string& room,
                     const std::string& label) {
    if (reqs.size() != 3) {
        std::string saw;
        for (const auto& r : reqs) saw += " " + r.method + " " + r.path + ";";
        check(false, label + ": exactly three REST requests — settings, room join, "
                           "call join (got " + std::to_string(reqs.size()) + ":" + saw + ")");
        return false;
    }
    check(true, label + ": exactly three REST requests — settings, room join, call join");
    CheckShape(reqs[0], "GET", kSettingsPath, label + " #1 settings");
    CheckShape(reqs[1], "POST", kRoomPrefix + room + kRoomJoinSuffix,
               label + " #2 room join");
    CheckShape(reqs[2], "POST", kCallPrefix + room, label + " #3 call join");
    return true;
}

void CheckCallJoin(const SeenRequest& req, int n, const std::string& label) {
    const std::string cookie = Header(req, "cookie");
    check(cookie == ExpectedCookieHeader(n),
          label + " carries the room join's four cookies as one Cookie header — "
                 "name=value only, wire order (got: " + cookie + ")");
    check(req.body == "{\"flags\":3}",
          label + ": body is {\"flags\":3} (IN_CALL | WITH_AUDIO; got " + req.body + ")");
    check(Header(req, "content-type") == "application/json",
          label + ": Content-Type: application/json");
}

// After a refused call join or a leave: no call left, and the wire shows
// the adapter's own leave — in-call 0, then bye, then the connection is
// closed.
void CheckTornDown(const Fixture& f, size_t connIndex, const std::string& label) {
    const Json::Value st = f.adapter.CallStatus();
    check(!st["in_call"].asBool() && st["room"].asString().empty(),
          label + ": CallStatus shows no call (in_call false, room empty)");
    const auto conns = f.ws.Conns();
    if (conns.size() <= connIndex) {
        check(false, label + ": signaling connection " + std::to_string(connIndex) +
                         " was never made");
        return;
    }
    const auto& conn = conns[connIndex];
    check(!conn.tail.empty(),
          label + ": the connection is closed (close frame or EOF seen by the "
                  "signaling server)");
    std::string saw;
    for (const auto& t : conn.texts) saw += " " + StrAt(Parse(t), "type") + ";";
    if (conn.texts.size() != 4) {
        check(false, label + ": wire is hello, room, in-call 0, bye (got " +
                          std::to_string(conn.texts.size()) + " text frames:" + saw + ")");
        return;
    }
    check(true, label + ": wire is hello, room, in-call 0, bye");
    const Json::Value incall = Parse(conn.texts[2]);
    check(StrAt(incall, "type") == "internal" &&
              IntAt(incall["internal"]["incall"], "incall", -1) == 0,
          label + ": the in-call flags are cleared (0) on the wire first");
    check(StrAt(Parse(conn.texts[3]), "type") == "bye",
          label + ": then the graceful bye");
}

// ---------------------------------------------------------------------------
// Scenarios
// ---------------------------------------------------------------------------

// The Dec 2 2026 failure: Talk answers the call join with 404. Before the
// fix the adapter logged a warning and reported "Call joined".
void ScenarioRefused(Fixture& f) {
    std::cout << "\n-- the call join is refused (HTTP 404): the join fails and "
                 "the seat is torn down\n";
    f.ocs.callJoinStatus = 404;
    const size_t base = f.ocs.Requests().size();
    const size_t connIndex = f.ws.Conns().size();
    const int n = f.ocs.roomJoins.load() + 1;

    const JoinOutcome out = RunJoin(f, "room404");
    check(!out.joined, "404: call.join reports failure");
    check(Has(out.error, "call join failed: Talk REST joinCall returned HTTP 404"),
          "404: the error names the step and the status: " + out.error);

    const auto reqs = Since(f, base);
    if (CheckRestTriple(reqs, "room404", "404")) {
        CheckCallJoin(reqs[2], n, "404 call join");
    }

    check(Has(out.log, "[ERROR] [calls] REST joinCall failed (HTTP 404)"),
          "404: error-level log line carrying the status");
    check(!Has(out.log, "Call joined"),
          "404: no 'Call joined' for a seat that is only in the room");
    check(!Has(out.log, "stays room-only"), "404: the room-only warning is gone");
    check(!Has(out.log, kSecret), "404: no cookie value in the log");
    check(!Has(out.log, kPassword), "404: the app password is not in the log");

    check(WaitForClose(f, connIndex), "404: the connection was closed after the refusal");
    CheckTornDown(f, connIndex, "404");
}

void ScenarioAccepted(Fixture& f) {
    std::cout << "\n-- the call join succeeds (HTTP 200): the seat is in the call\n";
    f.ocs.callJoinStatus = 200;
    const size_t base = f.ocs.Requests().size();
    const size_t connIndex = f.ws.Conns().size();
    const int n = f.ocs.roomJoins.load() + 1;

    const JoinOutcome out = RunJoin(f, "room200");
    check(out.joined, "200: call.join reports success" +
                          (out.error.empty() ? std::string() : " — " + out.error));

    const auto reqs = Since(f, base);
    if (CheckRestTriple(reqs, "room200", "200")) {
        check(!reqs[0].headers.count("cookie"),
              "200: no Cookie header on the settings request");
        check(!reqs[1].headers.count("cookie"),
              "200: no Cookie header on the room join — it is the request that "
              "creates them");
        CheckCallJoin(reqs[2], n, "200 call join");
        check(!Has(Header(reqs[2], "cookie"), kSecret + "settingsOnly"),
              "200: a cookie only the settings response set is not forwarded");
    }

    const Json::Value st = f.adapter.CallStatus();
    check(st["in_call"].asBool() && st["room"].asString() == "room200" &&
              st["state"].asString() == "Joined",
          "200: CallStatus = in call, room room200, signaling Joined");

    const auto conns = f.ws.Conns();
    if (conns.size() != connIndex + 1) {
        check(false, "200: one signaling connection for the join (got " +
                         std::to_string(conns.size() - connIndex) + ")");
    } else {
        const auto& c = conns[connIndex];
        check(Has(c.upgrade, "GET /standalone-signaling/spreed HTTP/1.1"),
              "200: the signaling join goes to the settings' server + /spreed (unchanged)");
        check(HeaderValue(c.upgrade, "cookie").empty() &&
                  !Has(Lower(c.upgrade), Lower(kSecret)),
              "200: no Cookie header, no cookie value on the WebSocket handshake");
        if (c.texts.size() != 2) {
            check(false, "200: signaling wire is hello, then room (got " +
                             std::to_string(c.texts.size()) + " text frames)");
        } else {
            const Json::Value hello = Parse(c.texts[0]);
            check(StrAt(hello, "type") == "hello" &&
                      StrAt(hello["hello"], "version") == "2.0" &&
                      StrAt(hello["hello"]["auth"], "type") == "client" &&
                      StrAt(hello["hello"]["auth"]["params"], "token") == kHelloToken &&
                      StrAt(hello["hello"]["auth"], "url") == f.baseUrl,
                  "200: signaling hello is the hello-v2 seat auth (token + backend url "
                      "from settings)");
            const Json::Value room = Parse(c.texts[1]);
            check(StrAt(room, "type") == "room" &&
                      StrAt(room["room"], "roomid") == "room200" &&
                      StrAt(room["room"], "sessionid") == RoomSession(n),
                  "200: the signaling join is pinned to the REST room session");
        }
    }

    check(Has(out.log, "Call entered via REST joinCall (flags=3, 4 cookies)"),
          "200: log says the call was entered, with the cookie count");
    check(Has(out.log, "Call joined: room200"),
          "200: log says Call joined — and only now");
    check(!Has(out.log, "[ERROR]"), "200: no error-level line");
    check(!Has(out.log, kSecret), "200: no cookie value in the log");
    check(!Has(out.log, kPassword), "200: the app password is not in the log");

    std::string err;
    check(f.adapter.LeaveCall(&err),
          "200: call.leave succeeds" + (err.empty() ? std::string() : " — " + err));
    check(WaitForClose(f, connIndex), "200: the leave closed the signaling connection");
    CheckTornDown(f, connIndex, "200 leave");
}

// A failed join must not wedge the seat, and its cookies must not leak
// into the next call.
void ScenarioReusableSeat(Fixture& f) {
    std::cout << "\n-- after a refused call join the seat is reusable; the next "
                 "join sends only its own room join's cookies\n";
    f.ocs.callJoinStatus = 404;
    const size_t connA = f.ws.Conns().size();
    const int nA = f.ocs.roomJoins.load() + 1;
    const JoinOutcome first = RunJoin(f, "roomA");
    check(!first.joined, "reuse: the first join is refused");
    check(WaitForClose(f, connA), "reuse: the failed join's connection closed");
    CheckTornDown(f, connA, "reuse (failed join)");

    f.ocs.callJoinStatus = 200;
    const size_t base = f.ocs.Requests().size();
    const size_t connB = f.ws.Conns().size();
    const int nB = f.ocs.roomJoins.load() + 1;
    const JoinOutcome second = RunJoin(f, "roomB");
    check(second.joined, "reuse: the next join is not refused as 'already in a call'" +
                             (second.error.empty() ? std::string()
                                                   : " — " + second.error));
    const auto reqs = Since(f, base);
    if (CheckRestTriple(reqs, "roomB", "reuse")) {
        const std::string cookie = Header(reqs[2], "cookie");
        check(nB != nA && cookie == ExpectedCookieHeader(nB),
              "reuse: the next call join carries its own room join's cookies (got: " +
                  cookie + ")");
        check(!Has(cookie, kSecret + "passphrase" + std::to_string(nA)),
              "reuse: none of the failed join's cookie values is resent");
    }

    std::string err;
    check(f.adapter.LeaveCall(&err), "reuse: call.leave succeeds");
    check(WaitForClose(f, connB), "reuse: the leave closed the connection");
    CheckTornDown(f, connB, "reuse leave");
}

// No cookies from the room join: no Cookie header at all — never an
// empty one.
void ScenarioNoCookies(Fixture& f) {
    std::cout << "\n-- a room join that sets no cookies: no Cookie header is sent\n";
    f.ocs.callJoinStatus = 200;
    f.ocs.roomJoinSetsCookies = false;
    const size_t base = f.ocs.Requests().size();
    const size_t connIndex = f.ws.Conns().size();

    const JoinOutcome out = RunJoin(f, "roombare");
    f.ocs.roomJoinSetsCookies = true;
    check(out.joined, "no cookies: the join completes when Talk answers 200" +
                          (out.error.empty() ? std::string() : " — " + out.error));
    const auto reqs = Since(f, base);
    if (CheckRestTriple(reqs, "roombare", "no cookies")) {
        check(!reqs[2].headers.count("cookie"),
              "no cookies: the call join has no Cookie header (never an empty one)");
    }

    std::string err;
    check(f.adapter.LeaveCall(&err), "no cookies: call.leave succeeds");
    check(WaitForClose(f, connIndex), "no cookies: the leave closed the connection");
    CheckTornDown(f, connIndex, "no cookies leave");
}

// No answer at all: status 0 is a transport verdict, and the join still
// fails — with the cause named.
void ScenarioTransportFailure(Fixture& f) {
    std::cout << "\n-- the call join gets no answer: the join fails with the cause "
                 "named\n";
    f.ocs.dropCallJoin = true;
    const size_t connIndex = f.ws.Conns().size();
    const JoinOutcome out = RunJoin(f, "roomdrop");
    f.ocs.dropCallJoin = false;
    check(!out.joined, "no answer: call.join reports failure");
    check(Has(out.error, "call join failed: Talk REST joinCall returned HTTP 0 - ") &&
              Has(out.error, "HTTP request failed:"),
          "no answer: the error names status 0 and the transport cause: " + out.error);
    check(Has(out.log, "[ERROR] [calls] REST joinCall failed (HTTP 0 - HTTP request failed:"),
          "no answer: error-level log line with status 0 and the cause");
    check(!Has(out.log, "Call joined"), "no answer: no 'Call joined'");
    check(WaitForClose(f, connIndex), "no answer: the connection was closed");
    CheckTornDown(f, connIndex, "no answer");
}

} // namespace

// #369: the default for join_policy. A channel that sets no policy must
// not auto-join a ring, not even its owner's: exposure is set explicitly.
// The second fixture is the control, the same owner with auto_owner set,
// and shows that this path can join at all.
void ScenarioDefaultJoinPolicy() {
    const std::string other = "another-seat";
    std::cout << "\n-- join_policy default: no policy set -> the owner's ring "
                 "is not auto-joined\n";
    {
        Fixture f{nullptr, {kUser}};
        if (!f.started) {
            check(false, "default: fixture up without a join_policy key — " +
                             f.startError);
            return;
        }
        const size_t base = f.ocs.Requests().size();
        const size_t conns = f.ws.Conns().size();

        const JoinOutcome out = RunAutoJoin(f, "roomDefault", kUser);
        check(!out.joined, "default: TryAutoJoin declines the owner's ring");
        check(f.ocs.Requests().size() == base,
              "default: no request reached the server (got " +
                  std::to_string(f.ocs.Requests().size() - base) + ")");
        check(f.ws.Conns().size() == conns,
              "default: no signaling connection was opened");
        const Json::Value st = f.adapter.CallStatus();
        check(!st["in_call"].asBool(), "default: CallStatus reports no call");
        check(Has(out.log, "Ring from the owner (" + kUser + ")") &&
                  Has(out.log, "policy manual requires call.join"),
              "default: the log names the ringer and the policy that declined");

        // Counted from after the owner's ring, so this check fails only
        // for its own reason.
        const size_t afterOwner = f.ocs.Requests().size();
        const JoinOutcome otherOut = RunAutoJoin(f, "roomDefault", other);
        check(!otherOut.joined && f.ocs.Requests().size() == afterOwner,
              "default: a ring from anyone else is declined the same way");
        check(Has(otherOut.log, "Ring from a non-owner (" + other + ")"),
              "default: the log says the ringer is not the owner");
    }

    std::cout << "\n-- join_policy default: the control, auto_owner set -> the "
                 "owner's ring is auto-joined\n";
    {
        Fixture f{"auto_owner", {kUser}};
        if (!f.started) {
            check(false, "default control: fixture up with auto_owner — " +
                             f.startError);
            return;
        }
        const size_t base = f.ocs.Requests().size();
        const size_t connIndex = f.ws.Conns().size();

        const JoinOutcome out = RunAutoJoin(f, "roomOwner", kUser);
        check(out.joined, "control: TryAutoJoin joins the owner's ring");
        check(f.ocs.Requests().size() > base,
              "control: the join reached the server (got " +
                  std::to_string(f.ocs.Requests().size() - base) +
                  " requests)");
        const Json::Value st = f.adapter.CallStatus();
        check(st["in_call"].asBool() && st["room"].asString() == "roomOwner" &&
                  st["state"].asString() == "Joined",
              "control: CallStatus = in call, room roomOwner, signaling Joined");
        check(Has(out.log, "Call joined: roomOwner"),
              "control: log says Call joined");
        check(!Has(out.log, "[ERROR]"), "control: no error-level line");
        check(!Has(out.log, kPassword) && !Has(out.log, kSecret),
              "control: no app password, no cookie value in the log");

        std::string err;
        check(f.adapter.LeaveCall(&err),
              "control: call.leave succeeds" +
                  (err.empty() ? std::string() : " — " + err));
        check(WaitForClose(f, connIndex),
              "control: the leave closed the signaling connection");

        const size_t afterLeave = f.ocs.Requests().size();
        const JoinOutcome otherOut = RunAutoJoin(f, "roomOther", other);
        check(!otherOut.joined && f.ocs.Requests().size() == afterLeave,
              "control: auto_owner still declines a ring from anyone else");
    }
}

// A calls config carrying only the relay keys given ("" leaves a key out).
Json::Value RelayConfig(const std::string& server, const std::string& user,
                        const std::string& password) {
    Json::Value v(Json::objectValue);
    if (!server.empty()) v["turn_server"] = server;
    if (!user.empty()) v["turn_user"] = user;
    if (!password.empty()) v["turn_password"] = password;
    return v;
}

// One entry of Talk's turnservers list, as Talk sends it (#361): the
// relay's URLs and the pair minted for that request.
Json::Value TurnEntry(const std::vector<std::string>& urls,
                      const std::string& user,
                      const std::string& credential) {
    Json::Value entry(Json::objectValue);
    entry["urls"] = Json::Value(Json::arrayValue);
    for (const auto& url : urls) entry["urls"].append(url);
    entry["username"] = user;
    entry["credential"] = credential;
    return entry;
}

// The relay pair for a call (#361). A pair staged by hand in the config
// has two ways to die — it expires a day after it was minted, and a
// restart drops turn_password — and an empty password is what killed the
// daemon on every join: libnice's credential hash faults on it at the
// first TURN 401. Talk is the relay's doorman: every signaling/settings
// answer carries a fresh pair in `turnservers`, and the seat already
// fetches that answer for its hello token. So the pair is read there,
// once per join, and kept for the call only — never in the config, never
// in a log line. The config pair stays as the fallback: a relay Talk
// does not list, and the internal lane, which has no settings answer.
void ScenarioRelayPairPerJoin() {
    // Nothing listens at port 1 on loopback, and no join here reaches a
    // peer connection (the fake signaling server sends no offer), so no
    // relay is ever contacted.
    const std::string kTurn = "127.0.0.1:1";
    const std::string kTurnUser = "seat-turn";
    const std::string kTurnPassword = "not-a-real-turn-password";
    // The pair Talk minted for a request; the username is Talk's
    // composite "<expiry>:<session>". Both carry the log marker.
    const std::string kMintedUser = "1900000000:SECRETminteduser";
    const std::string kMintedPassword = "SECRETmintedpassword";
    const std::string kListed = "turn:" + kTurn + "?transport=udp";
    // Talk's turnservers list with one relay in it.
    const auto talkLists = [&](const std::string& url) {
        Json::Value list(Json::arrayValue);
        list.append(TurnEntry({url}, kMintedUser, kMintedPassword));
        return list;
    };
    const std::string kFromTalk =
        "Relay credentials for this call: minted by Talk";
    const std::string kFromConfig =
        "Relay credentials for this call: from the channel config";
    const std::string kGapPass =
        "turn_server is configured but turn_password is empty";
    const std::string kGapUser =
        "turn_server is configured but turn_user is empty";
    const std::string kGapBoth =
        "turn_server is configured but turn_user, turn_password are empty";
    const std::string kNoPairFromTalk =
        ", and Talk's settings carry no relay credentials for this server";
    const std::string kWaysOut =
        "Stage both turn_user and turn_password again, name a relay that "
        "Talk lists, or remove turn_server.";

    // A join that must go through and say where its relay pair came from:
    // `sourceLine` is in the log and `otherLine` is not, no pair is in the
    // log, and the leave closes the connection.
    const auto joinsWithPair = [&](Fixture& f, const std::string& room,
                                   const std::string& sourceLine,
                                   const std::string& otherLine,
                                   const std::string& label) {
        f.ocs.callJoinStatus = 200;
        const size_t connIndex = f.ws.Conns().size();
        const JoinOutcome out = RunJoin(f, room);
        check(out.joined, label + ": call.join reports success" +
                              (out.error.empty() ? std::string()
                                                 : " — " + out.error));
        check(Has(out.log, sourceLine) && !Has(out.log, otherLine),
              label + ": the log says where the pair came from — " + sourceLine);
        check(Has(out.log, "Call joined: " + room),
              label + ": the seat is in the call");
        check(!Has(out.log, "[ERROR]"), label + ": no error-level line");
        check(!Has(out.log, kSecret) && !Has(out.log, kTurnPassword) &&
                  !Has(out.log, kMintedPassword) && !Has(out.log, kPassword),
              label + ": neither pair, nor any cookie value, is in the log");
        std::string err;
        check(f.adapter.LeaveCall(&err),
              label + ": call.leave succeeds" +
                  (err.empty() ? std::string() : " — " + err));
        check(WaitForClose(f, connIndex),
              label + ": the leave closed the signaling connection");
    };

    // A join that must be refused: no usable pair for the relay. The
    // settings answer was read — that is one request — and nothing else
    // left the seat: no room join, so no session is left behind.
    const auto refusesJoin = [&](Fixture& f, const std::string& label,
                                 const std::string& situation) {
        const size_t base = f.ocs.Requests().size();
        const size_t conns = f.ws.Conns().size();
        const int roomJoins = f.ocs.roomJoins.load();
        const JoinOutcome out = RunJoin(f, "roomNoPair");
        check(!out.joined, label + ": call.join reports failure");
        check(Has(out.error, "call join refused: " + situation) &&
                  Has(out.error, kWaysOut),
              label + ": the error names the situation and the operator's "
                      "ways out — " + out.error);
        const auto reqs = Since(f, base);
        std::string saw;
        for (const auto& r : reqs) saw += " " + r.method + " " + r.path + ";";
        check(reqs.size() == 1 && reqs[0].method == "GET" &&
                  reqs[0].path == kSettingsPath,
              label + ": only the settings request reached the server (got " +
                  std::to_string(reqs.size()) + ":" + saw + ")");
        check(f.ocs.roomJoins.load() == roomJoins,
              label + ": no room join, so no session is left behind");
        check(f.ws.Conns().size() == conns,
              label + ": no signaling connection was opened");
        check(!f.adapter.CallStatus()["in_call"].asBool(),
              label + ": CallStatus reports no call");
        check(Has(out.log, "[ERROR] [calls] Call join refused: " + situation),
              label + ": error-level log line naming the situation");
        check(!Has(out.log, kPassword) && !Has(out.log, kSecret) &&
                  !Has(out.log, kTurnPassword) && !Has(out.error, kSecret),
              label + ": no password or cookie value in the log or the error");
    };

    std::cout << "\n-- turn_server set and no pair left in the config (a restart "
                 "dropped it): the join takes the pair Talk minted\n";
    {
        LogCapture startLog;
        Fixture f{"manual", {}, RelayConfig(kTurn, "", "")};
        const std::string startOut = startLog.str();
        if (!f.started) {
            check(false, "minted: fixture up — " + f.startError);
            return;
        }
        // The lane takes its pair from Talk: an incomplete config pair is
        // nothing to warn about at Start.
        check(!Has(startOut, "turn_server is configured but"),
              "minted: Start raises no relay warning on the public lane" +
                  (Has(startOut, "turn_server is configured but")
                       ? " — Start logged: " + startOut
                       : std::string()));
        f.ocs.SetTurnServers(talkLists(kListed));
        joinsWithPair(f, "roomMinted", kFromTalk, kFromConfig, "minted");
    }

    std::cout << "\n-- turn_server set and an older pair still in the config: "
                 "Talk's pair wins (it is the fresh one)\n";
    {
        Fixture f{"manual", {}, RelayConfig(kTurn, kTurnUser, kTurnPassword)};
        if (!f.started) {
            check(false, "both pairs: fixture up — " + f.startError);
            return;
        }
        f.ocs.SetTurnServers(talkLists(kListed));
        joinsWithPair(f, "roomBoth", kFromTalk, kFromConfig, "both pairs");
    }

    std::cout << "\n-- Talk lists no relay and the config pair is complete: the "
                 "config pair is used\n";
    {
        Fixture f{"manual", {}, RelayConfig(kTurn, kTurnUser, kTurnPassword)};
        if (!f.started) {
            check(false, "config pair: fixture up — " + f.startError);
            return;
        }
        joinsWithPair(f, "roomConfigPair", kFromConfig, kFromTalk,
                      "config pair");
    }

    std::cout << "\n-- Talk names the relay under another name for the same "
                 "machine: still Talk's pair\n";
    {
        // Two names of this machine on any Linux; the selection resolves
        // both to see that they share an address.
        Fixture f{"manual", {}, RelayConfig("localhost:1", "", "")};
        if (!f.started) {
            check(false, "other name: fixture up — " + f.startError);
            return;
        }
        f.ocs.SetTurnServers(talkLists("turn:127.0.0.1:3478?transport=udp"));
        joinsWithPair(f, "roomOtherName", kFromTalk, kFromConfig, "other name");
    }

    std::cout << "\n-- no relay configured: what Talk lists changes nothing\n";
    {
        Fixture f;
        if (!f.started) {
            check(false, "no relay: fixture up — " + f.startError);
            return;
        }
        f.ocs.SetTurnServers(talkLists(kListed));
        f.ocs.callJoinStatus = 200;
        const size_t connIndex = f.ws.Conns().size();
        const JoinOutcome out = RunJoin(f, "roomNoRelay");
        check(out.joined, "no relay: call.join reports success" +
                              (out.error.empty() ? std::string()
                                                 : " — " + out.error));
        check(!Has(out.log, kFromTalk) && !Has(out.log, kFromConfig) &&
                  !Has(out.log, "[ERROR]"),
              "no relay: no relay line and no error — the seat uses no relay "
              "it was not configured for");
        check(!Has(out.log, kSecret) && !Has(out.log, kMintedPassword),
              "no relay: no cookie value or minted pair in the log");
        std::string err;
        check(f.adapter.LeaveCall(&err),
              "no relay: call.leave succeeds" +
                  (err.empty() ? std::string() : " — " + err));
        check(WaitForClose(f, connIndex),
              "no relay: the leave closed the signaling connection");
    }

    std::cout << "\n-- Talk lists no relay and the config pair is incomplete: "
                 "the join is refused after the settings answer, before the "
                 "room join\n";
    {
        struct Case {
            const char* label;
            Json::Value config;
            const std::string* gap;
        };
        const Case cases[] = {
            {"no password", RelayConfig(kTurn, kTurnUser, ""), &kGapPass},
            {"no user", RelayConfig(kTurn, "", kTurnPassword), &kGapUser},
            {"neither", RelayConfig(kTurn, "", ""), &kGapBoth},
        };
        for (const auto& c : cases) {
            const std::string label(c.label);
            Fixture f{"manual", {}, c.config};
            if (!f.started) {
                check(false, label + ": fixture up — " + f.startError);
                return;
            }
            refusesJoin(f, label, *c.gap);
        }
    }

    std::cout << "\n-- Talk lists a relay that is not the configured one: its "
                 "pair is not borrowed\n";
    {
        Fixture f{"manual", {}, RelayConfig(kTurn, kTurnUser, "")};
        if (!f.started) {
            check(false, "other relay: fixture up — " + f.startError);
            return;
        }
        f.ocs.SetTurnServers(talkLists("turn:127.0.0.2:3478?transport=udp"));
        refusesJoin(f, "other relay", kGapPass + kNoPairFromTalk);
    }

    std::cout << "\n-- Talk lists the configured relay with an empty credential: "
                 "that entry is not usable\n";
    {
        Fixture f{"manual", {}, RelayConfig(kTurn, "", "")};
        if (!f.started) {
            check(false, "half from Talk: fixture up — " + f.startError);
            return;
        }
        Json::Value list(Json::arrayValue);
        list.append(TurnEntry({kListed}, kMintedUser, ""));
        f.ocs.SetTurnServers(list);
        refusesJoin(f, "half from Talk", kGapBoth + kNoPairFromTalk);
    }

    // The internal lane hellos straight at the signaling server (HMAC, no
    // settings answer): its pair is the config's. Start says when that is
    // incomplete, and the join is refused before any request leaves the
    // seat — the gate of PR #376, kept for this lane. The fixture's fake
    // stands in for the signaling server: a join that gets past the gate
    // lands on it and fails the WebSocket handshake there.
    const auto internalConfig = [&](const std::string& user,
                                    const std::string& password) {
        Json::Value v = RelayConfig(kTurn, user, password);
        v["auth_mode"] = "internal";
        v["server_url"] = "{base}/standalone-signaling";
        v["backend_url"] = "{base}";
        v["internal_secret"] = "not-a-real-internal-secret";
        return v;
    };
    const std::string kWarnTail =
        " — call joins will be refused until the TURN credentials are staged "
        "or turn_server is removed";

    std::cout << "\n-- internal lane, config pair incomplete: Start warns, and "
                 "the join is refused before any request leaves the seat\n";
    {
        LogCapture startLog;
        Fixture f{"manual", {}, internalConfig(kTurnUser, "")};
        const std::string startOut = startLog.str();
        if (!f.started) {
            check(false, "internal: fixture up — " + f.startError);
            return;
        }
        const bool warned = Has(startOut, "[WARN] [calls] " + kGapPass + kWarnTail);
        check(warned, "internal: Start warns that joins will be refused" +
                          (warned ? std::string() : " — Start logged: " + startOut));
        const size_t base = f.ocs.Requests().size();
        const JoinOutcome out = RunJoin(f, "roomInternal");
        check(!out.joined, "internal: call.join reports failure");
        check(Has(out.error, "call join refused: " + kGapPass) &&
                  Has(out.error, "The channel's operator needs to stage the TURN "
                                 "credentials again or remove turn_server."),
              "internal: the error names the gap and the operator's two ways "
                      "out — " + out.error);
        check(f.ocs.Requests().size() == base,
              "internal: no request left the seat (got " +
                  std::to_string(f.ocs.Requests().size() - base) + ")");
        check(!f.adapter.CallStatus()["in_call"].asBool(),
              "internal: CallStatus reports no call");
        check(Has(out.log, "[ERROR] [calls] Call join refused: " + kGapPass),
              "internal: error-level log line naming the gap");
        check(!Has(out.log, kPassword) && !Has(out.log, kSecret) &&
                  !Has(out.log, kTurnPassword),
              "internal: no password or cookie value in the log");
    }

    std::cout << "\n-- internal lane, config pair complete: no warning, and the "
                 "join takes the config pair past the gate\n";
    {
        LogCapture startLog;
        Fixture f{"manual", {}, internalConfig(kTurnUser, kTurnPassword)};
        const std::string startOut = startLog.str();
        if (!f.started) {
            check(false, "internal ok: fixture up — " + f.startError);
            return;
        }
        check(!Has(startOut, "turn_server is configured but"),
              "internal ok: no incomplete-relay warning at Start");
        const size_t base = f.ocs.Requests().size();
        const JoinOutcome out = RunJoin(f, "roomInternalOk");
        check(Has(out.log, kFromConfig) && !Has(out.log, kFromTalk),
              "internal ok: the log says the pair is the config's");
        check(f.ocs.Requests().size() > base,
              "internal ok: a request reached the signaling server, so the "
              "gate let the join through (got " +
                  std::to_string(f.ocs.Requests().size() - base) + ")");
        check(!out.joined && Has(out.error, "signaling join failed"),
              "internal ok: what stops the join is the handshake against the "
              "fake, not the relay — " + out.error);
        check(!Has(out.log, kTurnPassword) && !Has(out.log, kPassword) &&
                  !Has(out.log, kSecret),
              "internal ok: no password in the log");
        check(!f.adapter.CallStatus()["in_call"].asBool(),
              "internal ok: the failed join left no call behind");
    }
}

// The pair a join selected is the pair the media stack is handed
// (#361). The fake signaling server answers the room join and then
// delivers a publisher's offer, so the offer handler runs for real on
// the signaling thread: it builds the peer connection from the pair the
// call holds and logs where that pair came from — never the pair. The
// marker frame follows the offer; its own log line says the offer
// handler has returned, so the leave cannot overtake it. What libnice
// then does with the pair needs a relay on the wire: one real call.
void ScenarioRelayPairReachesSubscription() {
    // Nothing listens at port 1 on loopback: the relay entries are built
    // and every attempt to reach them is refused at once.
    const std::string kTurn = "127.0.0.1:1";
    const std::string kTurnUser = "seat-turn";
    const std::string kTurnPassword = "not-a-real-turn-password";
    // Talk's pair for the request; both halves carry the log marker.
    const std::string kMintedUser = "1900000000:SECRETminteduser";
    const std::string kMintedPassword = "SECRETmintedpassword";
    const std::string kSubscription =
        "Subscription to " + kPublisherShort +
        ": relay over UDP and TCP, credentials ";
    const std::string kFromTalk = "minted by Talk for this call";
    const std::string kFromConfig = "from the channel config";
    const std::string kWithoutRelay = "built WITHOUT the relay";

    struct Case {
        const char* label;
        Json::Value config;          // the channel's relay keys
        bool talkLists;              // Talk's answer names the relay
        const std::string* source;   // what the subscription line says
    };
    const Case cases[] = {
        {"minted pair", RelayConfig(kTurn, "", ""), true, &kFromTalk},
        {"both pairs", RelayConfig(kTurn, kTurnUser, kTurnPassword), true,
         &kFromTalk},
        {"config pair", RelayConfig(kTurn, kTurnUser, kTurnPassword), false,
         &kFromConfig},
    };
    for (const auto& c : cases) {
        const std::string label(c.label);
        Fixture f{"manual", {}, c.config};
        if (!f.started) {
            check(false, label + ": fixture up — " + f.startError);
            return;
        }
        if (c.talkLists) {
            Json::Value list(Json::arrayValue);
            list.append(TurnEntry({"turn:" + kTurn + "?transport=udp"},
                                  kMintedUser, kMintedPassword));
            f.ocs.SetTurnServers(list);
        }
        f.ocs.callJoinStatus = 200;
        f.ws.OfferAfterRoom();
        const size_t connIndex = f.ws.Conns().size();
        std::string log;
        std::string error;
        bool joined = false;
        bool handled = false;
        {
            // The offer is handled on the signaling thread, so its lines
            // arrive after JoinCall returns: a capture that can be read
            // while it is written to.
            SharedLogCapture capture;
            joined = f.adapter.JoinCall("roomOffer", &error);
            handled = WaitUntil([&] { return Has(capture.str(), kMarkerLine); });
            log = capture.str();
        }
        check(joined, label + ": call.join reports success" +
                              (error.empty() ? std::string() : " — " + error));
        check(handled, label + ": the offer was handled while the call lasted" +
                             (handled ? std::string() : " — log: " + log));
        check(Has(log, kSubscription + *c.source),
              label + ": the subscription is built with the call's pair — " +
                  kSubscription + *c.source);
        check(!Has(log, kSubscription +
                        (c.source == &kFromTalk ? kFromConfig : kFromTalk)) &&
                  !Has(log, kWithoutRelay) && !Has(log, "[ERROR]"),
              label + ": no other pair, and no error-level line");
        check(!Has(log, kSecret) && !Has(log, kTurnPassword) &&
                  !Has(log, kPassword),
              label + ": neither pair, nor any cookie value, is in the log");
        std::string err;
        check(f.adapter.LeaveCall(&err),
              label + ": call.leave succeeds" +
                  (err.empty() ? std::string() : " — " + err));
        check(WaitForClose(f, connIndex),
              label + ": the leave closed the signaling connection");
    }
}

// ---------------------------------------------------------------------------
// #338: the hub will not have the seat's publisher
// ---------------------------------------------------------------------------

// The `message.data` of a session-message frame, or null.
Json::Value MessageData(const Json::Value& frame) {
    if (!frame.isObject() || !frame.isMember("message") ||
        !frame["message"].isObject()) {
        return Json::Value();
    }
    return frame["message"]["data"];
}

// The frames by which the seat offered its own publisher.
std::vector<Json::Value> PublisherOffers(const SignalingFake::Conn& conn) {
    std::vector<Json::Value> offers;
    for (const auto& text : conn.texts) {
        const Json::Value frame = Parse(text);
        if (StrAt(frame, "type") == "message" &&
            StrAt(MessageData(frame), "type") == "offer") {
            offers.push_back(frame);
        }
    }
    return offers;
}

// The types of a connection's text frames, in order, as CheckTornDown
// prints them: " hello; room;".
std::string WireTypes(const SignalingFake::Conn& conn) {
    std::string saw;
    for (const auto& text : conn.texts)
        saw += " " + StrAt(Parse(text), "type") + ";";
    return saw;
}

// #338: how many times the seat asked the publisher for its offer, as
// the server saw it: `requestoffer` messages addressed to that session.
size_t OfferRequestsTo(const SignalingFake::Conn& conn,
                       const std::string& sid) {
    size_t n = 0;
    for (const auto& text : conn.texts) {
        const Json::Value f = Parse(text);
        if (StrAt(f, "type") != "message") continue;
        if (StrAt(f["message"]["recipient"], "sessionid") != sid) continue;
        if (StrAt(f["message"]["data"], "type") == "requestoffer") ++n;
    }
    return n;
}

// #338: `say` needs a publisher the hub has. When the hub refuses the
// seat's offer, the join still stands (the seat listens without a
// publisher), and `say` fails at once with the hub's own words rather than
// after a whole publisher wait. The refused build is not reused: each `say`
// builds the publisher again, and the hub refuses that one too.
void ScenarioSayOfferRefused() {
    std::cout << "\n-- #338: the hub refuses the seat's offer: say fails at "
                 "once, by name\n";
    // Nothing listens at port 1 on loopback: a say that got as far as
    // text-to-speech would fail there, under another name.
    Json::Value extra(Json::objectValue);
    extra["tts_url"] = "http://127.0.0.1:1/tts";
    const std::string phrase = "A phrase the hub will not carry";
    const std::string refused = "the hub refused the seat's offer (" +
                                kRefusalCode + ": " + kRefusalMessage + ")";
    Fixture f{"manual", {}, extra};
    if (!f.started) {
        check(false, "refused: fixture up — " + f.startError);
        return;
    }
    f.ws.RefuseOffers();
    f.ocs.callJoinStatus = 200;
    const size_t connIndex = f.ws.Conns().size();

    bool joined = false;
    bool handled = false;
    std::string log;
    std::string error;
    {
        // The offer goes out and its refusal comes back on other threads,
        // so their lines arrive after JoinCall returns: a capture that can
        // be read while it is written to. The marker follows the refusal
        // (frames are handled in order on one thread), so this line says
        // the refusal was handled to the end.
        SharedLogCapture capture;
        joined = f.adapter.JoinCall("roomRefused", &error);
        handled = WaitUntil([&] { return Has(capture.str(), kMarkerLine); });
        log = capture.str();
    }
    check(joined, "refused: call.join reports success — the seat listens "
                  "without a publisher" +
                      (error.empty() ? std::string() : " — " + error));
    check(handled, "refused: the seat's offer went out, and the hub's "
                   "refusal was handled" +
                       (handled ? std::string() : " — log: " + log));
    check(Has(log, "Publisher offer built ("),
          "refused: the publisher was built at join, and offered");
    check(Has(log, "The hub refused the publisher's offer: " + kRefusalCode +
                       " - " + kRefusalMessage),
          "refused: the log names the hub's refusal");
    check(Has(log, "Publisher offering -> failed: " + refused),
          "refused: the publisher's stage is failed, with the hub's words" +
              (Has(log, "Publisher offering -> failed: " + refused)
                   ? std::string()
                   : " — stage lines: " + StageLines(log)));
    check(!Has(log, "Publisher not started at join"),
          "refused: the build itself started — the hub is what refused it");
    check(!Has(log, "[ERROR]"), "refused: no error-level line at join");
    check(!Has(log, kSecret) && !Has(log, kPassword),
          "refused: no cookie value in the log at join");

    {
        const auto conns = f.ws.Conns();
        if (conns.size() != connIndex + 1) {
            check(false, "refused: one signaling connection for the call (got " +
                             std::to_string(conns.size()) + ")");
        } else {
            const std::vector<Json::Value> offers =
                PublisherOffers(conns[connIndex]);
            check(offers.size() == 1,
                  "refused: the seat offered its publisher once at join");
            if (offers.size() == 1) {
                const Json::Value& offer = offers[0];
                const Json::Value data = MessageData(offer);
                check(StrAt(offer["message"]["recipient"], "sessionid") ==
                          "sigsess-" + std::to_string(connIndex),
                      "refused: the offer is addressed to the seat's own "
                      "session");
                check(StrAt(data, "type") == "offer" &&
                          StrAt(data, "roomType") == "video" &&
                          StrAt(data["payload"], "type") == "offer" &&
                          Has(StrAt(data["payload"], "sdp"), "m=audio"),
                      "refused: it is the publisher's offer — type, room type "
                      "and audio SDP");
                check(StartsWith(StrAt(data, "sid"), "animus-"),
                      "refused: the publisher speaks under its own session id");
            }
        }
    }

    // `say`: the refused build is given up, a new one offered and refused
    // in its turn — and the answer comes back with the refusal, not a
    // whole publisher wait later.
    bool said = false;
    double elapsed = 0;
    {
        SharedLogCapture capture;
        const auto start = std::chrono::steady_clock::now();
        said = f.adapter.SayCall(phrase, &error);
        elapsed = std::chrono::duration<double>(
                      std::chrono::steady_clock::now() - start)
                      .count();
        log = capture.str();
    }
    check(!said, "refused: say reports failure");
    check(Has(error, "the seat's publisher is down: " + refused),
          "refused: the error carries the hub's words — " + error);
    check(elapsed < 10.0,
          "refused: say returned at the refusal, not after a publisher wait "
          "(" + std::to_string(elapsed) + " s)");
    check(Has(log, "say: " + std::to_string(phrase.size()) + " characters"),
          "refused: the phrase got past preflight — it is the publisher "
          "that stopped it");
    check(Has(log, "The hub refused the publisher's offer: " + kRefusalCode +
                       " - " + kRefusalMessage),
          "refused: the publisher say built was refused as well");
    check(!Has(log, "audio-out: TTS refused"),
          "refused: nothing reached text-to-speech");
    check(!Has(log, "[ERROR]"), "refused: no error-level line during say");
    check(!Has(log, kSecret) && !Has(log, kPassword),
          "refused: no cookie value in the log during say");
    {
        const auto conns = f.ws.Conns();
        check(conns.size() == connIndex + 1 &&
                  PublisherOffers(conns[connIndex]).size() == 2,
              "refused: say did not reuse the refused build — a second "
              "offer is on the wire");
    }

    // A failed say releases the one-at-a-time flag: the next say is a
    // fresh attempt with the same answer, not "already speaking".
    {
        SharedLogCapture capture;
        said = f.adapter.SayCall(phrase, &error);
        log = capture.str();
    }
    check(!said && Has(error, refused) && !Has(error, "already speaking"),
          "refused: a second say is a fresh attempt with the same answer — " +
              error);
    check(Has(log, "The hub refused the publisher's offer: " + kRefusalCode +
                       " - " + kRefusalMessage),
          "refused: the hub refused the third build as well");

    check(f.adapter.LeaveCall(&error),
          "refused: call.leave succeeds" +
              (error.empty() ? std::string() : " — " + error));
    check(WaitForClose(f, connIndex),
          "refused: the leave closed the signaling connection");
    {
        const Json::Value st = f.adapter.CallStatus();
        check(!st["in_call"].asBool() && st["room"].asString().empty(),
              "refused: CallStatus shows no call after the leave");
        const auto conns = f.ws.Conns();
        if (conns.size() == connIndex + 1) {
            // Not CheckTornDown: it wants four frames, and the three
            // refused offers are on the wire between the room join and
            // the leave.
            const std::string wire = WireTypes(conns[connIndex]);
            check(wire ==
                      " hello; room; message; message; message; internal; bye;",
                  "refused: the wire is hello, room, three refused offers, "
                  "in-call 0, bye — got" + wire);
        }
    }
}

// #338: one ask per publisher. The join asks every in-call publisher for
// its offer, and so does every participants event. A live call on Dec 15
// 2026 showed what happened while the first offer was still on its way:
// nothing said "asked", so the second trigger asked again, the publisher
// built a second offer, the second one replaced a subscription that was
// still connecting, and the seat heard nothing for the whole call. The
// fake never delivers the offer here, so the seat stays in that waiting
// state for every trigger.
void ScenarioStatusCanSay() {
    std::cout << "\n-- #336: call.status says whether say would be accepted "
                 "now, and whether a phrase is in flight\n";
    // The hub neither refuses nor answers the seat's publisher offer, so a
    // say that passes preflight waits for the publisher. It holds the
    // one-at-a-time flag from that moment until it returns: the flag it
    // holds while its frames go out.
    Json::Value extra(Json::objectValue);
    extra["tts_url"] = "http://127.0.0.1:1/tts";
    const std::string phrase = "Held at the publisher wait";
    const std::string sayLine =
        "say: " + std::to_string(phrase.size()) + " characters";
    Fixture f{"manual", {}, extra};
    if (!f.started) {
        check(false, "can_say: fixture up — " + f.startError);
        return;
    }
    f.ocs.callJoinStatus = 200;
    const size_t connIndex = f.ws.Conns().size();
    std::string error;
    // What a check prints when the three flags are not as expected.
    const auto flags = [](const Json::Value& st) {
        const auto one = [&st](const char* key) {
            return std::string(key) +
                   (st.isMember(key) ? (st[key].asBool() ? " true" : " false")
                                     : " absent");
        };
        return one("in_call") + ", " + one("can_say") + ", " +
               one("speaking");
    };

    // tts_url is set, and there is no call: say would be refused.
    {
        const Json::Value st = f.adapter.CallStatus();
        check(!st["in_call"].asBool() && st.isMember("can_say") &&
                  !st["can_say"].asBool() && st.isMember("speaking") &&
                  !st["speaking"].asBool(),
              "can_say: tts_url set and no call — can_say false, speaking "
              "false, got " +
              flags(st));
    }

    bool joined = false;
    bool offered = false;
    {
        SharedLogCapture capture;
        joined = f.adapter.JoinCall("roomCanSay", &error);
        offered = WaitUntil(
            [&] { return Has(capture.str(), "Publisher offer built ("); });
    }
    check(joined, "can_say: call.join succeeds" +
                      (error.empty() ? std::string() : " — " + error));
    check(offered, "can_say: the seat's publisher was offered at join");

    // In a call with nothing in flight: say would be accepted. The
    // publisher is still `offering` here, and is no condition: say brings
    // it up, or waits for it, itself.
    {
        const Json::Value st = f.adapter.CallStatus();
        check(st["in_call"].asBool() && st["can_say"].asBool() &&
                  st.isMember("speaking") && !st["speaking"].asBool(),
              "can_say: in a call, nothing in flight — can_say true, "
              "speaking false, got " +
              flags(st));
    }

    // A say in flight, on its own thread: it takes the flag, passes
    // preflight, and waits for the publisher that never comes up.
    bool said = true;
    std::string sayError;
    bool entered = false;
    std::thread speaker;
    {
        // In place before the thread starts: the line is written as soon
        // as the flag is taken, and it is the thread's last line until the
        // call ends.
        SharedLogCapture capture;
        speaker = std::thread(
            [&] { said = f.adapter.SayCall(phrase, &sayError); });
        entered = WaitUntil([&] { return Has(capture.str(), sayLine); });
    }
    if (entered) {
        const Json::Value st = f.adapter.CallStatus();
        check(st["in_call"].asBool() && st.isMember("can_say") &&
                  !st["can_say"].asBool() && st.isMember("speaking") &&
                  st["speaking"].asBool(),
              "can_say: a say in flight — can_say false, speaking true, "
              "got " +
              flags(st));
        std::string second;
        check(!f.adapter.SayCall("A second phrase", &second) &&
                  Has(second, "already speaking"),
              "can_say: and say itself is refused while the phrase is in "
              "flight — " +
              second);
    } else {
        check(false, "can_say: the say never took the flag (no '" + sayLine +
                         "' line within 5 s)");
    }

    // The call's end releases the say, and the flag with it.
    check(f.adapter.LeaveCall(&error),
          "can_say: call.leave succeeds with a phrase held" +
              (error.empty() ? std::string() : " — " + error));
    if (speaker.joinable()) speaker.join();
    check(!said && Has(sayError, "the call ended while the publisher was "
                                 "coming up"),
          "can_say: the held say returned when the call ended — " + sayError);
    check(WaitForClose(f, connIndex),
          "can_say: the leave closed the signaling connection");
    {
        const Json::Value st = f.adapter.CallStatus();
        check(!st["in_call"].asBool() && st.isMember("can_say") &&
                  !st["can_say"].asBool() && st.isMember("speaking") &&
                  !st["speaking"].asBool(),
              "can_say: after the leave — can_say false, speaking false, "
              "got " +
              flags(st));
    }
}

void ScenarioOfferAskedOnce() {
    std::cout << "\n-- offer request: the publisher is asked once while its "
                 "offer is still on its way\n";
    Fixture f{"manual"};
    if (!f.started) {
        check(false, "offer request: fixture up — " + f.startError);
        return;
    }
    const size_t connIndex = f.ws.Conns().size();
    f.ws.PublisherEventsAfterRoom();
    std::string log;
    std::string error;
    bool joined = false;
    bool handled = false;
    size_t asked = 0;
    {
        // The events are handled on the signaling thread: a capture that
        // can be read while it is written to.
        SharedLogCapture capture;
        joined = f.adapter.JoinCall("roomAsk", &error);
        handled = WaitUntil([&] { return Has(capture.str(), kMarkerLine); });
        // Both events before the marker were handled to the end. An ask
        // the seat does send now is already on its way to the server:
        // wait for the first, then give a second time to get there.
        WaitUntil([&] {
            const auto conns = f.ws.Conns();
            return conns.size() > connIndex &&
                   OfferRequestsTo(conns[connIndex], kPublisherSid) >= 1;
        });
        std::this_thread::sleep_for(300ms);
        const auto conns = f.ws.Conns();
        if (conns.size() > connIndex)
            asked = OfferRequestsTo(conns[connIndex], kPublisherSid);
        log = capture.str();
    }
    check(joined, "offer request: call.join reports success" +
                      (error.empty() ? std::string() : " — " + error));
    check(handled, "offer request: the events were handled while the call lasted" +
                       (handled ? std::string() : " — log: " + log));
    check(Has(log, "Requesting offer from " + kPublisherShort),
          "offer request: the publisher is asked for its offer");
    check(asked == 1, "offer request: asked exactly once (the server saw " +
                          std::to_string(asked) + ")");
    check(!Has(log, "[ERROR]"), "offer request: no error-level line");
    check(!Has(log, kSecret) && !Has(log, kPassword),
          "offer request: no cookie value, no app password in the log");

    std::string leaveError;
    check(f.adapter.LeaveCall(&leaveError),
          "offer request: call.leave succeeds" +
              (leaveError.empty() ? std::string() : " — " + leaveError));
    check(WaitForClose(f, connIndex),
          "offer request: the leave closed the signaling connection");
}

// ---------------------------------------------------------------------------
// #338: the end of the seat's candidates (third real call, Dec 15 2026).
// The media server refuses a candidate that names no section, and the
// seat ended its candidates with exactly that: an empty string. It is
// the hub's own message now — what Talk's browsers send — read back
// here from the wire, on both legs.
// ---------------------------------------------------------------------------

// The frames of a connection that carry a `message` whose data is of a
// type, in wire order.
std::vector<Json::Value> FramesOf(const SignalingFake::Conn& conn,
                                  const char* type) {
    std::vector<Json::Value> out;
    for (const auto& text : conn.texts) {
        const Json::Value frame = Parse(text);
        if (StrAt(frame, "type") == "message" &&
            StrAt(MessageData(frame), "type") == type) {
            out.push_back(frame);
        }
    }
    return out;
}

// What the seat sent on a connection to one session, as the hub routes
// it: the candidate messages and the endOfCandidates message.
struct TrickleTrace {
    size_t candidates = 0; // candidate messages
    size_t unnamed = 0;    // of them: naming no section (sdpMid, sdpMLineIndex)
    size_t empty = 0;      // of them: carrying an empty candidate string
    size_t ends = 0;       // endOfCandidates messages
    size_t endAt = 0;      // wire position of the first of them
    bool endLast = true;   // nothing for the session followed the first
    Json::Value endFrame;  // the first of them, whole
};

TrickleTrace TraceTrickle(const SignalingFake::Conn& conn,
                          const std::string& toSession) {
    TrickleTrace t;
    for (size_t i = 0; i < conn.texts.size(); ++i) {
        const Json::Value frame = Parse(conn.texts[i]);
        if (StrAt(frame, "type") != "message") continue;
        if (StrAt(frame["message"]["recipient"], "sessionid") != toSession) {
            continue;
        }
        const Json::Value d = MessageData(frame);
        const std::string type = StrAt(d, "type");
        if (type == "candidate") {
            if (t.ends > 0) t.endLast = false;
            ++t.candidates;
            const Json::Value& c = d["payload"]["candidate"];
            const bool namesSection =
                c.isObject() && c["sdpMid"].isString() &&
                c["sdpMLineIndex"].isIntegral() &&
                c["sdpMLineIndex"].asInt() >= 0;
            if (!namesSection) ++t.unnamed;
            if (!c["candidate"].isString() ||
                c["candidate"].asString().empty()) {
                ++t.empty;
            }
        } else if (type == "endOfCandidates") {
            if (t.ends == 0) {
                t.endAt = i;
                t.endFrame = frame;
            }
            ++t.ends;
        }
    }
    return t;
}

// What both legs must show. `stream` is the id every message for the
// leg repeats.
void CheckEndOfCandidates(const std::string& label,
                          const SignalingFake::Conn& conn,
                          const std::string& toSession,
                          const std::string& stream) {
    const TrickleTrace t = TraceTrickle(conn, toSession);
    check(t.ends == 1,
          label + ": the seat ended its candidates once, in the hub's own "
                  "message (the server saw " +
              std::to_string(t.ends) + ")");
    check(t.candidates > 0,
          label + ": its candidates went out as well (the server saw " +
              std::to_string(t.candidates) + ")");
    check(t.unnamed == 0,
          label + ": every candidate names its section, as the media server "
                  "demands (" +
              std::to_string(t.unnamed) + " did not)");
    check(t.empty == 0,
          label + ": no candidate message carries an empty string, the "
                  "shape the media server refuses (" +
              std::to_string(t.empty) + ")");
    check(t.endLast, label + ": nothing for the stream followed it");
    if (t.ends > 0) {
        const Json::Value d = MessageData(t.endFrame);
        check(StrAt(d, "sid") == stream &&
                  StrAt(d, "roomType") == "video" && !d.isMember("payload"),
              label + ": it repeats the stream's id and carries no candidate");
    }
}

// #338, on the wire: the publisher's SDP is an audio line with a data
// line after it, the two bundled, the data line offering an SCTP port.
// With `like`, the mids are those of that SDP, in its order: the answer
// to a re-offer names the sections the re-offer named.
void CheckPublisherDataSection(const std::string& label,
                               const std::string& sdp,
                               const std::string& like = std::string()) {
    const auto sections = SdpSections(sdp);
    std::string seen;
    for (const auto& s : sections) {
        if (!seen.empty()) seen += " | ";
        seen += s.mline;
    }
    check(sections.size() == 2 && sections[0].audio && sections[1].data,
          label + ": an audio line, then a data line (the SDP has " +
              std::to_string(sections.size()) + " m-lines: " + seen + ")");
    if (sections.size() != 2) return;
    check(!sections[0].mid.empty() && !sections[1].mid.empty() &&
              sections[0].mid != sections[1].mid,
          label + ": both lines are named, differently (mids \"" +
              sections[0].mid + "\", \"" + sections[1].mid + "\")");
    check(SdpHas(sections[1], "a=sctp-port:"),
          label + ": the data line offers an SCTP port");
    const auto bundle = SdpBundleMids(sdp);
    check(bundle.size() == 2 && bundle[0] == sections[0].mid &&
              bundle[1] == sections[1].mid,
          label +
              ": the two lines are bundled as the SDP orders them (bundle: " +
              Joined(bundle) + ")");
    if (like.empty()) return;
    const auto wanted = SdpSections(like);
    check(wanted.size() == 2 && wanted[0].mid == sections[0].mid &&
              wanted[1].mid == sections[1].mid,
          label + ": it names the same sections as the offer it answers");
}

// The sending leg: the hub answers the seat's publisher offer, so the
// seat lets go of what it held — candidates, then the end of them.
void ScenarioPublisherAnswered() {
    std::cout << "\n-- #338: the hub answers the seat's offer: the end of its "
                 "candidates is the hub's own message\n";
    // Nothing listens at port 1 on loopback, so no phrase could be
    // spoken; the publisher is still built at join.
    Json::Value extra(Json::objectValue);
    extra["tts_url"] = "http://127.0.0.1:1/tts";
    Fixture f{"manual", {}, extra};
    if (!f.started) {
        check(false, "publisher answered: fixture up — " + f.startError);
        return;
    }
    f.ws.AnswerOffers();
    f.ocs.callJoinStatus = 200;
    const size_t connIndex = f.ws.Conns().size();
    std::string log;
    std::string error;
    bool joined = false;
    bool handled = false;
    {
        // The answer is handled on the signaling thread, so its lines
        // arrive after JoinCall returns: a capture that can be read while
        // it is written to. The marker follows the answer; gathering may
        // still have been running when the answer came.
        SharedLogCapture capture;
        joined = f.adapter.JoinCall("roomAnswered", &error);
        handled = WaitUntil([&] { return Has(capture.str(), kMarkerLine); });
        WaitUntil([&] {
            const auto conns = f.ws.Conns();
            return conns.size() > connIndex &&
                   !FramesOf(conns[connIndex], "endOfCandidates").empty();
        });
        log = capture.str();
    }
    check(joined, "publisher answered: call.join reports success" +
                          (error.empty() ? std::string() : " — " + error));
    check(handled, "publisher answered: the offer and the answer were handled "
                   "while the call lasted" +
                       (handled ? std::string() : " — log: " + log));
    check(Has(log, "Publisher gathering complete"),
          "publisher answered: the seat gathered its candidates to the end");
    check(!Has(log, "could not be applied"),
          "publisher answered: the media server's answer was applied");
    check(!Has(log, "The hub refused"),
          "publisher answered: the hub refused nothing");

    std::string offerSdp;
    std::string publisherSid;
    const auto conns = f.ws.Conns();
    if (conns.size() != connIndex + 1) {
        check(false, "publisher answered: one signaling connection for the join "
                     "(got " +
                     std::to_string(conns.size() - connIndex) + ")");
    } else {
        const auto& c = conns[connIndex];
        const auto offers = PublisherOffers(c);
        check(offers.size() == 1,
              "publisher answered: the seat offered its publisher once (the "
              "server saw " +
              std::to_string(offers.size()) + ")");
        if (offers.size() == 1) {
            const Json::Value offer = MessageData(offers[0]);
            offerSdp = StrAt(offer["payload"], "sdp");
            publisherSid = StrAt(offer, "sid");
            // #338: the publisher's offer carries a data section.
            CheckPublisherDataSection("publisher answered", offerSdp);
            CheckEndOfCandidates("publisher answered", c,
                                 "sigsess-" + std::to_string(connIndex),
                                 publisherSid);
        }
    }

    // The media server re-offers the publisher, on the seat's own
    // session. The publisher negotiates only when the adapter says so
    // (auto-negotiation is off on it: EnsurePublisher), so the answer
    // has to be asked for by the adapter — and it is.
    const std::string ownSession = "sigsess-" + std::to_string(connIndex);
    Json::Value reOffer(Json::objectValue);
    reOffer["type"] = "offer";
    reOffer["roomType"] = "video";
    reOffer["sid"] = publisherSid;
    reOffer["payload"]["type"] = "offer";
    reOffer["payload"]["sdp"] = ReOfferSdp(offerSdp);
    // Handled on the signaling thread; the marker says it was handled to
    // the end. The answer is written by another thread still, so the
    // wire is waited on apart (answersOnWire).
    const auto reOfferRound = [&](const char* what) {
        const std::string label(what);
        SharedLogCapture capture;
        check(f.ws.SendToClient(MessageFrame(ownSession, reOffer)),
              label + ": the server sent the re-offer");
        check(f.ws.SendToClient(MessageFrame(kMarkerSid, MarkerData())),
              label + ": the server sent the marker after it");
        const bool handledHere =
            WaitUntil([&] { return Has(capture.str(), kMarkerLine); });
        log = capture.str();
        check(handledHere,
              label + ": the re-offer was handled while the call lasted" +
                  (handledHere ? std::string() : " — log: " + log));
    };
    const auto answersOnWire = [&]() -> size_t {
        const auto now = f.ws.Conns();
        return now.size() > connIndex
                   ? FramesOf(now[connIndex], "answer").size()
                   : 0;
    };
    check(answersOnWire() == 0,
          "re-offer: no publisher answer on the wire before the re-offer");
    reOfferRound("re-offer");
    WaitUntil([&] { return answersOnWire() > 0; });
    check(Has(log, "Publisher answer sent ("),
          "re-offer: the seat answered the media server's re-offer" +
              (Has(log, "Publisher answer sent (") ? std::string()
                                                 : " — log: " + log));
    check(!Has(log, "could not be applied or answered"),
          "re-offer: the re-offer was applied");
    check(!Has(log, "took the audio track away"),
          "re-offer: the audio track survived the re-offer");
    check(answersOnWire() == 1,
          "re-offer: one answer on the wire (the server saw " +
              std::to_string(answersOnWire()) + ")");
    if (answersOnWire() == 1) {
        const auto now = f.ws.Conns();
        const Json::Value answer =
            MessageData(FramesOf(now[connIndex], "answer")[0]);
        check(StrAt(answer, "sid") == publisherSid &&
                  StrAt(answer, "roomType") == "video",
              "re-offer: the answer repeats the publisher's id");
        CheckPublisherDataSection("re-offer answer",
                                  StrAt(answer["payload"], "sdp"), offerSdp);
    }
    // The same re-offer a second time is a replay: no second answer.
    reOfferRound("replay");
    check(Has(log, "Duplicate publisher re-offer ignored"),
          "replay: the seat logged the replay");
    check(answersOnWire() == 1,
          "replay: no second answer was sent (the server saw " +
              std::to_string(answersOnWire()) + ")");

    std::string leaveError;
    check(f.adapter.LeaveCall(&leaveError),
          "publisher answered: call.leave succeeds" +
              (leaveError.empty() ? std::string() : " — " + leaveError));
    check(WaitForClose(f, connIndex),
          "publisher answered: the leave closed the signaling connection");
}

// The receiving leg: the fake offers a publisher, the seat answers, and
// its own candidates end the same way.
void ScenarioSubscriberEndOfCandidates() {
    std::cout << "\n-- #338: on the receiving side, the end of the seat's "
                 "candidates is the hub's own message too\n";
    Fixture f{"manual"};
    if (!f.started) {
        check(false, "receiving side: fixture up — " + f.startError);
        return;
    }
    f.ocs.callJoinStatus = 200;
    f.ws.OfferAfterRoom();
    const size_t connIndex = f.ws.Conns().size();
    std::string log;
    std::string error;
    bool joined = false;
    bool handled = false;
    {
        SharedLogCapture capture;
        joined = f.adapter.JoinCall("roomEndIn", &error);
        handled = WaitUntil([&] { return Has(capture.str(), kMarkerLine); });
        WaitUntil([&] {
            const auto conns = f.ws.Conns();
            return conns.size() > connIndex &&
                   !FramesOf(conns[connIndex], "endOfCandidates").empty();
        });
        log = capture.str();
    }
    check(joined, "receiving side: call.join reports success" +
                          (error.empty() ? std::string() : " — " + error));
    check(handled, "receiving side: the offer was handled while the call lasted" +
                       (handled ? std::string() : " — log: " + log));
    check(Has(log, "Gathering complete for " + kPublisherShort +
                         " — end-of-candidates sent"),
          "receiving side: the seat logged the end of its candidates as sent");

    const auto conns = f.ws.Conns();
    if (conns.size() != connIndex + 1) {
        check(false, "receiving side: one signaling connection for the join (got " +
                     std::to_string(conns.size() - connIndex) + ")");
    } else {
        const auto answers = FramesOf(conns[connIndex], "answer");
        check(answers.size() == 1,
              "receiving side: the seat answered the publisher's offer once (the "
              "server saw " +
              std::to_string(answers.size()) + ")");
        if (!answers.empty()) {
            CheckEndOfCandidates("receiving side", conns[connIndex],
                                 kPublisherSid,
                                 StrAt(MessageData(answers[0]), "sid"));
        }
    }

    std::string leaveError;
    check(f.adapter.LeaveCall(&leaveError),
          "receiving side: call.leave succeeds" +
              (leaveError.empty() ? std::string() : " — " + leaveError));
    check(WaitForClose(f, connIndex),
          "receiving side: the leave closed the signaling connection");
}

// ---------------------------------------------------------------------------
// #387: the seat's publisher, up for real.
// The answer the fake builds by hand names an address nothing listens at,
// so in the scenarios above the publisher never connects, and what the
// seat does when it connects is never reached. Here a second peer
// connection, in this process, plays the media server: the fake hands it
// what the seat sends for its publisher, it answers, and its candidates
// go back through the fake. The two connect, the publisher comes up, and
// the wire says what left the seat — as it came up, and as a listener
// joined the call after.
// ---------------------------------------------------------------------------

// Where the m-line `mid` sits in an SDP, counted from 0 — the index a
// candidate message carries for it. -1 when the SDP has no such m-line.
int MlineIndexOf(const std::string& sdp, const std::string& mid) {
    const auto sections = SdpSections(sdp);
    for (size_t i = 0; i < sections.size(); ++i) {
        if (sections[i].mid == mid) return static_cast<int>(i);
    }
    return -1;
}

// How many times `needle` is in `haystack`.
size_t Count(const std::string& haystack, const std::string& needle) {
    size_t n = 0;
    for (size_t at = haystack.find(needle); at != std::string::npos;
         at = haystack.find(needle, at + needle.size())) {
        ++n;
    }
    return n;
}

// A listener that joins the call once the seat's publisher is up, and
// the first 8 characters the seat prints of it.
const std::string kLateListenerSid = "browser-two-session";
const std::string kLateListenerShort = "browser-";

// #387, on the wire: the seat's publisher connects, and no notice
// leaves the seat — not as it comes up, with a listener already in the
// call, and not as a listener joins after.
void ScenarioNoPublisherNotice() {
    std::cout << "\n-- #387: the publisher connects for real, and no notice "
                 "leaves the seat — as it comes up, or as a listener joins "
                 "after\n";
    // Nothing listens at port 1 on loopback, so no phrase could be
    // spoken; the publisher is still built at join.
    Json::Value extra(Json::objectValue);
    extra["tts_url"] = "http://127.0.0.1:1/tts";
    Fixture f{"manual", {}, extra};
    if (!f.started) {
        check(false, "no notice: fixture up — " + f.startError);
        return;
    }
    f.ocs.callJoinStatus = 200;
    const size_t connIndex = f.ws.Conns().size();
    const std::string ownSession = "sigsess-" + std::to_string(connIndex);
    // A listener in the call from the moment the seat joins it, as the
    // browser was in the sixth call: the seat asks for its stream, and
    // no offer ever comes.
    f.ws.PublisherEventsAfterRoom();

    // The media server's side of the seat's publisher. The fake calls
    // into it from the thread that reads the seat's socket, and the
    // library from its own threads: what they share is under `mutex`,
    // which is never held through a call into the library. `live` tells
    // the library's callbacks the side is being taken down.
    struct MediaSide {
        std::mutex mutex;
        std::string publisherSid; // the id the seat's offer named
        std::string offerSdp;     // that offer, for its m-lines
        std::string failure;      // what this side could not take
    };
    MediaSide media;
    auto live = std::make_shared<std::atomic<bool>>(true);
    auto server = std::make_shared<rtc::PeerConnection>(rtc::Configuration{});
    // The answer, as the hub delivers it: from the seat's own session,
    // under the publisher's id.
    server->onLocalDescription(
        [&f, &media, ownSession, live](rtc::Description d) {
            if (!live->load() ||
                d.type() != rtc::Description::Type::Answer) {
                return;
            }
            Json::Value answer(Json::objectValue);
            answer["type"] = "answer";
            answer["roomType"] = "video";
            {
                std::lock_guard<std::mutex> lock(media.mutex);
                answer["sid"] = media.publisherSid;
            }
            answer["payload"]["type"] = "answer";
            answer["payload"]["sdp"] = std::string(d);
            f.ws.SendToClient(MessageFrame(ownSession, answer));
        });
    // Its candidates, in the hub's shape: the candidate and its m-line.
    server->onLocalCandidate(
        [&f, &media, ownSession, live](rtc::Candidate c) {
            if (!live->load()) return;
            Json::Value data(Json::objectValue);
            data["type"] = "candidate";
            data["roomType"] = "video";
            {
                std::lock_guard<std::mutex> lock(media.mutex);
                data["sid"] = media.publisherSid;
                data["payload"]["candidate"]["candidate"] = c.candidate();
                data["payload"]["candidate"]["sdpMid"] = c.mid();
                data["payload"]["candidate"]["sdpMLineIndex"] =
                    MlineIndexOf(media.offerSdp, c.mid());
            }
            f.ws.SendToClient(MessageFrame(ownSession, data));
        });
    // And the end of them, in the hub's own message.
    server->onGatheringStateChange(
        [&f, &media, ownSession, live](rtc::PeerConnection::GatheringState g) {
            if (g != rtc::PeerConnection::GatheringState::Complete ||
                !live->load()) {
                return;
            }
            Json::Value data(Json::objectValue);
            data["type"] = "endOfCandidates";
            data["roomType"] = "video";
            {
                std::lock_guard<std::mutex> lock(media.mutex);
                data["sid"] = media.publisherSid;
            }
            f.ws.SendToClient(MessageFrame(ownSession, data));
        });
    f.ws.PublisherLegTo([&](const Json::Value& data) {
        const std::string type = StrAt(data, "type");
        if (type == "offer") {
            std::string sdp;
            {
                std::lock_guard<std::mutex> lock(media.mutex);
                media.publisherSid = StrAt(data, "sid");
                sdp = StrAt(data["payload"], "sdp");
                media.offerSdp = sdp;
            }
            try {
                // The library answers an offer by itself: the answer
                // leaves through onLocalDescription above.
                server->setRemoteDescription(rtc::Description(sdp, "offer"));
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lock(media.mutex);
                media.failure =
                    std::string("the seat's offer was not taken: ") + e.what();
            }
        } else if (type == "candidate") {
            const Json::Value& c = data["payload"]["candidate"];
            // An empty candidate is the end of the seat's: nothing to add.
            if (!c.isObject() || !c["candidate"].isString() ||
                c["candidate"].asString().empty()) {
                return;
            }
            try {
                server->addRemoteCandidate(rtc::Candidate(
                    c["candidate"].asString(), StrAt(c, "sdpMid")));
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lock(media.mutex);
                media.failure = std::string("a candidate of the seat's was "
                                            "not taken: ") +
                                e.what();
            }
        }
    });

    std::string log;
    std::string error;
    std::string mediaFailure;
    bool joined = false;
    bool listenerKnown = false;
    bool up = false;
    bool lateHandled = false;
    size_t offers = 0;
    size_t requests = 0;
    size_t noticesAtUp = 0;
    size_t noticesAfter = 0;
    {
        // The answer, the publisher's stages and the late event are all
        // handled off the joining thread: a capture that can be read
        // while it is written to.
        SharedLogCapture capture;
        joined = f.adapter.JoinCall("roomNoNotice", &error);
        // The listener's events came right after the room, before the
        // publisher was built; the marker after them says they were
        // handled to the end.
        listenerKnown =
            WaitUntil([&] { return Has(capture.str(), kMarkerLine); });
        // The publisher's stages are logged from the library's threads.
        up = WaitUntil([&] {
            return Has(capture.str(), "Publisher answered -> ready");
        }, 10000ms);
        // Whatever the seat sends as the publisher comes up is queued by
        // the thread that logged the stage: given time to reach the
        // server before the wire is read.
        std::this_thread::sleep_for(300ms);
        {
            const auto conns = f.ws.Conns();
            if (conns.size() > connIndex) {
                offers = PublisherOffers(conns[connIndex]).size();
                noticesAtUp = FramesOf(conns[connIndex], "sendoffer").size();
            }
        }
        // A listener joins the call now, the publisher being up. The
        // marker after the event says it was handled to the end, on the
        // thread that handles it — as the marker is.
        const size_t marks = Count(capture.str(), kMarkerLine);
        const bool sent =
            f.ws.SendToClient(ParticipantsEvent(kLateListenerSid)) &&
            f.ws.SendToClient(MessageFrame(kMarkerSid, MarkerData()));
        lateHandled = sent && WaitUntil([&] {
            return Count(capture.str(), kMarkerLine) > marks;
        });
        std::this_thread::sleep_for(300ms);
        {
            const auto conns = f.ws.Conns();
            if (conns.size() > connIndex) {
                noticesAfter = FramesOf(conns[connIndex], "sendoffer").size();
                requests = OfferRequestsTo(conns[connIndex], kLateListenerSid);
            }
        }
        log = capture.str();
    }
    {
        std::lock_guard<std::mutex> lock(media.mutex);
        mediaFailure = media.failure;
    }

    check(joined, "no notice: call.join reports success" +
                      (error.empty() ? std::string() : " — " + error));
    check(listenerKnown,
          "no notice: the listener was in the call before the publisher "
          "was built" +
              (listenerKnown ? std::string() : " — log: " + log));
    check(up, "no notice: the publisher came up — the media server took "
              "its offer, and the two connected" +
                  (up ? std::string()
                      : " — stages: " + StageLines(log) +
                            "; the media server's side: " +
                            (mediaFailure.empty() ? "nothing refused"
                                                  : mediaFailure)));
    check(!Has(log, "The hub refused"), "no notice: the hub refused nothing");
    check(offers == 1, "no notice: the seat offered its publisher once (the "
                       "server saw " +
                           std::to_string(offers) + ")");
    check(noticesAtUp == 0,
          "no notice: nothing went to the listener in the call as the "
          "publisher came up (the server saw " +
              std::to_string(noticesAtUp) + " sendoffer)");
    check(lateHandled,
          "no notice: the late listener's event was handled while the call "
          "lasted" +
              (lateHandled ? std::string() : " — log: " + log));
    check(Has(log, "Requesting offer from " + kLateListenerShort) &&
              requests >= 1,
          "no notice: the seat still asked for the late listener's stream "
          "(the server saw " +
              std::to_string(requests) + " requestoffer)");
    check(noticesAfter == 0,
          "no notice: nothing went to the listener that joined after the "
          "publisher was up (the server saw " +
              std::to_string(noticesAfter) + " sendoffer)");
    check(!Has(log, "the seat's audio is being published"),
          "no notice: the seat logged no notice");

    std::string leaveError;
    check(f.adapter.LeaveCall(&leaveError),
          "no notice: call.leave succeeds" +
              (leaveError.empty() ? std::string() : " — " + leaveError));
    check(WaitForClose(f, connIndex),
          "no notice: the leave closed the signaling connection");

    // The media server's side goes once the seat has left.
    live->store(false);
    f.ws.PublisherLegTo(nullptr);
    server.reset();
}

int main() {
    {
        Fixture f;
        if (!f.started) {
            std::cout << "[FAIL] fixture up: " << f.startError << "\n";
            return 1;
        }
        check(true, "fixture: fake Talk + fake signaling listening on loopback, adapter "
                    "armed on the public lane");

        ScenarioRefused(f);
        ScenarioAccepted(f);
        ScenarioReusableSeat(f);
        ScenarioNoCookies(f);
        ScenarioTransportFailure(f);
    }

    // #369: its own fixtures, started once the first one is gone.
    ScenarioDefaultJoinPolicy();

    // #361: the relay pair per join, on its own fixtures.
    ScenarioRelayPairPerJoin();
    // #361: the pair the offer handler hands the media stack.
    ScenarioRelayPairReachesSubscription();

    // #338: the hub will not have the seat's publisher, on its own fixture.
    ScenarioSayOfferRefused();

    // #336: call.status answers from the state say is refused on, on its
    // own fixture.
    ScenarioStatusCanSay();

    // #338: a publisher is asked for its offer once while that offer is
    // still on its way, on its own fixture.
    ScenarioOfferAskedOnce();

    // #338: the seat ends its candidates in the hub's own message, on the
    // sending leg (the fake answers its offer) and on the receiving one.
    ScenarioPublisherAnswered();
    ScenarioSubscriberEndOfCandidates();

    // #387: the publisher connects for real, and no notice leaves the
    // seat — as it comes up, and as a listener joins after.
    ScenarioNoPublisherNotice();

    if (failures > 0) {
        std::cout << "CALL ADAPTER JOIN TESTS FAILED (" << failures << ")\n";
        return 1;
    }
    std::cout << "ALL CALL ADAPTER JOIN TESTS PASSED\n";
    return 0;
}
