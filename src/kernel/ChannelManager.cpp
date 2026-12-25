#include "animus_kernel/Log.h"
#include "animus_kernel/ChannelManager.h"
#include "animus_kernel/MediaVault.h"

#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <algorithm>
#include <set>
#include <map>
#include <thread>
#include <vector>
#include <iomanip>
#include <ctime>
#include <cstdio>
#include <cstdlib>

#include "animus_kernel/AgentConfigStore.h"
#include "animus_kernel/ChannelHelpers.h"
#include "animus_kernel/tools/HttpClient.h"
#include "animus_kernel/whatsapp/WABinary.h"

#include <json/json.h>
#include <json/writer.h>

namespace animus::kernel {

// ============================================================================
// JSON helpers
// ============================================================================

namespace {

Json::Value ParseJson(const std::string& json) {
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::istringstream stream(json);
    std::string errors;
    Json::parseFromStream(builder, stream, &root, &errors);
    return root;
}

std::string GetString(const Json::Value& v, const std::string& key,
                       const std::string& def = "") {
    if (v.isMember(key) && v[key].isString()) return v[key].asString();
    return def;
}

// Default-true config bool: only explicit negative forms disable. The old
// `GetString(...) != "false"` idiom silently enabled on every near-miss
// ("False", "NO", "0", trailing space); this accepts the obvious negatives,
// case-insensitively. Unset ("") stays enabled — default-on is intended.
bool GetBoolDefaultTrue(const Json::Value& v, const std::string& key) {
    std::string s = GetString(v, key);
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return !(s == "false" || s == "0" || s == "no" || s == "off");
}

// #415: a default-true switch read in EITHER JSON form. The two existing
// readers each ignore the other's form (Discord's gate is bool-only, Slack's
// string-only), so a form that saves a JSON false into a string-read switch
// leaves it silently on. A bool or a number disables at zero; a string
// disables on the GetBoolDefaultTrue negatives; unset, null and anything
// else keep the default.
bool GetSwitchDefaultTrue(const Json::Value& config, const std::string& key) {
    if (!config.isObject() || !config.isMember(key)) return true;
    const Json::Value& x = config[key];
    if (x.isBool()) return x.asBool();
    if (x.isIntegral()) return x.asInt64() != 0;
    if (x.isString()) {
        std::string s = x.asString();
        for (auto& c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return !(s == "false" || s == "0" || s == "no" || s == "off");
    }
    return true;
}

// #415: the social poll interval in seconds ("60" or 60), clamped to
// [15, 3600]. The default is the Bluesky loop's fixed cadence; the floor is
// the Mastodon form's minimum.
int GetPollIntervalSeconds(const Json::Value& config) {
    int seconds = 0;
    if (config.isObject() && config.isMember("poll_interval")) {
        const Json::Value& x = config["poll_interval"];
        if (x.isString()) seconds = std::atoi(x.asString().c_str());
        else if (x.isNumeric()) seconds = static_cast<int>(x.asDouble());
    }
    if (seconds <= 0) seconds = 60;
    return std::max(15, std::min(3600, seconds));
}

// "a, b ,,c" -> {"a", "b", "c"}: a comma-separated config list.
std::vector<std::string> SplitCommaList(const std::string& text) {
    std::vector<std::string> out;
    std::string item;
    std::istringstream stream(text);
    while (std::getline(stream, item, ',')) {
        const auto first = item.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) continue;
        const auto last = item.find_last_not_of(" \t\r\n");
        out.push_back(item.substr(first, last - first + 1));
    }
    return out;
}

// "%Y-%m-%dT%H:%M:%SZ" (UTC, the adapter's iso_time) -> seconds since the
// epoch. False when the text is not that shape.
bool ParseUtcIso8601(const std::string& stamp, std::time_t& out) {
    std::tm tm{};
    int year = 0;
    if (std::sscanf(stamp.c_str(), "%d-%d-%dT%d:%d:%d", &year, &tm.tm_mon,
                    &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return false;
    }
    if (year < 1970 || tm.tm_mon < 1 || tm.tm_mon > 12 ||
        tm.tm_mday < 1 || tm.tm_mday > 31) {
        return false;
    }
    tm.tm_year = year - 1900;
    tm.tm_mon -= 1;
    out = ::timegm(&tm);
    return true;
}

std::string TruncateForLog(const std::string& text, size_t maxChars) {
    if (text.size() <= maxChars) return text;
    return text.substr(0, maxChars) + "...[+" +
           std::to_string(text.size() - maxChars) + " chars]";
}

// #415: an arrival older than this is logged and skipped, so a long downtime
// does not become a burst of stale answers.
constexpr std::time_t kSocialMaxArrivalAgeSeconds = 24 * 60 * 60;

int64_t GetInt(const Json::Value& v, const std::string& key, int64_t def = 0) {
    if (v.isMember(key) && v[key].isInt64()) return v[key].asInt64();
    if (v.isMember(key) && v[key].isInt()) return v[key].asInt();
    return def;
}

std::string GetConfigString(const Json::Value& config, const std::string& key,
                             const std::string& def = "") {
    return GetString(config, key, def);
}

std::string UrlEncode(const std::string& input) {
    // RFC 3986 unreserved characters
    static const std::string unreserved =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
    std::string result;
    result.reserve(input.size() * 3);
    for (unsigned char c : input) {
        if (unreserved.find(c) != std::string::npos) {
            result += static_cast<char>(c);
        } else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", c);
            result += buf;
        }
    }
    return result;
}

// ISO 8601 UTC timestamp for Bluesky API
std::string iso_now_bsky_cm() {
    auto t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S.000Z");
    return oss.str();
}

// Base64 encoder for HTTP Basic auth
std::string Base64EncodeStr(const std::string& input) {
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

} // anonymous namespace

// ============================================================================
// ChannelRouter
// ============================================================================

std::string ChannelRouter::MakeKey(const std::string& channelName,
                                    const std::string& routingKey) {
    return channelName + ":" + routingKey;
}

void ChannelRouter::Register(const std::string& channelName,
                              const std::string& routingKey,
                              const std::string& sessionKey,
                              const std::string& agentId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    RoutingEntry entry;
    entry.session_key = sessionKey;
    entry.created = std::chrono::steady_clock::now();
    entry.agent_id = agentId;
    entry.channel_name = channelName;
    m_entries[MakeKey(channelName, routingKey)] = std::move(entry);
}

std::optional<ChannelRouter::RoutingEntry> ChannelRouter::Lookup(
    const std::string& channelName,
    const std::string& routingKey) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_entries.find(MakeKey(channelName, routingKey));
    if (it != m_entries.end()) return it->second;
    return std::nullopt;
}

void ChannelRouter::PruneExpired(std::chrono::seconds ttl) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto now = std::chrono::steady_clock::now();
    for (auto it = m_entries.begin(); it != m_entries.end(); ) {
        if (now - it->second.created > ttl) {
            it = m_entries.erase(it);
        } else {
            ++it;
        }
    }
}

// ============================================================================
// ChannelManager — Construction / Destruction
// ============================================================================

ChannelManager::ChannelManager(HttpClient& httpClient,
                               AgentConfigStore* configStore,
                               DispatchCallback dispatch,
                               LogCallback logCallback,
                               SessionQueryCallback sessionQuery)
    : m_httpClient(httpClient)
    , m_configStore(configStore)
    , m_dispatch(std::move(dispatch))
    , m_logCallback(std::move(logCallback))
    , m_sessionQuery(std::move(sessionQuery)) {
}

ChannelManager::~ChannelManager() {
    Shutdown();
}

// ============================================================================
// ============================================================================
// #181: channel config secret discipline.
//
// The persisted channel.<name>.config row replicates across peers
// (agent_config is in the synced set). Credential-shaped fields must not
// ride that row: they are mirrored to their own
// channels.<type:name>.<key> rows, where the config store's
// credential-suffix interception vaults them (secret_ref values replicate;
// plaintext never does). Structural fields (nick, host, instance_url, ...)
// stay in the config row — they are the non-secret surface #181 replicates.
// ============================================================================

static const std::vector<std::string>& ChannelCredentialKeys() {
    // Keys synced from ChannelState.config to AgentConfigStore — the
    // credential fields Lua adapters read via config.get(). Superset of the
    // secret fields: identifiers like nick/host/tier are mirrored for
    // adapter access but are structural, not secret.
    static const std::vector<std::string> keys = {
        // Common
        "api_key", "access_token", "bot_token", "app_token", "app_password",
        "client_id", "client_secret", "refresh_token",
        // Base-URL overrides read by Lua adapters (moltbook mock harness;
        // any adapter whose api_base can be overridden needs it mirrored)
        "api_base_url",
        // Bluesky
        "handle", "pds", "access_jwt", "refresh_jwt", "did",
        // VK
        "group_id",
        // Twitter
        "tier",
        // Discord
        "application_id",
        // IRC
        "nick", "host", "server_password",
        // Moltbook
        "agent_name",
        // Email
        "inbox_id", "backend",
        // Mastodon
        "instance_url", "poll_interval",
        // Nextcloud Talk
        "server_url", "username",
        // Calls: relay secrets (#361). Credential-shaped, so the scrub
        // strips them from the config row; with no mirror row they were
        // typed, then gone at the next reload.
        "turn_password", "internal_secret",
    };
    return keys;
}

static bool IsSecretChannelField(const std::string& field) {
    return AgentConfigStore::IsCredentialKey(field);
}

static Json::Value StripSecretChannelFields(const Json::Value& config) {
    Json::Value out = config;
    for (const auto& member : out.getMemberNames()) {
        if (IsSecretChannelField(member)) out.removeMember(member);
    }
    return out;
}

// Channel CRUD
// ============================================================================

std::vector<ChannelState> ChannelManager::ListChannels() const {
    std::lock_guard<std::mutex> lock(m_channelsMutex);
    std::vector<ChannelState> result;
    result.reserve(m_channels.size());
    for (const auto& [_, state] : m_channels) {
        result.push_back(state);
    }
    return result;
}

std::optional<ChannelState> ChannelManager::GetChannel(const std::string& name) const {
    std::lock_guard<std::mutex> lock(m_channelsMutex);
    auto it = m_channels.find(name);
    if (it != m_channels.end()) return it->second;
    return std::nullopt;
}

bool ChannelManager::CreateChannel(const ChannelState& state, std::string* error) {
    if (state.name.empty()) {
        if (error) *error = "Channel name is required";
        return false;
    }
    if (state.type.empty()) {
        if (error) *error = "Channel type is required";
        return false;
    }

    // Validate config
    if (!ValidateConfig(state.type, state.config, error)) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        if (m_channels.count(state.name)) {
            if (error) *error = "Channel already exists: " + state.name;
            return false;
        }
    }

    // Persist to config store
    if (m_configStore) {
        m_configStore->Set("", "channel." + state.name + ".type", state.type);
        m_configStore->Set("", "channel." + state.name + ".enabled",
                           state.enabled ? "true" : "false");
        Json::StreamWriterBuilder wb;
        wb.settings_["indentation"] = "";
        // #181: persist the structural config only — credential-shaped
        // fields are mirrored to vaulted rows and merged back on load;
        // they must not ride the replicated config row.
        m_configStore->Set("", "channel." + state.name + ".config",
                           Json::writeString(wb, StripSecretChannelFields(state.config)));
    }

    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        m_channels[state.name] = state;
    }

    // Auto-start if enabled (async to avoid blocking HTTP handler)
    if (state.enabled && m_running) {
        EnqueueRestart(state.name, state);
    }

    // Sync credential keys from ChannelState.config into AgentConfigStore
    // so Lua adapters can read them via config.get("channels.<platform_id>.<key>")
    SyncChannelCredentialsToConfigStore(state.name, state.type, state.config);

    return true;
}

bool ChannelManager::UpdateChannelConfig(const std::string& name,
                                          const Json::Value& config,
                                          std::string* error) {
    ChannelState state;
    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        auto it = m_channels.find(name);
        if (it == m_channels.end()) {
            if (error) *error = "Channel not found: " + name;
            return false;
        }
        state = it->second;
    }

    if (!ValidateConfig(state.type, config, error)) {
        return false;
    }

    // Persist
    if (m_configStore) {
        Json::StreamWriterBuilder wb;
        wb.settings_["indentation"] = "";
        // #181: structural config only (see CreateChannel).
        m_configStore->Set("", "channel." + name + ".config",
                           Json::writeString(wb, StripSecretChannelFields(config)));
    }

    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        m_channels[name].config = config;
    }

    // Re-sync credential keys into AgentConfigStore BEFORE enqueuing restart
    // so the adapter reads fresh credentials when it starts.
    SyncChannelCredentialsToConfigStore(name, state.type, config);

    // Restart the channel with new config (async to avoid blocking HTTP handler)
    if (m_running && state.enabled) {
        state.config = config;
        EnqueueRestart(name, state);
    }

    return true;
}

bool ChannelManager::DeleteChannel(const std::string& name, std::string* error) {
    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        if (!m_channels.count(name)) {
            if (error) *error = "Channel not found: " + name;
            return false;
        }
    }

    StopChannel(name);

    if (m_configStore) {
        m_configStore->DeleteByPrefix("", "channel." + name + ".");
    }

    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        m_channels.erase(name);
    }

    return true;
}

bool ChannelManager::SetChannelEnabled(const std::string& name, bool enabled,
                                        std::string* error) {
    ChannelState state;
    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        auto it = m_channels.find(name);
        if (it == m_channels.end()) {
            if (error) *error = "Channel not found: " + name;
            return false;
        }
        state = it->second;
        state.enabled = enabled;
        it->second.enabled = enabled;
    }

    if (m_configStore) {
        m_configStore->Set("", "channel." + name + ".enabled",
                           enabled ? "true" : "false");
    }

    if (m_running) {
        // Enqueue async restart — StopChannel is called, then StartChannel
        // only if state.enabled is true. Handles both enable and disable.
        EnqueueRestart(name, state);
    }

    return true;
}

