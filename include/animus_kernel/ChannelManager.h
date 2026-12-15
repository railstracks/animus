#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <json/value.h>

#include "animus_kernel/ChannelState.h"
#include "animus_kernel/IChannelAdapter.h"
#include "animus_kernel/ChannelAdapters.h"

namespace drogon {
class WebSocketClient;
using WebSocketClientPtr = std::shared_ptr<WebSocketClient>;
}

namespace trantor {
class EventLoop;
}

namespace animus::kernel {

class AgentConfigStore;
class HttpClient;
class SessionManager;
class ChainRunner;
class AgentStore;
struct KernelConfig;

// Forward declarations
namespace telegram {
    struct Message;
    class TelegramBotApi;
    struct Update;
}


// ============================================================================
// ChannelRouter — routes inbound events to agent sessions
//
// Maintains a registry mapping conversation identifiers to session keys:
//   channel_name + routing_key → session key
//
// When the agent creates a reply, the routing info carries back through
// ReplyTarget so the connector knows where to send the response.
// ============================================================================

class ChannelRouter {
public:
    struct RoutingEntry {
        std::string session_key;
        std::chrono::steady_clock::time_point created;
        std::string agent_id;
        std::string channel_name;
    };

    ChannelRouter() = default;
    ~ChannelRouter() = default;

    void Register(const std::string& channelName,
                  const std::string& routingKey,
                  const std::string& sessionKey,
                  const std::string& agentId);

    std::optional<RoutingEntry> Lookup(const std::string& channelName,
                                        const std::string& routingKey) const;

    void PruneExpired(std::chrono::seconds ttl);

private:
    std::unordered_map<std::string, RoutingEntry> m_entries;
    mutable std::mutex m_mutex;

    static std::string MakeKey(const std::string& channelName,
                               const std::string& routingKey);
};

// ============================================================================
// ChannelManager — unified manager for all communication channels
//
// Owns connector runtimes (IRC sockets, Telegram/VK long poll threads, etc.)
// and routes inbound messages to agent sessions via a unified dispatch path.
//
// Storage: AgentConfigStore (SQLite) under channel.{name}.* keys.
// Each channel stores: type, enabled, config (JSON blob).
// ============================================================================

class ChannelManager {
public:
    // ReplyTarget and dispatch callbacks are now defined in IChannelAdapter.h
    // as ChannelReplyTarget, ChannelDispatchCallback, ChannelLogCallback.
    // These aliases preserve backward compatibility for existing callers.
    using ReplyTarget = ChannelReplyTarget;
    using DispatchCallback = ChannelDispatchCallback;
    using LogCallback = ChannelLogCallback;
    using SessionQueryCallback = ChannelSessionQueryCallback;

    ChannelManager(HttpClient& httpClient,
                   AgentConfigStore* configStore,
                   DispatchCallback dispatch,
                   LogCallback logCallback,
                   SessionQueryCallback sessionQuery = {});
    ~ChannelManager();

    ChannelManager(const ChannelManager&) = delete;
    ChannelManager& operator=(const ChannelManager&) = delete;

    /// #181: (re)load channel configs from the store — also the scrub
    /// seam: migrates embedded credentials out of stored
    /// channel.<name>.config rows into vaulted mirror rows (the structural
    /// row replicates across peers; secrets never do) and merges them back
    /// into the in-memory states.
    void LoadChannelsFromConfigStore();

    // Send-failure sink (#30): adapters report yielded replies that did not
    // land; the kernel writes a session-visible witness. Safe to call after
    // construction (read at failure time, not captured at adapter start).
    void SetSendFailureCallback(ChannelSendFailureCallback cb) {
        m_sendFailureCb = std::move(cb);
    }

    // #144: live probe for Lua-registered social adapters, checked at channel
    // start. Lets StartChannel distinguish "type owned by a Lua plugin"
    // (normal — mastodon/twitter-style channels register via
    // animus.register_channel) from "type with no implementation anywhere",
    // and WARN loudly on the latter — a config error that must not
    // masquerade as silence (Oct 11 Mastodon trial postmortem).
    void SetSocialPluginProbe(std::function<bool(const std::string&)> probe) {
        m_socialPluginProbe = std::move(probe);
    }

    // --- Channel CRUD ---
    std::vector<ChannelState> ListChannels() const;
    std::optional<ChannelState> GetChannel(const std::string& name) const;
    // #328: delivery resolution for channel dispatch — tool-submission vs
    // auto-delivery. Non-webchat channels are tool-submission by default:
    // the chain's text body never auto-returns to the channel; replies ride
    // explicit channel tool calls. Per-channel delivery_mode:"auto" pins the
    // legacy auto behavior during seat migration; adapter dispatch metadata
    // overrides both ("auto" | "tool"). Precedence: metadata > config > default.
    bool ResolveAutoDelivery(const std::string& channelName,
                             const std::string& metadata) const;

