// ============================================================================
// EmailPollFallbackTests — adapter-level gates for the 2026-12-04 email
// poll-fallback replay incident.
//
// Each scenario drives the REAL EmailAdapter, a REAL AgentConfigStore on a
// REAL SQLite file, and a loopback fake of the mail API: the listing, the
// single-message and the inbox endpoints, plus a scriptable websocket.
//
// One idea under all of it: a channel's persisted position — the cursor, its
// newest accounted message — is the only thing that decides what a poll pass
// dispatches. Mail at or below it never; mail above it exactly once, oldest
// first, with the body read in full; and the position is saved before each
// dispatch, not after.
//
// House test style: assert-accumulate (g_failures), plain main(). Registered
// in the ROOT CMakeLists.txt (ctest name EmailPollFallbackTests). Runs about
// four minutes: several scenarios wait for genuine later poll passes (a pass
// paces itself at 25 s, 30 s after an aborted one). An optional argument runs
// only the scenarios whose name contains it; "=Name" runs exactly that one.
// ============================================================================

#include "animus_kernel/AgentConfigStore.h"
#include "animus_kernel/ChannelAdapters.h"
#include "animus_kernel/ChannelContext.h"
#include "animus_kernel/ChannelHelpers.h"
#include "animus_kernel/ChannelManager.h"
#include "animus_kernel/ChannelState.h"
#include "animus_kernel/SqliteDataStore.h"
#include "animus_kernel/tools/HttpClient.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <set>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <openssl/sha.h>

#include <json/json.h>

using namespace animus::kernel;
using channel_detail::JsonCompact;
using channel_detail::ParseJson;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

/// Wait until pred() holds. Returns false on timeout.
bool WaitFor(const std::function<bool()>& pred, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}

