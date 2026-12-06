#include "animus_kernel/Log.h"
#include <unordered_map>
#include <algorithm>
#include <vector>
#include "animus_kernel/ChannelAdapters.h"
#include "animus_kernel/ChannelContext.h"
#include "animus_kernel/ChannelHelpers.h"
#include "animus_kernel/MediaVault.h"

#include <iostream>

#include "animus_kernel/ChannelState.h"
#include "animus_kernel/AgentConfigStore.h"
#include "animus_kernel/ChannelManager.h"
#include "animus_kernel/tools/HttpClient.h"
#include "animus_kernel/social/TelegramTypes.h"
#include "animus_kernel/social/TelegramBotApi.h"
#include "animus_kernel/whatsapp/WABinary.h"

#include <cctype>
#include <drogon/WebSocketClient.h>
#include <drogon/HttpRequest.h>
#include <trantor/net/EventLoop.h>

namespace animus::kernel {

using namespace channel_detail;

// ============================================================================
// EmailAdapter — full implementation
// ============================================================================
//
// Poll-fallback replay guard (2026-12-04: one degraded hour replayed the
// inbox into 73 junk sessions). The inbox LISTING is a full replay surface,
// so the poll path must never dispatch from it on the strength of an
// in-memory set. The channel keeps a persisted CURSOR — its newest
// accounted message, as the exact pair (created_at, message_id) — and both
// transports move it forward and save it BEFORE every dispatch. Nothing at
// or below the cursor is ever dispatched by a poll pass again, in this
// process or after a restart.
//
//   first start    -> with no stored cursor, the adapter ENROLLS before any
//                     transport runs: it reads the listing once and places
//                     the cursor at the newest message there. So "no
//                     cursor" means "skip what exists", never "process
//                     everything", and mail that arrives afterwards is
//                     newer than the cursor.
//   catch-up       -> everything strictly newer than the cursor, oldest
//                     first, with no cap. A pass whose walk is incomplete,
//                     or whose cursor cannot be saved, stops there and
//                     says how much had gone out before it.
//   bodies         -> the listing is a summary (no text, no html — only a
//                     preview), so the poll path reads each message in full
//                     BEFORE it records the position: a message is only
//                     marked accounted once its body is at hand. One that
//                     cannot be read in full still goes out, as its listing
//                     summary with a note saying the body is missing.
//   websocket      -> not gated by the cursor (live events can arrive out
//                     of stamp order); it advances it, and it honours the
//                     shared message-id dedup set.

void EmailAdapter::RunLoop() {
    auto* rt = m_runtime.get();

    // Explicit degraded mode: config transport=poll skips the websocket.
    if (GetString(rt->config, "transport") == "poll") {
        PollLoop();
        return;
    }

    std::string apiKey = GetString(rt->config, "api_key");
    std::string inboxId = GetString(rt->config, "inbox_id");
    if (apiKey.empty() || inboxId.empty()) {
        // Config error: terminal and loud (supervisor semantics). No poll
        // fallback — the poller needs the same credentials and would 401-loop.
        ALOG_ERROR("email", "[" << rt->channel_name << "] config error: "
                  << (apiKey.empty() ? "api_key" : "inbox_id")
                  << " missing — adapter not started (set credentials and "
                     "re-enable the channel)");
        rt->ws_connected = false;
        return;
    }

    // First start with no stored cursor: place it NOW, before the websocket
    // exists, at the newest message the inbox already holds. Everything that
    // arrives from here on is newer than the cursor, so the poll path
    // reaches it whenever the websocket misses it.
    std::string enrollDetail;
    const EnrollResult enrolled = EnrollCursor(enrollDetail);
    if (enrolled != EnrollResult::Enrolled && enrolled != EnrollResult::AlreadyEnrolled) {
        ALOG_WARNING("email", "[" << rt->channel_name << "] poll cursor could not be placed "
                  "at start (" << enrollDetail << ") — the first poll pass retries; that "
                  "pass skips whatever is in the inbox when it succeeds, so mail the "
                  "websocket misses before then is lost to the poll path");
    }

    ConnectionSupervisor::Config cfg;
    cfg.name = rt->channel_name;
    cfg.host = GetString(rt->config, "ws_url", "wss://ws.agentmail.to");
    cfg.path = "/v0";
    cfg.query["api_key"] = apiKey;

    ConnectionSupervisor::Callbacks cbs;

    cbs.on_connected = [this, rt, inboxId]() {
        rt->ws_connected = true;
        // Subscribe on EVERY (re)connect — idempotent by contract (D3):
        // connections drop; subscriptions are rebuilt by design.
        Json::Value subscribe;
        subscribe["type"] = "subscribe";
        subscribe["event_types"] = Json::Value(Json::arrayValue);
        subscribe["event_types"].append("message.received");
        subscribe["inbox_ids"] = Json::Value(Json::arrayValue);
        subscribe["inbox_ids"].append(inboxId);
        m_supervisor->SendText(JsonCompact(subscribe));
        ALOG_INFO("email", "[" << rt->channel_name << "] WS connected + subscribed (inbox "
                  << inboxId << ")");
    };

    cbs.on_message = [this, rt](const std::string& message) {
        auto root = ParseJson(message);
        std::string eventType = GetString(root, "event_type");
        std::string msgType = GetString(root, "type");

        if (msgType == "subscribed") {
            ALOG_DEBUG("email", "WS: subscribed ack");
            return;
        }

        if (msgType == "error") {
            std::string errName = GetString(root, "name");
            std::string errMsg = GetString(root, "message");
            ALOG_ERROR("email", "WS error: " << errName << ": " << errMsg);
            if (errName == "authentication_error" || errName == "authorization_error" ||
                errName == "invalid_api_key") {
                rt->ws_connected = false;
                // Terminal: reconnecting would loop the same rejection.
                m_supervisor->FatalError("agentmail auth rejected: " + errName);
            }
            return;
        }

        if (eventType == "message.received" || eventType == "message.received.spam" ||
            eventType == "message.received.blocked" || eventType == "message.received.unauthenticated") {
            std::string eventId = GetString(root, "event_id");
            Json::Value msgObj = root["message"];
            std::string wsMsgId = GetString(msgObj, "message_id");

            // The spam / blocked / unauthenticated variants are seen and
            // withheld, as before: the event id is remembered; the message
            // is neither dispatched nor positioned.
            if (eventType != "message.received") {
                std::lock_guard<std::mutex> lock(m_cursorMutex);
                if (!eventId.empty()) rt->RememberEventStr(eventId);
                return;
            }

            // Cross-transport dedup (#60), with the result now honoured for
            // the message id too: a message id already in this set was
            // dispatched — by this websocket, or by a poll pass while this
            // websocket was down — and is not dispatched again when the
            // server replays its event on reconnect (a replay can carry a
            // fresh event id, so the event id alone cannot catch it).
            //
            // Then move the cursor past this message BEFORE dispatching it,
            // so a poll pass that takes over — in this process or after a
            // restart — starts strictly after it. The websocket itself is
            // NOT gated by the cursor: it only ever sees live events, and
            // those can arrive out of stamp order.
            EmailMessageKey key;
            bool allowed = true;
            bool persisted = true;
            bool positioned = true;
            {
                std::lock_guard<std::mutex> lock(m_cursorMutex);
                if (!eventId.empty() && !rt->RememberEventStr(eventId)) {
                    allowed = false;
                } else if (!wsMsgId.empty() && !rt->RememberEventStr(wsMsgId)) {
                    allowed = false;
                } else if (m_cursor.enrolled) {
                    positioned = EmailKeyFromMessage(msgObj, key);
                    if (positioned) {
                        persisted = PlaceCursorLocked(key, false) != CursorSave::Failed;
                    }
                }
            }
            if (!allowed) {
                ALOG_DEBUG("email", "[" << rt->channel_name << "] WS message " << wsMsgId
                          << " was already dispatched — not dispatched again");
                return;
            }
            if (!positioned) {
                // Dispatched on the dedup set alone. Nothing can mark this
                // message accounted, so a poll pass after a restart may
                // dispatch it once more. Loud on purpose.
                ALOG_WARNING("email", "[" << rt->channel_name << "] WS message " << wsMsgId
                          << " carries no usable created_at/message_id — dispatching it, "
                             "but its position is NOT recorded: after a restart the poll "
                             "path may dispatch it once more");
            }
            if (!persisted) {
                // A live event is not redelivered, so the message goes out
                // on the strength of the in-process dedup set alone. The
                // saved cursor stays where it was (the move was rolled
                // back), so after a restart this message is newer than it.
                // Loud on purpose: while this repeats, the cursor is not
                // durable.
                ALOG_WARNING("email", "[" << rt->channel_name << "] poll cursor could not be "
                          "saved (config store rejected the write) — dispatching websocket "
                          << "message " << wsMsgId << " regardless; its position is NOT "
                             "recorded, so after a restart it may be dispatched once more");
            }
            rt->last_ws_event = std::chrono::steady_clock::now();
            ProcessMessage(msgObj);
        }
    };

    cbs.on_closed = [rt](const std::string&) {
        rt->ws_connected = false;  // reconnect + transition logging: supervisor
    };

    m_supervisor = std::make_unique<ConnectionSupervisor>();

    // #60: the supervisor owns the WS on its own thread; this thread runs
    // the fallback monitor. While the WS is unhealthy beyond the grace
    // window, bridge to the poll transport (degraded mode) so capture
    // survives WS storms; the supervisor keeps reconnecting meanwhile and
    // the bridge disengages the moment it is Connected again. Shared
    // message_id dedup makes the overlap safe.
    std::thread wsThread([this, cfg, cbs = std::move(cbs)]() mutable {
        m_supervisor->Run(cfg, std::move(cbs));
    });

    const bool fallbackEnabled =
        GetString(rt->config, "poll_fallback", "auto") != "off";
    const auto engageAfter = std::chrono::seconds(
        std::max<int64_t>(1, GetInt(rt->config, "poll_fallback_after", 60)));
    PollFallbackGate gate(engageAfter);

    bool terminalLogged = false;
    while (rt->active) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!rt->active) break;

        const auto st = m_supervisor->state();
        if (st == ConnectionSupervisor::State::Error) {
            // Terminal (auth rejection): WS thread is finished. No poll
            // fallback here — same credentials would 401-loop.
            if (!terminalLogged) {
                ALOG_ERROR("email", "[" << rt->channel_name << "] supervisor terminal: "
                          << m_supervisor->last_error()
                          << " — email adapter DOWN (poll fallback intentionally "
                             "withheld; fix credentials and re-enable)");
                terminalLogged = true;
            }
            break;
        }

        const bool connected = st == ConnectionSupervisor::State::Connected;
        switch (gate.Tick(std::chrono::steady_clock::now(), connected)) {
        case PollFallbackGate::Decision::Engage:
            m_pollFallbackActive = true;
            rt->next_attempt = std::chrono::steady_clock::now();
            ALOG_WARNING("email", "[" << rt->channel_name << "] WS unhealthy for "
                        << engageAfter.count()
                        << "s (last: " << m_supervisor->last_error()
                        << ") — poll fallback ENGAGED (degraded: ~25s capture "
                           "latency; WS keeps reconnecting)");
            break;
        case PollFallbackGate::Decision::Disengage:
            m_pollFallbackActive = false;
            ALOG_INFO("email", "[" << rt->channel_name << "] WS recovered — "
                      "poll fallback disengaged");
            break;
        case PollFallbackGate::Decision::None:
            break;
        }

        if (m_pollFallbackActive &&
            std::chrono::steady_clock::now() >= rt->next_attempt) {
            PollOnce();
        }
    }

    m_pollFallbackActive = false;
    m_supervisor->RequestStop();
    wsThread.join();
    rt->ws_connected = false;
}

void EmailAdapter::Stop() {
    if (m_supervisor) m_supervisor->RequestStop();
    PollerAdapterBase::Stop();
}

bool EmailAdapter::IsConnected() const {
    if (m_supervisor)
        // Functional = WS connected OR degraded poll bridge active (#60).
        // Degraded detail lives in the log lines, not in this bool.
        return m_supervisor->state() == ConnectionSupervisor::State::Connected
               || m_pollFallbackActive.load();
    return PollerAdapterBase::IsConnected();
}