// ============================================================================
// Lifecycle
// ============================================================================

bool ChannelManager::Initialize() {
    // Migrate legacy data first
    MigrateFromLegacy();

    LoadChannelsFromConfigStore();

    // Start all enabled channels
    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        for (const auto& [name, state] : m_channels) {
            // Sync credentials for existing channels that were created before
            // the SyncChannelCredentialsToConfigStore feature was added
            SyncChannelCredentialsToConfigStore(name, state.type, state.config);
            if (state.enabled) {
                StartChannel(state);
            }
        }
    }

    m_running = true;
    return true;
}

void ChannelManager::Shutdown() {
    if (!m_running) return;
    m_running = false;
    m_stopRequested = true;

    // Clear pending restarts so the restart thread doesn't race with shutdown
    {
        std::lock_guard<std::mutex> lock(m_restartMutex);
        m_pendingRestarts.clear();
    }

    // Stop all poller threads
    {
        std::lock_guard<std::mutex> lock(m_pollersMutex);
        for (auto& [name, state] : m_pollers) {
            state->active = false;
        }
        for (auto& [name, state] : m_pollers) {
            if (state->thread.joinable()) {
                state->thread.join();
            }
        }
        m_pollers.clear();
    }

    // Stop all adapters
    {
        std::lock_guard<std::mutex> lock(m_adaptersMutex);
        for (auto& [name, adapter] : m_adapters) {
            adapter->Stop();
        }
        m_adapters.clear();
        m_adapterTypes.clear();
    }
}

bool ChannelManager::RestartChannel(const std::string& name, std::string* error) {
    ChannelState state;
    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        auto it = m_channels.find(name);
        if (it == m_channels.end()) {
            if (error) *error = "Channel not found: " + name;
            return false;
        }
        state = it->second;
    }
    if (m_running) {
        EnqueueRestart(name, state);
    } else {
        StopChannel(name);
        if (state.enabled) {
            StartChannel(state);
        }
    }
    return true;
}

// ============================================================================
// Runtime status
// ============================================================================

bool ChannelManager::IsChannelConnected(const std::string& name) const {
    // Check adapters first
    {
        std::lock_guard<std::mutex> lock(m_adaptersMutex);
        auto it = m_adapters.find(name);
        if (it != m_adapters.end()) {
            return it->second->IsConnected();
        }
    }
    // Check pollers (Discord, WhatsApp — legacy)
    {
        std::lock_guard<std::mutex> lock(m_pollersMutex);
        auto it = m_pollers.find(name);
        if (it != m_pollers.end()) {
            return it->second->active && it->second->consecutive_errors == 0;
        }
    }
    // Check if channel exists in m_channels (configured but no poller — Bluesky, Twitter)
    {
        std::lock_guard<std::mutex> lock(m_channelsMutex);
        auto it = m_channels.find(name);
        if (it != m_channels.end()) return true;
    }
    return false;
}

// ============================================================================
// SendReply — route auto-reply through the right connector
// ============================================================================

// Get WhatsApp QR URL from poller state (used by admin API)
std::string ChannelManager::GetWhatsAppQrUrl(const std::string& name) const {
    std::lock_guard<std::mutex> lock(m_pollersMutex);
    auto it = m_pollers.find(name);
    if (it == m_pollers.end()) return "";
    std::lock_guard<std::mutex> qrLock(it->second->whatsapp_qr_mutex);
    return it->second->whatsapp_qr_url;
}

void ChannelManager::SendAction(const ReplyTarget& target, const std::string& text) {
    // #328: actions reach the channel too — count as sends for the epoch.
    m_sendEpoch.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(m_adaptersMutex);
    auto it = m_adapters.find(target.channel_name);
    if (it != m_adapters.end()) {
        it->second->SendAction(target, text);
        return;
    }
    if (target.channel_type == "irc") {
        ALOG_WARNING("channels", "IRC adapter not found for: "
                  << target.channel_name);
    }
}

// --- #205: dynamic channel membership ---
bool ChannelManager::JoinChannel(const ReplyTarget& target, const std::string& key) {
    std::lock_guard<std::mutex> lock(m_adaptersMutex);
    auto it = m_adapters.find(target.channel_name);
    if (it == m_adapters.end()) {
        if (target.channel_type == "irc") {
            ALOG_WARNING("channels", "IRC adapter not found for: "
                      << target.channel_name);
        }
        return false;
    }
    return it->second->JoinChannel(target, key);
}

bool ChannelManager::PartChannel(const ReplyTarget& target, const std::string& reason) {
    std::lock_guard<std::mutex> lock(m_adaptersMutex);
    auto it = m_adapters.find(target.channel_name);
    if (it == m_adapters.end()) {
        if (target.channel_type == "irc") {
            ALOG_WARNING("channels", "IRC adapter not found for: "
                      << target.channel_name);
        }
        return false;
    }
    return it->second->PartChannel(target, reason);
}

// ============================================================================
// Calls lane (#336) — verb delegation
// ============================================================================
bool ChannelManager::JoinCall(const std::string& channelName,
                              const std::string& roomToken,
                              std::string* error) {
    // Resolve under the lock, join OUTSIDE it: JoinCall performs
    // synchronous network work (OCS + REST + WS, bounded 15s) and must
    // not block every adapter operation meanwhile. The raw pointer is
    // safe for the manager's lifetime: adapters are destroyed only in
    // Stop()/Shutdown, which cannot run concurrently with a tool call.
    IChannelAdapter* adapter = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_adaptersMutex);
        auto it = m_adapters.find(channelName);
        if (it == m_adapters.end()) {
            if (error) *error = "channel not found: " + channelName;
            return false;
        }
        if (m_adapterTypes[channelName] != "calls") {
            if (error) *error = "not a calls channel: " + channelName;
            return false;
        }
        adapter = it->second.get();
    }
    return adapter->JoinCall(roomToken, error);
}

bool ChannelManager::SayCall(const std::string& channelName,
                             const std::string& text,
                             std::string* error) {
    // Resolve under the lock, speak OUTSIDE it — as JoinCall does. SayCall
    // blocks for the publisher to come up (bounded 20 s), one TTS request
    // and the paced playback of the phrase; under this mutex that would
    // stall every adapter send. The raw pointer is safe for the manager's
    // lifetime: adapters are destroyed only in Stop()/Shutdown, which
    // cannot run concurrently with a tool call.
    IChannelAdapter* adapter = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_adaptersMutex);
        auto it = m_adapters.find(channelName);
        if (it == m_adapters.end()) {
            if (error) *error = "channel not found: " + channelName;
            return false;
        }
        if (m_adapterTypes[channelName] != "calls") {
            if (error) *error = "not a calls channel: " + channelName;
            return false;
        }
        adapter = it->second.get();
    }
    return adapter->SayCall(text, error);
}

bool ChannelManager::LeaveCall(const std::string& channelName,
                               std::string* error) {
    // Resolve under the lock, leave OUTSIDE it - as JoinCall does. Since
    // the leave-time flush, LeaveCall does synchronous network work: one
    // STT request per publisher with an open segment (up to 30 s each),
    // then a dispatch that can wait on the provider throttle. Under this
    // mutex that stalled every adapter send, and deadlocked outright
    // with a chain that held the throttle slot and then sent to a
    // channel (a send needs this mutex). The raw pointer is safe for the
    // manager's lifetime: adapters are destroyed only in Stop()/
    // Shutdown, which cannot run concurrently with a tool call.
    IChannelAdapter* adapter = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_adaptersMutex);
        auto it = m_adapters.find(channelName);
        if (it == m_adapters.end()) {
            if (error) *error = "channel not found: " + channelName;
            return false;
        }
        adapter = it->second.get();
    }
    return adapter->LeaveCall(error);
}

Json::Value ChannelManager::CallStatus(const std::string& channelName) const {
    std::lock_guard<std::mutex> lock(m_adaptersMutex);
    auto it = m_adapters.find(channelName);
    if (it == m_adapters.end()) return Json::Value(Json::objectValue);
    return it->second->CallStatus();
}

// ============================================================================
// #328 — delivery resolution: tool-submission is the channel default
// ============================================================================
bool ChannelManager::ResolveAutoDelivery(const std::string& channelName,
                                         const std::string& metadata) const {
    // Adapter dispatch metadata wins ("auto" | "tool").
    {
        Json::Value meta;
        Json::CharReaderBuilder rb;
        std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
        std::string errs;
        if (reader->parse(metadata.data(), metadata.data() + metadata.size(),
                          &meta, &errs)
                && meta.isObject()) {
            const std::string d = meta.get("delivery", "").asString();
            if (d == "auto") return true;
            if (d == "tool") return false;
        }
    }
    // Per-channel migration pin (delivery_mode:"auto") — legacy behavior.
    auto ch = GetChannel(channelName);
    if (ch && ch->config.get("delivery_mode", "").asString() == "auto") {
        return true;
    }
    // #328 default: tool-submission — text bodies never auto-return.
    return false;
}