std::string UrlDecode(const std::string& in) {
    auto hex = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && hex(in[i + 1]) && hex(in[i + 2])) {
            out += static_cast<char>(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

std::string QueryValue(const std::string& query, const std::string& name) {
    for (size_t pos = 0; pos < query.size();) {
        const size_t amp = query.find('&', pos);
        const std::string pair =
            query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        if (pair.rfind(name + "=", 0) == 0) return UrlDecode(pair.substr(name.size() + 1));
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

// ---------------------------------------------------------------------------
// Mail fixtures. Nothing here is a real mailbox: `.test` is reserved and can
// never route, and the adapter only ever talks to the loopback fake below.
// ---------------------------------------------------------------------------
const std::string kOwnAddress = "own-inbox@example.test";
const std::string kOther = "Ada <ada@example.test>";

/// A message as the single-message endpoint returns it: with its body.
Json::Value Mail(const std::string& id, const std::string& stamp,
                 const std::string& from = kOther,
                 const std::string& label = "received") {
    Json::Value m(Json::objectValue);
    m["message_id"] = id;
    m["thread_id"] = "thr-" + id;
    m["from"] = from;
    m["to"] = kOwnAddress;
    m["subject"] = "Sub " + id;
    m["created_at"] = stamp;
    Json::Value labels(Json::arrayValue);
    labels.append(label);
    m["labels"] = labels;
    m["text"] = "FULL BODY " + id;
    return m;
}

/// Sent by the inbox itself and labelled `sent`: what this inbox's own
/// outbound mail looks like in the listing.
Json::Value OwnSent(const std::string& id, const std::string& stamp) {
    return Mail(id, stamp, "Me <" + kOwnAddress + ">", "sent");
}

/// Sent by the inbox itself but carrying no `sent` label: only the sender
/// address identifies it.
Json::Value OwnUnlabelled(const std::string& id, const std::string& stamp) {
    return Mail(id, stamp, kOwnAddress, "unread");
}

Json::Value Old(size_t i) {   // i = 1..3
    return Mail("old-" + std::to_string(i), "2026-11-20T09:00:0" + std::to_string(i) + "Z");
}

Json::Value New(size_t i) {   // i = 1..7
    return Mail("n" + std::to_string(i), "2026-12-04T16:09:0" + std::to_string(i) + "Z");
}

/// The same message as the listing shows it: a summary, with no body.
Json::Value Summary(const Json::Value& full) {
    Json::Value s = full;
    s.removeMember("text");
    s["preview"] = "preview " + full["message_id"].asString();
    return s;
}

std::vector<std::string> IdsOf(const std::vector<Json::Value>& msgs) {
    std::vector<std::string> ids;
    for (const auto& m : msgs) ids.push_back(m["message_id"].asString());
    return ids;
}

bool EndsWith(const std::vector<std::string>& all, const std::vector<std::string>& tail) {
    return all.size() >= tail.size() &&
           std::equal(tail.begin(), tail.end(), all.end() - static_cast<std::ptrdiff_t>(tail.size()));
}

/// Is the stored cursor exactly on `msg`?
bool RowIs(const std::string& row, const Json::Value& msg) {
    if (row.empty()) return false;
    const Json::Value v = ParseJson(row);
    if (!v.isObject()) return false;
    return v["created_at"].asString() == msg["created_at"].asString() &&
           v["message_id"].asString() == msg["message_id"].asString();
}

/// A `message.received` event as the mail websocket delivers it.
Json::Value WsEvent(const std::string& eventId, Json::Value message) {
    Json::Value e(Json::objectValue);
    e["type"] = "event";
    e["event_id"] = eventId;
    e["event_type"] = "message.received";
    e["message"] = std::move(message);
    return e;
}

// ---------------------------------------------------------------------------
// Fake mail API: the three endpoints the adapter uses, scripted by the test.
// Every other path answers 404.
// ---------------------------------------------------------------------------
struct FakeMailServer {
    int listenFd{-1};
    int port{0};
    std::thread acceptThread;
    std::atomic<int> liveHandlers{0};

    const std::string inboxId{kOwnAddress};
    std::string inboxEmail{kOwnAddress};   // GET /v0/inboxes/{id}: the top-level `email`
    int inboxStatus{200};                  // ... and its status code
    int listingStatus{200};                // the listing's status code
    int pageSize{0};                       // 0 = the whole inbox is one page
    // An incomplete listing walk, scripted: every page after the first
    // answers 500, or is answered with the FIRST page again — token
    // included — as a server stuck on one page would.
    std::atomic<bool> failPagedListings{false};
    std::atomic<bool> repeatFirstPage{false};
    std::set<std::string> unreadable;      // ids whose full read answers 500

    // Guarded by `mutex`.
    std::mutex mutex;
    std::vector<Json::Value> inbox;        // the listing's order: newest first
    std::vector<std::string> messageGets;  // ids read in full, in order

    std::atomic<int> listingGets{0};
    std::atomic<int> inboxGets{0};

    /// Adds a message as the newest one in the inbox — so add oldest first.
    void Add(const Json::Value& full) {
        std::lock_guard<std::mutex> lock(mutex);
        inbox.insert(inbox.begin(), full);
    }

    bool Start() {
        listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd < 0) return false;
        int one = 1;
        setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;  // ephemeral
        if (bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listenFd, 8) != 0) {
            ::close(listenFd);
            listenFd = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        getsockname(listenFd, reinterpret_cast<sockaddr*>(&addr), &len);
        port = ntohs(addr.sin_port);
        acceptThread = std::thread([this] { AcceptLoop(); });
        return true;
    }

    void AcceptLoop() {
        while (true) {
            int c = ::accept(listenFd, nullptr, nullptr);
            if (c < 0) return;  // listening socket closed
            ++liveHandlers;
            std::thread([this, c] { Serve(c); --liveHandlers; }).detach();
        }
    }

    static void SendResponse(int c, int status, const std::string& body) {
        const char* reason = status == 200 ? "OK"
                             : status == 404 ? "Not Found"
                             : status == 500 ? "Internal Server Error" : "Error";
        std::string resp = "HTTP/1.1 " + std::to_string(status) + " " + reason +
                           "\r\nContent-Type: application/json\r\nConnection: close\r\n"
                           "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        size_t off = 0;
        while (off < resp.size()) {
            const ssize_t n = ::send(c, resp.data() + off, resp.size() - off, 0);
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        ::close(c);
    }

    void Serve(int c) {
        char buf[4096];
        std::string req;
        while (req.find("\r\n\r\n") == std::string::npos) {  // GET has no body
            const ssize_t n = ::recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
        }

        // "GET <target> HTTP/1.1"
        const size_t sp1 = req.find(' ');
        const size_t sp2 = sp1 == std::string::npos ? std::string::npos : req.find(' ', sp1 + 1);
        const std::string target =
            sp1 == std::string::npos || sp2 == std::string::npos
                ? std::string() : req.substr(sp1 + 1, sp2 - sp1 - 1);
        const size_t q = target.find('?');
        const std::string path = target.substr(0, q);
        const std::string query = q == std::string::npos ? std::string() : target.substr(q + 1);

        const std::string base = "/v0/inboxes/" + inboxId;
        int status = 404;
        std::string body;
        if (path == base) {
            ++inboxGets;
            status = inboxStatus;
            if (status == 200) {
                Json::Value obj(Json::objectValue);
                obj["inbox_id"] = inboxId;
                obj["email"] = inboxEmail;
                body = JsonCompact(obj);
            }
        } else if (path == base + "/messages") {
            ++listingGets;
            status = listingStatus;
            const std::string token = QueryValue(query, "page_token");
            if (failPagedListings && !token.empty()) status = 500;
            if (status == 200) {
                std::lock_guard<std::mutex> lock(mutex);
                size_t start = 0;
                try {
                    const long long t = std::stoll(token);
                    if (t > 0) start = static_cast<size_t>(t);
                } catch (const std::exception&) {
                }
                // The stuck server: the token is honoured with page 1, and
                // page 1's token again (the next_page_token below).
                if (repeatFirstPage && !token.empty()) start = 0;
                start = std::min(start, inbox.size());
                const size_t end = pageSize > 0
                    ? std::min(inbox.size(), start + static_cast<size_t>(pageSize))
                    : inbox.size();
                Json::Value listing(Json::objectValue);
                Json::Value arr(Json::arrayValue);
                for (size_t i = start; i < end; ++i) arr.append(Summary(inbox[i]));
                listing["messages"] = arr;
                if (pageSize > 0 && end < inbox.size())
                    listing["next_page_token"] = std::to_string(end);
                body = JsonCompact(listing);
            }
        } else if (path.rfind(base + "/messages/", 0) == 0) {
            const std::string id = UrlDecode(path.substr(base.size() + 10));
            std::lock_guard<std::mutex> lock(mutex);
            messageGets.push_back(id);
            const auto it = std::find_if(inbox.begin(), inbox.end(),
                [&](const Json::Value& m) { return m["message_id"].asString() == id; });
            if (it == inbox.end()) {
                status = 404;
            } else if (unreadable.count(id) > 0) {
                status = 500;
            } else {
                status = 200;
                body = JsonCompact(*it);
            }
        }
        SendResponse(c, status, body);
    }

    void Stop() {
        if (listenFd >= 0) {
            ::shutdown(listenFd, SHUT_RDWR);
            ::close(listenFd);
            listenFd = -1;
        }
        if (acceptThread.joinable()) acceptThread.join();
        WaitFor([&] { return liveHandlers.load() == 0; }, 2000);  // nothing touches `this` after this
    }
};

// ---------------------------------------------------------------------------
// Minimal websocket server: one client at a time, scriptable. Mirrors the
// one in ConnectionSupervisorTests.cpp, on an ephemeral port.
// ---------------------------------------------------------------------------
std::string Sha1Base64(const std::string& in) {
    unsigned char digest[20];
    SHA1(reinterpret_cast<const unsigned char*>(in.data()), in.size(), digest);
    return channel_detail::Base64EncodeStr(std::string(reinterpret_cast<char*>(digest), 20));
}

struct WsServer {
    // True unless a scenario says otherwise: an accepted socket is closed at
    // once, so the websocket never comes up and the poll bridge takes over.
    std::atomic<bool> refuseConnections{true};
    std::atomic<int> subscribeCount{0};          // text frames carrying the adapter's subscribe
    std::atomic<int> liveClients{0};
    // Every connection the adapter has tried since Start(), refused or
    // served. `onAttempt` runs on the accept thread for each, right after it
    // is counted; set it once, before Start().
    std::atomic<int> attempts{0};
    std::function<void()> onAttempt;

    std::string Port() const { return std::to_string(m_port); }

    void Start();
    void Stop();
    void SendText(const std::string& text);
    void CloseClient();  // hard TCP close of the current client connection

private:
    void AcceptLoop();
    void ClientLoop(int fd);
    std::atomic<bool> m_running{false};
    int m_listenFd{-1};
    std::atomic<int> m_clientFd{-1};
    std::thread m_acceptThread;
    uint16_t m_port{0};
    std::mutex m_sendMutex;
};

void WsServer::Start() {
    m_listenFd = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(m_listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(m_listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(m_listenFd);
        m_listenFd = -1;
        return;
    }
    socklen_t len = sizeof(addr);
    getsockname(m_listenFd, reinterpret_cast<sockaddr*>(&addr), &len);
    m_port = ntohs(addr.sin_port);
    listen(m_listenFd, 4);
    m_running = true;
    m_acceptThread = std::thread([this] { AcceptLoop(); });
}

void WsServer::Stop() {
    if (!m_running.exchange(false)) return;
    if (m_listenFd >= 0) {
        shutdown(m_listenFd, SHUT_RDWR);
        close(m_listenFd);
        m_listenFd = -1;
    }
    CloseClient();
    if (m_acceptThread.joinable()) m_acceptThread.join();
    // The client loop owns its socket's close; nothing touches `this` after.
    WaitFor([&] { return liveClients.load() == 0; }, 2000);
}

void WsServer::AcceptLoop() {
    while (m_running) {
        int fd = accept(m_listenFd, nullptr, nullptr);
        if (fd < 0) break;
        ++attempts;
        if (onAttempt) onAttempt();
        if (refuseConnections) {
            close(fd);
            continue;
        }
        CloseClient();  // one client at a time is enough
        m_clientFd = fd;
        ++liveClients;
        std::thread([this, fd] { ClientLoop(fd); --liveClients; }).detach();
    }
}

void WsServer::ClientLoop(int fd) {
    auto dropAndReturn = [this, fd] {
        int expected = fd;
        m_clientFd.compare_exchange_strong(expected, -1);
        close(fd);
    };
    // --- Read the HTTP upgrade request, answer 101 ---
    std::string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return dropAndReturn();
        req.append(buf, static_cast<size_t>(n));
    }
    auto keyPos = req.find("Sec-WebSocket-Key:");
    if (keyPos == std::string::npos) keyPos = req.find("sec-websocket-key:");
    std::string wsKey;
    if (keyPos != std::string::npos) {
        size_t v = req.find(':', keyPos) + 1;
        size_t e = req.find("\r\n", v);
        wsKey = req.substr(v, e - v);
        while (!wsKey.empty() && wsKey.front() == ' ') wsKey.erase(0, 1);
        while (!wsKey.empty() && (wsKey.back() == ' ' || wsKey.back() == '\r')) wsKey.pop_back();
    }
    std::string accept = Sha1Base64(wsKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
    if (send(fd, resp.data(), resp.size(), 0) < 0) return dropAndReturn();

    // --- Frame loop: decode client frames (masked), answer pings ---
    std::string pending;
    while (true) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        pending.append(buf, static_cast<size_t>(n));

        bool exitLoop = false;
        while (pending.size() >= 2 && !exitLoop) {
            unsigned char b0 = static_cast<unsigned char>(pending[0]);
            unsigned char b1 = static_cast<unsigned char>(pending[1]);
            bool masked = (b1 & 0x80) != 0;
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
                for (int i = 0; i < 8; ++i)
                    len = (len << 8) | static_cast<unsigned char>(pending[2 + i]);
                headerLen = 10;
            }
            size_t maskLen = masked ? 4 : 0;
            if (pending.size() < headerLen + maskLen + len) break;

            std::string mask = pending.substr(headerLen, maskLen);
            std::string payload = pending.substr(headerLen + maskLen, len);
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i)
                    payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
            }
            pending.erase(0, headerLen + maskLen + len);

            unsigned char opcode = b0 & 0x0F;
            if (opcode == 0x8) {  // close
                exitLoop = true;
                break;
            }
            if (opcode == 0x9) {  // ping -> pong
                std::string pong;
                pong += static_cast<char>(0x8A);
                pong += static_cast<char>(payload.size());
                pong += payload;
                send(fd, pong.data(), pong.size(), 0);
                continue;
            }
            if (opcode == 0x1 && payload.find("subscribe") != std::string::npos) {
                ++subscribeCount;
            }
        }
        if (exitLoop) break;
    }
    dropAndReturn();
}

void WsServer::SendText(const std::string& text) {
    std::lock_guard<std::mutex> lock(m_sendMutex);
    int fd = m_clientFd;
    if (fd < 0) return;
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
        for (int i = 7; i >= 0; --i)
            frame += static_cast<char>((text.size() >> (8 * i)) & 0xFF);
    }
    frame += text;
    send(fd, frame.data(), frame.size(), 0);
}