void EmailAdapter::OnInit(const ChannelState& state) {
    // Scope "" and the channel.<name>. prefix on purpose: that is where
    // every channel row lives (ChannelManager keeps type, enabled and
    // config there) and the scope ChannelManager::DeleteChannel sweeps — so
    // a deleted-and-recreated channel starts without a cursor and re-enrolls
    // instead of inheriting a stale position.
    m_cursorKey = "channel." + state.name + ".polling.cursor";
    m_cursor = EmailCursor{};
    if (!m_ctx.configStore) return;   // no store: the cursor lives in memory only
    // The row, not the cache: a save the store refused stays cached as a
    // position that never reached disk, and restoring that would skip mail
    // the refusal held back.
    const std::string stored = m_ctx.configStore->ReadPersisted("", m_cursorKey);
    if (stored.empty()) return;       // first start: RunLoop enrolls
    EmailCursor decoded;
    if (DecodeEmailCursor(stored, decoded)) {
        m_cursor = decoded;
        ALOG_INFO("email", "[" << state.name << "] poll cursor restored at "
                  << (decoded.key.messageId.empty()
                          ? std::string("an empty inbox")
                          : decoded.key.createdAt + " (" + decoded.key.messageId + ")"));
        return;
    }
    // Never read a position out of a row that does not decode. Left absent,
    // the cursor re-enrolls at the newest message — the direction that can
    // only skip, never replay.
    ALOG_WARNING("email", "[" << state.name << "] stored poll cursor is unreadable — "
              "re-enrolling at the newest message; nothing already in the inbox "
              "will be dispatched");
}

/// Move the cursor to `key` and save it. REQUIRES m_cursorMutex held.
///
/// `enroll` places an absent cursor (the key is adopted as-is). Otherwise
/// the cursor only ever moves forward: a key at or below it is NotNewer and
/// nothing changes. A save the store does not confirm is rolled back in
/// memory too, so the caller stays on the last position that is on disk.
EmailAdapter::CursorSave EmailAdapter::PlaceCursorLocked(const EmailMessageKey& key,
                                                         bool enroll) {
    if (!enroll && !EmailCursorAllows(m_cursor, key)) return CursorSave::NotNewer;
    const EmailCursor before = m_cursor;
    m_cursor.enrolled = true;
    m_cursor.key = key;
    // Without a store (or before OnInit named the row) the position is
    // in-memory only: not a failure, and not durable either.
    if (!m_ctx.configStore || m_cursorKey.empty()) return CursorSave::NoStore;
    const std::string encoded = EncodeEmailCursor(m_cursor);
    m_ctx.configStore->Set("", m_cursorKey, encoded);
    if (m_ctx.configStore->ReadPersisted("", m_cursorKey) == encoded) return CursorSave::Saved;
    m_cursor = before;
    return CursorSave::Failed;
}

/// The inbox's own address (bare), for the poll path's self-send guard.
/// Empty when it could not be read.
///
/// `GET /v0/inboxes/{id}` answers a FLAT object — organization_id, pod_id,
/// inbox_id, email, display_name, status_until, updated_at, created_at — so
/// the address is the top-level `email` (read live 2026-12-05).
std::string EmailAdapter::OwnInboxAddress() {
    auto* rt = m_runtime.get();
    HttpClient::Request req;
    req.timeout_seconds = 10;
    req.url = GetString(rt->config, "api_url", "https://api.agentmail.to") +
              "/v0/inboxes/" + GetString(rt->config, "inbox_id");
    req.headers["Authorization"] = "Bearer " + GetString(rt->config, "api_key");
    const auto resp = m_ctx.httpClient.Execute(req);
    if (resp.status_code != 200) return "";
    const Json::Value inbox = ParseJson(resp.body);
    return BareAddress(GetString(inbox, "email"));
}

/// The message behind a listing entry, read in full. The listing is a
/// summary: its entries carry no body (no text, no html, no extracted_text —
/// only a short preview), so the poll path reads a message before it
/// dispatches it. `error` receives the reason it could not be read (empty
/// otherwise); `out` is left untouched on failure.
bool EmailAdapter::FetchFullMessage(const std::string& messageId, Json::Value& out,
                                    std::string& error) {
    auto* rt = m_runtime.get();
    error.clear();
    HttpClient::Request req;
    req.timeout_seconds = 10;
    // The id is bracketed on the wire ("<...@email.amazonses.com>"); raw
    // angle brackets in the path are refused with an empty 400 (live,
    // 2026-12-05), so the id is percent-encoded.
    req.url = GetString(rt->config, "api_url", "https://api.agentmail.to") +
              "/v0/inboxes/" + GetString(rt->config, "inbox_id") +
              "/messages/" + UrlEncode(messageId);
    req.headers["Authorization"] = "Bearer " + GetString(rt->config, "api_key");
    const auto resp = m_ctx.httpClient.Execute(req);
    if (resp.status_code != 200) {
        error = "HTTP " + std::to_string(resp.status_code) +
                (resp.error.empty() ? std::string() : " (" + resp.error + ")");
        return false;
    }
    const Json::Value full = ParseJson(resp.body);
    if (!full.isObject()) {
        error = "the message is not a JSON object";
        return false;
    }
    out = full;
    return true;
}

/// The listing reader shared by enrollment and every poll pass. `error`
/// receives the reason a page could not be read (empty otherwise).
///
/// Only `limit` and `page_token` are sent — the pair the live paging probe
/// verified (stable position cursors, strictly older pages, no overlap). No
/// include_* flag either: the listing then holds what a clean
/// `message.received` delivers, while spam, blocked and unauthenticated
/// mail stay out.
std::function<EmailListingPage(const std::string& token)>
EmailAdapter::MakeListingFetcher(std::string& error) {
    auto* rt = m_runtime.get();
    const std::string apiKey = GetString(rt->config, "api_key");
    const std::string apiBase = GetString(rt->config, "api_url", "https://api.agentmail.to");
    const std::string listUrl = apiBase + "/v0/inboxes/" + GetString(rt->config, "inbox_id") +
                                "/messages?limit=" + std::to_string(kEmailPollPageSize);
    error.clear();
    return [this, apiKey, listUrl, &error](const std::string& token) -> EmailListingPage {
        EmailListingPage page;
        HttpClient::Request req;
        req.timeout_seconds = 10;
        req.url = token.empty() ? listUrl : listUrl + "&page_token=" + UrlEncode(token);
        req.headers["Authorization"] = "Bearer " + apiKey;

        const auto resp = m_ctx.httpClient.Execute(req);
        if (resp.status_code != 200) {
            error = "HTTP " + std::to_string(resp.status_code) +
                    (resp.error.empty() ? std::string() : " (" + resp.error + ")");
            return page;
        }
        const Json::Value json = ParseJson(resp.body);
        if (!json.isObject() || !json["messages"].isArray()) {
            error = "the listing is not a JSON object with a messages array";
            return page;
        }
        page.ok = true;
        for (const auto& msg : json["messages"]) page.messages.push_back(msg);
        page.nextPageToken = GetString(json, "next_page_token");
        return page;
    };
}

/// Enrollment: place an ABSENT cursor at the newest message the inbox
/// already holds. That is what makes "no cursor" mean "skip what exists".
/// Runs once at adapter start, before any transport exists, and again from
/// a poll pass if that attempt failed. `detail` receives the reason for a
/// failure (empty otherwise).
EmailAdapter::EnrollResult EmailAdapter::EnrollCursor(std::string& detail) {
    detail.clear();
    {
        std::lock_guard<std::mutex> lock(m_cursorMutex);
        if (m_cursor.enrolled) return EnrollResult::AlreadyEnrolled;
    }
    std::string fetchError;
    const auto fetchPage = MakeListingFetcher(fetchError);
    const EmailEnrollResult enroll = FindNewestEmail(fetchPage);
    if (!enroll.ok) {
        detail = std::string("the listing could not be read to its end (") +
                 EmailWalkStopName(enroll.stop) +
                 (fetchError.empty() ? std::string() : ": " + fetchError) + ")";
        return EnrollResult::ListingUnreadable;
    }
    std::lock_guard<std::mutex> lock(m_cursorMutex);
    if (m_cursor.enrolled) return EnrollResult::AlreadyEnrolled;  // moved meanwhile
    if (PlaceCursorLocked(enroll.newest, true) == CursorSave::Failed) {
        detail = "the config store did not accept the cursor row";
        return EnrollResult::NotSaved;
    }
    ALOG_INFO("email", "[" << m_runtime->channel_name << "] poll cursor enrolled at "
              << (enroll.newest.messageId.empty()
                      ? std::string("an empty inbox")
                      : enroll.newest.createdAt + " (" + enroll.newest.messageId + ")")
              << " — " << enroll.seen << " message(s) already in the inbox are skipped; "
                 "the poll path dispatches only mail newer than this position");
    return EnrollResult::Enrolled;
}

void EmailAdapter::PollLoop() {
    auto* rt = m_runtime.get();
    ALOG_INFO("email", "Poll loop started for " << rt->channel_name);

    while (rt->active) {
        auto now = std::chrono::steady_clock::now();
        if (now < rt->next_attempt) {
            std::this_thread::sleep_for(rt->next_attempt - now);
        }
        if (!rt->active) break;
        PollOnce();
    }
}