void ChannelManager::SendReply(const ReplyTarget& target, const std::string& text) {
    // #328: every outbound send advances the epoch — the dispatch lane's
    // fail-loud check uses it to detect tool-delivery chains that ended
    // without any send.
    m_sendEpoch.fetch_add(1, std::memory_order_relaxed);
    // --- Adapter-based dispatch ---
    // For connectors migrated to IChannelAdapter, delegate directly.
    {
        std::lock_guard<std::mutex> lock(m_adaptersMutex);
        auto it = m_adapters.find(target.channel_name);
        if (it != m_adapters.end()) {
            it->second->SendReply(target, text);
            return;
        }
    }

    // --- Legacy dispatch ---
    // For connectors not yet migrated (Discord, WhatsApp, Twitter).
    // IRC is fully adapter-based now; if we reach here for IRC, the adapter wasn't found.

    if (target.channel_type == "irc") {
        ALOG_WARNING("channels", "IRC adapter not found for: "
                  << target.channel_name);
        return;
    }

    if (target.channel_type == "discord") {
        // Discord replies go through DiscordAdapter (registered since #30).
        // Reaching here means the adapter failed to start for this channel.
        ALOG_WARNING("discord", "Discord adapter not found for: "
                  << target.channel_name);
        return;
    }

    if (target.channel_type == "whatsapp") {
        std::lock_guard<std::mutex> lock(m_pollersMutex);
        auto it = m_pollers.find(target.channel_name);
        if (it == m_pollers.end()) return;
        auto* pState = it->second.get();

        if (!pState->config.isMember("_wa_outbox_mutex") || !pState->config.isMember("_wa_outbox"))
            return;

        auto* outboxMutex = reinterpret_cast<std::mutex*>(
            pState->config["_wa_outbox_mutex"].asUInt64());
        auto* outbox = reinterpret_cast<std::vector<OutboundMessage>*>(
            pState->config["_wa_outbox"].asUInt64());

        if (!outboxMutex || !outbox) return;

        {
            // Chat target: peer_id. Group arrivals build Wall targets
            // (post_id = group jid) — accept both so group replies work.
            std::string chatJid = target.peer_id.empty() ? target.post_id : target.peer_id;
            if (chatJid.empty()) {
                ALOG_WARNING("channels", "WhatsApp SendReply: no chat target "
                          << "(peer_id/post_id both empty) — dropping");
                return;
            }
            std::lock_guard<std::mutex> olk(*outboxMutex);
            OutboundMessage msg;
            msg.baseJid = chatJid;
            msg.jid = chatJid;
            msg.text = text;
            msg.is_group = animus::whatsapp::isJidGroup(chatJid);
            outbox->push_back(std::move(msg));
        }
        return;
    }

    if (target.channel_type == "twitter") {
        ALOG_DEBUG("channels", "Twitter auto-reply not yet wired");
        return;
    }

    if (target.channel_type == "bluesky") {
        // Bluesky reply: DM (chat) or post reply (wall)
        std::string pds, accessJwt, did;

        // Try poller state first (has fresh JWTs from polling)
        {
            std::lock_guard<std::mutex> lock(m_pollersMutex);
            auto it = m_pollers.find(target.channel_name);
            if (it != m_pollers.end()) {
                accessJwt = it->second->bsky_access_jwt;
                did = it->second->bsky_did;
                pds = GetString(it->second->config, "pds");
            }
        }

        // Fallback to channel config
        if (accessJwt.empty()) {
            std::lock_guard<std::mutex> lock(m_channelsMutex);
            auto it = m_channels.find(target.channel_name);
            if (it != m_channels.end()) {
                const auto& cfg = it->second.config;
                accessJwt = GetString(cfg, "access_jwt");
                did = GetString(cfg, "did");
                pds = GetString(cfg, "pds");
                std::string handle = GetString(cfg, "handle");
                std::string appPassword = GetString(cfg, "app_password");

                // If no JWT but we have credentials, create a session
                if (accessJwt.empty() && !handle.empty() && !appPassword.empty()) {
                    Json::Value body;
                    body["identifier"] = handle;
                    body["password"] = appPassword;

                    HttpClient::Request authReq;
                    authReq.method = "POST";
                    authReq.url = (pds.empty() ? "https://bsky.social" : pds)
                        + "/xrpc/com.atproto.server.createSession";
                    authReq.headers["Content-Type"] = "application/json";
                    authReq.body = channel_detail::JsonCompact(body);

                    auto authResp = m_httpClient.Execute(authReq);
                    if (authResp.status_code == 200) {
                        auto authData = ParseJson(authResp.body);
                        accessJwt = GetString(authData, "accessJwt");
                        did = GetString(authData, "did");
                    }
                }
            }
        }

        if (pds.empty()) pds = "https://bsky.social";

        // --- DM (chat) path ---
        if (target.type == ReplyTarget::Chat && !target.peer_id.empty()) {
            // peer_id is the convoId
            std::string convoId = target.peer_id;

            Json::Value msgRecord;
            msgRecord["text"] = text;

            Json::Value sendBody;
            sendBody["convoId"] = convoId;
            sendBody["message"] = msgRecord;

            HttpClient::Request chatReq;
            chatReq.method = "POST";
            chatReq.url = "https://api.bsky.chat/xrpc/chat.bsky.convo.sendMessage";
            chatReq.headers["Authorization"] = "Bearer " + accessJwt;
            chatReq.headers["Content-Type"] = "application/json";
            chatReq.body = channel_detail::JsonCompact(sendBody);

            auto chatResp = m_httpClient.Execute(chatReq);
            if (chatResp.status_code != 200) {
                ALOG_WARNING("bluesky", "SendReply: chat sendMessage failed ("
                            << chatResp.status_code << "): " << chatResp.body);
            } else {
                ALOG_DEBUG("bluesky", "SendReply: DM sent to convo " << convoId);
            }
            return;
        }

        // --- Post reply (wall) path ---
        // Build the reply record
        std::string parentUri = target.post_id;
        if (parentUri.empty()) {
            ALOG_WARNING("bluesky", "SendReply: no post_id for reply target");
            return;
        }

        // Resolve parent CID via getRecord
        std::string parentCid;
        {
            // Parse AT-URI: at://<repo>/<collection>/<rkey>
            std::string repo, collection, rkey;
            size_t pos = parentUri.find("//");
            if (pos != std::string::npos) {
                size_t slashPos = parentUri.find('/', pos + 2);
                if (slashPos != std::string::npos) {
                    repo = parentUri.substr(pos + 2, slashPos - pos - 2);
                    size_t nextSlash = parentUri.find('/', slashPos + 1);
                    if (nextSlash != std::string::npos) {
                        collection = parentUri.substr(slashPos + 1, nextSlash - slashPos - 1);
                        rkey = parentUri.substr(nextSlash + 1);
                    }
                }
            }
            if (!repo.empty() && !collection.empty() && !rkey.empty()) {
                std::string recordUrl = pds + "/xrpc/com.atproto.repo.getRecord?repo="
                    + UrlEncode(repo) + "&collection=" + UrlEncode(collection)
                    + "&rkey=" + UrlEncode(rkey);
                HttpClient::Request recReq;
                recReq.method = "GET";
                recReq.url = recordUrl;
                recReq.headers["Authorization"] = "Bearer " + accessJwt;
                auto recResp = m_httpClient.Execute(recReq);
                if (recResp.status_code == 200) {
                    auto recData = ParseJson(recResp.body);
                    parentCid = GetString(recData, "cid");
                }
            }
        }
        if (parentCid.empty()) {
            ALOG_WARNING("bluesky", "SendReply: could not resolve parent CID for " << parentUri);
            return;
        }

        // Build reply record
        Json::Value record;
        record["$type"] = "app.bsky.feed.post";
        record["text"] = text;
        record["createdAt"] = iso_now_bsky_cm();
        record["langs"][0] = "en";
        Json::Value replyObj;
        replyObj["root"]["uri"] = parentUri;
        replyObj["root"]["cid"] = parentCid;
        replyObj["parent"]["uri"] = parentUri;
        replyObj["parent"]["cid"] = parentCid;
        record["reply"] = replyObj;

        Json::Value createBody;
        createBody["repo"] = did;
        createBody["collection"] = "app.bsky.feed.post";
        createBody["record"] = record;

        HttpClient::Request postReq;
        postReq.method = "POST";
        postReq.url = pds + "/xrpc/com.atproto.repo.createRecord";
        postReq.headers["Authorization"] = "Bearer " + accessJwt;
        postReq.headers["Content-Type"] = "application/json";
        postReq.body = channel_detail::JsonCompact(createBody);

        auto postResp = m_httpClient.Execute(postReq);
        if (postResp.status_code != 200) {
            ALOG_WARNING("bluesky", "SendReply: createRecord failed (" << postResp.status_code << ")");
        } else {
            ALOG_DEBUG("bluesky", "SendReply: posted reply to " << parentUri);
        }
        return;
    }

    ALOG_DEBUG("channels", "SendReply: unsupported type: "
              << target.channel_type);
}


// ============================================================================
// Async restart queue — processes channel restarts off the HTTP handler thread
// ============================================================================

void ChannelManager::EnqueueRestart(const std::string& name,
                                     const ChannelState& state) {
    {
        std::lock_guard<std::mutex> lock(m_restartMutex);
        // Coalesce: remove any existing pending restart for this channel
        m_pendingRestarts.erase(
            std::remove_if(m_pendingRestarts.begin(), m_pendingRestarts.end(),
                [&](const PendingRestart& r) { return r.channel_name == name; }),
            m_pendingRestarts.end());
        m_pendingRestarts.push_back({name, state});
    }
    // Spawn worker thread if not already running
    if (!m_restartThreadRunning.exchange(true)) {
        std::thread(&ChannelManager::ProcessPendingRestarts, this).detach();
    }
}

void ChannelManager::ProcessPendingRestarts() {
    while (true) {
        PendingRestart restart;
        {
            std::lock_guard<std::mutex> lock(m_restartMutex);
            if (m_pendingRestarts.empty()) {
                m_restartThreadRunning = false;
                break;
            }
            restart = std::move(m_pendingRestarts.front());
            m_pendingRestarts.erase(m_pendingRestarts.begin());
        }

        // Stop the old channel instance
        StopChannel(restart.channel_name);

        // Brief pause to allow socket/file cleanup to complete
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        // Start with new config (only if still enabled)
        if (restart.state.enabled) {
            StartChannel(restart.state);
        }
    }
}

// ============================================================================
// StartChannel / StopChannel — dispatch to the right connector type
// ============================================================================

void ChannelManager::StartChannel(const ChannelState& state) {
    // --- Adapter-based connectors ---
    // These use IChannelAdapter implementations with their own loop threads.
    // Discord and WhatsApp still use the legacy poller path (deep coupling).
    if (state.type == "irc" || state.type == "telegram" || state.type == "vk" ||
        state.type == "email" || state.type == "slack" ||
        state.type == "nextcloud" || state.type == "moltbook" ||
        state.type == "calls") {

        // Ensure channel context is initialized
        if (!m_channelCtx) {
            m_channelCtx = std::make_unique<ChannelContext>(
                ChannelContext{
                    m_httpClient, m_configStore, m_router,
                    m_dispatch, m_logCallback
                });
        }
        // Forward send failures to the kernel-set callback (read at call time
        // so wiring order after construction doesn't matter) — #30.
        m_channelCtx->sendFailure =
            [this](const ChannelReplyTarget& t, const std::string& err) {
                if (m_sendFailureCb) m_sendFailureCb(t, err);
            };

        std::unique_ptr<IChannelAdapter> adapter;
        std::string err;

        if (state.type == "irc") {
            adapter = std::make_unique<IrcAdapter>(*m_channelCtx);
        } else if (state.type == "telegram") {
            adapter = std::make_unique<TelegramAdapter>(*m_channelCtx);
        } else if (state.type == "vk") {
            adapter = std::make_unique<VkAdapter>(*m_channelCtx);
        } else if (state.type == "email") {
            adapter = std::make_unique<EmailAdapter>(*m_channelCtx);
        } else if (state.type == "slack") {
            adapter = std::make_unique<SlackAdapter>(*m_channelCtx);
        } else if (state.type == "nextcloud") {
            adapter = std::make_unique<NextcloudAdapter>(*m_channelCtx);
        } else if (state.type == "moltbook") {
            adapter = std::make_unique<MoltbookAdapter>(*m_channelCtx);
#ifdef ANIMUS_WITH_CALLS
        } else if (state.type == "calls") {
            adapter = std::make_unique<CallAdapter>(*m_channelCtx);
#endif
        }

        if (adapter && adapter->Start(state, &err)) {
            std::lock_guard<std::mutex> lock(m_adaptersMutex);
            m_adapters[state.name] = std::move(adapter);
            m_adapterTypes[state.name] = state.type;
            ALOG_INFO("channels", "Started " << state.type
                      << " adapter: " << state.name);
        } else {
            ALOG_WARNING("channels", "Failed to start " << state.type
                      << " adapter: " << state.name
                      << " — " << err);
        }
        return;
    }

    // --- Discord: hybrid (#30) ---
    // Inbound: legacy gateway poller (DiscordGatewayLoop, deep WebSocket
    // coupling — migrates later). Outbound: SendReply via DiscordAdapter,
    // registered here, so there is exactly one send path and the legacy
    // truncating copy in SendReply is gone. Both halves start below.
    if (state.type == "discord") {
        if (!m_channelCtx) {
            m_channelCtx = std::make_unique<ChannelContext>(
                ChannelContext{
                    m_httpClient, m_configStore, m_router,
                    m_dispatch, m_logCallback
                });
        }
        m_channelCtx->sendFailure =
            [this](const ChannelReplyTarget& t, const std::string& err) {
                if (m_sendFailureCb) m_sendFailureCb(t, err);
            };

        {
            std::string err;
            auto adapter = std::make_unique<DiscordAdapter>(*m_channelCtx);
            if (adapter->Start(state, &err)) {
                std::lock_guard<std::mutex> lock(m_adaptersMutex);
                m_adapters[state.name] = std::move(adapter);
                m_adapterTypes[state.name] = state.type;
                ALOG_INFO("channels", "Started discord adapter (SendReply): "
                          << state.name);
            } else {
                ALOG_WARNING("channels", "Failed to start discord adapter: "
                          << state.name << " — " << err
                          << " (replies will not deliver)");
            }
        }

        auto poller = std::make_unique<PollerState>();
        poller->channel_name = state.name;
        poller->channel_type = state.type;
        poller->config = state.config;
        poller->agent_id = GetString(state.config, "agent_id", "");
        poller->next_attempt = std::chrono::steady_clock::now();
        poller->active = true;

        std::string name = state.name;
        poller->thread = std::thread(&ChannelManager::DiscordGatewayLoop, this, poller.get());

        {
            std::lock_guard<std::mutex> lock(m_pollersMutex);
            m_pollers[name] = std::move(poller);
        }

        ALOG_INFO("channels", "Started Discord Gateway (legacy): " << state.name);
        return;
    }

    if (state.type == "whatsapp") {
        auto poller = std::make_unique<PollerState>();
        poller->channel_name = state.name;
        poller->channel_type = state.type;
        poller->config = state.config;
        poller->agent_id = GetString(state.config, "agent_id", "");
        poller->next_attempt = std::chrono::steady_clock::now();
        poller->active = true;

        std::string name = state.name;
        poller->thread = std::thread(&ChannelManager::WhatsAppGatewayLoop, this, poller.get());

        {
            std::lock_guard<std::mutex> lock(m_pollersMutex);
            m_pollers[name] = std::move(poller);
        }

        ALOG_INFO("channels", "Started WhatsApp Gateway (legacy): " << state.name);
        return;
    }

    // --- Bluesky (REST polling via AT Protocol) ---
    if (state.type == "bluesky") {
        auto poller = std::make_unique<PollerState>();
        poller->channel_name = state.name;
        poller->channel_type = state.type;
        poller->config = state.config;
        poller->agent_id = GetString(state.config, "agent_id", "");
        poller->next_attempt = std::chrono::steady_clock::now();
        poller->active = true;

        std::string name = state.name;
        poller->thread = std::thread(&ChannelManager::BlueskyPollLoop, this, poller.get());

        {
            std::lock_guard<std::mutex> lock(m_pollersMutex);
            m_pollers[name] = std::move(poller);
        }

        ALOG_INFO("channels", "Started Bluesky poller: " << state.name);
        return;
    }

    // --- #415: Lua-adapter types with an inbound lane (generic poll loop) ---
    // The adapter's `poll` action does the reading; this loop calls it on a
    // cadence and dispatches what it surfaces. Only when the kernel wired
    // the seam. Otherwise the type falls through to the #144 log below,
    // exactly as before.
    if (IsSocialPollType(state.type) && m_socialPoller) {
        std::lock_guard<std::mutex> lock(m_pollersMutex);
        auto existing = m_pollers.find(state.name);
        if (existing != m_pollers.end() && existing->second->active) {
            // The Bluesky and WhatsApp blocks start their thread before they
            // register the poller, so overwriting a live slot would destroy
            // a joinable std::thread. Here: say so, and leave it running.
            ALOG_WARNING("channels", "a poller for '" << state.name
                        << "' is already running. Not starting a second one");
            return;
        }

        if (existing != m_pollers.end() && existing->second->thread.joinable()) {
            // A loop that ended by itself (the adapter offered no poll)
            // leaves a finished thread behind: join it before the slot is
            // replaced, since dropping a joinable std::thread terminates
            // the process. It never takes this mutex, so the join is instant.
            existing->second->thread.join();
        }
        // Always a new state. What a manual cycle (PollSocialChannelNow)
        // remembered stays with that cycle's state under shared ownership
        // and is not carried over: across a start it is the adapter's own
        // cursor that keeps a post from coming back.
        auto poller = std::make_shared<PollerState>();
        m_pollers[state.name] = poller;
        poller->channel_name = state.name;
        poller->channel_type = state.type;
        poller->config = state.config;
        poller->agent_id = GetString(state.config, "agent_id", "");
        poller->consecutive_errors = 0;
        poller->next_attempt = std::chrono::steady_clock::now();
        poller->active = true;
        try {
            poller->thread = std::thread(&ChannelManager::SocialPollLoop, this, poller.get());
        } catch (...) {
            // Nothing may stay behind that claims to be running.
            poller->active = false;
            m_pollers.erase(state.name);
            throw;
        }

        ALOG_INFO("channels", "Started social poller: " << state.name << " (type '"
                  << state.type << "', every " << GetPollIntervalSeconds(state.config) << "s)");
        return;
    }

    // #144: unknown to every C++ connector path. Either a Lua-registered
    // social adapter owns this type (normal — plugin channels register via
    // animus.register_channel and never pass through the C++ paths above),
    // or the channel is configured with a type that has no implementation
    // anywhere. The latter is a config error that must not masquerade as
    // silence: in the Oct 11 Mastodon trial it surfaced only later as
    // adapter_registered:false and "unknown platform" dispatch errors, with
    // zero boot-time indication of why.
    if (m_socialPluginProbe && m_socialPluginProbe(state.type)) {
        ALOG_INFO("channels", "Channel '" << state.name << "' (type '"
                  << state.type << "') is handled by a registered Lua plugin");
    } else {
        ALOG_WARNING("channels", "Channel '" << state.name << "' has type '"
                  << state.type << "' with no implementation: no built-in "
                  << "C++ connector and no registered Lua plugin — the "
                  << "channel will not start. Check the channel's 'type' in "
                  << "your configuration, or install/load the Lua adapter "
                  << "script for this platform.");
    }
}