void WsServer::CloseClient() {
    int fd = m_clientFd.exchange(-1);
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
}

// ---------------------------------------------------------------------------
// One scenario's world: the fake API, the fake websocket, a real store on a
// real SQLite file, and the adapter. Every Start() is a fresh adapter on
// that same store — a restart.
// ---------------------------------------------------------------------------
struct DispatchRecord {
    std::string sourceMessageId;   // metadata.source_message_id
    std::string message;           // the turn the agent would receive
    std::string cursorRow;         // the stored cursor AT the moment of dispatch
};

struct DbFile {
    std::string path;
    explicit DbFile(std::string p) : path(std::move(p)) { RemoveAll(); }
    ~DbFile() { RemoveAll(); }
    void RemoveAll() {
        for (const char* suffix : {"", "-wal", "-shm", "-journal"})
            std::remove((path + suffix).c_str());
    }
};

int g_harnessSerial = 0;

struct Harness {
    FakeMailServer api;
    WsServer ws;
    DbFile dbFile;
    std::unique_ptr<SqliteDataStore> dataStore;
    std::unique_ptr<AgentConfigStore> configStore;
    HttpClient http;
    ChannelRouter router;
    ChannelContext ctx;
    Json::Value config{Json::objectValue};

    const std::string channelName{"email-test"};
    const std::string cursorKey{"channel.email-test.polling.cursor"};

    std::mutex dispatchMutex;
    std::vector<DispatchRecord> dispatches;   // guarded by dispatchMutex
    std::unique_ptr<EmailAdapter> adapter;

    // Start-time enrollment's signature. Armed by Start() just before the
    // adapter exists; the fake websocket's accept thread then takes one
    // snapshot — is a cursor on disk? — at its FIRST connection attempt, and
    // disarms the probe.
    std::atomic<bool> probeArmed{false};
    std::atomic<bool> cursorOnDiskAtFirstAttempt{false};

    Harness()
        : dbFile("/tmp/animus_email_poll_fallback_tests_" +
                 std::to_string(++g_harnessSerial) + ".db"),
          ctx(http, nullptr, router) {
        // The fake mail API is loopback, which HttpClient refuses by default
        // (SSRF guard). Production flips the same switch for private mail
        // hosts through web.allowPrivateAddresses.
        http.SetAllowPrivateAddresses(true);
        Assert(api.Start(), "the fake mail API failed to start");
        // Before the accept thread exists, so it never sees the hook half-set.
        ws.onAttempt = [this] {
            if (probeArmed.exchange(false))
                cursorOnDiskAtFirstAttempt.store(StoredCursorDecodes());
        };
        ws.Start();
        Assert(ws.Port() != "0", "the fake websocket failed to start");

        dataStore = std::make_unique<SqliteDataStore>(dbFile.path);
        configStore = std::make_unique<AgentConfigStore>(dataStore.get());
        Assert(dataStore->IsOpen(), "the SQLite store opened");

        ctx.configStore = configStore.get();
        ctx.dispatch = [this](const std::string&, const std::string&,
                              const std::string& message, const std::string&,
                              const ChannelReplyTarget&, const std::string& metadata) {
            std::lock_guard<std::mutex> lock(dispatchMutex);
            DispatchRecord record;
            record.message = message;
            const Json::Value meta = ParseJson(metadata);
            if (meta.isObject())
                record.sourceMessageId = meta.get("source_message_id", Json::Value("")).asString();
            record.cursorRow = configStore->ReadPersisted("", cursorKey);
            dispatches.push_back(std::move(record));
        };
        ctx.logCallback = [](const std::string&, const std::string&,
                             const std::string&, const std::string&) {};
        ctx.sendFailure = nullptr;

        config["api_key"] = "test-key-not-a-secret";
        config["inbox_id"] = api.inboxId;
        config["agent_id"] = "agent-test";
        config["api_url"] = "http://127.0.0.1:" + std::to_string(api.port);
        config["ws_url"] = "ws://127.0.0.1:" + ws.Port();
        config["poll_fallback_after"] = 1;   // the smallest grace the adapter accepts
    }

