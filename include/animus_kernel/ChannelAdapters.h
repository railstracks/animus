#pragma once

#include "animus_kernel/IChannelAdapter.h"
#include "animus_kernel/ChannelContext.h"
#include "animus_kernel/ChannelHelpers.h"
#include "animus_kernel/ConnectionSupervisor.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace animus::kernel {

// Forward declarations to avoid heavy includes in header
namespace telegram { struct Message; struct Update; class TelegramBotApi; }
class IrcInterfaceRuntime;
struct ChannelState;
namespace calls { class SignalingClient; struct Utterance; }

// ============================================================================
// PollerAdapterBase — common lifecycle for poller-based connectors
// ============================================================================

class PollerAdapterBase : public IChannelAdapter {
public:
    explicit PollerAdapterBase(ChannelContext& ctx) : m_ctx(ctx) {}
    ~PollerAdapterBase() override { Stop(); }

    bool Start(const ChannelState& state, std::string* error) override;
    void Stop() override;
    bool IsConnected() const override;

protected:
    ChannelContext& m_ctx;
    std::unique_ptr<PollerRuntime> m_runtime;
    std::atomic<bool> m_stopRequested{false};

    /// Subclass hook for adapter-specific init (load persisted state, etc.)
    virtual void OnInit(const ChannelState& state) { (void)state; }

    /// Subclass implements the polling loop entry point.
    virtual void RunLoop() = 0;

    /// Dispatch helper — routes message to agent session. Metadata and
    /// explicitSessionKey pass through to ChannelDispatch (Aug 31).
    void Dispatch(const std::string& routingKey,
                  const std::string& message,
                  const std::string& sessionType,
                  const std::string& metadata = "{}",
                  const std::string& explicitSessionKey = "");

    /// Log helper — records message without triggering chain
    void Log(const std::string& routingKey,
             const std::string& message,
             const std::string& sessionType);
};

// ============================================================================
// IrcAdapter
// ============================================================================

class IrcAdapter : public IChannelAdapter {
public:
    explicit IrcAdapter(ChannelContext& ctx) : m_ctx(ctx) {}
    ~IrcAdapter() override { Stop(); }

    bool Start(const ChannelState& state, std::string* error) override;
    void Stop() override;
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;
    void SendAction(const ChannelReplyTarget& target, const std::string& text) override;
    bool JoinChannel(const ChannelReplyTarget& target, const std::string& key) override;
    bool PartChannel(const ChannelReplyTarget& target, const std::string& reason) override;
    bool IsConnected() const override;

private:
    ChannelContext& m_ctx;
    std::shared_ptr<IrcInterfaceRuntime> m_runtime;
    mutable std::mutex m_mutex;
    std::string m_channelName;
    std::string m_botNick;
    std::string m_agentId;      // #262: config agent_id, stored at Start()

    void OnMessage(const std::string& sourceNick,
                   const std::string& target,
                   const std::string& message,
                   bool isNotice);
    void OnStatus(bool connected, std::uint64_t eventUnixMs);
};

// ============================================================================
// TelegramAdapter
// ============================================================================

class TelegramAdapter : public PollerAdapterBase {
public:
    using PollerAdapterBase::PollerAdapterBase;
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;

protected:
    void RunLoop() override;
    void ProcessMessage(const telegram::Message& msg);
    void ProcessChatMemberUpdate(const telegram::Update& update);
};

// ============================================================================
// VkAdapter
// ============================================================================

class VkAdapter : public PollerAdapterBase {
public:
    using PollerAdapterBase::PollerAdapterBase;
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;

protected:
    void RunLoop() override;

private:
    void ProcessEvent(const std::string& eventType, const std::string& objectJson);
    void ProcessMessageNew(const std::string& objectJson);
    void ProcessWallPostNew(const std::string& objectJson);
    void ProcessWallReplyNew(const std::string& objectJson);
    bool FetchLongPollServer();
    std::string BuildLongPollUrl() const;
    std::unordered_map<std::string, std::string> ResolveUsers(
        const std::vector<std::string>& userIds);
    std::string FetchChatHistory(const std::string& peerId, int count);
};

// ============================================================================
// EmailAdapter (AgentMail)
// ============================================================================

class EmailAdapter : public PollerAdapterBase {
public:
    using PollerAdapterBase::PollerAdapterBase;
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;
    void Stop() override;
    bool IsConnected() const override;

protected:
    void RunLoop() override;
    void OnInit(const ChannelState& state) override;

private:
    // Supervisor-managed websocket (reconnect + loud transitions — #60 fix).
    // Null before RunLoop starts and after Stop.
    std::unique_ptr<ConnectionSupervisor> m_supervisor;