void ChannelManager::StopChannel(const std::string& name) {
    // Stop adapter-based connector. Discord (#30) also runs a gateway poller
    // under the same name — no early return, fall through to stop both halves.
    {
        std::lock_guard<std::mutex> lock(m_adaptersMutex);
        auto it = m_adapters.find(name);
        if (it != m_adapters.end()) {
            it->second->Stop();
            m_adapters.erase(it);
            m_adapterTypes.erase(name);
            ALOG_INFO("channels", "Stopped adapter: " << name);
        }
    }

    // Stop poller (legacy — Discord/WhatsApp)
    {
        std::lock_guard<std::mutex> lock(m_pollersMutex);
        auto it = m_pollers.find(name);
        if (it != m_pollers.end()) {
            it->second->active = false;
            if (it->second->thread.joinable()) {
                it->second->thread.join();
            }
            m_pollers.erase(it);
        }
    }
}

// ============================================================================
// Config store helpers
// ============================================================================

void ChannelManager::LoadChannelsFromConfigStore() {
    if (!m_configStore) return;

    auto keys = m_configStore->ListKeys("");
    std::set<std::string> channelNames;

    for (const auto& key : keys) {
        if (key.substr(0, 8) != "channel.") continue;
        std::string rest = key.substr(8);
        auto dotPos = rest.find('.');
        if (dotPos == std::string::npos) continue;
        channelNames.insert(rest.substr(0, dotPos));
    }

    for (const auto& name : channelNames) {
        std::string prefix = "channel." + name + ".";
        std::string type = m_configStore->Get("", prefix + "type");
        if (type.empty()) continue;

        std::string enabledStr = m_configStore->Get("", prefix + "enabled");
        bool enabled = (enabledStr == "true" || enabledStr == "1");

        std::string configStr = m_configStore->Get("", prefix + "config");
        Json::Value config = ParseJson(configStr);
        if (config.isNull()) config = Json::objectValue;

        // #181: legacy rows may still embed credential fields. Migrate
        // them into vaulted mirror rows first, then rewrite the stored row
        // structural-only — idempotent, self-heals pre-#181 rows on boot
        // (MigrateFromLegacy's writes land here too: it runs before this
        // load in Initialize()).
        bool hadSecrets = false;
        for (const auto& member : config.getMemberNames()) {
            if (IsSecretChannelField(member)) { hadSecrets = true; break; }
        }
        if (hadSecrets) {
            SyncChannelCredentialsToConfigStore(name, type, config);
            Json::StreamWriterBuilder wb;
            wb.settings_["indentation"] = "";
            m_configStore->Set("", prefix + "config",
                               Json::writeString(wb, StripSecretChannelFields(config)));
            ALOG_INFO("channels", "#181 scrub: stripped embedded credentials"
                      " from " << prefix << "config (mirrored to vaulted rows)");
        }

        // #181: merge credentials back from the channel-namespace mirror
        // rows — the in-memory config is the adapters' source; the
        // persisted row stays structural-only.
        for (const auto& key : ChannelCredentialKeys()) {
            if (!IsSecretChannelField(key)) continue;
            if (config.isMember(key)) continue;
            const std::string v =
                m_configStore->Get("", "channels." + type + ":" + name + "." + key);
            if (!v.empty()) config[key] = v;
        }

        ChannelState state;
        state.name = name;
        state.type = type;
        state.enabled = enabled;
        state.config = config;

        ALOG_DEBUG("channels", "Found channel: " << name << " type=" << type
                  << " enabled=" << enabledStr);
        m_channels[name] = state;
    }

    ALOG_INFO("channels", "Loaded " << m_channels.size() << " channels from config store");
}

std::string ChannelManager::GetConfigString(const std::string& name,
                                              const std::string& key,
                                              const std::string& defaultVal) const {
    // Read from in-memory config
    std::lock_guard<std::mutex> lock(m_channelsMutex);
    auto it = m_channels.find(name);
    if (it != m_channels.end()) {
        return GetString(it->second.config, key, defaultVal);
    }
    return defaultVal;
}

// ============================================================================
// Validation
// ============================================================================

void ChannelManager::SyncChannelCredentialsToConfigStore(
        const std::string& name,
        const std::string& type,
        const Json::Value& config) {
    if (!m_configStore) return;

    // Build the platform_id: "type:name" (e.g. "moltbook:moltbook", "bluesky:personal")
    std::string platformId = type + ":" + name;
    std::string prefix = "channels." + platformId + ".";

    // Use the agent_id from the channel config as the config store namespace.
    // Lua adapters read via config.get() which passes their agentId — the key
    // must be stored under the same agent_id to be found.
    std::string agentId = config.get("agent_id", "").asString();

    // #181: mirror under the channel namespace ("") ALWAYS — it is the
    // merge-back source on load — plus the configured agent's namespace
    // when set (Lua adapters read config.get() under their agent_id).
    // Credential-suffixed rows are vaulted by the config store's
    // interception either way; only secret_ref values replicate.
    std::vector<std::string> agentIds{""};
    if (!agentId.empty()) {
        agentIds.push_back(agentId);
    }

    const std::vector<std::string>& credentialKeys = ChannelCredentialKeys();

    for (const auto& key : credentialKeys) {
        if (config.isMember(key)) {
            std::string value;
            if (config[key].isString()) {
                value = config[key].asString();
            } else if (config[key].isInt()) {
                value = std::to_string(config[key].asInt());
            } else if (config[key].isBool()) {
                value = config[key].asBool() ? "true" : "false";
            }
            if (!value.empty()) {
                for (const auto& aid : agentIds) {
                    m_configStore->Set(aid, prefix + key, value);
                }
            }
        }
    }
}