    ~Harness() {
        Stop();
        ws.Stop();
        api.Stop();
    }

    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    /// Starts a fresh adapter on this store. When no usable cursor is
    /// stored — no row, or a row that does not decode — the adapter places
    /// one before it does anything else, and Start waits until that is over
    /// either way: a cursor on disk, or a listing request answered and no
    /// cursor. So the count it returns is stable: the number of listing
    /// requests made before the first poll pass. AwaitPass takes that
    /// number to wait for the pass itself.
    ///
    /// A cursor on disk is also checked for WHERE it came from. Enrollment
    /// and a poll pass leave the same row, and a pass runs about a second
    /// after start; the websocket's first connection attempt (see
    /// cursorOnDiskAtFirstAttempt) tells the two apart, with no clock
    /// involved.
    int Start() {
        Stop();
        const int listingGetsBefore = api.listingGets.load();
        const bool enrolledBefore = StoredCursorDecodes();
        // Armed before the adapter exists, so its websocket's first attempt
        // is the one snapshotted.
        probeArmed.store(true);
        cursorOnDiskAtFirstAttempt.store(false);
        adapter = std::make_unique<EmailAdapter>(ctx);
        ChannelState state;
        state.name = channelName;
        state.type = "email";
        state.config = config;
        std::string err;
        Assert(adapter->Start(state, &err), "adapter start failed: " + err);
        if (!enrolledBefore) {
            // The start-time enrollment is over once the adapter has asked
            // for the listing and the websocket has made its first
            // connection attempt: the enrollment runs before any transport
            // exists.
            Assert(WaitFor([&] {
                     return StoredCursorDecodes() ||
                            (!probeArmed.load() && api.listingGets.load() > listingGetsBefore);
                 }, 15000),
                   "at start the adapter neither placed a cursor nor asked for the listing");
            Assert(WaitFor([&] { return !probeArmed.load(); }, 15000),
                   "the websocket made a connection attempt");
            if (StoredCursorDecodes()) {
                // A cursor is on disk — but whose? Enrollment and a poll
                // pass read the same listing the same way, so the row
                // cannot say. The websocket can: only the start-time
                // enrollment runs before it exists, while a pass needs it
                // unhealthy for a grace period. The snapshot taken at its
                // first attempt is the enrollment's signature; without it
                // the cursor was placed by the first poll pass instead.
                Assert(cursorOnDiskAtFirstAttempt.load(),
                       "the cursor was placed at start, before the websocket existed — not by "
                       "a poll pass (row: " + CursorRow() + ")");
            } else {
                // No cursor: the start-time enrollment failed, and the
                // request it made has been answered. Give the adapter a
                // moment to log that and move on.
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
        }
        probeArmed.store(false);
        return api.listingGets.load();
    }

    void Stop() {
        if (adapter) adapter->Stop();
        adapter.reset();
    }

    void Add(const Json::Value& full) { api.Add(full); }

    std::string CursorRow() const { return configStore->ReadPersisted("", cursorKey); }

    /// True when the stored row is a cursor the adapter would restore.
    /// Decided by the adapter's own decoder, so the harness cannot disagree
    /// with it about what counts as "already enrolled": a row that does not
    /// decode is not one. The adapter warns and places a fresh cursor at the
    /// newest message, which takes time like any first start.
    bool StoredCursorDecodes() const {
        const std::string row = CursorRow();
        animus::kernel::channel_detail::EmailCursor decoded;
        return !row.empty() &&
               animus::kernel::channel_detail::DecodeEmailCursor(row, decoded);
    }

    size_t DispatchCount() {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        return dispatches.size();
    }

    std::vector<DispatchRecord> Dispatches() {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        return dispatches;
    }

    std::vector<std::string> FetchedIds() {
        std::lock_guard<std::mutex> lock(api.mutex);
        return api.messageGets;
    }

    /// Makes the store refuse every write to the cursor row (or accept them
    /// again) at the SQL layer — what a refused statement looks like to the
    /// adapter. Set() writes with INSERT OR REPLACE, whose conflict path is
    // a delete plus an insert, so BEFORE INSERT is the hook that fires.
    void RefuseCursorWrites(bool refuse) {
        const char* name = "refuse_cursor_ins";
        if (!refuse) {
            Assert(dataStore->Exec(std::string("DROP TRIGGER IF EXISTS ") + name),
                   std::string("drop ") + name + ": " + dataStore->ErrMsg());
            return;
        }
        const std::string sql = std::string("CREATE TRIGGER ") + name + " BEFORE INSERT "
            "ON agent_config WHEN NEW.key = '" + cursorKey +
            "' BEGIN SELECT RAISE(ABORT, 'refused by test'); END;";
        Assert(dataStore->Exec(sql), std::string("arm ") + name + ": " + dataStore->ErrMsg());
    }
};

/// Waits for the next poll pass to reach the listing, then lets it finish.
/// The wait is longer than one pass period (25 s clean, 30 s aborted), so a
/// pass is always caught even if the listing counter had moved on already.
bool AwaitPass(Harness& h, int listingGetsBefore, int timeoutMs = 40000) {
    if (!WaitFor([&] { return h.api.listingGets.load() > listingGetsBefore; }, timeoutMs))
        return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    return true;
}

void LetThePassFinish() { std::this_thread::sleep_for(std::chrono::milliseconds(300)); }

/// What a catch-up of `want` must look like, in the dispatches after the
/// first `skip`: exactly `want`, oldest first; each message dispatched with
/// the body read from the message endpoint; and the stored cursor already
/// on each message at the moment it went out.
void AssertCatchUpFrom(Harness& h, const std::vector<Json::Value>& want, size_t skip) {
    const std::vector<DispatchRecord> got = h.Dispatches();
    Assert(got.size() == skip + want.size(),
           "dispatched " + std::to_string(got.size()) + " message(s) in all, expected " +
               std::to_string(skip + want.size()));
    for (size_t i = 0; skip + i < got.size() && i < want.size(); ++i) {
        const DispatchRecord& record = got[skip + i];
        const std::string id = want[i]["message_id"].asString();
        const std::string n =
            "dispatch " + std::to_string(skip + i + 1) + " (" + id + "): ";
        Assert(record.sourceMessageId == id,
               n + "it is " + id + " (got '" + record.sourceMessageId + "')");
        Assert(record.message.find("FULL BODY " + id) != std::string::npos,
               n + "it carries the body read from the message endpoint");
        Assert(record.message.find("From: " + want[i]["from"].asString()) != std::string::npos,
               n + "it names its sender");
        Assert(RowIs(record.cursorRow, want[i]),
               n + "the stored cursor was already on it when it went out (row: " +
                   record.cursorRow + ")");
    }
}

void AssertCatchUp(Harness& h, const std::vector<Json::Value>& want) {
    AssertCatchUpFrom(h, want, 0);
}

// ---------------------------------------------------------------------------
// The incident shape: an inbox of old mail and own sent mail, a websocket
// that never comes up, and the poll bridge passing over it again and again.
// Nothing may ever be dispatched — not on the first pass, not on a genuine
// second pass 25 s later, not after a restart on the same store.
// ---------------------------------------------------------------------------
void TestIncidentInboxDispatchesNothingOnAnyPass() {
    std::cerr << "  TestIncidentInboxDispatchesNothingOnAnyPass...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));
    h.Add(OwnSent("own-1", "2026-11-20T09:05:00Z"));
    h.Add(OwnSent("own-2", "2026-11-20T09:06:00Z"));
    const Json::Value newest = OwnUnlabelled("own-3", "2026-11-20T09:07:00Z");
    h.Add(newest);

    int before = h.Start();
    Assert(RowIs(h.CursorRow(), newest),
           "the cursor is enrolled at the newest message before Start returns (row: " +
               h.CursorRow() + ")");
    Assert(AwaitPass(h, before), "the first poll pass reached the listing");
    Assert(h.FetchedIds().empty(), "the first pass reads no message in full");
    Assert(RowIs(h.CursorRow(), newest), "the first pass leaves the cursor where it was enrolled");

    before = h.api.listingGets.load();
    Assert(AwaitPass(h, before), "a second poll pass reached the listing");
    Assert(h.Dispatches().empty(),
           "two poll passes over the incident inbox dispatched nothing (got " +
               std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds().empty(), "and read no message in full");
    Assert(RowIs(h.CursorRow(), newest), "and never moved the cursor");
    h.Stop();

    before = h.Start();
    Assert(AwaitPass(h, before), "the pass after a restart reached the listing");
    h.Stop();
    Assert(h.Dispatches().empty(),
           "a restart on the same inbox and store dispatched nothing (got " +
               std::to_string(h.DispatchCount()) + ")");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// A channel that starts against an empty inbox: its cursor is enrolled on
// "nothing", and the first mail to arrive is dispatched — not skipped as
// mail the channel had already seen.
// ---------------------------------------------------------------------------
void TestEmptyInboxEnrollsEmptyAndFirstMailIsDispatched() {
    std::cerr << "  TestEmptyInboxEnrollsEmptyAndFirstMailIsDispatched...";
    Harness h;
    int before = h.Start();
    Assert(!h.CursorRow().empty(), "an empty inbox still enrolls a cursor");
    {
        const Json::Value v = ParseJson(h.CursorRow());
        Assert(v.isObject() && v["created_at"].asString().empty() &&
                   v["message_id"].asString().empty(),
               "the cursor is enrolled on an empty position (row: " + h.CursorRow() + ")");
    }
    Assert(AwaitPass(h, before), "the first poll pass reached the listing");
    Assert(h.Dispatches().empty(), "an empty inbox dispatches nothing");

    const std::vector<Json::Value> want{New(1), New(2)};
    for (const auto& m : want) h.Add(m);
    before = h.api.listingGets.load();
    Assert(AwaitPass(h, before), "a later poll pass reached the listing");
    AssertCatchUp(h, want);
    Assert(RowIs(h.CursorRow(), want.back()), "the cursor ends on the newest message");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// Mail that arrives after the channel existed IS dispatched: exactly once,
// oldest first, each read in full before it goes out, with no cap. Own
// newer mail moves the cursor and is never dispatched.
// ---------------------------------------------------------------------------
void TestNewMailAfterRestartDispatchedOnceOldestFirstWithBodies() {
    std::cerr << "  TestNewMailAfterRestartDispatchedOnceOldestFirstWithBodies...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));

    int before = h.Start();
    Assert(AwaitPass(h, before), "round 1: the poll pass reached the listing");
    h.Stop();
    Assert(h.Dispatches().empty(), "round 1: a pass over the existing inbox dispatched nothing");
    Assert(RowIs(h.CursorRow(), Old(3)), "round 1: the cursor sits on the newest existing message");

    std::vector<Json::Value> want;
    for (size_t i = 1; i <= 7; ++i) {   // seven: well past the old per-pass cap of two
        want.push_back(New(i));
        h.Add(want.back());
    }
    h.Add(OwnSent("own-new", "2026-12-04T16:09:08Z"));
    const Json::Value ownAddrNew = OwnUnlabelled("own-addr-new", "2026-12-04T16:09:09Z");
    h.Add(ownAddrNew);

    before = h.Start();
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size(); }, 15000),
           "round 2: the backlog was dispatched");
    LetThePassFinish();
    h.Stop();
    AssertCatchUp(h, want);
    Assert(h.FetchedIds() == IdsOf(want),
           "round 2: exactly the new inbound mail was read in full, oldest first");
    Assert(RowIs(h.CursorRow(), ownAddrNew),
           "round 2: newer own mail moved the cursor without being dispatched");
    const size_t fetches = h.FetchedIds().size();
    const size_t dispatched = h.DispatchCount();

