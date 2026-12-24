#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <json/value.h>

#include "animus_kernel/ChannelState.h"

namespace animus::kernel {

class HttpClient;
class AgentConfigStore;

/// Reply routing target — tells the adapter how to deliver a response.
/// This struct is owned by ChannelManager and passed to adapters.
struct ChannelReplyTarget {
    std::string channel_name;
    std::string channel_type;
    enum Type { Chat, Wall } type{Chat};
    std::string peer_id;
    std::string post_id;
    std::string reply_to_comment;
    std::string group_id;
    // IRC-specific
    std::string irc_target;
    std::string interface_name;
    // Email-specific
    std::string email_thread_id;
    std::string email_inbox_id;
    // Delivery-failure reporting (#30): populated at the dispatch boundary so
    // send failures can be written back to the originating session.
    std::string session_key;
    std::string agent_id;
};

/// Dispatch callback for routing inbound messages to agent sessions.
using ChannelDispatchCallback = std::function<void(
    const std::string& agentId,
    const std::string& sessionKey,
    const std::string& message,
    const std::string& sessionType,
    const ChannelReplyTarget& replyTarget,
    const std::string& metadata)>;

/// Log callback for storing messages without triggering a chain.
using ChannelLogCallback = std::function<void(
    const std::string& agentId,
    const std::string& sessionKey,
    const std::string& message,
    const std::string& sessionType)>;

/// Send-failure callback: adapters report yielded replies that did NOT land
/// (non-2xx, missing credentials) so the failure becomes a session-visible
/// witness instead of a kernel log line (#30). Populated by the kernel;
/// adapters check for null before calling.
using ChannelSendFailureCallback = std::function<void(
    const ChannelReplyTarget& target,
    const std::string& error)>;

/// Query callback: returns metadata values for a session matching a JSON key.
/// Used by channel pollers to determine which external message IDs have already
/// been stored (replaces separate watermark storage).
using ChannelSessionQueryCallback = std::function<std::vector<std::string>(
    const std::string& sessionKey,
    const std::string& metadataKey)>;

/// Interface for platform-specific channel connectors.
///
/// Each platform (IRC, Telegram, VK, Discord, Slack, Email, WhatsApp, etc.)
/// implements this interface. ChannelManager acts as a registry, delegating
/// lifecycle and reply operations to the appropriate adapter.
///
/// Migration status: ChannelManager still contains most connector implementations
/// inline. Adapters are being extracted incrementally. The interface establishes
/// the boundary so new connectors can be added as separate classes.
class IChannelAdapter {
public:
    virtual ~IChannelAdapter() = default;

    /// Start the connector (begin polling, connect socket, etc.)
    /// Returns true on success.
    virtual bool Start(const ChannelState& state, std::string* error) = 0;

    /// Stop the connector (disconnect, join threads).
    virtual void Stop() = 0;

    /// Send a reply message through this channel.
    virtual void SendReply(const ChannelReplyTarget& target,
                           const std::string& text) = 0;

    /// Send a /me-style action message through this channel. Adapters
    /// without action semantics fall back to a normal reply.
    virtual void SendAction(const ChannelReplyTarget& target,
                            const std::string& text) {
        SendReply(target, text);
    }

    /// Join a channel (#205: dynamic membership). Returns false when the
    /// adapter cannot join (unsupported, invalid target, no connection).
    /// Adapters without channel-membership semantics report unsupported.
    virtual bool JoinChannel(const ChannelReplyTarget& target,
                             const std::string& key) {
        (void)target;
        (void)key;
        return false;
    }

    /// Leave a channel with an optional farewell reason. Same contract
    /// as JoinChannel.
    virtual bool PartChannel(const ChannelReplyTarget& target,
                             const std::string& reason) {
        (void)target;
        (void)reason;
        return false;
    }

    // --- Calls lane (#336). Default: unsupported on non-call adapters. ---

    /// Join a live room call on this adapter's seat (mints credentials,
    /// joins the signaling room, sets in-call flags). Returns false with
    /// *error set when the adapter has no calls surface or the join fails.
    virtual bool JoinCall(const std::string& roomToken, std::string* error) {
        (void)roomToken;
        if (error) *error = "calls not supported on this adapter";
        return false;
    }

    /// Leave the live call (in-call flags down, graceful signaling bye).
    virtual bool LeaveCall(std::string* error) {
        if (error) *error = "calls not supported on this adapter";
        return false;
    }

    /// Truth about the seat's call state (JSON: in_call, room, state,
    /// session_id, participants). Empty object when unsupported.
    virtual Json::Value CallStatus() const {
        return Json::Value(Json::objectValue);
    }

    /// Speak in the live call (#338): text -> speech -> the room's audio.
    /// Blocks until the phrase has played out; nothing is queued. Returns
    /// false with *error set when the adapter has no calls surface or the
    /// phrase could not be spoken — a phrase that is not spoken is never
    /// reported as spoken.
    virtual bool SayCall(const std::string& text, std::string* error) {
        (void)text;
        if (error) *error = "calls not supported on this adapter";
        return false;
    }

    /// Check if the connector is currently connected/active.
    virtual bool IsConnected() const = 0;

    /// Validate a channel configuration for this adapter type.
    /// Returns true if valid; if false, sets *error.
    static bool ValidateConfig(const std::string& type,
                               const Json::Value& config,
                               std::string* error);

    /// Factory: create an adapter for a channel type.
    /// Returns nullptr if the type is unknown.
    /// Dependencies (httpClient, configStore, dispatch, log) are injected.
    static std::unique_ptr<IChannelAdapter> Create(
        const std::string& type,
        HttpClient& httpClient,
        AgentConfigStore* configStore,
        ChannelDispatchCallback dispatch,
        ChannelLogCallback logCallback);
};

} // namespace animus::kernel