bool ChannelManager::ValidateConfig(const std::string& type,
                                     const Json::Value& config,
                                     std::string* error) {
    if (type == "irc") {
        if (GetString(config, "host").empty()) {
            if (error) *error = "IRC host is required";
            return false;
        }
        if (GetString(config, "nick").empty()) {
            if (error) *error = "IRC nick is required";
            return false;
        }
    } else if (type == "telegram") {
        // Token may be empty on edit (kept secret) — only required on create
        // Validation is best-effort here
    } else if (type == "discord") {
        if (!config.isMember("bot_token") || !config["bot_token"].isString()
            || config["bot_token"].asString().empty()) {
            if (error) *error = "Discord channel requires a bot_token";
            return false;
        }
    } else if (type == "vk") {
        // Same — credentials validated at runtime
    } else if (type == "whatsapp") {
        // WhatsApp uses Linked Devices protocol — no token needed
        // auth_dir defaults to /tmp/wa-auth if not specified
    } else if (type == "email") {
        if (GetString(config, "api_key").empty()) {
            if (error) *error = "AgentMail API key is required";
            return false;
        }
        if (GetString(config, "inbox_id").empty()) {
            if (error) *error = "AgentMail inbox ID is required";
            return false;
        }
    } else if (type == "nextcloud") {
        if (GetString(config, "server_url").empty()) {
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
        // A2 allowlist: unknown keys fail loudly - a typo'd key that rides
        // the config row doing nothing is the bug class this prevents.
        // Adapter-read set + framework keys (agent_id injected at creation,
        // poll_interval read by the base poller).
        static const std::set<std::string> kNextcloudKeys = {
            "server_url", "username", "app_password", "watch_tokens",
            "respond_in_dm", "respond_in_group_on_mention",
            "group_mention_trigger", "agent_id", "poll_interval", "stt_url",
            "delivery_mode",  // #328 framework-read key
            // #337-notify: opt-in call lifecycle notices — call_started /
            // call_ended / call_ended_everyone in watched rooms are
            // forwarded to the agent (default false).
            "notify_calls",
            // Ticket 114 queueing knobs: framework-read per-arrival
            // (AgentKernel/MessageQueue); the admin UI writes them on
            // every channel save, so the allowlist must accept them.
            "min_response_interval", "aggregation_window_ms",
            "allow_interjection"};
        for (const auto& key : config.getMemberNames()) {
            if (!kNextcloudKeys.count(key)) {
                if (error) *error = "Unknown nextcloud channel config key: " + key;
                return false;
            }
        }
    } else if (type == "calls") {
#ifdef ANIMUS_WITH_CALLS
        // Adapter-owned key set (A2 allowlist discipline: unknown keys
        // fail loudly) — the shape check lives with the adapter.
        return CallAdapter::ValidateConfigShape(config, error);
#else
        if (error) *error = "calls support not compiled into this build";
        return false;
#endif
    }
    return true;
}

// ============================================================================
// Migration from legacy systems
// ============================================================================

int ChannelManager::MigrateFromLegacy() {
    int migrated = 0;
    if (!m_configStore) return 0;

    // --- Migrate social.* keys ---
    auto keys = m_configStore->ListKeys("");
    std::map<std::string, std::map<std::string, std::string>> socialInstances;

    for (const auto& key : keys) {
        if (key.substr(0, 7) != "social.") continue;
        std::string rest = key.substr(7);
        auto dotPos = rest.find('.');
        if (dotPos == std::string::npos) continue;

        std::string platformId = rest.substr(0, dotPos);
        std::string field = rest.substr(dotPos + 1);
        std::string value = m_configStore->Get("", key);
        if (!value.empty()) {
            socialInstances[platformId][field] = value;
        }
    }

    for (const auto& [platformId, fields] : socialInstances) {
        // Skip if already migrated
        if (m_configStore->Get("", "channel." + platformId + ".type") != "") continue;

        auto typeIt = fields.find("type");
        if (typeIt == fields.end()) continue;

        std::string type = typeIt->second;

        // Build config blob from flat fields
        Json::Value config(Json::objectValue);
        for (const auto& [field, value] : fields) {
            if (field == "type" || field == "polling.enabled" ||
                field == "polling.method" || field == "polling.wait" ||
                field == "polling.interval" || field == "polling.events" ||
                field == "polling.session_ttl" || field == "polling.ts" ||
                field == "polling.key" || field == "polling.server" ||
                field == "polling.last_update_id") {
                continue; // Skip meta fields
            }
            config[field] = value;
        }

        // Write as channel
        m_configStore->Set("", "channel." + platformId + ".type", type);
        m_configStore->Set("", "channel." + platformId + ".enabled", "true");
        Json::StreamWriterBuilder wb;
        wb.settings_["indentation"] = "";
        m_configStore->Set("", "channel." + platformId + ".config",
                           Json::writeString(wb, config));

        // Delete old keys
        m_configStore->DeleteByPrefix("", "social." + platformId + ".");

        ALOG_DEBUG("channels", "Migrated social instance: " << platformId);
        migrated++;
    }

    // --- Migrate interfaces.json ---
    // TODO: Read interfaces.json file, write to config store, rename file

    if (migrated > 0) {
        ALOG_DEBUG("channels", "Migrated " << migrated << " legacy social instances");
    }
    return migrated;
}

// ============================================================================
// Session dispatch — unified path for all connectors
// ============================================================================

void ChannelManager::LogToSession(PollerState* state,
                                  const std::string& routingKey,
                                  const std::string& message,
                                  const std::string& sessionType) {
    bool isPeer = (routingKey.size() > 5 && routingKey.substr(0, 5) == "peer:");
    bool isPost = (routingKey.size() > 5 && routingKey.substr(0, 5) == "post:");

    std::string routingValue = routingKey.substr(5);

    // Look up existing session
    auto entry = m_router.Lookup(state->channel_name, routingKey);

    std::string sessionKey;
    if (entry) {
        sessionKey = entry->session_key;
    } else {
        sessionKey = sessionType + ":" + state->channel_name + ":" + routingValue;
        m_router.Register(state->channel_name, routingKey, sessionKey, state->agent_id);
    }

    // Log the message without triggering a chain
    m_logCallback(state->agent_id, sessionKey, message, sessionType);
}

// ============================================================================
// Bluesky Poll Loop
// ============================================================================

bool ChannelManager::BlueskyReAuth(PollerState* state) {
    std::string handle = GetString(state->config, "handle");
    std::string appPassword = GetString(state->config, "app_password");
    std::string pds = GetString(state->config, "pds");
    if (pds.empty()) pds = "https://bsky.social";

    if (handle.empty() || appPassword.empty()) {
        ALOG_ERROR("bluesky", "missing handle or app_password for " << state->channel_name);
        return false;
    }

    Json::Value body;
    body["identifier"] = handle;
    body["password"] = appPassword;

    HttpClient::Request req;
    req.method = "POST";
    req.url = pds + "/xrpc/com.atproto.server.createSession";
    req.headers["Content-Type"] = "application/json";
    req.body = channel_detail::JsonCompact(body);

    auto resp = m_httpClient.Execute(req);
    if (resp.status_code != 200) {
        ALOG_ERROR("bluesky", "createSession failed (" << resp.status_code
                  << "): " << resp.body.substr(0, 200));
        return false;
    }

    auto data = ParseJson(resp.body);
    state->bsky_access_jwt = GetString(data, "accessJwt");
    state->bsky_refresh_jwt = GetString(data, "refreshJwt");
    state->bsky_did = GetString(data, "did");

    state->bsky_next_refresh = std::chrono::steady_clock::now() + std::chrono::minutes(90);
    ALOG_INFO("bluesky", "authenticated as " << state->bsky_did
              << " (" << GetString(data, "handle") << ")");
    return true;
}

std::string ChannelManager::BlueskyResolveParentCid(PollerState* state, const std::string& uri) {
    // Parse AT-URI: at://<repo>/<collection>/<rkey>
    size_t pos = uri.find("//");
    if (pos == std::string::npos) return "";
    size_t slashPos = uri.find('/', pos + 2);
    if (slashPos == std::string::npos) return "";
    std::string repo = uri.substr(pos + 2, slashPos - pos - 2);

    size_t nextSlash = uri.find('/', slashPos + 1);
    if (nextSlash == std::string::npos) return "";
    std::string collection = uri.substr(slashPos + 1, nextSlash - slashPos - 1);
    std::string rkey = uri.substr(nextSlash + 1);

    std::string pds = GetString(state->config, "pds");
    if (pds.empty()) pds = "https://bsky.social";

    std::string url = pds + "/xrpc/com.atproto.repo.getRecord?repo="
        + UrlEncode(repo) + "&collection=" + UrlEncode(collection)
        + "&rkey=" + UrlEncode(rkey);

    HttpClient::Request req;
    req.method = "GET";
    req.url = url;
    req.headers["Authorization"] = "Bearer " + state->bsky_access_jwt;

    auto resp = m_httpClient.Execute(req);
    if (resp.status_code != 200) return "";

    auto data = ParseJson(resp.body);
    return GetString(data, "cid");
}

void ChannelManager::BlueskyPollLoop(PollerState* state) {
    ALOG_INFO("bluesky", "poll loop starting for " << state->channel_name);

    // Restore persisted notification watermark (survives daemon restarts).
    // Without this, every restart reprocesses the first notifications page —
    // the agent re-replies to old mentions/quotes (observed: 12 identical
    // replies across one day of container restarts).
    if (state->bsky_last_seen.empty() && m_configStore) {
        state->bsky_last_seen = m_configStore->Get("",
            "social." + state->channel_name + ".last_seen");
        if (!state->bsky_last_seen.empty()) {
            ALOG_INFO("bluesky", "restored notification watermark "
                      << state->bsky_last_seen << " for " << state->channel_name);
        }
    }

    // Initial auth
    if (!BlueskyReAuth(state)) {
        ALOG_ERROR("bluesky", "initial auth failed for " << state->channel_name);
        state->active = false;
        return;
    }

    while (state->active && !m_stopRequested) {
        auto now = std::chrono::steady_clock::now();

        // Sleep until next poll
        if (now < state->next_attempt) {
            auto sleepMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                state->next_attempt - now).count();
            std::this_thread::sleep_for(std::chrono::milliseconds(
                std::min(sleepMs, (int64_t)30000)));
            continue;
        }

        // Refresh auth if needed
        if (now >= state->bsky_next_refresh || state->bsky_access_jwt.empty()) {
            // Try refresh token first
            bool refreshed = false;
            if (!state->bsky_refresh_jwt.empty()) {
                std::string pds = GetString(state->config, "pds");
                if (pds.empty()) pds = "https://bsky.social";

                HttpClient::Request refreshReq;
                refreshReq.method = "POST";
                refreshReq.url = pds + "/xrpc/com.atproto.server.refreshSession";
                refreshReq.headers["Authorization"] = "Bearer " + state->bsky_refresh_jwt;
                refreshReq.headers["Content-Type"] = "application/json";
                refreshReq.body = "";

                auto refreshResp = m_httpClient.Execute(refreshReq);
                if (refreshResp.status_code == 200) {
                    auto refreshData = ParseJson(refreshResp.body);
                    state->bsky_access_jwt = GetString(refreshData, "accessJwt");
                    state->bsky_refresh_jwt = GetString(refreshData, "refreshJwt");
                    if (!GetString(refreshData, "did").empty())
                        state->bsky_did = GetString(refreshData, "did");
                    state->bsky_next_refresh = now + std::chrono::minutes(90);
                    ALOG_INFO("bluesky", "token refreshed for " << state->channel_name);
                    refreshed = true;
                }
            }
            if (!refreshed) {
                ALOG_WARNING("bluesky", "refresh failed, full re-auth for " << state->channel_name);
                if (!BlueskyReAuth(state)) {
                    state->consecutive_errors++;
                    int backoff = std::min(300, 30 * state->consecutive_errors);
                    state->next_attempt = now + std::chrono::seconds(backoff);
                    continue;
                }
            }
        }

        std::string pds = GetString(state->config, "pds");
        if (pds.empty()) pds = "https://bsky.social";

        // --- Notification (posts) polling ---
        bool enablePosts = GetBoolDefaultTrue(state->config, "enable_posts");
        if (enablePosts) {
            HttpClient::Request req;
            req.method = "GET";
            req.url = pds + "/xrpc/app.bsky.notification.listNotifications?limit=50";
            req.headers["Authorization"] = "Bearer " + state->bsky_access_jwt;

            auto resp = m_httpClient.Execute(req);

            if (resp.status_code == 401 || resp.status_code == 400) {
                ALOG_WARNING("bluesky", "got " << resp.status_code << " — forcing re-auth");
                state->bsky_next_refresh = std::chrono::steady_clock::time_point::min();
                state->next_attempt = now + std::chrono::seconds(5);
                continue;
            }

            if (resp.status_code != 200) {
                ALOG_WARNING("bluesky", "listNotifications failed (" << resp.status_code << ")");
                state->consecutive_errors++;
                int backoff = std::min(300, 30 * state->consecutive_errors);
                state->next_attempt = now + std::chrono::seconds(backoff);
                continue;
            }

            state->consecutive_errors = 0;
            auto data = ParseJson(resp.body);

            if (data.isNull() || !data.isMember("notifications")) {
                state->next_attempt = now + std::chrono::seconds(60);
                continue;
            }

            const auto& notifs = data["notifications"];
            std::string latestSeen = state->bsky_last_seen;
            int processed = 0;
            int totalNotifs = notifs.size();

            ALOG_INFO("bluesky", "listNotifications returned " << totalNotifs
                      << " notifications, watermark=" << state->bsky_last_seen);

            for (const auto& n : notifs) {
                std::string reason = GetString(n, "reason");
                std::string indexedAt = GetString(n, "indexedAt");

                if (!state->bsky_last_seen.empty() && indexedAt <= state->bsky_last_seen)
                    continue;

                ALOG_DEBUG("bluesky", "notification reason=" << reason << " indexedAt=" << indexedAt);

                if (reason != "mention" && reason != "reply" && reason != "quote")
                    continue;

                std::string authorHandle, authorDisplayName, authorDid;
                if (n.isMember("author")) {
                    authorHandle = GetString(n["author"], "handle");
                    authorDisplayName = GetString(n["author"], "displayName");
                    authorDid = GetString(n["author"], "did");
                    if (authorDisplayName.empty()) authorDisplayName = authorHandle;
                }

                std::string postText;
                std::string postUri;
                if (n.isMember("record"))
                    postText = GetString(n["record"], "text");
                postUri = GetString(n, "uri");

                if (postText.empty()) continue;

                // --- Session-metadata dedup (survives watermark loss) ---
                // The post URI is stored as metadata on its session after the
                // first dispatch; re-fires (restart with lost watermark, cursor
                // reset, notification re-index) are skipped. Mirrors the DM
                // rev-ID dedup in BlueskyChatPollLoop.
                if (m_sessionQuery && !postUri.empty()) {
                    // Session keys are thread-scoped as of Aug 31: probe the
                    // wall-typed, root-keyed session this post will route to.
                    std::string probeRoot = postUri;
                    if (n.isMember("record") && n["record"].isMember("reply")
                        && n["record"]["reply"].isMember("root")) {
                        std::string r0 = GetString(n["record"]["reply"]["root"], "uri");
                        if (!r0.empty()) probeRoot = r0;
                    }
                    std::string postSessionKey = "wall:" + state->channel_name
                        + ":" + probeRoot;
                    auto stored = m_sessionQuery(postSessionKey, "bluesky_post_uris");
                    bool alreadyProcessed = false;
                    for (const auto& u : stored) {
                        if (u == postUri) { alreadyProcessed = true; break; }
                    }
                    if (alreadyProcessed) {
                        ALOG_INFO("bluesky", "skipping already-processed "
                                  << reason << " " << postUri);
                        if (latestSeen.empty() || indexedAt > latestSeen)
                            latestSeen = indexedAt;
                        continue;
                    }
                }

                // --- Auto-reply filtering ---
                bool autoReply = GetBoolDefaultTrue(state->config, "auto_reply");
                bool replyToAll = GetBoolDefaultTrue(state->config, "reply_to_all");

                if (!autoReply) {
                    ALOG_DEBUG("bluesky", "auto_reply disabled, skipping " << reason
                              << " from @" << authorHandle << " for " << state->channel_name);
                    if (latestSeen.empty() || indexedAt > latestSeen)
                        latestSeen = indexedAt;
                    continue;
                }

                if (!replyToAll) {
                    bool inAllowlist = false;
                    if (state->config.isMember("reply_to_users") && state->config["reply_to_users"].isArray()) {
                        for (const auto& u : state->config["reply_to_users"]) {
                            if (u.asString() == authorHandle) {
                                inAllowlist = true;
                                break;
                            }
                        }
                    }
                    if (!inAllowlist) {
                        ALOG_DEBUG("bluesky", "@" << authorHandle << " not in reply_to_users allowlist, skipping");
                        if (latestSeen.empty() || indexedAt > latestSeen)
                            latestSeen = indexedAt;
                        continue;
                    }
                }

                // Thread refs: for replies, record.reply.root.uri is the thread
                // root (may differ from the parent when replying mid-thread).
                // For mentions/quotes the post itself is the root.
                std::string rootUri = postUri;
                if (n.isMember("record") && n["record"].isMember("reply")
                    && n["record"]["reply"].isMember("root")) {
                    std::string r = GetString(n["record"]["reply"]["root"], "uri");
                    if (!r.empty()) rootUri = r;
                }

                // Parent / root context for replies — mini-hydration so the
                // session opens with the conversation it is answering (#47-
                // flavored: platform as source of truth). Non-fatal on failure.
                std::string parentUri, parentAuthor, parentText, rootAuthor, rootText;
                if (reason == "reply" && n.isMember("record")
                    && n["record"].isMember("reply")) {
                    parentUri = GetString(n["record"]["reply"]["parent"], "uri");
                    std::string pds = GetString(state->config, "pds");
                    if (pds.empty()) pds = "https://bsky.social";
                    auto fetchPost = [&](const std::string& uri,
                                         std::string& author, std::string& text) {
                        if (uri.empty() || state->bsky_access_jwt.empty()) return;
                        HttpClient::Request pr;
                        pr.method = "GET";
                        pr.url = pds + "/xrpc/app.bsky.feed.getPostThread?uri="
                                 + UrlEncode(uri) + "&depth=0";
                        pr.headers["Authorization"] = "Bearer " + state->bsky_access_jwt;
                        auto pres = m_httpClient.Execute(pr);
                        if (pres.status_code != 200) return;
                        auto pd = ParseJson(pres.body);
                        if (!pd.isMember("thread") || !pd["thread"].isMember("post")) return;
                        const auto& ppost = pd["thread"]["post"];
                        if (ppost.isMember("record")) text = GetString(ppost["record"], "text");
                        if (ppost.isMember("author")) author = GetString(ppost["author"], "handle");
                    };
                    fetchPost(parentUri, parentAuthor, parentText);
                    if (rootUri != parentUri)
                        fetchPost(rootUri, rootAuthor, rootText);
                }

                // Body: attribution header only — ids and delivery semantics
                // live in the context card (#15), never inline in the body.
                std::string message;
                if (reason == "reply") {
                    message = "Bluesky post from " + authorDisplayName + " (@" + authorHandle
                            + ") in thread:\n" + postText;
                    if (!parentText.empty())
                        message += "\n\n--- In reply to ---\n@" + parentAuthor
                                 + ": " + parentText;
                    if (!rootText.empty())
                        message += "\n\n--- Thread root ---\n@" + rootAuthor
                                 + ": " + rootText;
                } else {
                    // mention / quote: top-level post addressing us
                    message = "Bluesky post from " + authorDisplayName + " (@" + authorHandle
                            + "):\n" + postText;
                }

                ALOG_INFO("bluesky", "dispatching " << reason << " from @"
                          << authorHandle << " for " << state->channel_name);

                // Dispatch metadata → context card fields (#15/#42):
                // origin map (user = handle, user_id = DID), typed reply-target
                // fields (post_id = the post to answer, thread_root_id = root),
                // explicit reply_instructions. Delivery is tool-only (wall).
                Json::Value meta;
                meta["message_type"] = "wall";
                Json::Value origin;
                origin["user"] = "@" + authorHandle;
                if (authorDisplayName != authorHandle)
                    origin["user_display"] = authorDisplayName;
                if (!authorDid.empty())
                    origin["user_id"] = authorDid; // did:plc — stable id (#42)
                if (reason == "reply")
                    origin["channel"] = "thread";
                meta["origin"] = origin;
                meta["post_id"] = postUri;
                meta["thread_root_id"] = rootUri;
                if (!parentUri.empty())
                    meta["reply_parent_id"] = parentUri;
                meta["source_message_id"] = postUri;
                meta["reply_instructions"] =
                    "Reply using the channels tool with action=reply; post_id and "
                    "root_id are provided by the reply target and filled "
                    "automatically. Text replies are NOT posted. Not every "
                    "mention needs a reply.";
                Json::Value uris(Json::arrayValue);
                uris.append(postUri);
                meta["bluesky_post_uris"] = uris; // session-level dedup
                // #158: attachments — embedded post media (images/video) as
                // PDS getBlob URLs. Raw descriptors only; the dispatch path
                // vaults them (scope: configured PDS host) and stores refs on
                // the arrival. Alt text rides when the author provided it.
                {
                    Json::Value atts(Json::arrayValue);
                    auto blobAtt = [&atts, &pds, &authorDid](
                                       const Json::Value& blob,
                                       const std::string& alt) {
                        if (!blob.isObject() || !blob.isMember("ref")) return;
                        const std::string cid =
                            blob["ref"].get("$link", "").asString();
                        const std::string mime =
                            blob.get("mimeType", "").asString();
                        if (cid.empty() || mime.empty()) return;
                        Json::Value e;
                        e["url"] = pds +
                                   "/xrpc/com.atproto.sync.getBlob?did=" +
                                   authorDid + "&cid=" + cid;
                        e["dedupe_key"] = "bsky:" + cid;
                        e["mime"] = mime;
                        e["kind"] = MediaVault::KindFromMime(mime);
                        if (!alt.empty()) e["alt_text"] = alt;
                        atts.append(e);
                    };
                    if (n.isMember("record") && n["record"].isObject() &&
                        n["record"].isMember("embed") &&
                        n["record"]["embed"].isObject()) {
                        const auto& embed = n["record"]["embed"];
                        const std::string etype =
                            embed.get("$type", "").asString();
                        if (etype == "app.bsky.embed.images" &&
                            embed.isMember("images") &&
                            embed["images"].isArray()) {
                            for (const auto& im : embed["images"]) {
                                blobAtt(im.get("image", Json::Value()),
                                        im.get("alt", "").asString());
                            }
                        } else if (etype == "app.bsky.embed.video" &&
                                   embed.isMember("video")) {
                            blobAtt(embed["video"], "");
                        }
                    }
                    if (!atts.empty()) meta["attachments"] = atts;
                }
                Json::StreamWriterBuilder wb;
                wb["indentation"] = "";
                std::string metadata = Json::writeString(wb, meta);

                // Sessions are thread-scoped: routing key stays per-post (so the
                // reply target is the specific post) while the session key is
                // the thread root — one session per conversation, not per post.
                DispatchToSession(state, "post:" + postUri, message, "wall", metadata,
                                  "wall:" + state->channel_name + ":" + rootUri);

                processed++;
                if (latestSeen.empty() || indexedAt > latestSeen)
                    latestSeen = indexedAt;
            }

            if (latestSeen != state->bsky_last_seen) {
                state->bsky_last_seen = latestSeen;
                // Persist so restarts don't reprocess old notifications
                if (m_configStore) {
                    m_configStore->Set("",
                        "social." + state->channel_name + ".last_seen",
                        latestSeen);
                }
            }

            // Mark as seen
            {
                Json::Value seenBody;
                seenBody["seenAt"] = iso_now_bsky_cm();

                HttpClient::Request seenReq;
                seenReq.method = "POST";
                seenReq.url = pds + "/xrpc/app.bsky.notification.updateSeen";
                seenReq.headers["Authorization"] = "Bearer " + state->bsky_access_jwt;
                seenReq.headers["Content-Type"] = "application/json";
                seenReq.body = channel_detail::JsonCompact(seenBody);
                m_httpClient.Execute(seenReq);
            }
        } else {
            ALOG_DEBUG("bluesky", "enable_posts disabled, skipping notification poll for " << state->channel_name);
        }

        // --- Chat (DM) polling ---
        bool enableDm = GetBoolDefaultTrue(state->config, "enable_dm");
        if (enableDm && now >= state->bsky_chat_next_poll) {
            BlueskyChatPollLoop(state);
            state->bsky_chat_next_poll = now + std::chrono::seconds(60);
        }

        state->next_attempt = now + std::chrono::seconds(60);
    }

    ALOG_INFO("bluesky", "poll loop ended for " << state->channel_name);
}