    before = h.Start();
    Assert(AwaitPass(h, before), "round 3: the poll pass reached the listing");
    h.Stop();
    Assert(h.DispatchCount() == dispatched,
           "round 3: a restart replayed nothing (got " +
               std::to_string(h.DispatchCount() - dispatched) + " more)");
    Assert(h.FetchedIds().size() == fetches, "round 3: and read nothing in full again");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// A backlog longer than one listing page, in two-pages-per-request steps,
// with a same-millisecond tie group straddling the first page boundary. The
// listing shows that group in ASCENDING id order — so reversing the listing
// would dispatch its largest id first and strand its smaller neighbours
// below the cursor for good. Only the cursor's total order gets it right.
// ---------------------------------------------------------------------------
void TestCatchUpFollowsPagesAndTieGroups() {
    std::cerr << "  TestCatchUpFollowsPagesAndTieGroups...";
    Harness h;
    h.api.pageSize = 2;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));

    int before = h.Start();
    Assert(AwaitPass(h, before), "round 1: the poll pass reached the listing");
    h.Stop();
    Assert(RowIs(h.CursorRow(), Old(3)), "round 1: the cursor sits on the newest existing message");

    // The listing (newest first) will read n5, n6, n7, n4, n3, n2, n1, old-3,
    // old-2, old-1: the tied three on top, smallest id first. Each Add puts
    // its message at the top, so they are added in the opposite order.
    const std::string stamps[7] = {"2026-12-04T16:09:01Z", "2026-12-04T16:09:02Z",
                                   "2026-12-04T16:09:03Z", "2026-12-04T16:09:04Z",
                                   "2026-12-04T16:09:07Z", "2026-12-04T16:09:07Z",
                                   "2026-12-04T16:09:07Z"};
    std::vector<Json::Value> want;
    for (size_t i = 0; i < 7; ++i) want.push_back(Mail("n" + std::to_string(i + 1), stamps[i]));
    for (size_t i = 0; i < 4; ++i) h.Add(want[i]);     // n1..n4
    for (size_t i = 7; i > 4; --i) h.Add(want[i - 1]); // n7, n6, n5

    before = h.Start();
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size(); }, 15000),
           "round 2: the backlog was dispatched");
    LetThePassFinish();
    h.Stop();
    AssertCatchUp(h, want);
    Assert(h.FetchedIds() == IdsOf(want), "round 2: read in full, oldest first");
    // Ten entries at two per page. The cursor's own message closes page 4
    // and is not strictly older, so the walk needs page 5 to be sure nothing
    // tied with it is left — and reads not one page more.
    Assert(h.api.listingGets.load() - before == 5,
           "round 2: the walk read exactly the five pages it took to pass the cursor (got " +
               std::to_string(h.api.listingGets.load() - before) + ")");
    Assert(RowIs(h.CursorRow(), want.back()), "round 2: the cursor ends on the newest message");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// The store refuses the cursor row. A pass that cannot save the position