    // #60: automatic degraded mode. While the WS is unhealthy beyond the
    // configured grace, the RunLoop thread bridges to the poll transport;
    // the gate owns the engage/disengage hysteresis. Both poll modes run
    // only on the RunLoop thread - never concurrently.
    std::atomic<bool> m_pollFallbackActive{false};
    std::string m_pollOwnAddress;  // lazily-resolved self-send guard (poll)

    // Poll-fallback replay guard (2026-12-04): the channel's persisted
    // position in the inbox — its newest accounted message — and the lock
    // that serialises every change to it. The websocket (supervisor thread)
    // and the poll path (RunLoop thread) both move the cursor before they
    // dispatch, so the lock also covers the runtime's dedup set and every
    // config-store access for this adapter (AgentConfigStore has no locking
    // of its own).
    std::mutex m_cursorMutex;
    channel_detail::EmailCursor m_cursor;
    std::string m_cursorKey;  // config-store row channel.<name>.polling.cursor

    enum class CursorSave { Saved, NoStore, Failed, NotNewer };
    CursorSave PlaceCursorLocked(const channel_detail::EmailMessageKey& key,
                                 bool enroll);

    // The listing reader shared by enrollment and every poll pass.
    // `error` receives the reason a page could not be read (empty otherwise).
    std::function<channel_detail::EmailListingPage(const std::string& token)>
    MakeListingFetcher(std::string& error);

    // The inbox's own address (bare) for the poll path's self-send guard.
    // Empty when it could not be read.
    std::string OwnInboxAddress();

    // The message behind a listing entry, read in full. The listing is a
    // summary: its entries carry no body (no text, no html, no
    // extracted_text — only a short preview), so the poll path reads a
    // message before it dispatches it. `error` receives the reason it could
    // not be read (empty otherwise); `out` is left untouched on failure.
    bool FetchFullMessage(const std::string& messageId, Json::Value& out,
                          std::string& error);

    // Enrollment: place an ABSENT cursor at the newest message the inbox
    // already holds. Runs once at adapter start, before any transport
    // exists, and again from a poll pass if that attempt failed.
    // `detail` receives the reason for a failure (empty otherwise).
    enum class EnrollResult { Enrolled, AlreadyEnrolled, ListingUnreadable, NotSaved };
    EnrollResult EnrollCursor(std::string& detail);

    void PollLoop();   // explicit degraded mode (config transport=poll)
    bool PollOnce();   // one HTTP poll pass (shared by both poll modes)
    void ProcessMessage(const Json::Value& msg);
};

// ============================================================================
// DiscordAdapter
// ============================================================================

class DiscordAdapter : public PollerAdapterBase {
public:
    using PollerAdapterBase::PollerAdapterBase;
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;

protected:
    void RunLoop() override;

private:
    void ProcessMessage(const std::string& channelId,
                        const std::string& messageId,
                        const std::string& authorId,
                        const std::string& authorUsername,
                        const std::string& content);
};

// ============================================================================
// WhatsAppAdapter
// ============================================================================

struct WhatsAppOutboundMessage {
    std::string jid;
    std::string baseJid;
    std::string text;
    bool is_group = false;
};

class WhatsAppAdapter : public PollerAdapterBase {
public:
    explicit WhatsAppAdapter(ChannelContext& ctx) : PollerAdapterBase(ctx) {}
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;

    std::string GetQrUrl() const;

protected:
    void RunLoop() override;

private:
    void GatewayLoopInner();

    std::mutex m_outboxMutex;
    std::vector<WhatsAppOutboundMessage> m_outbox;
};

// ============================================================================
// SlackAdapter
// ============================================================================

class SlackAdapter : public PollerAdapterBase {
public:
    explicit SlackAdapter(ChannelContext& ctx) : PollerAdapterBase(ctx) {}
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;

protected:
    void OnInit(const ChannelState& state) override;
    void RunLoop() override;

private:
    bool m_useSocketMode{false};
    void SocketModeLoop();
    void PollingLoop();
};

// ============================================================================
// NextcloudAdapter
// ============================================================================

class NextcloudAdapter : public PollerAdapterBase {
public:
    using PollerAdapterBase::PollerAdapterBase;
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;