void ChannelManager::BlueskyChatPollLoop(PollerState* state) {
    // Chat endpoints: hit the chat service directly (api.bsky.chat)
    // PDS proxying via atproto-proxy header returns 501 MethodNotImplemented
    // on bsky.social PDS. The chat service accepts the same JWT directly.
    const std::string chatHost = "https://api.bsky.chat";

    // Hydrate persisted chat watermarks once (PR #34 review follow-up).
    // The in-memory map is same-run dedup only; without this, every restart
    // refetched and re-filtered the whole visible window. Durable dedup of
    // record remains session metadata (bluesky_revs) + store dedup URIs —
    // this layer avoids the redundant work, it is not a correctness boundary.
    if (state->bsky_chat_watermarks.empty() && m_configStore) {
        std::string storedWm = m_configStore->Get("",
            "social." + state->channel_name + ".chat_watermarks");
        if (!storedWm.empty()) {
            Json::Value stored = ParseJson(storedWm);
            if (stored.isObject()) {
                for (auto memberIt = stored.begin(); memberIt != stored.end(); ++memberIt)
                    state->bsky_chat_watermarks[memberIt.name()] = memberIt->asString();
                ALOG_DEBUG("bluesky", "restored " << state->bsky_chat_watermarks.size()
                          << " chat watermarks for " << state->channel_name);
            }
        }
    }

    // Fetch conversation list
    HttpClient::Request listReq;
    listReq.method = "GET";
    listReq.url = chatHost + "/xrpc/chat.bsky.convo.listConvos?limit=50";
    listReq.headers["Authorization"] = "Bearer " + state->bsky_access_jwt;

    auto listResp = m_httpClient.Execute(listReq);
    ALOG_INFO("bluesky", "chat listConvos status=" << listResp.status_code
              << " body_len=" << listResp.body.size());
    if (listResp.status_code != 200) {
        ALOG_WARNING("bluesky", "chat listConvos failed (" << listResp.status_code
                     << "): " << listResp.body.substr(0, 200));
        return;
    }

    auto listData = ParseJson(listResp.body);
    if (listData.isNull() || !listData.isMember("convos")) {
        ALOG_DEBUG("bluesky", "chat listConvos: no convos field in response");
        return;
    }

    int totalConvos = listData["convos"].size();
    ALOG_INFO("bluesky", "chat listConvos returned " << totalConvos << " conversations");

    for (const auto& convo : listData["convos"]) {
        std::string convoId = GetString(convo, "id");
        int unreadCount = 0;
        if (convo.isMember("unreadCount")) unreadCount = convo["unreadCount"].asInt();
        ALOG_DEBUG("bluesky", "convo " << convoId << " unread=" << unreadCount);
        if (unreadCount == 0) continue;

        // Build DID→handle/display maps from convo members. Membership also
        // drives the 1-1 vs group distinction (Aug 31): Bluesky chats can be
        // group conversations, so chats get channel-style attribution and
        // tool-based replies rather than DM-minimal + auto-delivery.
        std::map<std::string, std::string> didToHandle;
        std::map<std::string, std::string> didToDisplay;
        if (convo.isMember("members") && convo["members"].isArray()) {
            for (const auto& m : convo["members"]) {
                std::string memberDid = GetString(m, "did");
                std::string handle = GetString(m, "handle");
                if (!memberDid.empty() && !handle.empty())
                    didToHandle[memberDid] = handle;
                std::string display = GetString(m, "displayName");
                if (!memberDid.empty() && !display.empty())
                    didToDisplay[memberDid] = display;
            }
        }
        const bool isGroupConvo = (didToHandle.size() > 2);
        std::string groupOthersLabel;
        if (isGroupConvo) {
            for (const auto& [memberDid, handle] : didToHandle) {
                if (memberDid == state->bsky_did) continue; // us
                groupOthersLabel += (groupOthersLabel.empty() ? "@" : ", @") + handle;
            }
        }

        // Fetch messages for this convo
        HttpClient::Request msgReq;
        msgReq.method = "GET";
        msgReq.url = chatHost + "/xrpc/chat.bsky.convo.getMessages?convoId=" + convoId + "&limit=50";
        msgReq.headers["Authorization"] = "Bearer " + state->bsky_access_jwt;

        auto msgResp = m_httpClient.Execute(msgReq);
        if (msgResp.status_code != 200) {
            ALOG_WARNING("bluesky", "chat getMessages failed for " << convoId
                        << " (" << msgResp.status_code << ")");
            continue;
        }

        auto msgData = ParseJson(msgResp.body);
        if (msgData.isNull() || !msgData.isMember("messages")) continue;

        // Process messages: dispatch each new one individually
        std::string maxRev;
        int dispatchCount = 0;

        // Query session metadata for already-processed Bluesky rev IDs
        std::string sessionKey = "chat:" + state->channel_name + ":" + convoId;
        std::set<std::string> seenRevs;
        if (m_sessionQuery) {
            // Query both singular (bluesky_rev) and plural (bluesky_revs) metadata keys
            auto stored = m_sessionQuery(sessionKey, "bluesky_revs");
            for (const auto& r : stored) {
                seenRevs.insert(r);
            }
        }
        // In-memory watermark for same-run dedup
        std::string watermark;
        {
            auto wf = state->bsky_chat_watermarks.find(convoId);
            if (wf != state->bsky_chat_watermarks.end()) watermark = wf->second;
        }

        ALOG_DEBUG("bluesky", "convo " << convoId << " messages="
                  << msgData["messages"].size() << " watermark=\"" << watermark << "\""
                  << " stored_revs=" << seenRevs.size());

        // Auto-reply filter config
        bool autoReply = GetBoolDefaultTrue(state->config, "auto_reply");
        bool replyToAll = GetBoolDefaultTrue(state->config, "reply_to_all");

        // Process messages oldest-first (API returns newest-first, so reverse)
        const auto& messages = msgData["messages"];
        std::vector<std::string> newMessages;
        std::vector<std::string> newRevs;
        std::vector<std::string> newSenders;   // sender DIDs
        std::vector<std::string> newHandles;   // sender handles
        std::vector<std::string> newDisplays;  // sender display names
        std::vector<Json::Value> newEmbeds;     // #158: record embeds per message

        for (int i = static_cast<int>(messages.size()) - 1; i >= 0; --i) {
            const auto& msg = messages[i];
            std::string rev = GetString(msg, "rev");
            std::string senderDid;

            if (msg.isMember("sender")) senderDid = GetString(msg["sender"], "did");

            // Track max rev across ALL messages (including own)
            if (maxRev.empty() || (!rev.empty() && rev > maxRev)) maxRev = rev;

            // Skip our own messages
            if (senderDid == state->bsky_did) continue;

            // Dedup: in-memory watermark
            if (!watermark.empty() && !rev.empty() && rev <= watermark) {
                continue;
            }

            // Dedup: already stored in session metadata
            if (!rev.empty() && seenRevs.count(rev)) {
                continue;
            }

            std::string text;
            if (msg.isMember("text")) text = GetString(msg, "text");
            // #158: embeds ride both shapes (flattened on the view, nested
            // in record); a media-only message still arrives with placeholder
            // text — its content is the attachment.
            Json::Value embeds;
            if (msg.isMember("embeds") && msg["embeds"].isArray())
                embeds = msg["embeds"];
            else if (msg.isMember("record") && msg["record"].isObject() &&
                     msg["record"].isMember("embeds") &&
                     msg["record"]["embeds"].isArray())
                embeds = msg["record"]["embeds"];
            const bool hasEmbeds = !embeds.empty();
            if (text.empty() && !hasEmbeds) continue;
            if (text.empty()) text = "(media attachment)";

            // Resolve sender identity: members map first (getMessages
            // senders carry only a DID), sender fields as fallback.
            std::string senderHandle, senderDisplay;
            auto it = didToHandle.find(senderDid);
            if (it != didToHandle.end()) {
                senderHandle = it->second;
                auto dt = didToDisplay.find(senderDid);
                if (dt != didToDisplay.end()) senderDisplay = dt->second;
            } else if (msg.isMember("sender")) {
                senderHandle = GetString(msg["sender"], "handle");
                senderDisplay = GetString(msg["sender"], "displayName");
            }
            if (senderDisplay.empty()) senderDisplay = senderHandle;
            std::string senderName = senderHandle.empty()
                ? senderDid
                : ("@" + senderHandle); // allowlist matching, unchanged shape

            // Apply auto-reply filter
            bool shouldDispatch = false;
            if (autoReply) {
                if (replyToAll) {
                    shouldDispatch = true;
                } else if (state->config.isMember("reply_to_users") && state->config["reply_to_users"].isArray()) {
                    for (const auto& u : state->config["reply_to_users"]) {
                        if (senderName.find(u.asString()) != std::string::npos) {
                            shouldDispatch = true;
                            break;
                        }
                    }
                }
            }

            if (shouldDispatch) {
                newMessages.push_back(text);
                newRevs.push_back(rev);
                newSenders.push_back(senderDid);
                newHandles.push_back(senderHandle);
                newDisplays.push_back(senderDisplay);
                newEmbeds.push_back(embeds);
            }
        }

        // Per-message dispatch (Aug 31): every message gets its own arrival
        // row + card, so history attribution is per-sender and the latest
        // arrival's origin always matches the message being answered.
        // Delivery is tool-only everywhere on Bluesky (delivery:"tool"):
        // chats can be groups, so "not addressed to me" must be a real
        // outcome — silence is first-class.
        for (std::size_t i = 0; i < newMessages.size(); ++i) {
            const std::string& text = newMessages[i];
            const std::string& rev = newRevs[i];
            const std::string& senderDid = newSenders[i];
            const std::string& handle = newHandles[i];
            const std::string& display = newDisplays.empty()
                ? std::string() : newDisplays[i];

            // Body: attribution header only (1-1 vs group form), content, no
            // delivery hints — those live in the card.
            std::string header = "Bluesky chat message from " + display;
            if (!handle.empty()) header += " (@" + handle + ")";
            if (isGroupConvo && !groupOthersLabel.empty())
                header += " in group chat with " + groupOthersLabel;
            header += ":";
            std::string message = header + "\n" + text;

            Json::Value meta;
            meta["message_type"] = "chat";
            meta["delivery"] = "tool";
            Json::Value origin;
            if (!handle.empty()) origin["user"] = "@" + handle;
            if (!display.empty() && display != handle && !handle.empty())
                origin["user_display"] = display;
            if (!senderDid.empty())
                origin["user_id"] = senderDid; // did:plc — stable id (#42)
            if (isGroupConvo && !groupOthersLabel.empty())
                origin["channel"] = "group chat with " + groupOthersLabel;
            meta["origin"] = origin;
            // #46: participants — presence for group convos, from the members
            // map already built for this poll cycle (zero extra calls — the
            // issue's near-free case). Excludes us; DID canonical, handle/
            // display display-only (#42 rule). 1-1 convos omit the line —
            // the author card already identifies the peer.
            if (isGroupConvo) {
                Json::Value members(Json::arrayValue);
                for (const auto& [memberDid, handle] : didToHandle) {
                    if (memberDid == state->bsky_did) continue;  // us
                    Json::Value m;
                    m["id"] = memberDid;
                    m["handle"] = handle;
                    auto dit = didToDisplay.find(memberDid);
                    if (dit != didToDisplay.end())
                        m["display"] = dit->second;
                    members.append(m);
                }
                meta["participants"] = members;
            }
            if (!rev.empty()) {
                meta["source_message_id"] = rev;
                Json::Value revs(Json::arrayValue);
                revs.append(rev);
                meta["bluesky_revs"] = revs; // session-level dedup
            }
            meta["reply_instructions"] =
                "Reply using the channels tool with action=chat_send; convo_id is "
                "provided by the reply target and filled automatically. Text "
                "replies are NOT delivered. If the message is not addressed to "
                "you, staying silent is correct.";
            // #158: attachments — embedded chat media as getBlob URLs
            // (chatHost serves the blobs; did = the sender).
            if (i < newEmbeds.size() && !newEmbeds[i].empty()) {
                Json::Value atts(Json::arrayValue);
                const std::string& blobDid = newSenders[i];
                auto blobAtt = [&atts, &chatHost, &blobDid](
                                   const Json::Value& blob,
                                   const std::string& alt) {
                    if (!blob.isObject() || !blob.isMember("ref")) return;
                    const std::string cid =
                        blob["ref"].get("$link", "").asString();
                    const std::string mime =
                        blob.get("mimeType", "").asString();
                    if (cid.empty() || mime.empty()) return;
                    Json::Value e;
                    e["url"] = chatHost +
                               "/xrpc/com.atproto.sync.getBlob?did=" +
                               blobDid + "&cid=" + cid;
                    e["dedupe_key"] = "bsky:" + cid;
                    e["mime"] = mime;
                    e["kind"] = MediaVault::KindFromMime(mime);
                    if (!alt.empty()) e["alt_text"] = alt;
                    atts.append(e);
                };
                for (const auto& em : newEmbeds[i]) {
                    if (!em.isObject()) continue;
                    const std::string etype = em.get("$type", "").asString();
                    if (etype == "app.bsky.embed.images" &&
                        em.isMember("images") && em["images"].isArray()) {
                        for (const auto& im : em["images"]) {
                            blobAtt(im.get("image", Json::Value()),
                                    im.get("alt", "").asString());
                        }
                    } else if (etype == "app.bsky.embed.video" &&
                               em.isMember("video")) {
                        blobAtt(em["video"], "");
                    }
                }
                if (!atts.empty()) meta["attachments"] = atts;
            }
            Json::StreamWriterBuilder wb;
            wb["indentation"] = "";
            std::string metadata = Json::writeString(wb, meta);

            ALOG_INFO("bluesky", "dispatching chat message from @"
                      << handle << " for convo " << convoId
                      << " (" << state->channel_name
                      << (isGroupConvo ? ", group" : ", 1-1") << ")");
            DispatchToSession(state, "peer:" + convoId, message, "chat", metadata);
            dispatchCount++;
        }

        // Update in-memory watermark (same-run dedup only)
        if (!maxRev.empty()) {
            state->bsky_chat_watermarks[convoId] = maxRev;
            // Persist across restarts (mirror of notification last_seen)
            if (m_configStore) {
                Json::Value wmOut(Json::objectValue);
                for (const auto& kv : state->bsky_chat_watermarks)
                    wmOut[kv.first] = kv.second;
                Json::StreamWriterBuilder wmb;
                wmb["indentation"] = "";
                m_configStore->Set("", "social." + state->channel_name
                                       + ".chat_watermarks",
                                   Json::writeString(wmb, wmOut));
            }
            ALOG_DEBUG("bluesky", "convo " << convoId << " watermark=\""
                      << maxRev << "\" dispatched=" << dispatchCount);

            // Mark as read up to maxRev
            Json::Value readBody;
            readBody["convoId"] = convoId;
            readBody["rev"] = maxRev;

            HttpClient::Request readReq;
            readReq.method = "POST";
            readReq.url = chatHost + "/xrpc/chat.bsky.convo.updateRead";
            readReq.headers["Authorization"] = "Bearer " + state->bsky_access_jwt;
            readReq.headers["Content-Type"] = "application/json";
            readReq.body = channel_detail::JsonCompact(readBody);
            m_httpClient.Execute(readReq);
        }
    }
}