    // #328: monotonic send epoch — every outbound channel send advances it.
    // The dispatch lane snapshots it around the chain to fail loud when a
    // tool-delivery chain ends without any send (silent no-reply).
    std::uint64_t SendEpoch() const {
        return m_sendEpoch.load(std::memory_order_relaxed);
    }
    bool CreateChannel(const ChannelState& state, std::string* error);
    bool UpdateChannelConfig(const std::string& name,
                             const Json::Value& config,
                             std::string* error);
    bool DeleteChannel(const std::string& name, std::string* error);
    bool SetChannelEnabled(const std::string& name, bool enabled, std::string* error);

    // --- Lifecycle ---
    // Load channels from config store, start enabled connectors
    bool Initialize();

    // Stop all connectors
    void Shutdown();

    // Restart a specific channel (after config change)
    bool RestartChannel(const std::string& name, std::string* error);

    // --- Runtime status ---
    bool IsChannelConnected(const std::string& name) const;

    // --- WhatsApp-specific (legacy, reads from poller state) ---
    std::string GetWhatsAppQrUrl(const std::string& name) const;

    // --- Send auto-reply via the right connector ---
    void SendReply(const ReplyTarget& target, const std::string& text);

    /// Send a /me-style action (adapters without action semantics fall back
    /// to a plain reply). Mirrors SendReply's adapter dispatch.
    void SendAction(const ReplyTarget& target, const std::string& text);
    // #205: dynamic channel membership. Returns false when no adapter is
    // found for the instance or the adapter reports failure (invalid
    // target / no connection) — callers surface that to the agent.
    bool JoinChannel(const ReplyTarget& target, const std::string& key);
    bool PartChannel(const ReplyTarget& target, const std::string& reason);

    // --- Calls lane (#336): verb delegation to the calls adapter ---
    /// Join a room call on the named calls channel. False + *error when
    /// the channel is not a calls adapter or the join fails.
    bool JoinCall(const std::string& channelName, const std::string& roomToken,
                  std::string* error);
    /// #338: speak `text` into the live call on the named calls channel
    /// (text-to-speech, published to the room). Blocks for the publisher
    /// (up to ~20 s), the synthesis and the playback of the phrase; one
    /// phrase at a time, none queued. False + *error when nothing was
    /// said — a phrase that was not fully spoken is never reported as
    /// spoken.
    bool SayCall(const std::string& channelName, const std::string& text,
                 std::string* error);
    /// Leave the live call on the named calls channel.
    bool LeaveCall(const std::string& channelName, std::string* error);
    /// Live call truth (JSON) for the named calls channel; empty object
    /// when the channel is not a calls adapter.
    Json::Value CallStatus(const std::string& channelName) const;

    // --- Migration ---
    // Migrate from legacy interfaces.json + social.* keys
    int MigrateFromLegacy();

    // --- Validation ---
    static bool ValidateConfig(const std::string& type,
                               const Json::Value& config,
                               std::string* error);

    /// Sync credential keys from a ChannelState.config JSON blob into the
    /// AgentConfigStore so Lua adapters can read them via config.get().
    /// Keys are written as channels.<platform_id>.<key>.
    void SyncChannelCredentialsToConfigStore(
        const std::string& name,
        const std::string& type,
        const Json::Value& config);

private:
    // --- Per-connector runtime state ---
    // Outbound message queue entry for WhatsApp gateway
    struct OutboundMessage {
        std::string jid;
        std::string baseJid;   // Base JID (without device) for message 'to' attr
        std::string text;
        bool is_group = false;
    };

    struct PollerState {
        std::string channel_name;
        std::string channel_type;
        Json::Value config;

        // VK Long Poll state
        std::string lp_server;
        std::string lp_key;
        std::string lp_ts;

        // Telegram Long Poll state
        int64_t last_update_id{0};

        // Agent association
        std::string agent_id{};  // Agent to dispatch to

        // VK state
        std::string group_id;        // VK: group_id (loaded from config)

        // Backoff
        int consecutive_errors{0};
        std::chrono::steady_clock::time_point next_attempt;

        // Event deduplication
        std::set<int64_t> seenEventIds;
        static constexpr size_t kMaxSeenIds = 200;