    // Own messages and own mentions, by user id. Nextcloud binds an app
    // password to the login name it was created under, and that login name
    // can be the account's e-mail address while Talk puts the user id on
    // the wire (`actorId`, and `messageParameters[].id` for mentions). A
    // login-name-only comparison then never matches: the seat re-read its
    // own posts. The poll loop resolves the user id once
    // (GET /ocs/v2.php/cloud/user) and keeps the login-name match too.
    // Public statics — the poll loop has no message-injection seam
    // (DetectVoiceNote pattern).
    //
    // ParseUserIdentity: the user id from a `GET /ocs/v2.php/cloud/user`
    // response. Empty on anything but a 200 whose payload carries a
    // non-empty string `ocs.data.id` — the caller then keeps the
    // login-name-only behavior and says so in the log.
    static std::string ParseUserIdentity(int statusCode,
                                         const std::string& body);

    // IsSelfId: true when `id` names the account itself — its user id, or
    // the login name it authenticates with (the two are equal unless the
    // account logs in with its e-mail address). An empty `id` is never
    // self, including while the user id is unresolved.
    static bool IsSelfId(const std::string& id,
                         const std::string& loginName,
                         const std::string& userId);

    // #324 voice inbound: true when a chat payload is a voice note
    // (messageType=voice-message) or an audio/* file share. Out-params carry
    // the file name + mimetype for the fetch/STT path. Public static —
    // fixture-tested against live Talk 25 payloads (ChannelManagerTests).
    static bool DetectVoiceNote(const Json::Value& msg,
                                std::string& fileName,
                                std::string& mimetype);

    // #337-notify: call lifecycle notices. Talk emits call_started /
    // call_ended / call_ended_everyone as system messages the poll loop
    // used to drop unconditionally (watermark still advanced). With
    // notify_calls=true (opt-in, default false), watched rooms forward
    // those three identifiers to the agent as a notice carrying the room
    // TOKEN — the channels-tool join verb takes the token, not the display
    // name. call_missed / call_left and every other system identifier keep
    // the drop behavior. Pure seam: the poll loop has no message-injection
    // seam, so the identifier+config -> notice-or-drop decision is a
    // fixture-tested static (DetectVoiceNote pattern).
    enum class CallNotice { None, Started, Ended };

    static CallNotice EvaluateCallNotice(const std::string& systemMessage,
                                         bool notifyCalls,
                                         bool roomWatched);

    static std::string FormatCallNotice(CallNotice kind,
                                        const std::string& displayName,
                                        const std::string& roomToken);

    // #370: the room watch list (`watch_tokens`). Two stored shapes of one
    // setting used to mean opposite things: an array of room tokens, or
    // that array encoded as a string (the shape the admin form writes). The
    // poll loop read the string only, so a stored array parsed to no tokens
    // — and no tokens means no filter, i.e. every room on the server. This
    // seam reads both shapes and reports a value it could not read in full,
    // so the loop logs it instead of following every room without a trace.
    // Public static (DetectVoiceNote pattern).
    struct WatchTokens {
        // The room tokens that could be read, in stored order. Empty means
        // "every room", the meaning an empty list has.
        std::vector<std::string> tokens;
        // Empty when nothing is wrong. Otherwise one sentence for the
        // warning line. It names the fault, never the stored value.
        std::string problem;
    };

    static WatchTokens ParseWatchTokens(const Json::Value& config);

    // #324 acceptance fix (Nov 18): DAV GET candidate targets for a shared
    // file name, from a received-shares JSON array. Composer-sent voice
    // notes arrive as the sender's per-room FOLDER share (room share type
    // 10 + per-user derivations, mimetype httpd/unix-directory) — the wav
    // is a child of the mount, so basename matching alone never sees it.
    // Direct basename targets come first, then directory-mount children.
    // Public static — fixture-tested against the live Nov 18 acceptance
    // shares (ChannelManagerTests).
    static std::vector<std::string> ResolveShareGetTargets(
            const Json::Value& shares, const std::string& fileName);

protected:
    void RunLoop() override;

private:
    // #324: room-shared file bytes via the received-shares route — the
    // share's file_target resolves in the RECIPIENT's own DAV namespace
    // (probe-proven Nov 17; direct sharer-path GETs 404). Empty on failure.
    std::string FetchSharedFileBytes(const std::string& serverUrl,
                                     const std::string& authHeader,
                                     const std::string& username,
                                     const std::string& fileName);
    // #324: whisper /inference multipart contract — the same service the
    // stt package calls (server converts formats via ffmpeg). Empty on
    // failure; callers decide how loud to be.
    std::string TranscribeAudio(const std::string& sttUrl,
                                const std::string& fileName,
                                const std::string& mimetype,
                                const std::string& audioBytes);
};