// ============================================================================
// Generic social poll loop (#415)
// ============================================================================
//
// For a channel type whose adapter is a Lua plugin with a `poll` action
// (Mattermost first). Each cycle calls the kernel's seam, which runs that
// action on the channel's own agent's VM; the digest that comes back is
// gated here and handed to the one dispatch path every channel uses.
// Modelled on BlueskyPollLoop. A cycle runs inside a try/catch (an exception
// on the loop thread would terminate the daemon) and holds no ChannelManager
// mutex while it runs, because dispatch may call back into this manager.

bool ChannelManager::IsSocialPollType(const std::string& type) {
    return type == "mattermost";
}

ChannelManager::SocialPollOutcome ChannelManager::SocialPollCall(
        PollerState* state, const std::string& channelId) {
    SocialPollOutcome out;
    if (!m_socialPoller) {
        out.kind = SocialPollOutcome::Kind::Unsupported;
        out.error = "no social poller is wired into ChannelManager";
        return out;
    }

    std::optional<ToolResult> result;
    try {
        result = m_socialPoller(state->agent_id, state->channel_type,
                                state->channel_name, channelId);
    } catch (const std::exception& e) {
        out.error = std::string("the poll threw: ") + e.what();
        return out;
    } catch (...) {
        out.error = "the poll threw a non-standard exception";
        return out;
    }

    if (!result) {
        // The kernel side logged the reason: no VM for the agent, no social
        // plugin of this type, or a plugin without a `poll` action.
        out.kind = SocialPollOutcome::Kind::Unsupported;
        out.error = "the adapter offers no poll for this channel";
        return out;
    }
    if (!result->success) {
        out.error = result->error.empty() ? "the poll failed without a reason"
                                          : result->error;
        return out;
    }

    // The digest is an object with a `posts` list. An empty Lua table
    // arrives as {} (an object), and the quiet case is exactly that, so an
    // empty object means nothing new. Anything else under `posts` is not a
    // digest this loop can read.
    Json::Value digest = ParseJson(result->output);
    if (!digest.isObject()) {
        out.error = "the poll returned no digest object";
        return out;
    }
    if (digest.isMember("posts")) {
        const Json::Value& posts = digest["posts"];
        const bool emptyObject = posts.isObject() && posts.size() == 0;
        if (!(posts.isArray() || posts.isNull() || emptyObject)) {
            out.error = "the digest's posts is not a list";
            return out;
        }
    }
    out.kind = SocialPollOutcome::Kind::Digest;
    out.digest = std::move(digest);
    return out;
}

size_t ChannelManager::DispatchSocialDigest(PollerState* state, const Json::Value& digest,
                                            bool fromListen) {
    std::vector<Json::Value> ordered;
    if (digest.isMember("posts") && digest["posts"].isArray()) {
        for (const auto& item : digest["posts"]) {
            if (item.isObject()) ordered.push_back(item);
        }
    }
    if (ordered.empty()) return 0;

    // Oldest first: the adapter orders each channel's posts, but a sweep
    // spans channels, and the ISO stamps sort as text.
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const Json::Value& a, const Json::Value& b) {
                         return GetString(a, "created_at") < GetString(b, "created_at");
                     });

    auto remember = [state](const std::string& key) {
        state->seenEventStrIds.insert(key);
        state->socialSeenOrder.push_back(key);
        // A std::set iterates in key order, not age: the deque says which
        // id is the oldest.
        while (state->seenEventStrIds.size() > PollerState::kMaxSeenIds &&
               !state->socialSeenOrder.empty()) {
            state->seenEventStrIds.erase(state->socialSeenOrder.front());
            state->socialSeenOrder.pop_front();
        }
    };

    const bool respondToDm = GetSwitchDefaultTrue(state->config, "respond_to_dm");
    const bool respondToMentions = GetSwitchDefaultTrue(state->config, "respond_to_mentions");
    const std::string& type = state->channel_type;
    const std::time_t now = std::time(nullptr);
    size_t dispatched = 0;

    for (const Json::Value& item : ordered) {
        const std::string messageId = GetString(item, "message_id");
        const std::string channelId = GetString(item, "channel_id");
        if (messageId.empty() || channelId.empty()) {
            ALOG_WARNING("channels", "social poll: an item without message_id or "
                        << "channel_id on '" << state->channel_name << "' is skipped");
            continue;
        }
        const std::string dedupKey = channelId + ":" + messageId;
        if (state->seenEventStrIds.count(dedupKey)) {
            ALOG_DEBUG("channels", "social poll: " << dedupKey << " was already dispatched");
            continue;
        }

        const std::string channelType = GetString(item, "channel_type");
        const bool direct = channelType == "D" || channelType == "G";
        auto flag = [&item](const char* key) {
            return item.isMember(key) && item[key].isBool() && item[key].asBool();
        };
        const bool mentioned = flag("mentions_me");
        const bool mentionsAll = flag("mentions_all");
        const bool replyToOwn = flag("reply_to_own_post");
        const bool addressed = mentioned || mentionsAll || replyToOwn;

        if (!fromListen) {
            // The adapter already kept only what is addressed to the account
            // or arrives in a direct channel. These switches are the kernel's
            // own say, one per kind.
            if (direct) {
                if (!respondToDm) {
                    ALOG_DEBUG("channels", "social poll: " << dedupKey
                              << " is a direct message and respond_to_dm is off");
                    continue;
                }
            } else if (addressed) {
                if (!respondToMentions) {
                    ALOG_DEBUG("channels", "social poll: " << dedupKey
                              << " is addressed and respond_to_mentions is off");
                    continue;
                }
            } else {
                ALOG_DEBUG("channels", "social poll: " << dedupKey
                          << " is neither direct nor addressed, skipped");
                continue;
            }
        }

        std::time_t created = 0;
        if (ParseUtcIso8601(GetString(item, "created_at"), created) &&
            now - created > kSocialMaxArrivalAgeSeconds) {
            ALOG_INFO("channels", "social poll: " << dedupKey << " on '"
                      << state->channel_name << "' is more than 24h old, skipped");
            continue;
        }

        // The author as a reader would name them: the display name, or the
        // handle when there is none. Both are in the metadata.
        const std::string handle = GetString(item, "author_handle");
        std::string who = GetString(item, "author_display");
        if (who.empty() && !handle.empty()) who = "@" + handle;
        if (who.empty()) who = "someone";
        const std::string channelLabel = GetString(item, "channel");
        const std::string root = GetString(item, "thread_root_id");

        std::string message = direct
            ? "[Mattermost DM from " + who + "]: "
            : "[Mattermost message from " + who + " in " + channelLabel + "]: ";
        message += GetString(item, "text");
        // The adapter lists files as {id, name, size, mime_type} and
        // publishes no url (they sit behind its token), so they are named,
        // not fetched. A post without files carries an empty Lua table, which
        // arrives as {} — an object, not an empty array.
        const Json::Value& files = item.isMember("files") ? item["files"] : Json::Value::nullSingleton();
        if (files.isArray() && files.size() > 0) {
            std::string names;
            for (const auto& file : files) {
                if (!file.isObject()) continue;
                if (!names.empty()) names += ", ";
                names += GetString(file, "name");
                if (file.isMember("size") && file["size"].isIntegral()) {
                    names += " (" + file["size"].asString() + " bytes)";
                }
            }
            if (!names.empty()) message += "\n[attachments, not downloaded: " + names + "]";
        }

        // The keys ChannelContextStore reads (src/kernel/session/
        // ChannelContextStore.cpp), then the ones that say why the item
        // surfaced, under the channel type like bluesky_post_uris.
        Json::Value meta(Json::objectValue);
        meta["message_type"] = direct ? "chat" : "wall";
        meta["delivery"] = "tool";
        meta["author_id"] = GetString(item, "author_id");
        meta["author_handle"] = handle;
        Json::Value origin(Json::objectValue);
        if (!handle.empty()) origin["user"] = "@" + handle;
        origin["user_display"] = GetString(item, "author_display");
        origin["user_id"] = GetString(item, "author_id");
        origin["channel"] = channelLabel;
        origin["channel_id"] = channelId;
        origin["channel_type"] = channelType;
        meta["origin"] = origin;
        meta["source_message_id"] = messageId;
        if (!root.empty()) meta["thread_root_id"] = root;
        // How the answer lands: a channel post with action=reply (the fill in
        // ChannelsTool supplies post_id and root_id from this arrival), a
        // direct message with action=post (the same fill supplies channel_id).
        meta["reply_instructions"] = direct
            ? "This is a Mattermost direct message. Answer with the channels tool: "
              "action=post, content=<your reply>. channel_id is filled in for you."
            : "This is a Mattermost channel message. Answer with the channels tool: "
              "action=reply, content=<your reply>. post_id and root_id are filled "
              "in for you; the answer lands in that post's thread.";
        Json::Value ids(Json::arrayValue);
        ids.append(messageId);
        meta[type + "_post_ids"] = ids;
        if (mentioned) meta[type + "_mentioned"] = true;
        if (mentionsAll) meta[type + "_mentions_all"] = true;
        if (replyToOwn) meta[type + "_reply_to_own_post"] = true;
        if (fromListen) meta[type + "_listened"] = true;

        if (direct) {
            DispatchToSession(state, "peer:" + channelId, message, "chat",
                              channel_detail::JsonCompact(meta));
        } else {
            // A thread is one conversation: a reply in a thread joins the
            // session of its root; a post of its own is a session of its own
            // (the Bluesky thread rule).
            const std::string sessionRoot = root.empty() ? messageId : root;
            DispatchToSession(state, "post:" + messageId, message, "wall",
                              channel_detail::JsonCompact(meta),
                              "wall:" + state->channel_name + ":" + sessionRoot);
        }

        remember(dedupKey);
        dispatched++;
    }
    return dispatched;
}