// dispatches nothing. A restart while writes are still refused is held at
// the same message again: the position comes from the ROW, not from the
// store's cache (which holds whatever was written last, refused or not — and
// here a decoy on top of that). And when writes are accepted again, WITHOUT
// a restart — the refused move having been rolled back in memory — the
// held-back message still goes out. Any other way, the first message of the
// backlog would be skipped for good.
// ---------------------------------------------------------------------------
void TestRefusedCursorSaveDispatchesNothingAndRestoresFromTheRow() {
    std::cerr << "  TestRefusedCursorSaveDispatchesNothingAndRestoresFromTheRow...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));

    int before = h.Start();
    Assert(AwaitPass(h, before), "round 1: the poll pass reached the listing");
    h.Stop();
    Assert(RowIs(h.CursorRow(), Old(3)), "round 1: the cursor sits on the newest existing message");

    std::vector<Json::Value> want;
    for (size_t i = 1; i <= 7; ++i) {
        want.push_back(New(i));
        h.Add(want.back());
    }

    h.RefuseCursorWrites(true);
    h.configStore->Set("", h.cursorKey, "decoy");
    Assert(h.configStore->Get("", h.cursorKey) == "decoy",
           "fixture: the store's cache holds the refused value");
    Assert(RowIs(h.CursorRow(), Old(3)),
           "fixture: the row behind it is unchanged");

    before = h.Start();
    Assert(AwaitPass(h, before), "round 2: the poll pass reached the listing");
    // The adapter stays up: what happens when a restart comes, and when
    // writes are accepted again, is the rest of this scenario.
    Assert(h.Dispatches().empty(),
           "a pass that cannot save the cursor dispatches nothing (got " +
               std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds() == std::vector<std::string>{"n1"},
           "round 2: it stopped at the first message, after reading it and before moving the cursor");
    Assert(RowIs(h.CursorRow(), Old(3)), "round 2: the stored cursor is where it was");

    // Still refused, with the cache holding a position the row never took:
    // a restart must be held at n1 again. Restored from the cache, it would
    // start from where the refused write meant to go (or the decoy) — and
    // never reach n1.
    before = h.Start();
    Assert(AwaitPass(h, before),
           "round 2b: the poll pass after a restart reached the listing");
    Assert(h.Dispatches().empty(),
           "a restart while writes are still refused dispatches nothing (got " +
               std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds() == std::vector<std::string>{"n1", "n1"},
           "round 2b: it is held at the first message again — the position came from the row");
    Assert(RowIs(h.CursorRow(), Old(3)), "round 2b: the stored cursor is where it was");

    // Writes are accepted again and the adapter is NOT restarted — the way
    // a refused write usually ends. The refused move must have been rolled
    // back in memory too: otherwise the next pass starts AT n1, and never
    // dispatches it — lost, and nothing would say so.
    h.RefuseCursorWrites(false);
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size(); }, 40000),
           "round 3: without a restart the backlog was dispatched, n1 included");
    LetThePassFinish();
    AssertCatchUp(h, want);
    Assert(EndsWith(h.FetchedIds(), IdsOf(want)),
           "round 3: the whole backlog was read, oldest first, the first message included");
    Assert(RowIs(h.CursorRow(), want.back()), "round 3: the cursor ends on the newest message");
    h.Stop();

    const size_t dispatched = h.DispatchCount();
    before = h.Start();
    Assert(AwaitPass(h, before), "round 4: the poll pass after a restart reached the listing");
    h.Stop();
    Assert(h.DispatchCount() == dispatched,
           "round 4: a restart replayed nothing (got " +
               std::to_string(h.DispatchCount() - dispatched) + " more)");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// The stored row does not decode as a cursor. The adapter re-enrolls at the
// newest message — the direction that can only skip, never replay — and
// mail newer than that is still dispatched.
// ---------------------------------------------------------------------------
void TestUndecodableStoredRowReEnrollsAtNewest() {
    std::cerr << "  TestUndecodableStoredRowReEnrollsAtNewest...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));
    std::vector<Json::Value> present;
    for (size_t i = 1; i <= 3; ++i) {
        present.push_back(New(i));
        h.Add(present.back());
    }
    h.configStore->Set("", h.cursorKey, "not-a-cursor");

    int before = h.Start();
    Assert(before == 1, "the start-time enrollment read the listing once (got " +
                            std::to_string(before) + " request(s))");
    Assert(RowIs(h.CursorRow(), present.back()),
           "the undecodable row was replaced by the newest message's position (row: " +
               h.CursorRow() + ")");
    Assert(AwaitPass(h, before), "the poll pass reached the listing");
    h.Stop();
    Assert(h.Dispatches().empty(),
           "nothing already in the inbox was dispatched (got " +
               std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds().empty(), "and no message was read in full");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// The inbox's own address cannot be read. Own sent mail is then
// unrecognisable, so the pass stops before dispatching anything.
// ---------------------------------------------------------------------------
void TestOwnAddressUnreadableDispatchesNothing() {
    std::cerr << "  TestOwnAddressUnreadableDispatchesNothing...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));

    int before = h.Start();
    Assert(AwaitPass(h, before), "round 1: the poll pass reached the listing");
    h.Stop();

    std::vector<Json::Value> want;
    for (size_t i = 1; i <= 3; ++i) {
        want.push_back(New(i));
        h.Add(want.back());
    }
    h.api.inboxStatus = 404;

    before = h.Start();
    Assert(AwaitPass(h, before), "round 2: the poll pass reached the listing");
    h.Stop();
    Assert(h.api.inboxGets.load() >= 1, "round 2: the pass did try to read the inbox's address");
    Assert(h.Dispatches().empty(),
           "without its own address the pass cannot recognise own mail, so it dispatches "
           "nothing (got " + std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds().empty(), "round 2: and reads no message in full");
    Assert(RowIs(h.CursorRow(), Old(3)), "round 2: the cursor did not move");

    h.api.inboxStatus = 200;
    before = h.Start();
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size(); }, 15000),
           "round 3: the backlog was dispatched");
    LetThePassFinish();
    h.Stop();
    AssertCatchUp(h, want);
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// The listing cannot be read: nothing is dispatched, and the cursor stays.
// ---------------------------------------------------------------------------
void TestUnreadableListingDispatchesNothing() {
    std::cerr << "  TestUnreadableListingDispatchesNothing...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));

    int before = h.Start();
    Assert(AwaitPass(h, before), "round 1: the poll pass reached the listing");
    h.Stop();

    std::vector<Json::Value> want;
    for (size_t i = 1; i <= 3; ++i) {
        want.push_back(New(i));
        h.Add(want.back());
    }
    h.api.listingStatus = 500;

    before = h.Start();
    Assert(AwaitPass(h, before), "round 2: the poll pass reached the listing");
    h.Stop();
    Assert(h.Dispatches().empty(),
           "a pass that cannot read the listing dispatches nothing (got " +
               std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds().empty(), "round 2: and reads no message in full");
    Assert(RowIs(h.CursorRow(), Old(3)), "round 2: the cursor did not move");

    h.api.listingStatus = 200;
    before = h.Start();
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size(); }, 15000),
           "round 3: the backlog was dispatched");
    LetThePassFinish();
    h.Stop();
    AssertCatchUp(h, want);
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// No cursor could be placed at start (the listing was unreadable). The pass
// that then places it dispatches nothing — though the inbox holds mail —
// and a later pass neither.
// ---------------------------------------------------------------------------
void TestCursorEnrollsOnTheFirstPassWhenStartCouldNot() {
    std::cerr << "  TestCursorEnrollsOnTheFirstPassWhenStartCouldNot...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));
    std::vector<Json::Value> present;
    for (size_t i = 1; i <= 3; ++i) {
        present.push_back(New(i));
        h.Add(present.back());
    }
    h.api.listingStatus = 500;

    h.Start();
    Assert(h.CursorRow().empty(),
           "the listing was unreadable at start, so no cursor could be placed");
    h.api.listingStatus = 200;   // readable again, before the first poll pass

    // The outcome, not the next listing request: a pass that happened to run
    // before the listing was readable again must not be mistaken for the
    // one that places the cursor.
    Assert(WaitFor([&] { return h.StoredCursorDecodes(); }, 40000),
           "the first poll pass that could read the listing placed the cursor");
    LetThePassFinish();
    h.Stop();
    Assert(h.Dispatches().empty(),
           "the pass that places the cursor dispatches nothing, though the inbox holds mail (got " +
               std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds().empty(), "and reads no message in full");
    Assert(RowIs(h.CursorRow(), present.back()),
           "the cursor was then placed at the newest message");

    int before2 = h.Start();
    Assert(AwaitPass(h, before2), "the pass after a restart reached the listing");
    h.Stop();
    Assert(h.Dispatches().empty(),
           "nor does a later pass (got " + std::to_string(h.DispatchCount()) + ")");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// One message cannot be read in full. It still goes out — once, as its
// listing summary, saying so — and is then accounted for like any other.
// ---------------------------------------------------------------------------
void TestUnreadableMessageGoesOutOnceAsANotedSummary() {
    std::cerr << "  TestUnreadableMessageGoesOutOnceAsANotedSummary...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));

    int before = h.Start();
    Assert(AwaitPass(h, before), "round 1: the poll pass reached the listing");
    h.Stop();

    std::vector<Json::Value> want;
    for (size_t i = 1; i <= 3; ++i) {
        want.push_back(New(i));
        h.Add(want.back());
    }
    h.api.unreadable.insert("n2");

    before = h.Start();
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size(); }, 15000),
           "round 2: the backlog was dispatched");
    LetThePassFinish();
    h.Stop();

    const std::vector<DispatchRecord> got = h.Dispatches();
    Assert(got.size() == 3, "round 2: all three went out (got " + std::to_string(got.size()) + ")");
    if (got.size() == 3) {
        Assert(got[0].sourceMessageId == "n1" && got[1].sourceMessageId == "n2" &&
                   got[2].sourceMessageId == "n3",
               "round 2: oldest first, the unreadable one in its place");
        Assert(got[0].message.find("FULL BODY n1") != std::string::npos &&
                   got[2].message.find("FULL BODY n3") != std::string::npos,
               "round 2: the readable messages carry their bodies");
        Assert(got[1].message.find("FULL BODY n2") == std::string::npos,
               "round 2: the unreadable one does not pretend to carry a body");
        Assert(got[1].message.find("could not be fetched") != std::string::npos &&
                   got[1].message.find("Preview: preview n2") != std::string::npos,
               "round 2: it goes out as its summary, saying that the body is missing");
        for (size_t i = 0; i < 3; ++i)
            Assert(RowIs(got[i].cursorRow, want[i]),
                   "round 2: the stored cursor was on " + IdsOf(want)[i] + " when it went out");
    }
    Assert(RowIs(h.CursorRow(), want.back()), "round 2: the cursor ends on n3");

    const size_t dispatched = h.DispatchCount();
    before = h.Start();
    Assert(AwaitPass(h, before), "round 3: the poll pass reached the listing");
    h.Stop();
    Assert(h.DispatchCount() == dispatched,
           "round 3: the unreadable message is not sent again (got " +
               std::to_string(h.DispatchCount() - dispatched) + " more)");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// The websocket path: it moves the cursor before it dispatches, never