// ============================================================================
// MoltbookAdapter
// ============================================================================

class MoltbookAdapter : public PollerAdapterBase {
public:
    using PollerAdapterBase::PollerAdapterBase;
    void SendReply(const ChannelReplyTarget& target, const std::string& text) override;

protected:
    void RunLoop() override;

private:
    void ProcessNotification(const Json::Value& n);
};

#ifdef ANIMUS_WITH_CALLS
// ============================================================================
// CallAdapter — Nextcloud Talk calls lane (#336, Calls Tier 1)
// ============================================================================
// Event-driven (owns a calls::SignalingClient; NOT a poller). v1 lifecycle:
// ring → join → attend → leave; one live call per seat. Join = the Q9-proven
// seat flow (OCS settings → v2 JWT, REST room join → Talk room session,
// signaling join pinned to that session). Audio-in/out ride later tickets;
// this adapter owns transport, verbs, policy, and truth.

class CallAdapter : public IChannelAdapter {
public:
    explicit CallAdapter(ChannelContext& ctx) : m_ctx(ctx) {}
    ~CallAdapter() override;

    bool Start(const ChannelState& state, std::string* error) override;
    void Stop() override;
    void SendReply(const ChannelReplyTarget& target,
                   const std::string& text) override;
    bool IsConnected() const override;

    // --- Calls-lane verbs ---
    bool JoinCall(const std::string& roomToken, std::string* error) override;
    bool LeaveCall(std::string* error) override;
    Json::Value CallStatus() const override;

    /// Speak `text` in the live call (#338): TTS → Opus → the seat's
    /// publisher. Blocks until the phrase has been sent and has played
    /// out — nothing is queued, by design. False + *error on every
    /// failure, never a silent no-op: not in a call, no TTS configured,
    /// TTS error, audio track not up, call ended mid-phrase.
    bool SayCall(const std::string& text, std::string* error) override;

    /// Ring/invite hook: evaluate the join policy (decision 2) for an
    /// inbound invite and auto-join only when it allows. The invite event
    /// source (nextcloud poller's call-activity dispatch) calls this.
    bool TryAutoJoin(const std::string& roomToken, const std::string& fromUser);

    // --- Join policy (decision 2) — pure, unit-tested ---
    enum class JoinDecision { AutoAccept, RequireToolCall };
    /// "manual" (the default, #369): everything needs the call.join tool
    /// verb. A channel that sets no policy, or an empty one, runs on this,
    /// so a new calls channel exposes nothing until someone sets a policy.
    /// "auto_owner": auto-accept invites from the owner's account only
    /// (the users in owner_users); everything else needs the tool verb.
    /// Unknown policies fail closed to manual. Self-initiated calls are
    /// structurally absent in
    /// v1 — no join path exists without an invite or a tool call.
    static JoinDecision EvaluateJoinPolicy(const std::string& policy,
                                            bool fromOwner);

    /// Config shape check for channel type "calls" (offline-testable).
    /// stt_url/tts_url/stun/turn are optional (media-less listen probes
    /// work; media needs them).
    static bool ValidateConfigShape(const Json::Value& config,
                                    std::string* error);

    // --- `say` and the publish leg (#338) — pure, unit-tested ---

    /// Phrase cap, in characters (the voice-note lane's is 300). A
    /// backstop: 256 characters is roughly 17–21 s of speech.
    static constexpr size_t kSayCapChars = 256;

    /// Why `say` cannot run, or "" when it can: the whole preflight,
    /// decided before any request leaves the seat.
    static std::string SayPreflight(const std::string& text, bool inCall,
                                    bool ttsConfigured);

    /// Where a signaling `message` frame goes, by sender and data type.
    /// The hub speaks for the seat's own publisher under the seat's own
    /// session id, so "from self" is another lane — not an echo.
    enum class FrameRoute {
        Ignore,             // nothing for the seat to do with it
        SubscribeOffer,     // the media server offers a publisher's feed
        SubscribeCandidate, // its candidates for that subscription
        PublisherAnswer,    // the answer to the seat's own offer
        PublisherCandidate, // the seat's publisher's candidates
        PublisherReOffer,   // the media server re-offers to that publisher
    };
    static FrameRoute RouteFrame(bool fromSelf, const std::string& dataType);