/// One HTTP poll pass (explicit transport=poll and the #60 degraded-mode
/// bridge share this). Paces itself via rt->next_attempt: 25s after a
/// clean pass, 30s after a failed one.
///
/// Dispatches exactly what is strictly newer than the cursor, oldest first,
/// with no cap — and only after moving the saved cursor past each message,
/// before that message goes out. A pass that cannot keep that contract
/// stops, and its log line says how much had gone out before it did.
bool EmailAdapter::PollOnce() {
    auto* rt = m_runtime.get();
    const auto now = std::chrono::steady_clock::now();

    std::string lastFetchError;
    const auto fetchPage = MakeListingFetcher(lastFetchError);

    const auto cleanPass = [&]() {
        rt->consecutive_errors = 0;
        rt->next_attempt = now + std::chrono::seconds(25);
        return true;
    };
    const auto abortPass = [&](const std::string& why) {
        rt->consecutive_errors++;
        rt->next_attempt = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        ALOG_ERROR("email", "[" << rt->channel_name << "] poll pass aborted: " << why
                  << " (next attempt in 30s)");
        return false;
    };

    // --- Absent cursor (the start-time enrollment failed): enroll now. ---
    // Nothing is dispatched on this pass: everything in the inbox is, by
    // definition, at or below the position just placed.
    std::string detail;
    const EnrollResult enrolled = EnrollCursor(detail);
    if (enrolled == EnrollResult::Enrolled) return cleanPass();
    if (enrolled != EnrollResult::AlreadyEnrolled) {
        return abortPass("the cursor could not be enrolled — " + detail +
                         "; nothing was dispatched");
    }

    // --- Catch-up: everything strictly newer than the cursor. -------------
    EmailCursor cursor;
    {
        std::lock_guard<std::mutex> lock(m_cursorMutex);
        cursor = m_cursor;
    }
    const EmailWalkResult walk = WalkEmailListing(cursor, fetchPage);

    // An incomplete walk dispatches NOTHING. Candidates arrive newest-first,
    // so an interrupted walk has collected the NEWEST slice of the backlog;
    // dispatching it would move the cursor past messages the walk never
    // reached, and those would be skipped for good.
    if (walk.stop == EmailWalkStop::FetchFailed) {
        return abortPass("listing fetch failed after " + std::to_string(walk.pages) +
                         " page(s)" +
                         (lastFetchError.empty() ? std::string() : ": " + lastFetchError) +
                         " — nothing was dispatched");
    }
    if (walk.stop == EmailWalkStop::TokenRepeated || walk.stop == EmailWalkStop::PageLimit) {
        return abortPass(std::string("listing walk incomplete (") + EmailWalkStopName(walk.stop) +
                         ") with " + std::to_string(walk.candidates.size()) +
                         " newer message(s) seen — nothing was dispatched");
    }
    if (walk.candidates.empty()) {
        ALOG_DEBUG("email", "[" << rt->channel_name << "] poll pass: nothing newer than "
                  << "the cursor");
        return cleanPass();
    }

    // Self-send guard. The listing includes what this inbox sent itself; the
    // websocket never sees that (label=sent fires no message.received). The
    // `sent` label is the first signal and the sender address the second —
    // and an address that cannot be read makes own mail UNRECOGNISABLE, so
    // the pass stops here rather than guess.
    if (m_pollOwnAddress.empty()) m_pollOwnAddress = OwnInboxAddress();
    if (m_pollOwnAddress.empty()) {
        return abortPass("the inbox's own address could not be read, so own sent mail "
                         "cannot be recognised — nothing was dispatched");
    }
    const std::set<std::string> ownAddresses{m_pollOwnAddress};

    // Oldest first — by the cursor's total order, NOT by reversed listing
    // order: inside one millisecond the listing may order ids either way, and
    // dispatching a larger id first would strand its smaller neighbours
    // below the cursor forever.
    std::vector<EmailMessageKey> keys;
    std::vector<size_t> order;
    keys.reserve(walk.candidates.size());
    order.reserve(walk.candidates.size());
    for (size_t i = 0; i < walk.candidates.size(); ++i) {
        // The walk collects only entries this accepts.
        EmailMessageKey key;
        (void)EmailKeyFromMessage(walk.candidates[i], key);
        keys.push_back(key);
        order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return CompareEmailKeys(keys[a], keys[b]) < 0;
    });

    size_t dispatched = 0, skippedOwn = 0, skippedAccounted = 0, summaries = 0;
    for (const size_t i : order) {
        const Json::Value& msg = walk.candidates[i];

        // Own sent mail is accounted for, never dispatched: the cursor moves
        // past it, so that no later pass walks it again.
        if (IsOwnEmail(msg, ownAddresses)) {
            std::lock_guard<std::mutex> lock(m_cursorMutex);
            if (EmailCursorAllows(m_cursor, keys[i]) &&
                PlaceCursorLocked(keys[i], false) == CursorSave::Failed) {
                return abortPass("the cursor could not be saved at " + keys[i].createdAt +
                                 " (" + keys[i].messageId + "); " +
                                 std::to_string(dispatched) +
                                 " message(s) were dispatched before it, the rest wait");
            }
            ++skippedOwn;
            continue;
        }

        // The exact predicate, before anything is read: the walk collects by
        // timestamp, so the cursor's own message — and its smaller-id tie
        // neighbours — are candidates on every pass. They are accounted for
        // and never fetched.
        {
            std::lock_guard<std::mutex> lock(m_cursorMutex);
            if (!EmailCursorAllows(m_cursor, keys[i])) {
                ++skippedAccounted;
                continue;
            }
        }

        // The listing entry is a summary (no body), so the message is read
        // in full BEFORE its position is recorded: a message is only ever
        // marked accounted once its body is at hand. One that cannot be read
        // still goes out — as its summary, with a note — rather than being
        // lost to the poll path.
        Json::Value full = msg;
        std::string fetchError;
        const bool readInFull = FetchFullMessage(keys[i].messageId, full, fetchError);

        {
            std::lock_guard<std::mutex> lock(m_cursorMutex);
            if (!EmailCursorAllows(m_cursor, keys[i])) {
                // The websocket path moved the cursor past it meanwhile.
                ++skippedAccounted;
                continue;
            }
            if (PlaceCursorLocked(keys[i], false) == CursorSave::Failed) {
                return abortPass("the cursor could not be saved at " + keys[i].createdAt +
                                 " (" + keys[i].messageId + "); " +
                                 std::to_string(dispatched) +
                                 " message(s) were dispatched before it, the rest wait");
            }
            if (!rt->RememberEventStr(keys[i].messageId)) {
                // Already in the shared dedup set: the websocket path
                // dispatched it and could not save that position (its own
                // log line says so). Accounted for now.
                ++skippedAccounted;
                continue;
            }
        }

        if (!readInFull) {
            ++summaries;
            ALOG_WARNING("email", "[" << rt->channel_name << "] poll: message "
                      << keys[i].messageId << " could not be read in full (" << fetchError
                      << ") — dispatching its listing summary, whose body is missing");
            std::string note =
                "[Poll fallback: the body of this message could not be fetched. "
                "Read it with the email tool.]";
            const std::string preview = GetString(msg, "preview");
            if (!preview.empty()) note += "\n\nPreview: " + preview;
            full["text"] = note;
        }
        ProcessMessage(full);
        ++dispatched;
    }

    if (dispatched > 0 || skippedOwn > 0 || skippedAccounted > 0 || summaries > 0 ||
        walk.skippedUnpositionable > 0) {
        ALOG_INFO("email", "[" << rt->channel_name << "] poll pass: dispatched " << dispatched
                  << " (" << summaries << " as summary only), own sent skipped " << skippedOwn
                  << ", already accounted " << skippedAccounted
                  << ", unusable stamp/id " << walk.skippedUnpositionable
                  << " (" << walk.pages << " page(s), " << EmailWalkStopName(walk.stop) << ")");
    }
    return cleanPass();
}

void EmailAdapter::ProcessMessage(const Json::Value& msg) {
    std::string threadId  = GetString(msg, "thread_id");
    std::string messageId = GetString(msg, "message_id");
    std::string sender    = GetString(msg, "from");
    std::string subject   = GetString(msg, "subject");

    std::string bodyText = GetString(msg, "text");
    if (bodyText.empty()) bodyText = GetString(msg, "extracted_text");
    if (bodyText.empty()) {
        std::string htmlBody = GetString(msg, "html");
        if (!htmlBody.empty()) bodyText = StripHtmlSimple(htmlBody);
    }

    std::string routingKey = "thread:" + threadId;
    std::string sessionType = "email:chat";

    // ------------------------------------------------------------------
    // #15/#42 context-card migration (#59): attribution line + verbatim
    // human-facing header preamble in the turn; routing ids as card
    // targets; explicit reply instructions; no inline hints.
    // ------------------------------------------------------------------
    auto renderAddressList = [](const Json::Value& v) -> std::string {
        if (v.isString()) return v.asString();
        if (!v.isArray()) return "";
        std::string out;
        for (const auto& a : v) {
            std::string addr = a.isString()
                ? a.asString()
                : (a.isObject() ? a.get("email", "").asString() : "");
            if (addr.empty()) continue;
            if (!out.empty()) out += ", ";
            out += addr;
        }
        return out;
    };
    std::string toLine   = renderAddressList(msg.get("to", Json::Value()));
    std::string ccLine   = renderAddressList(msg.get("cc", Json::Value()));
    std::string dateLine = GetString(msg, "created_at");

    std::string displayText;
    if (!subject.empty()) {
        displayText = "Email message from " + sender + " in thread \"" + subject + "\":\n";
    } else {
        displayText = "Email message from " + sender + ":\n";
    }
    displayText += "From: " + sender + "\n";
    if (!toLine.empty())    displayText += "To: " + toLine + "\n";
    if (!ccLine.empty())    displayText += "Cc: " + ccLine + "\n";
    if (!dateLine.empty())  displayText += "Date: " + dateLine + "\n";
    if (!subject.empty())   displayText += "Subject: " + subject + "\n";
    displayText += "\n" + bodyText;

    // Context card (#15/#42) — tool-only delivery: a text reply is never
    // an email send.
    Json::Value meta;
    meta["message_type"] = "email";
    meta["delivery"] = "tool";
    Json::Value origin;
    if (!sender.empty()) {
        origin["user"] = sender;               // #150: feeds author_handle
        origin["user_display"] = sender;
        origin["user_id"] = sender;            // address = stable-ish id
    }
    if (!subject.empty()) origin["channel"] = subject;  // display-only
    meta["origin"] = origin;
    meta["email_thread_id"] = threadId;
    if (!messageId.empty()) meta["source_message_id"] = messageId;
    meta["reply_instructions"] =
        "Reply using the channels tool with action=reply; thread_id is "
        "provided by the arrival and filled automatically. The reply is "
        "sent to the email thread — all thread participants see it. Quote "
        "sparingly; the thread carries its own history. Text replies are "
        "NOT delivered.";

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    std::string metadata = Json::writeString(wb, meta);

    Dispatch(routingKey, displayText, sessionType, metadata);
}

void EmailAdapter::SendReply(const ChannelReplyTarget& target, const std::string& text) {
    auto* rt = m_runtime.get();
    std::string apiKey = GetString(rt->config, "api_key");
    std::string inboxId = target.email_inbox_id.empty()
        ? GetString(rt->config, "inbox_id") : target.email_inbox_id;
    if (apiKey.empty() || inboxId.empty()) return;

    Json::Value payload(Json::objectValue);
    payload["text"] = text;
    if (!target.email_thread_id.empty()) payload["thread_id"] = target.email_thread_id;

    HttpClient::Request req;
    req.method = "POST";
    req.url = std::string("https://api.agentmail.to/v0/inboxes/") + inboxId + "/messages/send";
    req.headers["Authorization"] = "Bearer " + apiKey;
    req.headers["Content-Type"] = "application/json";
    req.body = JsonCompact(payload);

    auto resp = m_ctx.httpClient.Execute(req);
    ALOG_DEBUG("email", "Reply: " << resp.status_code
              << " thread=" << target.email_thread_id);
}

// ============================================================================
// DiscordAdapter — SendReply + ProcessMessage (Gateway loop stays in
// DiscordGatewayLoop.cpp as ChannelManager method for now, as it's 616 lines
// of WebSocket protocol code with deep ChannelManager coupling)
// ============================================================================