// dispatches a message twice (same event id, fresh event id, or a replay
// after reconnect), delivers out-of-order live events without moving the
// cursor backwards — and what it delivered, the poll bridge never delivers
// again.
// ---------------------------------------------------------------------------
void TestWebsocketAdvancesCursorAndNeverDispatchesTwice() {
    std::cerr << "  TestWebsocketAdvancesCursorAndNeverDispatchesTwice...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));
    h.ws.refuseConnections = false;

    h.Start();
    Assert(WaitFor([&] { return h.ws.subscribeCount.load() >= 1; }, 15000),
           "the websocket connected and subscribed");

    const Json::Value w1 = Mail("w1", "2026-12-04T16:30:00Z");
    const Json::Value w2 = Mail("w2", "2026-12-04T16:31:00Z");
    const Json::Value w3 = Mail("w3", "2026-12-04T16:30:30Z");   // older than w2
    const Json::Value n1 = Mail("n1", "2026-12-04T16:40:00Z");

    h.ws.SendText(JsonCompact(WsEvent("evt-1", w1)));
    Assert(WaitFor([&] { return h.DispatchCount() >= 1; }, 5000), "a live message is dispatched");
    {
        const std::vector<DispatchRecord> got = h.Dispatches();
        Assert(got.size() == 1 && got[0].sourceMessageId == "w1" &&
                   got[0].message.find("FULL BODY w1") != std::string::npos,
               "exactly w1, with its body");
        if (!got.empty())
            Assert(RowIs(got[0].cursorRow, w1),
                   "the stored cursor was already on w1 when it went out (row: " +
                       got[0].cursorRow + ")");
    }

    h.ws.SendText(JsonCompact(WsEvent("evt-1", w1)));   // the same event again
    h.ws.SendText(JsonCompact(WsEvent("evt-2", w1)));   // the same message, a fresh event id
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    Assert(h.DispatchCount() == 1,
           "a live message is never dispatched twice, whatever its event id (got " +
               std::to_string(h.DispatchCount()) + ")");

    h.ws.SendText(JsonCompact(WsEvent("evt-3", w2)));
    Assert(WaitFor([&] { return h.DispatchCount() >= 2; }, 5000), "w2 dispatched");
    h.ws.SendText(JsonCompact(WsEvent("evt-4", w3)));
    Assert(WaitFor([&] { return h.DispatchCount() >= 3; }, 5000),
           "an out-of-order live event is still delivered");
    Assert(RowIs(h.CursorRow(), w2), "the cursor stays on the newest position, w2");

    h.ws.CloseClient();   // the transport drops; the server "replays" on reconnect
    Assert(WaitFor([&] { return h.ws.subscribeCount.load() >= 2; }, 15000),
           "the websocket reconnected and subscribed again");
    h.ws.SendText(JsonCompact(WsEvent("evt-5", w2)));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    Assert(h.DispatchCount() == 3,
           "a replay after reconnect is not dispatched again (got " +
               std::to_string(h.DispatchCount()) + ")");

    // The poll bridge takes over while the websocket is down. Everything it
    // finds in the inbox was delivered by the websocket already — except n1.
    h.Add(w1);
    h.Add(w3);
    h.Add(w2);
    h.Add(n1);
    h.ws.refuseConnections = true;
    h.ws.CloseClient();
    Assert(WaitFor([&] { return h.DispatchCount() >= 4; }, 20000),
           "with the websocket down the bridge dispatched the one message it owed");
    LetThePassFinish();
    h.Stop();

    const std::vector<DispatchRecord> got = h.Dispatches();
    Assert(got.size() == 4,
           "and nothing else: four dispatches in all (got " +
               std::to_string(got.size()) + ")");
    if (got.size() >= 4)
        Assert(got[3].sourceMessageId == "n1" &&
                   got[3].message.find("FULL BODY n1") != std::string::npos,
               "the fourth is n1, read in full");
    Assert(h.FetchedIds() == std::vector<std::string>{"n1"},
           "the bridge read exactly that one message in full");
    Assert(RowIs(h.CursorRow(), n1), "the cursor ends on n1");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// The walk comes back INCOMPLETE with newer mail already in hand: the newest
// slice of the backlog, which is all the listing showed before page 2
// failed — or before the server handed back a page token the walk had
// already used. Dispatching that slice would move the cursor past messages
// the walk never reached, and those would be skipped for good. So nothing
// goes out and nothing is read in full, the cursor stays, and the pass that
// finally completes the walk delivers the whole backlog, oldest first.
// ---------------------------------------------------------------------------
void TestIncompleteWalkDispatchesNothing() {
    std::cerr << "  TestIncompleteWalkDispatchesNothing...";
    Harness h;
    h.api.pageSize = 2;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));

    int before = h.Start();
    Assert(AwaitPass(h, before), "round 1: the poll pass reached the listing");
    h.Stop();
    Assert(RowIs(h.CursorRow(), Old(3)), "round 1: the cursor sits on the newest existing message");

    // Five messages newer than the cursor. The listing (newest first) reads
    // n5, n4 | n3, n2 | n1, old-3 | ... — and each Add puts its message on
    // top, so they are added in the opposite order.
    std::vector<Json::Value> want;
    for (size_t i = 1; i <= 5; ++i) want.push_back(New(i));
    for (size_t i = want.size(); i > 0; --i) h.Add(want[i - 1]);

    // --- Page 2 answers 500. ----------------------------------------------
    h.api.failPagedListings = true;
    before = h.Start();
    Assert(AwaitPass(h, before), "round 2: the poll pass reached the listing");
    Assert(h.Dispatches().empty(),
           "a walk that failed on page 2 dispatched nothing, though page 1 had shown the "
           "two newest (got " + std::to_string(h.DispatchCount()) + ")");
    Assert(h.FetchedIds().empty(), "round 2: and read no message in full");
    Assert(RowIs(h.CursorRow(), Old(3)), "round 2: the cursor did not move");

    // Every page readable again, the adapter never restarted: the next pass
    // walks the listing whole and delivers all five.
    h.api.failPagedListings = false;
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size(); }, 40000),
           "round 3: once every page could be read, the whole backlog was dispatched");
    LetThePassFinish();
    h.Stop();
    AssertCatchUp(h, want);
    Assert(h.FetchedIds() == IdsOf(want),
           "round 3: read in full, oldest first — and not one of them before then");
    Assert(RowIs(h.CursorRow(), want.back()), "round 3: the cursor ends on the newest message");

    // --- Page 2 is page 1 again, token included. --------------------------
    std::vector<Json::Value> want2;
    for (size_t i = 1; i <= 5; ++i) {
        want2.push_back(Mail("m" + std::to_string(i),
                             "2026-12-04T17:10:0" + std::to_string(i) + "Z"));
    }
    for (size_t i = want2.size(); i > 0; --i) h.Add(want2[i - 1]);
    h.api.repeatFirstPage = true;
    before = h.Start();
    Assert(AwaitPass(h, before), "round 4: the poll pass reached the listing");
    Assert(h.DispatchCount() == want.size(),
           "a walk the server kept on one page dispatched nothing, though the two newest "
           "were in hand (got " +
               std::to_string(static_cast<long long>(h.DispatchCount()) -
                                static_cast<long long>(want.size())) +
               " more)");
    Assert(h.FetchedIds() == IdsOf(want), "round 4: and read no message in full");
    Assert(RowIs(h.CursorRow(), want.back()), "round 4: the cursor did not move");

    h.api.repeatFirstPage = false;
    Assert(WaitFor([&] { return h.DispatchCount() >= want.size() + want2.size(); }, 40000),
           "round 5: once the pages moved on, the whole backlog was dispatched");
    LetThePassFinish();
    h.Stop();
    AssertCatchUpFrom(h, want2, want.size());
    Assert(EndsWith(h.FetchedIds(), IdsOf(want2)),
           "round 5: read in full, oldest first — and not one of them before then");
    Assert(RowIs(h.CursorRow(), want2.back()), "round 5: the cursor ends on the newest message");
    std::cerr << "ok\n";
}