    /// The seat's publisher, in order. It exists on the hub only once the
    /// hub has answered the seat's offer.
    enum class PublisherStage { None, Offering, Answered, Ready, Failed };
    static const char* PublisherStageName(PublisherStage s);
    /// Why a locally gathered candidate may not go out yet: the hub takes
    /// a candidate for the seat's publisher only once it has handled the
    /// seat's offer, and gathering can outrun that offer on the wire (the
    /// hub answers an early one client_not_found). The hub's answer to the
    /// offer is the proof the publisher exists, so candidates wait for it.
    static bool CandidateMayGo(PublisherStage stage);

    /// The response instruction every call utterance carries: how an
    /// answer reaches the room. Plain text is heard by no one.
    static std::string VoiceReplyInstruction(bool canSpeak,
                                             const std::string& platformId);

private:
    ChannelContext& m_ctx;
    mutable std::mutex m_mutex;
    std::string m_channelName;
    std::string m_agentId;
    Json::Value m_config;
    std::shared_ptr<calls::SignalingClient> m_client; // one live call (v1)
    std::string m_activeRoom;

    // #337 media wiring: per-call media state (peer connections, opus
    // decoders, per-publisher pipelines) — defined in the .cpp; the
    // adapter owns teardown with the call.
    struct MediaState;
    std::shared_ptr<MediaState> m_media; // shared_ptr: incomplete in header TUs
    PollerRuntime m_dispatchRt;  // dispatch identity for ChannelDispatch

    // Signaling-frame router (offers/candidates/events → media layer).
    void HandleSignalFrame(const Json::Value& frame);
    void HandleOffer(const std::string& senderSid, const Json::Value& data);
    void HandleCandidate(const std::string& senderSid,
                         const Json::Value& data);
    void RequestOffersFromInCall();
    void FeedOpusFrame(const std::string& senderSid, const uint8_t* data,
                       size_t len);
    // Both take the call context the pipeline captured at build time: the
    // leave-time flush runs after the adapter's media state is detached.
    void OnUtterance(const calls::Utterance& u, const std::string& room,
                     const std::string& replyInstructions);
    std::string TranscribePcm16k(const std::vector<int16_t>& pcm,
                                 const std::string& sttUrl);
    void TearDownMedia();

    // --- #338: the publish leg and `say` ---
    // The hub's error frames name the request they refuse by id.
    void HandleHubError(const Json::Value& frame);
    void HandlePublisherAnswer(const Json::Value& data);
    void HandlePublisherReOffer(const Json::Value& data);
    void HandlePublisherCandidate(const Json::Value& data);
    void ApplyPublisherCandidate(const std::string& candidate,
                                 const std::string& mid);
    // One signaling frame to the seat's own publisher, addressed to the
    // seat itself. `what` names the request, in the words an error frame
    // refusing it should use.
    bool SendToPublisher(const Json::Value& data, const std::string& what);
    // A locally gathered candidate for the publisher: sent when the hub
    // can take it, held until then.
    void SendPublisherCandidate(const Json::Value& data,
                                const std::string& what);
    // Stage change for the call's publisher; wakes whoever waits on it.
    void SetPublisherStage(PublisherStage stage, const std::string& failure);
    // sendoffer to every in-call listener that has not had one (the
    // publisher's counterpart of RequestOffersFromInCall).
    void NotifyListeners();
    // True when the call has a publisher, building one when it has none.
    // Never fails a join: `say` is where a publisher that will not come
    // up is reported.
    bool EnsurePublisher(std::string* error);
    // Blocks (bounded) until the publisher's transport is up.
    bool WaitForPublisher(std::string* error);
    // The state `say` needs besides its text — the seat is in a call, and
    // the channel has a TTS service — read under m_mutex. One reading
    // for the refusal and for `status`, so the two cannot disagree.
    void SayStateLocked(bool* inCall, bool* ttsConfigured) const;
    bool SendVoiceFrame(const std::vector<uint8_t>& packet);
    bool CallLive() const;

    std::mutex m_publishMutex;        // one publisher build at a time
    // Waited on m_mutex; a publisher stage change or the call ending
    // wakes it.
    std::condition_variable m_pubCv;
    std::atomic<bool> m_saying{false}; // one phrase at a time; none queued
    // Signaling request id -> what it asked for, so a hub error frame can
    // say which request it refused. Under m_mutex; diagnostics only.
    std::map<std::string, std::string> m_requestTags;
};
#endif // ANIMUS_WITH_CALLS

} // namespace animus::kernel