        // Email WebSocket state
        bool ws_connected{false};               // True when WS is connected
        std::set<std::string> seenEventStrIds;  // String-based dedup for WS events
        std::chrono::steady_clock::time_point last_ws_event; // Liveness tracking

        // Discord Gateway state
        std::string discord_bot_user_id;
        std::string discord_guild_name;                            // #42: GUILD_CREATE
        std::map<std::string, std::string> discord_channel_names;  // #42: id -> name
        std::map<std::string, std::string> discord_thread_parents;  // thread id -> parent channel id

        // WhatsApp state
        std::string whatsapp_qr_url;
        std::mutex whatsapp_qr_mutex;

        // Bluesky state
        std::string bsky_access_jwt;
        std::string bsky_refresh_jwt;
        std::string bsky_did;
        std::string bsky_last_seen;  // ISO timestamp watermark
        std::chrono::steady_clock::time_point bsky_next_refresh;
        // Bluesky chat (DM) state
        std::map<std::string, std::string> bsky_chat_watermarks;  // convoId → last seen rev
        std::chrono::steady_clock::time_point bsky_chat_next_poll;

        std::thread thread;
        bool active{false};
    };

    // --- Legacy connector threads (Discord/WhatsApp) ---
    // These remain as ChannelManager methods until adapter migration.
    void DiscordGatewayLoop(PollerState* state);
    void WhatsAppGatewayLoop(PollerState* state);
    void WhatsAppGatewayLoopInner(PollerState* state);
    void ProcessDiscordMessage(PollerState* state,
                               const std::string& channelId,
                               const std::string& messageId,
                               const std::string& authorId,
                               const std::string& authorUsername,
                               const std::string& content);

    // --- Bluesky poller ---
    void BlueskyPollLoop(PollerState* state);
    void BlueskyChatPollLoop(PollerState* state);
    bool BlueskyReAuth(PollerState* state);
    std::string BlueskyResolveParentCid(PollerState* state, const std::string& uri);

    // --- Session dispatch ---
    void DispatchToSession(PollerState* state,
                           const std::string& routingKey,
                           const std::string& message,
                           const std::string& sessionType,
                           const std::string& metadata = "{}",
                           // Optional adapter-stated session key: lets the
                           // routing key (reply target) and the session key
                           // (conversation identity) diverge — Bluesky threads
                           // key sessions by thread ROOT while each post keeps
                           // its own reply target (Aug 31).
                           const std::string& explicitSessionKey = "");

    // Log message to session history without triggering an agent chain.
    // Used for channel tracking — messages are stored as context for later mentions.
    void LogToSession(PollerState* state,
                      const std::string& routingKey,
                      const std::string& message,
                      const std::string& sessionType);

    // --- Async restart queue ---
    // Channel restarts are enqueued and processed by a background thread
    // to avoid blocking HTTP handlers (which caused Drogon response errors).
    struct PendingRestart {
        std::string channel_name;
        ChannelState state;
    };
    std::mutex m_restartMutex;
    mutable std::atomic<std::uint64_t> m_sendEpoch{0};  // #328
    std::vector<PendingRestart> m_pendingRestarts;
    std::atomic<bool> m_restartThreadRunning{false};
    void EnqueueRestart(const std::string& name, const ChannelState& state);
    void ProcessPendingRestarts();

    // --- Config helpers ---
    void StartChannel(const ChannelState& state);
    void StopChannel(const std::string& name);
    std::string GetConfigString(const std::string& name,
                                const std::string& key,
                                const std::string& defaultVal = "") const;

    HttpClient& m_httpClient;
    AgentConfigStore* m_configStore;
    ChannelRouter m_router;
    DispatchCallback m_dispatch;
    LogCallback m_logCallback;
    SessionQueryCallback m_sessionQuery;
    ChannelSendFailureCallback m_sendFailureCb;
    std::function<bool(const std::string&)> m_socialPluginProbe;  // #144

    // All channel states (loaded from config store)
    std::unordered_map<std::string, ChannelState> m_channels;
    mutable std::mutex m_channelsMutex;

    // Poller runtimes — legacy path for Discord/WhatsApp only
    std::unordered_map<std::string, std::unique_ptr<PollerState>> m_pollers;
    mutable std::mutex m_pollersMutex;

    // Adapter instances — for connectors migrated to IChannelAdapter
    std::unordered_map<std::string, std::unique_ptr<IChannelAdapter>> m_adapters;
    std::unordered_map<std::string, std::string> m_adapterTypes; // name → type
    mutable std::mutex m_adaptersMutex;

    // Shared context for adapters
    std::unique_ptr<ChannelContext> m_channelCtx;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stopRequested{false};
};

} // namespace animus::kernel