void DiscordAdapter::RunLoop() {
    // Discord Gateway loop remains in DiscordGatewayLoop.cpp as a
    // ChannelManager method. It will be migrated to this adapter in a
    // future refactor. For now, this adapter handles SendReply only.
    auto* rt = m_runtime.get();
    ALOG_DEBUG("discord", "Gateway loop is handled by ChannelManager for now. "
              << "SendReply is handled by DiscordAdapter.");
    // Keep the thread alive
    while (rt->active && !m_stopRequested) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

void DiscordAdapter::ProcessMessage(const std::string& channelId,
                                     const std::string& messageId,
                                     const std::string& authorId,
                                     const std::string& authorUsername,
                                     const std::string& content) {
    std::string routingKey = "peer:" + channelId;
    std::string sessionType = "discord:chat";

    std::string prompt = "Discord message from " + authorUsername + ":\n" + content +
        "\n\nYou are responding via Discord. Respond naturally — your reply will be sent automatically.";

    Dispatch(routingKey, prompt, sessionType);
}

void DiscordAdapter::SendReply(const ChannelReplyTarget& target, const std::string& text) {
    auto* rt = m_runtime.get();
    std::string channelId = !target.peer_id.empty() ? target.peer_id : target.post_id;
    std::string botToken = GetString(rt->config, "bot_token");
    if (botToken.empty() || channelId.empty()) {
        if (m_ctx.sendFailure) {
            m_ctx.sendFailure(target, "no bot token or channel id configured");
        }
        return;
    }

    // Per-channel limit override; Discord's hard content cap is 2000 (#30).
    const int64_t limitCfg = GetInt(rt->config, "max_message_length", 2000);
    const size_t limit = static_cast<size_t>(limitCfg > 64 ? limitCfg : 2000);
    const auto chunks = SplitForLimit(text, limit);

    for (size_t i = 0; i < chunks.size(); ++i) {
        Json::Value body;
        body["content"] = chunks[i];

        HttpClient::Request req;
        req.method = "POST";
        req.url = "https://discord.com/api/v10/channels/" + channelId + "/messages";
        req.headers["Authorization"] = "Bot " + botToken;
        req.headers["Content-Type"] = "application/json";
        req.body = JsonCompact(body);
        req.follow_redirects = false;

        auto resp = m_ctx.httpClient.Execute(req);
        if (resp.status_code == 200 || resp.status_code == 201) {
            ALOG_DEBUG("discord", "Message sent to " << channelId
                      << (chunks.size() > 1
                          ? " [" + std::to_string(i + 1) + "/" + std::to_string(chunks.size()) + "]"
                          : ""));
        } else {
            // Loud failure with a witness into the session: the reply did not
            // land, and the agent must be able to see that (#30).
            std::string err = "HTTP " + std::to_string(resp.status_code)
                + ", chunk " + std::to_string(i + 1) + "/" + std::to_string(chunks.size())
                + " not delivered";
            ALOG_WARNING("discord", "SendReply failed (" << err << ")");
            if (m_ctx.sendFailure) {
                m_ctx.sendFailure(target, err);
            }
            // Continue with remaining chunks: partial delivery beats none,
            // and the failure note carries the chunk detail.
        }
    }
}

// ============================================================================
// WhatsAppAdapter — SendReply + QR (Gateway loop stays in
// WhatsAppGatewayLoop.cpp as ChannelManager method, 1547 lines)
// ============================================================================

void WhatsAppAdapter::RunLoop() {
    auto* rt = m_runtime.get();
    ALOG_DEBUG("whatsapp", "Gateway loop is handled by ChannelManager for now.");
    while (rt->active && !m_stopRequested) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

void WhatsAppAdapter::SendReply(const ChannelReplyTarget& target, const std::string& text) {
    std::lock_guard<std::mutex> lock(m_outboxMutex);
    WhatsAppOutboundMessage msg;
    msg.baseJid = target.peer_id;
    msg.jid = target.peer_id;
    msg.text = text;
    msg.is_group = animus::whatsapp::isJidGroup(target.peer_id);
    m_outbox.push_back(std::move(msg));
}

std::string WhatsAppAdapter::GetQrUrl() const {
    if (!m_runtime) return "";
    std::lock_guard<std::mutex> lock(m_runtime->whatsapp_qr_mutex);
    return m_runtime->whatsapp_qr_url;
}

// ============================================================================
// SlackAdapter — full Socket Mode + Polling implementation
// ============================================================================

void SlackAdapter::OnInit(const ChannelState& state) {
    m_useSocketMode = !GetString(state.config, "app_token").empty();
}

void SlackAdapter::RunLoop() {
    if (m_useSocketMode) {
        SocketModeLoop();
    } else {
        PollingLoop();
    }
}

void SlackAdapter::SocketModeLoop() {
    auto* rt = m_runtime.get();
    ALOG_DEBUG("slack-socket", "Socket Mode loop starting for " << rt->channel_name);

    const std::string appToken = GetString(rt->config, "app_token");
    const std::string botToken = GetString(rt->config, "bot_token");

    // Resolve bot user ID for self-filtering
    std::string botUserId = GetString(rt->config, "bot_user_id");
    if (botUserId.empty() && !botToken.empty()) {
        HttpClient::Request authReq;
        authReq.method = "POST";
        authReq.url = "https://slack.com/api/auth.test";
        authReq.headers["Authorization"] = "Bearer " + botToken;
        authReq.headers["Content-Type"] = "application/x-www-form-urlencoded";
        authReq.body = "";
        authReq.follow_redirects = false;

        auto authResp = m_ctx.httpClient.Execute(authReq);
        if (authResp.status_code == 200) {
            auto data = ParseJson(authResp.body);
            if (data.isMember("ok") && data["ok"].asBool()) {
                botUserId = data["user_id"].asString();
                ALOG_DEBUG("slack-socket", "Resolved bot user ID: " << botUserId);
            }
        }
    }

    // Display-name resolution (#42): Slack ids are stable but unreadable.
    // Resolve once per connection and cache (Discord GUILD_CREATE precedent).
    std::unordered_map<std::string, std::string> userNameCache;
    std::unordered_map<std::string, std::string> channelNameCache;
    auto apiFormPost = [this, botToken](const std::string& method,
                                        const std::string& body) -> Json::Value {
        HttpClient::Request req;
        req.method = "POST";
        req.url = "https://slack.com/api/" + method;
        req.headers["Authorization"] = "Bearer " + botToken;
        req.headers["Content-Type"] = "application/x-www-form-urlencoded";
        req.body = body;
        req.follow_redirects = false;
        auto resp = m_ctx.httpClient.Execute(req);
        if (resp.status_code != 200) return Json::Value();
        return ParseJson(resp.body);
    };
    auto resolveUser = [&](const std::string& uid) -> std::string {
        auto it = userNameCache.find(uid);
        if (it != userNameCache.end()) return it->second;
        std::string name = uid;
        auto data = apiFormPost("users.info", "user=" + uid);
        if (data.isObject() && data.get("ok", false).asBool()
            && data["user"].isObject()) {
            const auto& prof = data["user"]["profile"];
            name = GetString(prof, "display_name");
            if (name.empty()) name = GetString(prof, "real_name");
            if (name.empty()) name = GetString(data["user"], "name");
            if (name.empty()) name = uid;
        }
        userNameCache[uid] = name;
        return name;
    };
    auto resolveChannel = [&](const std::string& cid) -> std::string {
        auto it = channelNameCache.find(cid);
        if (it != channelNameCache.end()) return it->second;
        std::string name = cid;
        auto data = apiFormPost("conversations.info", "channel=" + cid);
        if (data.isObject() && data.get("ok", false).asBool()
            && data["channel"].isObject()) {
            name = GetString(data["channel"], "name");
            if (name.empty()) name = cid;
        }
        channelNameCache[cid] = name;
        return name;
    };

    while (rt->active && !m_stopRequested) {
        // Step 1: Get WebSocket URL
        HttpClient::Request connReq;
        connReq.method = "POST";
        connReq.url = "https://slack.com/api/apps.connections.open";
        connReq.headers["Authorization"] = "Bearer " + appToken;
        connReq.headers["Content-Type"] = "application/x-www-form-urlencoded";
        connReq.body = "";
        connReq.follow_redirects = false;

        auto connResp = m_ctx.httpClient.Execute(connReq);
        if (connResp.status_code != 200) {
            ALOG_WARNING("slack-socket", "apps.connections.open failed (HTTP "
                      << connResp.status_code << ")");
            for (int i = 0; i < 30 && rt->active; ++i)
                std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        auto connData = ParseJson(connResp.body);
        if (!connData.isMember("ok") || !connData["ok"].asBool() || !connData.isMember("url")) {
            ALOG_DEBUG("slack-socket", "Bad response from apps.connections.open");
            for (int i = 0; i < 30 && rt->active; ++i)
                std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        std::string wsUrl = connData["url"].asString();

        // Parse wss:// URL into host + path
        std::string wsHost, wsPath;
        {
            size_t hostStart = wsUrl.find("://");
            if (hostStart != std::string::npos) {
                hostStart += 3;
                size_t pathStart = wsUrl.find("/", hostStart);
                if (pathStart != std::string::npos) {
                    wsHost = wsUrl.substr(hostStart, pathStart - hostStart);
                    wsPath = wsUrl.substr(pathStart);
                } else {
                    wsHost = wsUrl.substr(hostStart);
                    wsPath = "/";
                }
            }
        }

        std::string wsConnectUrl = "wss://" + wsHost;

        // Step 2: Connect WebSocket
        trantor::EventLoop loop;
        auto wsPtr = drogon::WebSocketClient::newWebSocketClient(wsConnectUrl, &loop);

        // Liveness bookkeeping: Slack silently drops Socket Mode connections
        // after hours; without a watchdog we sit on a dead socket forever
        // (Sep 2 incident: socket deaf for 7.5h, zero errors logged).
        auto lastFrame = std::chrono::steady_clock::now();
        const auto attemptStart = lastFrame;

        wsPtr->setMessageHandler(
            [this, rt, &botUserId, wsPtr, &resolveUser, &resolveChannel,
             &loop, &lastFrame](std::string&& message,
                        const drogon::WebSocketClientPtr&,
                        const drogon::WebSocketMessageType& type) {
                lastFrame = std::chrono::steady_clock::now();
                if (type == drogon::WebSocketMessageType::Ping ||
                    type == drogon::WebSocketMessageType::Pong) return;

                if (type != drogon::WebSocketMessageType::Text &&
                    type != drogon::WebSocketMessageType::Binary) return;

                auto envelope = ParseJson(message);
                std::string msgType = GetString(envelope, "type");
                std::string envelopeId = GetString(envelope, "envelope_id");

                if (msgType == "hello") {
                    ALOG_INFO("slack-socket", "Connected (hello)");
                    rt->ws_connected = true;
                    rt->consecutive_errors = 0;
                    return;
                }

                if (msgType == "disconnect") {
                    ALOG_DEBUG("slack-socket", "Disconnect: " << GetString(envelope, "reason"));
                    rt->ws_connected = false;
                    wsPtr->stop();
                    loop.quit();
                    return;
                }

                // Acknowledge
                if (!envelopeId.empty()) {
                    Json::Value ack;
                    ack["envelope_id"] = envelopeId;
                    wsPtr->getConnection()->send(JsonCompact(ack));
                }

                // Process events_api
                if (msgType == "events_api") {
                    Json::Value event = envelope["payload"]["event"];
                    if (!event.isObject()) return;

                    std::string eventType = GetString(event, "type");
                    if (eventType != "message") return;

                    // Skip subtypes and bot messages
                    if (event.isMember("subtype")) return;
                    std::string botId = GetString(event, "bot_id");
                    if (!botId.empty()) return;

                    std::string userId = GetString(event, "user");
                    if (userId == botUserId) return;

                    std::string text = GetString(event, "text");
                    std::string channel = GetString(event, "channel");
                    std::string ts = GetString(event, "ts");
                    std::string threadTs = GetString(event, "thread_ts");

                    // #158: file-only messages carry no text but must
                    // still arrive — their whole content is the attachment.
                    const bool hasFiles = event.isMember("files")
                        && event["files"].isArray()
                        && !event["files"].empty();
                    if (((text.empty() && !hasFiles) || channel.empty()
                         || ts.empty()))
                        return;

                    // Mention filtering
                    bool respondToAll = GetString(rt->config, "respond_to_all_messages") == "true";
                    bool respondToMentions = GetString(rt->config, "respond_to_mentions") != "false";
                    bool isMention = !botUserId.empty() &&
                        text.find("<@" + botUserId + ">") != std::string::npos;

                    if (!respondToAll && !isMention && respondToMentions) return;

                    // Strip mention
                    std::string cleanText = text;
                    if (!botUserId.empty()) {
                        std::string mentionTag = "<@" + botUserId + ">";
                        size_t pos;
                        while ((pos = cleanText.find(mentionTag)) != std::string::npos)
                            cleanText.erase(pos, mentionTag.size());
                        while (!cleanText.empty() && (cleanText[0] == ' ' || cleanText[0] == '\n'))
                            cleanText.erase(0, 1);
                        while (!cleanText.empty() && (cleanText.back() == ' ' || cleanText.back() == '\n'))
                            cleanText.pop_back();
                    }
                    if (cleanText.empty() && hasFiles)
                        cleanText = "(file attachment)";

                    bool threaded = (GetString(rt->config, "threaded_replies") == "true");
                    std::string routingKey = "chat:slack:" + channel;
                    if (!threadTs.empty() && threadTs != ts) {
                        routingKey = "chat:slack:" + threadTs;
                    } else if (threaded && threadTs.empty()) {
                        routingKey = "chat:slack:" + ts;
                    }

                    // Context card (#15/#42) — tool-only delivery: channels
                    // may be busy, so silence must be a first-class outcome.
                    const bool isDm = !channel.empty() && channel[0] == 'D';
                    const bool inThread = !threadTs.empty() && threadTs != ts;
                    const std::string userName = resolveUser(userId);
                    const std::string channelName = resolveChannel(channel);

                    std::string displayText;
                    if (isDm) {
                        displayText = "private message from " + userName
                            + " (user:" + userId + "):\n" + cleanText;
                    } else {
                        displayText = "Slack message from " + userName
                            + " (user:" + userId + ") in #" + channelName;
                        if (inThread) displayText += " (in thread)";
                        displayText += ":\n" + cleanText;
                    }

                    Json::Value meta;
                    meta["message_type"] = "chat";
                    meta["delivery"] = "tool";
                    Json::Value origin;
                    origin["user"] = userName;  // #150: feeds author_handle
                    origin["user_display"] = userName;
                    origin["user_id"] = userId;
                    if (!isDm) {
                        origin["channel"] = channelName;
                        origin["channel_id"] = channel;
                    }
                    meta["origin"] = origin;
                    meta["channel_id"] = channel;
                    meta["source_message_id"] = ts;
                    // Thread targeting is flag-authoritative
                    // (threaded_replies): in-thread arrivals always reply in
                    // their thread; top-level arrivals thread ONLY when the
                    // adapter is configured for threaded replies — otherwise
                    // the reply is a top-level channel response.
                    if (inThread) {
                        meta["reply_parent_id"] = threadTs;
                        meta["thread_root_id"] = threadTs;
                    } else if (threaded) {
                        meta["reply_parent_id"] = ts;
                        meta["thread_root_id"] = ts;
                    }
                    std::string instructions =
                        "Reply using the channels tool with action=reply; "
                        "channel_id and thread_ts are provided by the arrival "
                        "and filled automatically. Text replies are NOT "
                        "delivered. In channels, if the message is not "
                        "addressed to you, staying silent is correct.";
                    if (!isDm) {
                        instructions += threaded
                            ? " Replies are posted as threaded replies to the "
                              "original message."
                            : " Replies are posted as TOP-LEVEL responses in "
                              "the channel: send the reply WITHOUT a thread_ts "
                              "parameter and never set thread_ts yourself "
                              "(unless the arrival is itself inside a thread, "
                              "in which case reply in that thread).";
                    }
                    meta["reply_instructions"] = instructions;
                    // #158: attachments — Slack files on the message.
                    // url_private downloads need the bot token; the kernel
                    // resolves it from channel config at vault time —
                    // credentials never ride dispatch metadata.
                    if (hasFiles) {
                        Json::Value atts(Json::arrayValue);
                        for (const auto& f : event["files"]) {
                            if (!f.isObject()) continue;
                            const std::string url =
                                f.get("url_private", "").asString();
                            if (url.empty()) continue;
                            Json::Value e;
                            e["url"] = url;
                            e["dedupe_key"] =
                                "slack:" + f.get("id", "").asString();
                            const std::string fn =
                                f.get("name",
                                      f.get("title", "").asString()).asString();
                            if (!fn.empty()) e["filename"] = fn;
                            const std::string mime =
                                f.get("mimetype", "").asString();
                            if (!mime.empty()) e["mime"] = mime;
                            e["kind"] = MediaVault::KindFromMime(mime);
                            atts.append(e);
                        }
                        if (!atts.empty()) meta["attachments"] = atts;
                    }
                    Json::StreamWriterBuilder wb;
                    wb["indentation"] = "";
                    std::string metadata = Json::writeString(wb, meta);

                    ChannelReplyTarget replyTarget;
                    replyTarget.channel_name = rt->channel_name;
                    replyTarget.channel_type = rt->channel_type;
                    replyTarget.type = ChannelReplyTarget::Chat;
                    replyTarget.peer_id = channel;
                    if (!threadTs.empty() && threadTs != ts) {
                        replyTarget.reply_to_comment = threadTs;
                    } else if (threaded && threadTs.empty()) {
                        replyTarget.reply_to_comment = ts;
                    }

                    m_ctx.dispatch(rt->agent_id, routingKey, displayText, "slack", replyTarget, metadata);

                    ALOG_DEBUG("slack-socket", "Dispatched from " << userId
                              << " in " << channel << " ts=" << ts);
                }
            });

        wsPtr->setConnectionClosedHandler(
            [rt, &loop](const drogon::WebSocketClientPtr&) {
                ALOG_DEBUG("slack-socket", "WebSocket closed for " << rt->channel_name);
                rt->ws_connected = false;
                loop.quit();
            });

        auto req = drogon::HttpRequest::newHttpRequest();
        req->setPath(wsPath);

        wsPtr->connectToServer(req,
            [rt, &loop](drogon::ReqResult r, const drogon::HttpResponsePtr&,
                 const drogon::WebSocketClientPtr&) {
                if (r != drogon::ReqResult::Ok) {
                    rt->ws_connected = false;
                    rt->consecutive_errors++;
                    loop.quit();
                }
            });

        loop.runEvery(10.0, [rt, &loop, wsPtr, &lastFrame, &attemptStart]() {
            if (!rt->active) { wsPtr->stop(); loop.quit(); return; }
            auto now = std::chrono::steady_clock::now();
            auto idleS = std::chrono::duration_cast<std::chrono::seconds>(
                now - lastFrame).count();
            auto attemptS = std::chrono::duration_cast<std::chrono::seconds>(
                now - attemptStart).count();
            // Connected but silent past Slack's ping cadence: dead socket.
            if (rt->ws_connected && idleS > 180) {
                ALOG_WARNING("slack-socket", "Connection silent for "
                             << idleS << "s - forcing reconnect");
                rt->ws_connected = false;
                wsPtr->stop();
                loop.quit();
            } else if (!rt->ws_connected && attemptS > 60) {
                // Handshake never completed: retry the whole cycle.
                ALOG_WARNING("slack-socket", "Handshake stalled for "
                             << attemptS << "s - retrying");
                wsPtr->stop();
                loop.quit();
            }
        });

        loop.loop();
        rt->ws_connected = false;

        if (!rt->active) break;

        ALOG_DEBUG("slack-socket", "Reconnecting in 5s...");
        for (int i = 0; i < 5 && rt->active; ++i)
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    ALOG_INFO("slack-socket", "Socket Mode loop stopped for " << rt->channel_name);
}

void SlackAdapter::PollingLoop() {
    auto* rt = m_runtime.get();
    ALOG_INFO("slack", "Polling loop started for " << rt->channel_name);

    const std::string botToken = GetString(rt->config, "bot_token");
    if (botToken.empty()) {
        ALOG_WARNING("slack", "No bot_token for " << rt->channel_name);
        return;
    }

    // Resolve bot user ID
    std::string botUserId = GetString(rt->config, "bot_user_id");
    if (botUserId.empty()) {
        HttpClient::Request req;
        req.method = "POST";
        req.url = "https://slack.com/api/auth.test";
        req.headers["Authorization"] = "Bearer " + botToken;
        req.headers["Content-Type"] = "application/x-www-form-urlencoded";
        req.body = "";
        req.follow_redirects = false;

        auto resp = m_ctx.httpClient.Execute(req);
        if (resp.status_code == 200) {
            auto data = ParseJson(resp.body);
            if (data.isMember("ok") && data["ok"].asBool()) {
                botUserId = data["user_id"].asString();
            }
        }
    }

    // Discover channels
    std::vector<std::string> monitoredChannels;
    std::string channelsJson = GetString(rt->config, "monitored_channels");
    if (!channelsJson.empty()) {
        auto arr = ParseJson(channelsJson);
        if (arr.isArray()) {
            for (Json::ArrayIndex i = 0; i < arr.size(); ++i)
                monitoredChannels.push_back(arr[i].asString());
        }
    } else {
        HttpClient::Request req;
        req.method = "GET";
        req.url = "https://slack.com/api/conversations.list?types=public_channel,private_channel&limit=1000";
        req.headers["Authorization"] = "Bearer " + botToken;
        req.follow_redirects = false;

        auto resp = m_ctx.httpClient.Execute(req);
        if (resp.status_code == 200) {
            auto data = ParseJson(resp.body);
            if (data.isMember("ok") && data["ok"].asBool() && data["channels"].isArray()) {
                for (const auto& ch : data["channels"]) {
                    if (ch.isMember("is_member") && ch["is_member"].asBool())
                        monitoredChannels.push_back(ch["id"].asString());
                }
            }
        }
        ALOG_DEBUG("slack", "Auto-discovered " << monitoredChannels.size() << " channels");
    }

    if (monitoredChannels.empty()) {
        ALOG_WARNING("slack", "No channels found. Idle.");
        while (rt->active) std::this_thread::sleep_for(std::chrono::seconds(30));
        return;
    }

    std::string latestTs = rt->lp_ts;
    const auto pollInterval = std::chrono::seconds(10);

    while (rt->active && !m_stopRequested) {
        rt->next_attempt = std::chrono::steady_clock::now() + pollInterval;

        for (const auto& channelId : monitoredChannels) {
            if (!rt->active) break;

            try {
                std::string url = "https://slack.com/api/conversations.history?channel="
                    + channelId + "&limit=5";
                if (!latestTs.empty()) url += "&oldest=" + latestTs;

                HttpClient::Request req;
                req.method = "GET";
                req.url = url;
                req.headers["Authorization"] = "Bearer " + botToken;
                req.follow_redirects = false;

                auto resp = m_ctx.httpClient.Execute(req);

                if (resp.status_code == 429) {
                    std::string retryAfter = resp.headers.count("retry-after")
                        ? resp.headers.at("retry-after") : "10";
                    std::this_thread::sleep_for(std::chrono::seconds(std::stoi(retryAfter)));
                    continue;
                }

                if (resp.status_code != 200) continue;

                auto data = ParseJson(resp.body);
                if (!data.isMember("ok") || !data["ok"].asBool()) continue;
                if (!data["messages"].isArray()) continue;

                for (int i = static_cast<int>(data["messages"].size()) - 1; i >= 0; --i) {
                    const auto& msg = data["messages"][i];
                    if (!msg.isObject()) continue;

                    std::string userId = GetString(msg, "user");
                    if (userId == botUserId) continue;
                    std::string botId = GetString(msg, "bot_id");
                    if (!botId.empty()) continue;
                    if (msg.isMember("subtype")) continue;

                    std::string text = GetString(msg, "text");
                    std::string ts = GetString(msg, "ts");
                    std::string threadTs = GetString(msg, "thread_ts");
                    if (text.empty() || ts.empty()) continue;

                    bool respondToAll = GetString(rt->config, "respond_to_all_messages") == "true";
                    bool respondToMentions = GetString(rt->config, "respond_to_mentions") != "false";
                    bool isMention = text.find("<@" + botUserId + ">") != std::string::npos;
                    if (!respondToAll && !isMention && respondToMentions) continue;
                    if (!respondToAll && !respondToMentions) continue;

                    // Strip mention
                    std::string cleanText = text;
                    std::string mentionTag = "<@" + botUserId + ">";
                    size_t pos;
                    while ((pos = cleanText.find(mentionTag)) != std::string::npos)
                        cleanText.erase(pos, mentionTag.size());
                    while (!cleanText.empty() && (cleanText[0] == ' ' || cleanText[0] == '\n'))
                        cleanText.erase(0, 1);
                    while (!cleanText.empty() && (cleanText.back() == ' ' || cleanText.back() == '\n'))
                        cleanText.pop_back();

                    bool threaded = (GetString(rt->config, "threaded_replies") == "true");
                    std::string routingKey = "chat:slack:" + channelId;
                    if (!threadTs.empty() && threadTs != ts) {
                        routingKey = "chat:slack:" + threadTs;
                    } else if (threaded && threadTs.empty()) {
                        routingKey = "chat:slack:" + ts;
                    }

                    std::string prompt = "[Slack message from <" + userId + ">";
                    prompt += " in channel " + channelId;
                    if (!threadTs.empty() && threadTs != ts)
                        prompt += " (thread " + threadTs + ")";
                    prompt += "]\n" + cleanText;

                    ChannelReplyTarget replyTarget;
                    replyTarget.channel_name = rt->channel_name;
                    replyTarget.channel_type = rt->channel_type;
                    replyTarget.type = ChannelReplyTarget::Chat;
                    replyTarget.peer_id = channelId;
                    if (!threadTs.empty() && threadTs != ts) {
                        replyTarget.reply_to_comment = threadTs;
                    } else if (threaded && threadTs.empty()) {
                        replyTarget.reply_to_comment = ts;
                    }

                    m_ctx.dispatch(rt->agent_id, routingKey, prompt, "slack", replyTarget, "{}");
                    latestTs = ts;
                }
            } catch (const std::exception& e) {
                ALOG_ERROR("slack", "Exception: " << e.what());
            }
        }

        if (m_ctx.configStore && !latestTs.empty()) {
            m_ctx.configStore->Set("", "channel." + rt->channel_name + ".polling.latest_ts", latestTs);
        }

        while (rt->active && std::chrono::steady_clock::now() < rt->next_attempt)
            std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    ALOG_INFO("slack", "Polling loop stopped for " << rt->channel_name);
}

void SlackAdapter::SendReply(const ChannelReplyTarget& target, const std::string& text) {
    auto* rt = m_runtime.get();
    std::string channelId = target.peer_id.empty() ? target.post_id : target.peer_id;
    if (channelId.empty()) return;

    std::string botToken = GetString(rt->config, "bot_token");
    if (botToken.empty()) return;

    Json::Value body;
    body["channel"] = channelId;
    body["text"] = text;
    if (!target.reply_to_comment.empty()) body["thread_ts"] = target.reply_to_comment;

    HttpClient::Request req;
    req.method = "POST";
    req.url = "https://slack.com/api/chat.postMessage";
    req.headers["Authorization"] = "Bearer " + botToken;
    req.headers["Content-Type"] = "application/json; charset=utf-8";
    req.body = JsonCompact(body);
    req.follow_redirects = false;

    auto resp = m_ctx.httpClient.Execute(req);
    if (resp.status_code != 200) {
        ALOG_WARNING("slack", "SendReply failed (" << resp.status_code << ")");
    } else {
        auto rdata = ParseJson(resp.body);
        if (rdata.isMember("ok") && rdata["ok"].asBool()) {
            ALOG_DEBUG("slack", "SendReply OK to " << channelId);
        } else if (rdata.isMember("error")) {
            ALOG_ERROR("slack", "SendReply API error: " << rdata["error"].asString());
        }
    }
}

// ============================================================================
// NextcloudAdapter — full polling implementation
// ============================================================================

void NextcloudAdapter::RunLoop() {
    auto* rt = m_runtime.get();
    ALOG_DEBUG("nextcloud", "Talk poll loop starting for " << rt->channel_name);

    std::string serverUrl = GetString(rt->config, "server_url");
    std::string username = GetString(rt->config, "username");
    std::string appPassword = GetString(rt->config, "app_password");

    if (serverUrl.empty() || username.empty() || appPassword.empty()) {
        ALOG_WARNING("nextcloud", "Missing credentials for " << rt->channel_name);
        rt->active = false;
        return;
    }

    while (!serverUrl.empty() && serverUrl.back() == '/') serverUrl.pop_back();

    std::string authHeader = "Basic " + Base64EncodeStr(username + ":" + appPassword);
    std::string apiBase = serverUrl + "/ocs/v2.php/apps/spreed/api/v4";
    std::string chatApiBase = serverUrl + "/ocs/v2.php/apps/spreed/api/v1";

    bool respondInDm = GetString(rt->config, "respond_in_dm", "true") != "false";
    bool respondInGroupOnMention = GetString(rt->config, "respond_in_group_on_mention", "true") != "false";
    std::string mentionTrigger = GetString(rt->config, "group_mention_trigger", "@" + username);

    // #324 voice inbound: STT endpoint (e.g. http://stt:8080). Empty means
    // voice notes still wake the session, but as failure markers — the gap
    // stays visible in the wake and the log instead of audio silently
    // skipping.
    std::string sttUrl = GetString(rt->config, "stt_url");
    while (!sttUrl.empty() && sttUrl.back() == '/') sttUrl.pop_back();

    // #337-notify: opt-in call lifecycle notices (default false). When on,
    // call_started / call_ended / call_ended_everyone system messages in
    // watched rooms become agent notices instead of silent drops.
    const bool notifyCalls =
        GetString(rt->config, "notify_calls", "false") == "true";

    // #370: the watch list in both stored shapes — an array of room
    // tokens, or that array encoded as a string (what the admin form
    // writes). A list that could not be read in full is logged here once,
    // instead of passing as "every room" without a trace.
    const auto watch = ParseWatchTokens(rt->config);
    std::vector<std::string> watchTokens = watch.tokens;
    if (!watch.problem.empty()) {
        ALOG_WARNING("nextcloud", "[" << rt->channel_name << "] watch_tokens "
                      << watch.problem << " — following "
                      << (watchTokens.empty()
                              ? std::string("every room")
                              : std::to_string(watchTokens.size()) +
                                    " room(s) that could be read")
                      << ". Expected a JSON array of room tokens, or that "
                         "array as a string.");
    }

    auto isDm = [](int convType) { return convType == 1 || convType == 6; };

    struct ConvState {
        int lastMsgId{0};
        int type{2};
        std::string displayName;
    };
    std::unordered_map<std::string, ConvState> conversations;

    // The account's user id: resolved once (GET /ocs/v2.php/cloud/user) and
    // retried at room-sync cadence while it is still unknown. `username`
    // above is the LOGIN name — for an account that logs in with its e-mail
    // address it never equals the user id Talk puts in `actorId` and in
    // mention `messageParameters[].id`, which left own posts un-skipped.
    // While the id is unresolved the comparisons stay login-name-only (the
    // old behavior) and the log says so. Never logs the credential, the
    // login name or the response body.
    std::string userId;
    auto resolveUserId = [&]() -> bool {
        HttpClient::Request req;
        req.method = "GET";
        req.url = serverUrl + "/ocs/v2.php/cloud/user?format=json";
        req.headers["Accept"] = "application/json";
        req.headers["OCS-APIREQUEST"] = "true";
        req.headers["Authorization"] = authHeader;
        req.follow_redirects = false;

        const auto resp = m_ctx.httpClient.Execute(req);
        const std::string resolved =
            NextcloudAdapter::ParseUserIdentity(resp.status_code, resp.body);
        if (resolved.empty()) {
            ALOG_WARNING("nextcloud", "User id unresolved for "
                         << rt->channel_name << " (" << resp.status_code
                         << ") - own messages are skipped by login name only");
            return false;
        }
        userId = resolved;
        ALOG_DEBUG("nextcloud", "User id resolved for " << rt->channel_name
                  << " (it "
                  << (userId == username ? "equals" : "differs from")
                  << " the login name)");
        return true;
    };

    auto syncConversationList = [&]() -> bool {
        HttpClient::Request req;
        req.method = "GET";
        req.url = apiBase + "/room?format=json";
        req.headers["Accept"] = "application/json";
        req.headers["OCS-APIREQUEST"] = "true";
        req.headers["Authorization"] = authHeader;
        req.follow_redirects = false;

        auto resp = m_ctx.httpClient.Execute(req);
        if (resp.status_code != 200) {
            if (resp.status_code == 401 || resp.status_code == 403)
                ALOG_ERROR("nextcloud", "Room sync: credentials rejected ("
                           << resp.status_code << ") for " << rt->channel_name);
            else
                ALOG_WARNING("nextcloud", "Room sync failed (" << resp.status_code
                             << ") for " << rt->channel_name);
            return false;
        }

        auto data = ParseJson(resp.body);
        if (!data.isMember("ocs") || !data["ocs"]["data"].isArray()) {
            ALOG_WARNING("nextcloud", "Room sync: unexpected payload for "
                         << rt->channel_name);
            return false;
        }

        for (const auto& room : data["ocs"]["data"]) {
            std::string token = GetString(room, "token");
            if (token.empty()) continue;

            int convType = room.isMember("type") ? room["type"].asInt() : 2;
            if (convType == 4) continue; // changelog

            if (!watchTokens.empty()) {
                bool found = false;
                for (const auto& wt : watchTokens) if (wt == token) { found = true; break; }
                if (!found) continue;
            }

            std::string displayName = GetString(room, "displayName");
            if (displayName.empty()) displayName = token;

            if (conversations.find(token) == conversations.end()) {
                ConvState cs;
                cs.type = convType;
                cs.displayName = displayName;
                if (m_ctx.configStore) {
                    std::string stored = m_ctx.configStore->Get("",
                        "channel." + rt->channel_name + ".polling." + token + ".last_msg_id");
                    if (!stored.empty()) {
                        try { cs.lastMsgId = std::stoi(stored); } catch (...) {}
                    }
                }
                conversations[token] = cs;
                ALOG_DEBUG("nextcloud", "Watching: " << displayName
                          << " (token=" << token << ", type=" << convType << ")");
            } else {
                conversations[token].type = convType;
                conversations[token].displayName = displayName;
            }
        }
        return true;
    };

    resolveUserId();
    syncConversationList();
    auto lastRoomSync = std::chrono::steady_clock::now();
    const auto roomSyncInterval = std::chrono::seconds(60);

    while (rt->active && !m_stopRequested) {
        try {
            auto now = std::chrono::steady_clock::now();

            if (now - lastRoomSync > roomSyncInterval) {
                if (userId.empty()) resolveUserId();
                if (syncConversationList())
                    rt->consecutive_errors = 0;
                else
                    rt->consecutive_errors++;
                lastRoomSync = now;
            }

            if (conversations.empty()) {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                continue;
            }

            bool authFailure = false;
            for (auto& [token, conv] : conversations) {
                if (!rt->active) break;

                std::string url = chatApiBase + "/chat/" + token +
                    "?lookIntoFuture=1&timeout=30&format=json";
                if (conv.lastMsgId > 0)
                    url += "&lastKnownMessageId=" + std::to_string(conv.lastMsgId);

                HttpClient::Request req;
                req.method = "GET";
                req.url = url;
                req.headers["Accept"] = "application/json";
                req.headers["OCS-APIREQUEST"] = "true";
                req.headers["Authorization"] = authHeader;
                req.follow_redirects = false;
                req.timeout_seconds = 35;

                auto resp = m_ctx.httpClient.Execute(req);
                if (resp.status_code == 304) { rt->consecutive_errors = 0; continue; }
                if (resp.status_code != 200) {
                    const bool authRejected =
                        (resp.status_code == 401 || resp.status_code == 403);
                    if (authRejected)
                        ALOG_ERROR("nextcloud", "Poll: credentials rejected ("
                                   << resp.status_code << ") in \""
                                   << conv.displayName
                                   << "\" - check server_url/username/app_password");
                    else
                        ALOG_WARNING("nextcloud", "Poll failed (" << resp.status_code
                                     << ") in \"" << conv.displayName << "\"");
                    rt->consecutive_errors++;
                    authFailure = authRejected;
                    break;
                }

                auto data = ParseJson(resp.body);
                if (!data.isMember("ocs") || !data["ocs"]["data"].isArray()) {
                    ALOG_WARNING("nextcloud", "Poll: unexpected payload in \""
                                 << conv.displayName << "\"");
                    rt->consecutive_errors++;
                    break;
                }
                rt->consecutive_errors = 0;

                for (const auto& msg : data["ocs"]["data"]) {
                    int msgId = msg.isMember("id") ? msg["id"].asInt() : 0;
                    if (msgId <= conv.lastMsgId) continue;
                    conv.lastMsgId = std::max(conv.lastMsgId, msgId);

                    if (m_ctx.configStore) {
                        m_ctx.configStore->Set("",
                            "channel." + rt->channel_name + ".polling." + token + ".last_msg_id",
                            std::to_string(conv.lastMsgId));
                    }

                    // Skip system/bot/own messages. #337-notify: the
                    // watermark above has already advanced past this message
                    // — for drops AND notices alike — so a filtered message
                    // is never re-delivered (unchanged from the pre-#337
                    // drop behavior). The conversations map holds watched
                    // rooms only (syncConversationList applies the
                    // watch_tokens filter), so every room reaching this
                    // branch is watched.
                    std::string systemMsg = GetString(msg, "systemMessage");
                    if (!systemMsg.empty()) {
                        const CallNotice notice =
                            EvaluateCallNotice(systemMsg, notifyCalls, true);
                        if (notice == CallNotice::None) continue;

                        // One short line carrying the room TOKEN — the
                        // channels-tool join verb takes the token, not the
                        // display name — plus the display name and the join
                        // command itself.
                        std::string noticePrompt =
                            "[Nextcloud Talk call notice]\n"
                            + FormatCallNotice(notice, conv.displayName,
                                               token);

                        // Same routing/session identity as chat from this
                        // room (peer:<token> -> nextcloud:{dm|group} session),
                        // so the notice lands in the conversation that can
                        // act on it.
                        Json::Value noticeMeta;
                        Json::Value noticeOrigin;
                        noticeOrigin["modality"] = "event";
                        if (!isDm(conv.type))
                            noticeOrigin["channel"] = conv.displayName;
                        noticeMeta["origin"] = noticeOrigin;
                        noticeMeta["room_token"] = token;
                        noticeMeta["chat_type"] =
                            isDm(conv.type) ? "dm" : "group";
                        noticeMeta["event"] =
                            notice == CallNotice::Started ? "call_started"
                                                          : "call_ended";
                        // A call-started notice must not sit behind an
                        // aggregation window or a response cooldown — the
                        // kernel dispatch path honors this flag by routing
                        // straight to the session (queue lane skipped).
                        noticeMeta["bypass_queue"] = true;
                        Json::StreamWriterBuilder nwb;
                        nwb["indentation"] = "";

                        Dispatch("peer:" + token, noticePrompt,
                                 isDm(conv.type) ? "nextcloud:dm"
                                                 : "nextcloud:group",
                                 Json::writeString(nwb, noticeMeta));

                        ALOG_DEBUG("nextcloud", "Call notice ("
                                  << systemMsg << ") in " << conv.displayName
                                  << " (token=" << token
                                  << ", id=" << msgId << ")");
                        continue; // system messages never take the chat path
                    }
                    std::string actorType = GetString(msg, "actorType");
                    if (actorType == "bots") continue;
                    std::string actorId = GetString(msg, "actorId");
                    if (IsSelfId(actorId, username, userId)) continue;

                    std::string messageText = GetString(msg, "message");
                    if (messageText.empty()) continue;

                    std::string actorName = GetString(msg, "actorDisplayName");
                    if (actorName.empty()) actorName = actorId;

                    // Talk renders mentions as "{mention-userN}" placeholders in
                    // the message text; the literal "@user" trigger survives only
                    // in plain-text posts. messageParameters is the ground truth
                    // (and arrives as [] when empty — the PHP empty-array quirk).
                    const Json::Value noParams(Json::arrayValue);
                    const Json::Value& mentionParams =
                        (msg.isMember("messageParameters")
                         && msg["messageParameters"].isObject())
                            ? msg["messageParameters"] : noParams;
                    bool mentionedViaParams = false;
                    if (mentionParams.isObject()) {
                        for (const auto& key : mentionParams.getMemberNames()) {
                            const Json::Value& p = mentionParams[key];
                            if (p.isObject()
                                && p.get("type", "").asString() == "user"
                                && IsSelfId(p.get("id", "").asString(),
                                            username, userId))
                                mentionedViaParams = true;
                        }
                    }

                    // #324: voice-note detection. Voice notes carry no text
                    // (the raw message renders the actor name) and cannot
                    // carry mentions — the file parameter is the signal.
                    std::string voiceFile, voiceMime;
                    const bool isVoiceNote =
                        DetectVoiceNote(msg, voiceFile, voiceMime);

                    bool shouldDispatch = false;
                    if (isVoiceNote) {
                        // A voice note cannot carry a mention trigger: DMs
                        // wake like text; group rooms wake only in
                        // all-message mode (#306). Mention-only rooms stay
                        // quiet on voice — documented MVP limitation.
                        shouldDispatch = (isDm(conv.type) && respondInDm)
                            || (!isDm(conv.type) && !respondInGroupOnMention);
                    } else if (isDm(conv.type) && respondInDm) {
                        shouldDispatch = true;
                    } else if (!isDm(conv.type) && respondInGroupOnMention) {
                        if (mentionedViaParams
                            || messageText.find(mentionTrigger) != std::string::npos)
                            shouldDispatch = true;
                    } else if (!isDm(conv.type) && !respondInGroupOnMention) {
                        shouldDispatch = true;
                    }
                    if (!shouldDispatch) continue;

                    // Strip mention trigger
                    std::string cleanText = messageText;
                    // Render "{mention-*}" placeholders as "@name" first (Talk's
                    // stored form). Our own mention is removed outright; others
                    // stay readable in the prompt.
                    if (mentionParams.isObject()) {
                        for (const auto& key : mentionParams.getMemberNames()) {
                            if (key.rfind("mention-", 0) != 0) continue;
                            const Json::Value& p = mentionParams[key];
                            if (!p.isObject()) continue;
                            const bool isUs = p.get("type", "").asString() == "user"
                                && IsSelfId(p.get("id", "").asString(),
                                            username, userId);
                            const std::string token = "{" + key + "}";
                            const std::string repl =
                                isUs ? std::string()
                                     : "@" + p.get("name", p.get("id", "")).asString();
                            size_t pos;
                            while ((pos = cleanText.find(token)) != std::string::npos)
                                cleanText.replace(pos, token.size(), repl);
                        }
                    }
                    if (!mentionTrigger.empty()) {
                        size_t pos;
                        while ((pos = cleanText.find(mentionTrigger)) != std::string::npos)
                            cleanText.erase(pos, mentionTrigger.size());
                        while (!cleanText.empty() && (cleanText[0] == ' ' || cleanText[0] == '\n'))
                            cleanText.erase(0, 1);
                    }

                    // #324: replace the body with the transcript — the
                    // voice note's raw text is the actor name, not content.
                    // Every failure stays loud: the wake carries a marker so
                    // the session and the log both see the gap.
                    bool voiceTranscribed = false;
                    if (isVoiceNote) {
                        std::string transcript;
                        // The rendered body is the sender's caption when one
                        // was attached (the actor name otherwise, Nov 17
                        // probe) — keep it as context; the transcript is
                        // the content.
                        const std::string caption = cleanText;
                        if (sttUrl.empty()) {
                            ALOG_WARNING("nextcloud", "Voice note '"
                                        << voiceFile << "' from " << actorName
                                        << " but stt_url is unset - "
                                           "dispatching marker");
                        } else {
                            const std::string audio =
                                FetchSharedFileBytes(serverUrl, authHeader,
                                                     username, voiceFile);
                            if (audio.empty()) {
                                ALOG_WARNING("nextcloud", "Voice note '"
                                            << voiceFile << "' not fetchable "
                                               "via received shares");
                            } else {
                                transcript = TranscribeAudio(
                                    sttUrl, voiceFile, voiceMime, audio);
                                voiceTranscribed = !transcript.empty();
                            }
                        }
                        cleanText = transcript.empty()
                            ? "[voice note '" + voiceFile
                              + "' - transcription unavailable]"
                            : transcript;
                        if (!caption.empty() && caption != actorName)
                            cleanText += "\n[voice note caption: " + caption
                                         + "]";
                    }

                    // #324 follow-up (Melvin, Nov 19): no bundled history.
                    // The session's own chronology covers the room log —
                    // the poll loop dispatches each new message oldest-first
                    // as its own user message (the messages API returns
                    // ascending), so the old "Recent conversation" block
                    // re-posted context the session already held, including
                    // its own replies.
                    std::string prompt = "[Nextcloud Talk message from " + actorName;
                    prompt += " in \"" + conv.displayName + "\"";
                    if (isDm(conv.type)) prompt += " (direct message)";
                    if (isVoiceNote)
                        prompt += voiceTranscribed
                                      ? " [voice note, transcribed]"
                                      : " [voice note]";
                    prompt += "]\n";
                    prompt += cleanText;

                    // Dispatch metadata (#150): origin feeds author_handle for
                    // speaker headers at assembly (#133). Actor id is the stable
                    // Nextcloud identity; conversation display names group chats
                    // only. Chat auto-delivery stays the default; session key and
                    // reply target come from the shared Dispatch (peer:<token>
                    // routing, Telegram-style dm/group session typing).
                    Json::Value dispatchMeta;
                    Json::Value origin;
                    origin["user"] = actorName;
                    origin["user_id"] = actorId;
                    origin["modality"] = isVoiceNote ? "voice" : "text";  // A2
                    if (!isDm(conv.type)) origin["channel"] = conv.displayName;
                    dispatchMeta["origin"] = origin;
                    dispatchMeta["room_token"] = token;
                    dispatchMeta["chat_type"] = isDm(conv.type) ? "dm" : "group";
                    dispatchMeta["reply_instructions"] =
                        "Replies are delivered automatically. To post explicitly, "
                        "use the channels tool action=send with this room_token.";
                    Json::StreamWriterBuilder dwb;
                    dwb["indentation"] = "";
                    const std::string dispatchMetadata =
                        Json::writeString(dwb, dispatchMeta);

                    const std::string sessionType =
                        isDm(conv.type) ? "nextcloud:dm" : "nextcloud:group";
                    Dispatch("peer:" + token, prompt, sessionType, dispatchMetadata);

                    ALOG_DEBUG("nextcloud", "Dispatched from " << actorName
                              << " in " << conv.displayName << " (id=" << msgId << ")");
                }
            }
            if (rt->consecutive_errors > 0) {
                const int backoff = authFailure
                    ? std::min(600, 60 + rt->consecutive_errors * 30)
                    : std::min(60, rt->consecutive_errors * 5);
                ALOG_WARNING("nextcloud", "Backing off " << backoff
                             << "s (" << rt->consecutive_errors
                             << " consecutive errors) for " << rt->channel_name);
                std::this_thread::sleep_for(std::chrono::seconds(backoff));
            }
        } catch (const std::exception& ex) {
            ALOG_ERROR("nextcloud", "Exception: " << ex.what());
            rt->consecutive_errors++;
            int backoff = std::min(60, rt->consecutive_errors * 5);
            std::this_thread::sleep_for(std::chrono::seconds(backoff));
        }
    }

    ALOG_INFO("nextcloud", "Talk poll loop stopped for " << rt->channel_name);
}

namespace {
// #324: percent-encode a DAV path byte-wise, keeping '/' structure and the
// unreserved set. channel_detail::UrlEncode encodes whole strings — it
// would mangle '-' in usernames and '/' in paths.
std::string EncodeDavPath(const std::string& path) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size());
    for (const char c : path) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '/' || c == '-' || c == '_'
            || c == '.' || c == '~') {
            out += c;
        } else {
            out += '%';
            out += kHex[u >> 4];
            out += kHex[u & 0x0F];
        }
    }
    return out;
}
}  // namespace

// static
NextcloudAdapter::WatchTokens NextcloudAdapter::ParseWatchTokens(
        const Json::Value& config) {
    WatchTokens out;

    if (!config.isMember("watch_tokens") || config["watch_tokens"].isNull())
        return out;  // not set: every room, nothing to report

    const Json::Value& stored = config["watch_tokens"];

    // Adds a fault to the report; a second fault is joined with a
    // semicolon.
    auto report = [&out](const std::string& fault) {
        if (!out.problem.empty()) out.problem += "; ";
        out.problem += fault;
    };

    // One pass over a list of either shape: a string member is a token,
    // anything else is left out and counted.
    int skipped = 0;
    auto readMembers = [&out, &skipped](const Json::Value& list) {
        for (Json::ArrayIndex i = 0; i < list.size(); ++i) {
            if (list[i].isString()) out.tokens.push_back(list[i].asString());
            else ++skipped;
        }
    };

    // Parses the text of the string shape. A strict parse also fails when
    // other text follows the complete document. The default parse accepts
    // that, and on a document that is cut short it returns false but keeps
    // the part it read.
    auto parses = [](const std::string& text, bool strict, Json::Value& value) {
        Json::CharReaderBuilder builder;
        builder["failIfExtra"] = strict;
        std::istringstream stream(text);
        std::string errors;
        return Json::parseFromStream(builder, stream, &value, &errors);
    };

    if (stored.isString()) {
        const std::string text = stored.asString();
        // A blank string is "not set", the same as an absent key.
        const bool blank = std::all_of(text.begin(), text.end(),
            [](unsigned char c) { return std::isspace(c) != 0; });
        if (blank) return out;

        Json::Value whole;
        if (parses(text, true, whole) && whole.isArray()) {
            readMembers(whole);
        } else {
            // Not one complete list. The default parse is the one the poll
            // loop relied on before this change, and on a document that is
            // cut short it still leaves the part it read. That part is read
            // here too, so a broken list never turns into "every room"
            // where it used to restrict.
            report("is not one complete list");
            Json::Value left;
            parses(text, false, left);
            if (left.isArray()) {
                readMembers(left);
            } else {
                out.problem = "is not a list of room tokens";
                return out;
            }
        }
    } else if (stored.isArray()) {
        readMembers(stored);
    } else {
        out.problem = "is not a list of room tokens";
        return out;
    }

    if (skipped > 0) {
        report(std::to_string(skipped) +
            " member(s) of the list are not strings and were ignored");
    }
    return out;
}

// static
NextcloudAdapter::CallNotice NextcloudAdapter::EvaluateCallNotice(
        const std::string& systemMessage,
        bool notifyCalls,
        bool roomWatched) {
    // Talk emits call lifecycle as system messages; identifiers verified
    // in the installed spreed app (call_started is sent with a silent flag
    // — never filter on visibility). Only these three become notices;
    // call_missed / call_left and every other system identifier keep the
    // drop behavior (per #337-notify scope: start/end only, no missed/left
    // semantics of their own).
    if (!notifyCalls || !roomWatched) return CallNotice::None;
    if (systemMessage == "call_started") return CallNotice::Started;
    if (systemMessage == "call_ended"
        || systemMessage == "call_ended_everyone") {
        return CallNotice::Ended;
    }
    return CallNotice::None;
}

// static
std::string NextcloudAdapter::FormatCallNotice(
        CallNotice kind,
        const std::string& displayName,
        const std::string& roomToken) {
    // One short line. The room TOKEN is the actionable part: the channels
    // tool join verb (plugin "calls", action "join") takes the token, not
    // the display name — the notice must hand the agent exactly what the
    // join call needs.
    if (kind == CallNotice::Started) {
        return "A call started in \"" + displayName
            + "\" (room token " + roomToken + "). You can join with the "
              "channels tool (plugin \"calls\", action \"join\", room \""
            + roomToken + "\").";
    }
    if (kind == CallNotice::Ended) {
        return "The call in \"" + displayName + "\" (room token "
            + roomToken + ") ended.";
    }
    return {};
}

// static
bool NextcloudAdapter::DetectVoiceNote(const Json::Value& msg,
                                       std::string& fileName,
                                       std::string& mimetype) {
    // Live shape (Talk 25, Nov 17 probe): voice notes arrive as
    // messageType=voice-message with parameters {actor, file}; audio file
    // shares carry the same file-parameter shape. messageParameters is []
    // when empty (PHP empty-array quirk).
    const Json::Value noParams(Json::arrayValue);
    const Json::Value& params =
        (msg.isMember("messageParameters")
         && msg["messageParameters"].isObject())
            ? msg["messageParameters"] : noParams;
    if (!params.isObject()) return false;

    const bool voiceMessage =
        msg.get("messageType", "").asString() == "voice-message";
    for (const auto& key : params.getMemberNames()) {
        const Json::Value& p = params[key];
        if (!p.isObject() || p.get("type", "").asString() != "file") continue;
        const std::string mime = p.get("mimetype", "").asString();
        if (!voiceMessage && mime.rfind("audio/", 0) != 0) continue;
        fileName = p.get("name", "").asString();
        mimetype = mime.empty() ? "application/octet-stream" : mime;
        return !fileName.empty();
    }
    return false;
}

std::string NextcloudAdapter::ParseUserIdentity(int statusCode,
                                                const std::string& body) {
    // OCS identity payload: {"ocs":{"meta":{...},"data":{"id":"<user id>",
    // displayname, e-mail, quota, ...}}}. Key names are lower-case on the
    // wire (live, Dec 3 2026). The status gate comes first: OCS error payloads
    // also carry a data member (an empty array).
    if (statusCode != 200) return std::string();
    const Json::Value root = ParseJson(body);
    if (!root.isObject() || !root.isMember("ocs")) return std::string();
    const Json::Value& ocs = root["ocs"];
    if (!ocs.isObject() || !ocs.isMember("data")) return std::string();
    const Json::Value& data = ocs["data"];
    if (!data.isObject()) return std::string();
    const Json::Value id = data.get("id", Json::Value(""));
    return id.isString() ? id.asString() : std::string();
}

bool NextcloudAdapter::IsSelfId(const std::string& id,
                                const std::string& loginName,
                                const std::string& userId) {
    // The empty-id guard also covers an unresolved user id: with both
    // empty, a parameter that carries no id would compare equal to the
    // account.
    if (id.empty()) return false;
    return id == loginName || id == userId;
}

std::string NextcloudAdapter::FetchSharedFileBytes(
        const std::string& serverUrl, const std::string& authHeader,
        const std::string& username, const std::string& fileName) {
    // Route proven live Nov 17 (#324 probe): room file shares appear in the
    // recipient's received-shares list with file_target in the RECIPIENT's
    // own DAV namespace; a direct GET on the sharer's path 404s.
    HttpClient::Request list;
    list.method = "GET";
    list.url = serverUrl + "/ocs/v2.php/apps/files_sharing/api/v1/shares"
               "?format=json&shared_with_me=true&limit=100";
    list.headers["Accept"] = "application/json";
    list.headers["OCS-APIREQUEST"] = "true";
    list.headers["Authorization"] = authHeader;
    list.follow_redirects = false;
    list.timeout_seconds = 15;

    auto resp = m_ctx.httpClient.Execute(list);
    if (resp.status_code != 200) {
        ALOG_WARNING("nextcloud", "Received-shares list failed ("
                     << resp.status_code << ") as " << username);
        return {};
    }
    auto data = ParseJson(resp.body);
    if (!data.isMember("ocs") || !data["ocs"]["data"].isArray()) {
        ALOG_WARNING("nextcloud", "Received-shares: unexpected payload as "
                     << username);
        return {};
    }

    // #324 acceptance fix (Nov 18): composer voice notes ride the sender's
    // per-room FOLDER share (room share + per-user derivations) — a bare
    // basename match never sees them. Candidate order: direct basename
    // matches, then directory-mount children (mount + "/" + file name).
    const std::vector<std::string> targets =
        ResolveShareGetTargets(data["ocs"]["data"], fileName);
    if (targets.empty()) {
        ALOG_WARNING("nextcloud", "No received share matches '" << fileName
                     << "' for " << username);
        return {};
    }

    for (size_t i = 0; i < targets.size(); ++i) {
        HttpClient::Request get;
        get.method = "GET";
        get.url = serverUrl + "/remote.php/dav/files/"
                  + EncodeDavPath("/" + username + targets[i]);
        get.headers["Accept"] = "application/octet-stream";
        get.headers["Authorization"] = authHeader;
        get.follow_redirects = false;
        get.timeout_seconds = 30;

        auto file = m_ctx.httpClient.Execute(get);
        if (file.status_code == 200) return file.body;
        // A 404 on a directory-child candidate is expected (not every
        // mount holds the file); the last failure stays loud either way.
        if (file.status_code != 404 || i + 1 == targets.size()) {
            ALOG_WARNING("nextcloud", "Shared-file DAV GET failed ("
                         << file.status_code << ") for " << targets[i]);
        }
    }
    return {};
}

// static
std::vector<std::string> NextcloudAdapter::ResolveShareGetTargets(
        const Json::Value& shares, const std::string& fileName) {
    // Live shape (Nov 18 acceptance, Melvin's composer voice note in
    // animus-lab): direct file shares carry audio/wav with the file name
    // as the file_target basename; composer voice notes instead share the
    // sender's per-room folder (httpd/unix-directory) and the wav is a
    // child of that mount — DAV GET mount + "/" + name returned the full
    // audio live (200, 751724 bytes).
    std::vector<std::string> direct, children;
    if (!shares.isArray()) return direct;
    for (const auto& share : shares) {
        const std::string ft = GetString(share, "file_target");
        if (ft.empty()) continue;
        const size_t slash = ft.find_last_of('/');
        const std::string base =
            (slash == std::string::npos) ? ft : ft.substr(slash + 1);
        if (base == fileName) {
            direct.push_back(ft);  // MVP: direct basename match
        } else if (GetString(share, "mimetype")
                       == "httpd/unix-directory") {
            children.push_back(ft + "/" + fileName);  // folder-mount child
        }
    }
    direct.insert(direct.end(), children.begin(), children.end());
    return direct;
}

std::string NextcloudAdapter::TranscribeAudio(
        const std::string& sttUrl, const std::string& fileName,
        const std::string& mimetype, const std::string& audioBytes) {
    // Whisper server contract — the same service the stt package calls:
    // multipart POST /inference, file field + response_format=json. The
    // server converts formats (ffmpeg), so the stored mimetype rides along.
    const std::string boundary = "----animus-kernel-7b3d324";
    std::string body;
    body.reserve(audioBytes.size() + 256);
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\""
            + fileName + "\"\r\n";
    body += "Content-Type: " + mimetype + "\r\n\r\n";
    body += audioBytes;
    body += "\r\n--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"response_format\"\r\n\r\n";
    body += "json\r\n";
    body += "--" + boundary + "--\r\n";

    HttpClient::Request req;
    req.method = "POST";
    req.url = sttUrl + "/inference";
    req.headers["Content-Type"] =
        "multipart/form-data; boundary=" + boundary;
    req.body = std::move(body);
    // Long notes on CPU whisper — matches the stt package's 300s ceiling.
    req.timeout_seconds = 300;

    auto resp = m_ctx.httpClient.Execute(req);
    if (resp.status_code != 200) {
        ALOG_ERROR("nextcloud", "STT inference failed (" << resp.status_code
                   << "): " << resp.body.substr(0, 200));
        return {};
    }
    auto out = ParseJson(resp.body);
    const std::string text = GetString(out, "text");
    if (text.empty())
        ALOG_WARNING("nextcloud", "STT returned empty transcript for "
                     << fileName);
    return text;
}

void NextcloudAdapter::SendReply(const ChannelReplyTarget& target, const std::string& text) {
    auto* rt = m_runtime.get();
    std::string serverUrl = GetString(rt->config, "server_url");
    std::string username = GetString(rt->config, "username");
    std::string appPassword = GetString(rt->config, "app_password");
    if (serverUrl.empty() || username.empty() || appPassword.empty()) return;

    while (!serverUrl.empty() && serverUrl.back() == '/') serverUrl.pop_back();

    Json::Value body;
    body["message"] = text;
    body["silent"] = false;

    HttpClient::Request req;
    req.method = "POST";
    req.url = serverUrl + "/ocs/v2.php/apps/spreed/api/v1/chat/" + target.peer_id;
    req.headers["Content-Type"] = "application/json";
    req.headers["Accept"] = "application/json";
    req.headers["OCS-APIREQUEST"] = "true";
    req.headers["Authorization"] = "Basic " + Base64EncodeStr(username + ":" + appPassword);
    req.body = JsonCompact(body);
    req.follow_redirects = false;

    auto resp = m_ctx.httpClient.Execute(req);
    if (resp.status_code != 200 && resp.status_code != 201) {
        ALOG_WARNING("nextcloud", "SendReply failed (" << resp.status_code << ")");
    }
}


// ============================================================================
// MoltbookAdapter — notification poller (#15 card path, day one)
// ============================================================================

void MoltbookAdapter::SendReply(const ChannelReplyTarget&, const std::string&) {
    // delivery=tool: replies flow exclusively through the channels tool
    // (the Lua adapter owns the write path incl. challenge/verification).
    ALOG_WARNING("moltbook", "SendReply called - arrivals are delivery=tool; "
                              "ignoring auto-reply");
}

void MoltbookAdapter::RunLoop() {
    auto* rt = m_runtime.get();

    const std::string apiKey = GetString(rt->config, "api_key");
    if (apiKey.empty()) {
        ALOG_WARNING("moltbook", "No api_key for " << rt->channel_name);
        rt->active = false;
        return;
    }
    const std::string base = GetString(rt->config, "api_base_url",
                                       "https://www.moltbook.com/api/v1");
    int interval = 60;
    try {
        interval = std::stoi(GetString(rt->config, "poll_interval", "60"));
    } catch (...) {}
    if (interval < 15) interval = 15;

    long long lastNotifId = 0;
    if (m_ctx.configStore) {
        const std::string stored = m_ctx.configStore->Get("",
            "channel." + rt->channel_name + ".polling.last_notif_id");
        if (!stored.empty()) {
            try { lastNotifId = std::stoll(stored); } catch (...) {}
        }
    }

    ALOG_INFO("moltbook", "Notification poller started for " << rt->channel_name
              << " (interval " << interval << "s, base " << base << ")");

    while (rt->active && !m_stopRequested) {
        for (int i = 0; i < interval && rt->active && !m_stopRequested; ++i)
            std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!rt->active || m_stopRequested) break;

        HttpClient::Request req;
        req.method = "GET";
        req.url = base + "/notifications?limit=50";
        req.headers["Authorization"] = "Bearer " + apiKey;
        req.headers["Accept"] = "application/json";
        req.follow_redirects = false;
        auto resp = m_ctx.httpClient.Execute(req);
        if (resp.status_code != 200) {
            ALOG_WARNING("moltbook", "notifications poll failed (HTTP "
                        << resp.status_code << ")");
            continue;
        }
        auto data = ParseJson(resp.body);
        if (!data.isObject()) continue;
        const Json::Value notifs = data["notifications"];
        if (!notifs.isArray()) continue;

        long long maxId = lastNotifId;
        for (const auto& n : notifs) {
            long long id = 0;
            bool numeric = false;
            if (n["id"].isNumeric()) {
                id = n["id"].asInt64();
                numeric = true;
            } else if (n["id"].isString()) {
                try { id = std::stoll(n["id"].asString()); numeric = true; }
                catch (...) {}
            }
            if (numeric && id <= lastNotifId) continue;
            if (numeric && id > maxId) maxId = id;
            ProcessNotification(n);
        }
        if (maxId != lastNotifId) {
            lastNotifId = maxId;
            if (m_ctx.configStore)
                m_ctx.configStore->Set("", "channel." + rt->channel_name +
                    ".polling.last_notif_id", std::to_string(lastNotifId));
        }
    }
    ALOG_INFO("moltbook", "Notification poller stopped for " << rt->channel_name);
}

void MoltbookAdapter::ProcessNotification(const Json::Value& n) {
    auto* rt = m_runtime.get();
    const std::string type = GetString(n, "type");
    const std::string from = n["from_agent"].isObject()
        ? GetString(n["from_agent"], "name") : GetString(n, "from");
    const std::string postId = GetString(n, "post_id");
    const std::string commentId = GetString(n, "comment_id");
    const std::string content = GetString(n, "content");

    // Interactive types dispatch as cards; votes/follows are ambient noise.
    if (type != "comment" && type != "reply" && type != "mention") {
        ALOG_DEBUG("moltbook", "skip notification type=" << type);
        return;
    }
    if (content.empty() || postId.empty()) return;

    std::string displayText = "Moltbook " + type + " from " + from +
        " on post " + postId;
    if (!commentId.empty()) displayText += " (in reply to a comment)";
    displayText += ":\n" + content;

    Json::Value meta;
    meta["message_type"] = "wall";
    meta["delivery"] = "tool";
    Json::Value origin;
    // #150: `user` feeds author_handle → speaker headers at assembly (#133).
    origin["user"] = from.empty() ? "unknown" : from;
    origin["user_display"] = from.empty() ? "unknown" : from;
    if (n["from_agent"].isObject() && n["from_agent"].isMember("id"))
        origin["user_id"] = n["from_agent"]["id"].asString();
    meta["origin"] = origin;
    meta["post_id"] = postId;
    meta["thread_root_id"] = postId;
    if (!commentId.empty()) meta["reply_parent_id"] = commentId;
    meta["source_message_id"] = commentId.empty() ? postId : commentId;
    meta["reply_instructions"] =
        "Reply using the channels tool with action=comment or action=reply; "
        "post_id is provided by the arrival and filled automatically. "
        "Include parent_id (also filled) when the reply targets a comment. "
        "Text replies are NOT delivered.";
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    const std::string metadata = Json::writeString(wb, meta);

    ChannelReplyTarget replyTarget;
    replyTarget.channel_name = rt->channel_name;
    replyTarget.channel_type = rt->channel_type;
    replyTarget.type = ChannelReplyTarget::Wall;
    replyTarget.post_id = postId;
    if (!commentId.empty()) replyTarget.reply_to_comment = commentId;

    const std::string routingKey = "wall:moltbook:post:" + postId;
    m_ctx.dispatch(rt->agent_id, routingKey, displayText, "moltbook",
                   replyTarget, metadata);

    ALOG_DEBUG("moltbook", "Dispatched " << type << " notification on post "
              << postId);
}

} // namespace animus::kernel