// ---------------------------------------------------------------------------
// The websocket delivers a live message while the store refuses the cursor
// row. A live event is not redelivered, so it goes out on the strength of
// the in-process dedup set alone; its position is not recorded. Then the
// websocket drops, the mail it delivered is in the inbox, and the poll
// bridge takes over: that message is newer than the saved cursor, so the
// bridge reads it — and must not dispatch it a second time. Only mail
// nobody has delivered goes out.
// ---------------------------------------------------------------------------
void TestWebsocketUnsavedMessageIsNotRepeatedByThePoll() {
    std::cerr << "  TestWebsocketUnsavedMessageIsNotRepeatedByThePoll...";
    Harness h;
    for (size_t i = 1; i <= 3; ++i) h.Add(Old(i));
    h.ws.refuseConnections = false;

    h.Start();
    Assert(WaitFor([&] { return h.ws.subscribeCount.load() >= 1; }, 15000),
           "the websocket connected and subscribed");

    const Json::Value w1 = Mail("w1", "2026-12-04T16:30:00Z");
    const Json::Value n1 = Mail("n1", "2026-12-04T16:40:00Z");
    h.RefuseCursorWrites(true);
    h.ws.SendText(JsonCompact(WsEvent("evt-1", w1)));
    Assert(WaitFor([&] { return h.DispatchCount() >= 1; }, 5000), "the live message is dispatched");
    Assert(RowIs(h.CursorRow(), Old(3)),
           "but its position could not be recorded: the cursor is where it was");
    h.RefuseCursorWrites(false);

    // The transport drops; what the websocket delivered is in the inbox
    // when the bridge looks.
    h.Add(w1);
    h.Add(n1);
    h.ws.refuseConnections = true;
    h.ws.CloseClient();
    Assert(WaitFor([&] { return h.DispatchCount() >= 2; }, 20000),
           "with the websocket down the bridge delivered the one message it owed");
    LetThePassFinish();
    h.Stop();

    const std::vector<DispatchRecord> got = h.Dispatches();
    Assert(got.size() == 2,
           "and nothing else: two dispatches in all (got " + std::to_string(got.size()) + ")");
    for (size_t i = 1; i < got.size(); ++i)
        Assert(got[i].sourceMessageId != "w1",
               "the message the websocket delivered goes out once only (dispatch " +
                   std::to_string(i + 1) + " is w1 again)");
    if (got.size() >= 2)
        Assert(got[1].sourceMessageId == "n1" &&
                   got[1].message.find("FULL BODY n1") != std::string::npos,
               "the second is n1, read in full");
    Assert(h.FetchedIds() == std::vector<std::string>{"w1", "n1"},
           "the bridge read both in full: it cannot know w1 was delivered before it looks");
    Assert(RowIs(h.CursorRow(), n1), "the cursor ends on n1");
    std::cerr << "ok\n";
}

}  // namespace

int main(int argc, char** argv) {
    // A plain filter selects the scenarios whose name contains it (so
    // "Websocket" also runs "WebsocketUnsaved"); "=Name" selects exactly
    // that one — the form the mutation runs use, so that each verdict rests
    // on one scenario.
    const std::string filter = argc > 1 ? argv[1] : "";
    const bool exact = filter.rfind("=", 0) == 0;
    const std::string pattern = exact ? filter.substr(1) : filter;
    const std::vector<std::pair<std::string, void (*)()>> tests = {
        {"IncidentInbox", TestIncidentInboxDispatchesNothingOnAnyPass},
        {"EmptyInbox", TestEmptyInboxEnrollsEmptyAndFirstMailIsDispatched},
        {"NewMailAfterRestart", TestNewMailAfterRestartDispatchedOnceOldestFirstWithBodies},
        {"PagesAndTieGroups", TestCatchUpFollowsPagesAndTieGroups},
        {"RefusedCursorSave", TestRefusedCursorSaveDispatchesNothingAndRestoresFromTheRow},
        {"UndecodableRow", TestUndecodableStoredRowReEnrollsAtNewest},
        {"OwnAddressUnreadable", TestOwnAddressUnreadableDispatchesNothing},
        {"UnreadableListing", TestUnreadableListingDispatchesNothing},
        {"EnrollsOnFirstPass", TestCursorEnrollsOnTheFirstPassWhenStartCouldNot},
        {"UnreadableMessage", TestUnreadableMessageGoesOutOnceAsANotedSummary},
        {"Websocket", TestWebsocketAdvancesCursorAndNeverDispatchesTwice},
        {"IncompleteWalk", TestIncompleteWalkDispatchesNothing},
        {"WebsocketUnsaved", TestWebsocketUnsavedMessageIsNotRepeatedByThePoll},
    };
    std::cerr << "EmailPollFallbackTests:\n";
    for (const auto& [name, fn] : tests) {
        const bool selected = exact ? name == pattern
                                    : name.find(pattern) != std::string::npos;
        if (!pattern.empty() && !selected) continue;
        fn();
    }
    std::cerr << "\n";
    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s)\n";
        return 1;
    }
    std::cerr << "All EmailPollFallback tests passed!\n";
    return 0;
}