void ChannelManager::SocialPollLoop(PollerState* state) {
    ALOG_INFO("channels", "social poll loop starting for " << state->channel_name
              << " (type '" << state->channel_type << "', every "
              << GetPollIntervalSeconds(state->config) << "s)");
    while (state->active && !m_stopRequested) {
        const auto now = std::chrono::steady_clock::now();
        if (now < state->next_attempt) {
            const auto sleepMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                state->next_attempt - now).count();
            // Short slices: StopChannel joins this thread, and a join should
            // not wait out a whole interval.
            std::this_thread::sleep_for(std::chrono::milliseconds(
                std::min(sleepMs, (int64_t)1000)));
            continue;
        }
        SocialPollReport report;
        if (!SocialPollTick(state, &report)) {
            ALOG_INFO("channels", "social poll loop for " << state->channel_name
                      << " ended: " << report.error);
            return;
        }
    }
    ALOG_INFO("channels", "social poll loop ended for " << state->channel_name);
}

bool ChannelManager::SocialPollTick(PollerState* state, SocialPollReport* report) {
    // One cycle at a time on a state, whoever starts it. A flag rather than
    // a mutex held across the cycle: dispatch may call back into this
    // manager, and a manager mutex taken there must never be waited for by
    // anyone who could be holding one here.
    bool expected = false;
    if (!state->ticking.compare_exchange_strong(expected, true)) {
        report->ok = false;
        report->error = "a poll cycle is already running for this channel";
        return true;
    }
    struct ResetTicking {
        std::atomic<bool>& flag;
        ~ResetTicking() { flag.store(false); }
    } resetTicking{state->ticking};

    // A cycle already running when Stop or Shutdown came along finishes what
    // it is doing, like every other loop here; but no cycle STARTS afterwards.
    // The loop threads are joined by those two, a cycle on some other thread
    // (PollSocialChannelNow) is not.
    if (m_stopRequested) {
        report->ok = false;
        report->error = "the channel manager is stopping";
        return true;
    }

    const auto now = std::chrono::steady_clock::now();
    std::string firstError;
    bool failed = false;
    auto noteFailure = [&firstError, &failed](std::string why) {
        if (!failed) firstError = std::move(why);
        failed = true;
    };
    auto unavailable = [state, report](const SocialPollOutcome& poll) {
        ALOG_WARNING("channels", "inbound for '" << state->channel_name << "' (type '"
                    << state->channel_type
                    << "') is off: its adapter offers no poll here — the warning "
                       "before this line says why. The poll loop ends");
        report->supported = false;
        report->error = poll.error;
        state->active = false;
        return false;
    };
    auto noteDigestErrors = [state, report](const Json::Value& digest, const char* what) {
        if (!digest.isMember("errors") || !digest["errors"].isArray() ||
            digest["errors"].size() == 0) {
            return;
        }
        // The adapter kept going past a channel that refused the read, so
        // what it gathered is dispatched. The refusal is reported, but it is
        // not a failed cycle: one member channel that stays unreadable must
        // not stretch the cadence of every other channel by backing the loop
        // off. That channel's cursor is unchanged, so the next cycle at the
        // normal interval tries it again.
        std::string first;
        if (digest["errors"][0].isObject()) {
            first = GetString(digest["errors"][0], "error");
            if (first.empty()) first = "an error entry without a reason";
        } else if (digest["errors"][0].isString()) {
            first = digest["errors"][0].asString();
        } else {
            first = "an unreadable error entry";
        }
        ALOG_WARNING("channels", "the " << what << " poll of '" << state->channel_name
                    << "' skipped " << digest["errors"].size() << " channel(s): "
                    << TruncateForLog(first, 300));
        if (report->error.empty()) report->error = first;
    };

    try {
        // 1. listen_channels: everything new in the named channels, addressed
        //    or not. Polled first; they share the adapter's cursor with the
        //    sweep, so nothing comes back from both.
        for (const auto& ref : SplitCommaList(GetString(state->config, "listen_channels"))) {
            const SocialPollOutcome poll = SocialPollCall(state, ref);
            if (poll.kind == SocialPollOutcome::Kind::Unsupported) return unavailable(poll);
            if (poll.kind == SocialPollOutcome::Kind::Failed) {
                ALOG_WARNING("channels", "listen_channels: the poll of '" << ref << "' on '"
                            << state->channel_name << "' failed: "
                            << TruncateForLog(poll.error, 300));
                noteFailure(poll.error);
                continue;
            }
            report->dispatched += DispatchSocialDigest(state, poll.digest, true);
            noteDigestErrors(poll.digest, "listen_channels");
        }

        // 2. The adapter's own sweep: what is addressed to the account.
        const SocialPollOutcome sweep = SocialPollCall(state, "");
        if (sweep.kind == SocialPollOutcome::Kind::Unsupported) return unavailable(sweep);
        if (sweep.kind == SocialPollOutcome::Kind::Failed) {
            noteFailure(sweep.error);
        } else {
            report->dispatched += DispatchSocialDigest(state, sweep.digest, false);
            noteDigestErrors(sweep.digest, "sweep");
        }
    } catch (const std::exception& e) {
        noteFailure(std::string("the cycle threw: ") + e.what());
    } catch (...) {
        noteFailure("the cycle threw a non-standard exception");
    }

    if (failed) {
        // The adapter's retry_after does not survive the C++ boundary, so
        // the backoff is the loop's own: the Bluesky loop's numbers.
        state->consecutive_errors++;
        const int backoffSeconds = std::min(300, 30 * state->consecutive_errors);
        state->next_attempt = now + std::chrono::seconds(backoffSeconds);
        report->nextAttemptInSeconds = backoffSeconds;
        ALOG_WARNING("channels", "poll on '" << state->channel_name << "' (type '"
                    << state->channel_type << "') failed: "
                    << TruncateForLog(firstError, 300) << " (error "
                    << state->consecutive_errors << "; next attempt in "
                    << backoffSeconds << "s)");
    } else {
        state->consecutive_errors = 0;
        const int interval = GetPollIntervalSeconds(state->config);
        state->next_attempt = now + std::chrono::seconds(interval);
        report->nextAttemptInSeconds = interval;
    }
    report->ok = !failed;
    // A failure is the cycle's reason and wins. A skipped channel, which
    // noteDigestErrors wrote here as the cycle went, is the report's reason
    // only when nothing failed.
    if (failed) report->error = firstError;
    report->consecutiveErrors = state->consecutive_errors;
    return true;
}

ChannelManager::SocialPollReport ChannelManager::PollSocialChannelNow(
        const std::string& channelName) {
    SocialPollReport report;

    // The channel's registration is read under its own mutex, before the
    // pollers mutex: that is the order Initialize() takes them in.
    ChannelState snapshot;
    {
        std::lock_guard<std::mutex> channelsLock(m_channelsMutex);
        auto it = m_channels.find(channelName);
        if (it == m_channels.end()) {
            report.supported = false;
            report.error = "no channel named '" + channelName + "'";
            return report;
        }
        snapshot = it->second;
    }
    if (!IsSocialPollType(snapshot.type)) {
        report.supported = false;
        report.error = "channel '" + channelName + "' is of type '" + snapshot.type +
                       "', which has no social poll loop";
        return report;
    }

    std::shared_ptr<PollerState> state;
    {
        std::lock_guard<std::mutex> pollersLock(m_pollersMutex);
        auto existing = m_pollers.find(channelName);
        if (existing != m_pollers.end()) {
            state = existing->second;
        } else {
            // No loop for it: a state of its own (no thread), shared by the
            // manual cycles until the channel is next started or stopped.
            state = std::make_shared<PollerState>();
            state->channel_name = channelName;
            state->channel_type = snapshot.type;
            state->config = snapshot.config;
            state->agent_id = GetString(snapshot.config, "agent_id", "");
            m_pollers[channelName] = state;
        }
    }
    if (!IsSocialPollType(state->channel_type)) {
        report.supported = false;
        report.error = "the poller for '" + channelName + "' is of type '" +
                       state->channel_type + "', which has no social poll loop";
        return report;
    }
    // The pollers mutex is released before the cycle: the cycle's dispatch
    // reads the channel under m_channelsMutex, and Initialize() takes
    // m_channelsMutex before m_pollersMutex. The shared_ptr keeps the state
    // alive whatever StopChannel or Shutdown do to the registry meanwhile.
    SocialPollTick(state.get(), &report);
    return report;
}

void ChannelManager::DispatchToSession(PollerState* state,
                                         const std::string& routingKey,
                                         const std::string& message,
                                         const std::string& sessionType,
                                         const std::string& metadata,
                                         const std::string& explicitSessionKey) {
    bool isPeer = (routingKey.size() > 5 && routingKey.substr(0, 5) == "peer:");
    bool isPost = (routingKey.size() > 5 && routingKey.substr(0, 5) == "post:");

    std::string routingValue = routingKey.substr(5);

    // Look up existing session
    auto entry = m_router.Lookup(state->channel_name, routingKey);

    std::string sessionKey;
    if (entry) {
        sessionKey = entry->session_key;
    } else {
        sessionKey = !explicitSessionKey.empty()
                         ? explicitSessionKey
                         : sessionType + ":" + state->channel_name + ":" + routingValue;
        m_router.Register(state->channel_name, routingKey, sessionKey, state->agent_id);
    }

    // Build reply target
    ReplyTarget replyTarget;
    replyTarget.channel_name = state->channel_name;
    replyTarget.channel_type = state->channel_type;

    bool isThread = (routingKey.size() > 7 && routingKey.substr(0, 7) == "thread:");

    if (isPeer) {
        replyTarget.type = ReplyTarget::Chat;
        replyTarget.peer_id = routingValue;
    } else if (isPost) {
        replyTarget.type = ReplyTarget::Wall;
        size_t commentPos = routingValue.find(":comment:");
        if (commentPos != std::string::npos) {
            replyTarget.post_id = routingValue.substr(0, commentPos);
            replyTarget.reply_to_comment = routingValue.substr(commentPos + 9);
        } else {
            replyTarget.post_id = routingValue;
        }
        replyTarget.group_id = state->group_id;
    } else if (isThread) {
        replyTarget.type = ReplyTarget::Chat;
        replyTarget.email_thread_id = routingValue;
        replyTarget.email_inbox_id = GetString(state->config, "inbox_id");
    }

    m_dispatch(state->agent_id, sessionKey, message, sessionType, replyTarget, metadata);
}


// Minimal HTML stripper for WS email event fallback
static std::string StripHtmlSimple(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    bool inTag = false;
    bool lastWasSpace = true; // trim leading space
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

// ============================================================================
// Email WebSocket Loop (real-time, with REST polling fallback)
//
// Connects to wss://ws.agentmail.to/v0 and subscribes to message.received
// events. Drogon's WebSocketClient handles reconnection automatically.
// On fatal WS failure, falls back to REST polling (EmailPollLoop).
//
// Architecture:
//   - Each email channel runs in its own thread

} // namespace animus::kernel
