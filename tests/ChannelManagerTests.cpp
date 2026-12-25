// ChannelManagerTests — #144: WARN loudly when a configured channel type has
// neither a C++ connector nor a registered Lua plugin.
//
// Origin (Oct 11 Mastodon trial): a configured channel whose type had no
// implementation anywhere was silently skipped at start — the entire signal
// was one DEBUG line; the failure only surfaced later as
// adapter_registered:false and "unknown platform" dispatch errors. "That's a
// config error masquerading as a missing feature."
//
// These tests pin the start-path behavior for all three states:
//   (a) made-up type, no implementation anywhere          -> WARN
//   (b) plugin-backed type, Lua plugin registered         -> no WARN (INFO)
//   (c) plugin-backed type, plugin absent (the trial)     -> WARN
//
// Test seam: a fresh ChannelManager has m_running == false, so RestartChannel
// takes its synchronous branch (StopChannel + StartChannel inline, no restart
// thread) — a deterministic, single-threaded path to the StartChannel
// fall-through under test. CreateChannel registers the channel without
// starting it (auto-start requires m_running, which only Initialize() sets).
// ALOG_* output is captured by swapping std::cerr's streambuf — the logger
// facade writes straight to std::cerr, so the buffer swap intercepts it
// without a production-code sink.

#include "animus_kernel/ChannelManager.h"
#include "animus_kernel/ChannelState.h"
#include <vector>
#include "animus_kernel/ChannelAdapters.h"
#include "animus_kernel/ChannelHelpers.h"
#include "animus_kernel/AgentConfigStore.h"
#include "animus_kernel/SqliteDataStore.h"
#include "animus_kernel/tools/HttpClient.h"

#include <json/reader.h>
#include <json/value.h>
#include <json/writer.h>

#include <cstdio>

#include <atomic>
#include <chrono>
#include <ctime>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

using namespace animus::kernel;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

class StderrCapture {
public:
    StderrCapture() : m_old(std::cerr.rdbuf(m_buffer.rdbuf())) {}
    ~StderrCapture() { std::cerr.rdbuf(m_old); }
    StderrCapture(const StderrCapture&) = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    std::string Take() {
        std::string out = m_buffer.str();
        m_buffer.str("");
        m_buffer.clear();
        return out;
    }

private:
    std::stringstream m_buffer;
    std::streambuf* m_old;
};

ChannelState MakeChannel(const std::string& name, const std::string& type) {
    ChannelState state;
    state.name = name;
    state.type = type;
    state.enabled = true;
    state.config = Json::Value(Json::objectValue);
    return state;
}

// Register the channel, then drive StartChannel synchronously via
// RestartChannel's m_running==false branch (see file header).
std::string StartAndGetLog(ChannelManager& manager, const ChannelState& state) {
    std::string error;
    if (!manager.CreateChannel(state, &error)) {
        Assert(false, "CreateChannel failed: " + error);
        return {};
    }
    StderrCapture capture;
    if (!manager.RestartChannel(state.name, &error)) {
        Assert(false, "RestartChannel failed: " + error);
    }
    return capture.Take();
}

// (a) configured type with no implementation anywhere (made-up type) -> WARN
void TestMadeUpTypeWithoutImplementationWarns() {
    std::cout << "[1/4] made-up type, no implementation anywhere -> WARN\n";
    HttpClient http;
    ChannelManager manager(http, nullptr, {}, {});
    manager.SetSocialPluginProbe(
        [](const std::string&) { return false; });

    const std::string log = StartAndGetLog(
        manager, MakeChannel("ghost", "definitely-not-a-platform"));

    Assert(log.find("WARN") != std::string::npos,
           "expected a WARN for a type with no implementation anywhere");
    Assert(log.find("definitely-not-a-platform") != std::string::npos,
           "WARN must name the channel type");
    Assert(log.find("C++ connector") != std::string::npos &&
               log.find("Lua") != std::string::npos,
           "WARN must say what to check (C++ connector vs Lua script)");
}

// (b) configured mastodon + Lua plugin registered -> no WARN
void TestPluginBackedTypeWithPluginRegisteredIsQuiet() {
    std::cout << "[2/4] plugin-backed type, plugin registered -> no WARN\n";
    HttpClient http;
    ChannelManager manager(http, nullptr, {}, {});

    // The probe is the kernel's live view of the Lua plugin registry —
    // here "mastodon" is registered (plugin.id == channel type).
    manager.SetSocialPluginProbe([](const std::string& type) {
        return type == "mastodon";
    });

    const std::string log = StartAndGetLog(
        manager, MakeChannel("mastodon-main", "mastodon"));

    Assert(log.find("WARN") == std::string::npos,
           "plugin-backed channel must not WARN at start");
    Assert(log.find("handled by a registered Lua plugin") != std::string::npos,
           "expected an INFO line naming the Lua plugin path");
}

// (c) configured mastodon, plugin absent — the Oct 11 trial condition -> WARN
void TestPluginBackedTypeWithPluginAbsentWarns() {
    std::cout << "[3/4] plugin-backed type, plugin absent (the trial) -> WARN\n";
    HttpClient http;
    ChannelManager manager(http, nullptr, {}, {});

    // Plugin registry answers "nothing registered".
    manager.SetSocialPluginProbe(
        [](const std::string&) { return false; });

    const std::string log = StartAndGetLog(
        manager, MakeChannel("mastodon-main", "mastodon"));

    Assert(log.find("WARN") != std::string::npos,
           "the trial condition (plugin absent) must WARN at start");
    Assert(log.find("mastodon") != std::string::npos,
           "WARN must name the channel type");
}

// A manager wired without any probe must keep the loud behavior for unknown
// types rather than regressing to silence.
void TestProbelessManagerWarnsOnUnknownType() {
    std::cout << "[4/4] no probe set, unknown type -> WARN (no silent skip)\n";
    HttpClient http;
    ChannelManager manager(http, nullptr, {}, {});

    const std::string log = StartAndGetLog(
        manager, MakeChannel("ghost2", "no-such-connector"));

    Assert(log.find("WARN") != std::string::npos,
           "without a probe, unknown types must WARN, not stay silent");
    Assert(log.find("no-such-connector") != std::string::npos,
           "WARN must name the channel type");
}

// ============================================================================
// #415: the social poll loop — the inbound lane for a channel type whose
// adapter does the polling itself (Mattermost). The loop's poller is the
// kernel's seam, where AgentKernel runs the adapter's `poll` on the Lua VM
// of the channel's own agent. Here it is a script, so every cycle is driven
// by hand: no network, no Lua VM, and no thread unless a test starts the
// loop on purpose.
//
// A cycle is driven through PollSocialChannelNow — the cycle the loop
// thread runs, inline on the caller's thread — on a channel that is
// registered but not started (CreateChannel never starts a channel;
// auto-start needs Initialize()).
// ============================================================================

// One poll the loop made. channelId is "" for the adapter's own sweep, and
// the channel for a listen_channels entry.
struct SocialPollRecord {
    std::string agentId;
    std::string type;
    std::string name;
    std::string channelId;
};

// What one cycle handed to dispatch.
struct SocialArrival {
    std::string agentId;
    std::string sessionKey;
    std::string message;
    std::string sessionType;
    ChannelReplyTarget target;
    Json::Value metadata;
};

Json::Value ParseSocialJson(const std::string& text) {
    Json::Value value;
    Json::CharReaderBuilder builder;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    std::string errors;
    reader->parse(text.data(), text.data() + text.size(), &value, &errors);
    return value;
}

std::string WriteSocialJson(const Json::Value& value) {
    Json::StreamWriterBuilder builder;
    builder.settings_["indentation"] = "";
    return Json::writeString(builder, value);
}

// A successful poll's result carrying this digest.
ToolResult SocialDigestOf(Json::Value digest) {
    ToolResult result;
    result.success = true;
    result.output = WriteSocialJson(digest);
    return result;
}

// The adapter's digest: an object with a `posts` list.
ToolResult SocialDigest(std::vector<Json::Value> items) {
    Json::Value digest(Json::objectValue);
    digest["summary"] = std::to_string(items.size()) + " new";
    Json::Value posts(Json::arrayValue);
    for (const auto& item : items) posts.append(item);
    digest["posts"] = posts;
    return SocialDigestOf(digest);
}

// The quiet case: an empty Lua table arrives as {} — an object, not an
// empty list.
ToolResult SocialQuiet() {
    return SocialDigestOf(Json::Value(Json::objectValue));
}

ToolResult SocialFailed(std::string error) {
    ToolResult result;
    result.success = false;
    result.error = std::move(error);
    return result;
}

// Now, stamped the way the adapter stamps a post. A post more than a day
// old is dropped as stale, so the stamp has to follow the clock.
std::string SocialStampNow() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    char text[32] = {0};
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return text;
}

// The same stamp, `days` in the past.
std::string SocialStampDaysAgo(int days) {
    const std::time_t then = std::time(nullptr) - static_cast<std::time_t>(days) * 86400;
    std::tm utc{};
    gmtime_r(&then, &utc);
    char text[32] = {0};
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
    return text;
}

// One post as the digest lists it. channelType "D" is a direct message,
// "O" a post in an open channel.
Json::Value SocialItem(const std::string& messageId,
                      const std::string& channelId,
                      const char* channelType) {
    Json::Value item(Json::objectValue);
    item["message_id"] = messageId;
    item["channel_id"] = channelId;
    item["channel_type"] = channelType;
    item["author_id"] = "user-1";
    item["author_handle"] = "mel";
    item["author_display"] = "Melvin";
    item["channel"] = "town-square";
    item["text"] = "hello there";
    item["created_at"] = SocialStampNow();
    return item;
}

// A manager with its poller and its dispatch recorded. `answer` is what the
// poller answers; left unset, it answers "no inbound for this channel".
class SocialRig {
public:
    SocialRig()
        : manager(http, nullptr,
                  [this](const std::string& agentId,
                         const std::string& sessionKey,
                         const std::string& message,
                         const std::string& sessionType,
                         const ChannelReplyTarget& target,
                         const std::string& metadata) {
                      SocialArrival arrival;
                      arrival.agentId = agentId;
                      arrival.sessionKey = sessionKey;
                      arrival.message = message;
                      arrival.sessionType = sessionType;
                      arrival.target = target;
                      arrival.metadata = ParseSocialJson(metadata);
                      arrivals.push_back(arrival);
                      ++arrivalCount;
                      if (onArrival) onArrival();
                  },
                  {}) {
        manager.SetSocialPluginProbe([](const std::string&) { return true; });
        manager.SetSocialPoller(
            [this](const std::string& agentId, const std::string& type,
                   const std::string& name,
                   const std::string& channelId) -> std::optional<ToolResult> {
                calls.push_back(SocialPollRecord{agentId, type, name, channelId});
                ++pollCount;
                if (!answer) return std::nullopt;
                return answer(channelId);
            });
    }

    SocialRig(const SocialRig&) = delete;
    SocialRig& operator=(const SocialRig&) = delete;

    // Register a mattermost channel under this configuration.
    void Create(const std::string& name, const Json::Value& config) {
        ChannelState state = MakeChannel(name, "mattermost");
        state.config = config;
        std::string error;
        if (!manager.CreateChannel(state, &error)) {
            Assert(false, "CreateChannel failed: " + error);
        }
    }

    // Declaration order is lifetime order: the manager goes first, while
    // everything its callbacks touch is still here. The counts are atomic —
    // a test may watch them while the loop thread runs; the vectors are read
    // only once that thread has been joined.
    HttpClient http;
    std::vector<SocialArrival> arrivals;
    std::vector<SocialPollRecord> calls;
    std::atomic<size_t> arrivalCount{0};
    std::atomic<size_t> pollCount{0};
    std::function<std::optional<ToolResult>(const std::string& channelId)> answer;
    std::function<void()> onArrival;
    ChannelManager manager;
};

// True when `done` holds within `limit`, looked at every 10 ms.
bool WaitFor(const std::function<bool()>& done,
             std::chrono::steady_clock::duration limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return done();
}

// (1) The gate: one type takes this loop, every other keeps its own.
void TestSocialPollTypeIsMattermostOnly() {
    std::cout << "[#415 1/9] mattermost is the one type on the social poll loop\n";
    Assert(ChannelManager::IsSocialPollType("mattermost"),
           "mattermost takes the social poll loop");
    for (const char* type : {"bluesky", "mastodon", "discord", "slack", "irc",
                             "telegram", "whatsapp", "vk", "email", "nextcloud",
                             "moltbook", "calls", "Mattermost", "mattermost ", ""}) {
        Assert(!ChannelManager::IsSocialPollType(type),
               std::string("type '") + type + "' keeps the loop it has");
    }
}

// (2) One cycle: what the adapter surfaces is dispatched, each post once.
void TestSocialPollCycleDispatchesDirectAndAddressed() {
    std::cout << "[#415 2/9] a cycle dispatches direct and addressed posts, each once\n";
    SocialRig rig;
    Json::Value config(Json::objectValue);
    config["agent_id"] = "agent-a";
    config["poll_interval"] = 120;
    rig.Create("mm", config);

    // The adapter's sweep keeps direct messages and what is addressed to
    // the account; the kernel keeps its own say, one switch per kind.
    Json::Value mentioned = SocialItem("m2", "chan-public", "O");
    mentioned["mentions_me"] = true;
    // A direct message from two days ago: the loop takes news for a day.
    Json::Value stale = SocialItem("m5", "chan-old", "D");
    stale["created_at"] = SocialStampDaysAgo(2);
    rig.answer = [mentioned, stale](const std::string&) -> std::optional<ToolResult> {
        return SocialDigest({
            SocialItem("m1", "chan-dm", "D"),      // a direct message
            mentioned,                              // addressed: a mention
            SocialItem("m3", "chan-public", "O"),  // neither: not dispatched
            SocialItem("m4", "", "D"),             // no channel to answer in
            stale,                                  // more than a day old: not dispatched
        });
    };

    const auto report = rig.manager.PollSocialChannelNow("mm");

    Assert(report.supported, "mattermost is a social poll type");
    Assert(report.ok, "the cycle finished without a failure, error: " + report.error);
    Assert(report.dispatched == 2,
           "one direct message and one addressed post are dispatched — not the unaddressed post, "
           "the one without a channel, or the day-old message — got " +
           std::to_string(report.dispatched));
    Assert(report.consecutiveErrors == 0, "a good cycle counts no error");
    Assert(report.nextAttemptInSeconds == 120,
           "the next cycle follows poll_interval, got " +
           std::to_string(report.nextAttemptInSeconds));
    Assert(report.error.empty(), "a good cycle reports no error, got: " + report.error);

    Assert(rig.pollCount.load() == 1,
           "a cycle without listen_channels makes one poll — the sweep");
    if (rig.calls.size() == 1) {
        Assert(rig.calls[0].agentId == "agent-a" && rig.calls[0].type == "mattermost" &&
                   rig.calls[0].name == "mm",
               "the poll is made as the channel's agent, for the channel's type and name");
        Assert(rig.calls[0].channelId.empty(), "the sweep names no channel");
    }

    Assert(rig.arrivals.size() == 2,
           "two arrivals reached dispatch, got " + std::to_string(rig.arrivals.size()));
    if (rig.arrivals.size() == 2) {
        const auto& dm = rig.arrivals[0];
        Assert(dm.agentId == "agent-a", "the arrival is the channel agent's");
        Assert(dm.sessionKey == "chat:mm:chan-dm",
               "a direct channel is one conversation, got " + dm.sessionKey);
        Assert(dm.sessionType == "chat", "a direct message is a chat arrival");
        Assert(dm.message == "[Mattermost DM from Melvin]: hello there",
               "the message names who it is from, got: " + dm.message);
        Assert(dm.target.type == ChannelReplyTarget::Chat,
               "the reply target is a chat target");
        Assert(dm.target.peer_id == "chan-dm",
               "the reply target carries the direct channel's id — what a post needs (got " +
               dm.target.peer_id + ")");
        Assert(dm.target.channel_type == "mattermost" && dm.target.channel_name == "mm",
               "the reply target names the channel");
        Assert(dm.metadata["message_type"].asString() == "chat",
               "metadata message_type is chat");
        Assert(dm.metadata["delivery"].asString() == "tool",
               "delivery is tool: nothing is sent without the model calling for it (#328)");
        Assert(dm.metadata["author_handle"].asString() == "mel" &&
                   dm.metadata["author_id"].asString() == "user-1",
               "the author's handle and id are data on the arrival");
        Assert(dm.metadata["source_message_id"].asString() == "m1",
               "the platform message id is on the arrival");
        Assert(dm.metadata["reply_instructions"].asString().find("action=post") !=
               std::string::npos,
               "a direct message says to answer with action=post");
        Assert(dm.metadata["origin"]["channel_id"].asString() == "chan-dm",
               "the origin names the direct channel");

        const auto& wall = rig.arrivals[1];
        Assert(wall.sessionKey == "wall:mm:m2",
               "a post of its own is a session of its own, got " + wall.sessionKey);
        Assert(wall.sessionType == "wall", "a channel post is a wall arrival");
        Assert(wall.message == "[Mattermost message from Melvin in town-square]: hello there",
               "the message names who and where, got: " + wall.message);
        Assert(wall.target.type == ChannelReplyTarget::Wall,
               "the reply target is a wall target");
        Assert(wall.target.post_id == "m2",
               "the reply target carries the post's id — what a reply needs");
        Assert(wall.target.peer_id.empty(),
               "a channel post has no peer to answer");
        Assert(wall.metadata["message_type"].asString() == "wall",
               "metadata message_type is wall");
        Assert(wall.metadata["delivery"].asString() == "tool",
               "delivery is tool: nothing is sent without the model calling for it (#328)");
        Assert(wall.metadata["reply_instructions"].asString().find("action=reply") !=
               std::string::npos,
               "a channel post says to answer with action=reply");
        Assert(wall.metadata["mattermost_mentioned"].asBool(),
               "why the post surfaced is on the metadata");
    }

    // The same digest again: nothing twice.
    const auto again = rig.manager.PollSocialChannelNow("mm");
    Assert(again.ok, "the second cycle is a good cycle, error: " + again.error);
    Assert(again.dispatched == 0,
           "a post already dispatched is not dispatched twice, got " +
           std::to_string(again.dispatched));
    Assert(rig.arrivals.size() == 2, "nothing new reached dispatch");
    Assert(rig.pollCount.load() == 2, "the second cycle polled all the same");

    // A first poll on a channel records where its history ends and surfaces
    // nothing: a digest with a `baselined` list and no posts. That is a
    // quiet cycle — not a failure, and not an arrival.
    rig.answer = [](const std::string&) -> std::optional<ToolResult> {
        Json::Value digest(Json::objectValue);
        digest["summary"] = "first poll on 2 channel(s)";
        Json::Value baselined(Json::arrayValue);
        baselined.append("chan-a");
        baselined.append("chan-b");
        digest["baselined"] = baselined;
        digest["posts"] = Json::Value(Json::arrayValue);
        return SocialDigestOf(digest);
    };
    const auto baseline = rig.manager.PollSocialChannelNow("mm");
    Assert(baseline.ok && baseline.dispatched == 0 && baseline.consecutiveErrors == 0,
           "a baselined digest with no posts dispatches nothing and is no error (ok " +
           std::to_string(baseline.ok) + ", dispatched " + std::to_string(baseline.dispatched) +
           ", error: " + baseline.error + ")");
    Assert(baseline.error.empty(), "a quiet cycle reports no error, got: " + baseline.error);
    Assert(rig.arrivals.size() == 2 && rig.pollCount.load() == 3,
           "and polled once more, dispatching nothing");
}

// (3) The kernel's own switches, one per kind.
void TestSocialPollCycleHonoursTheSwitches() {
    std::cout << "[#415 3/9] respond_to_dm and respond_to_mentions off: nothing is dispatched\n";
    SocialRig rig;
    Json::Value config(Json::objectValue);
    config["respond_to_dm"] = false;
    config["respond_to_mentions"] = false;
    rig.Create("mm", config);

    Json::Value all = SocialItem("m2", "chan-public", "O");
    all["mentions_all"] = true;
    Json::Value ownThread = SocialItem("m3", "chan-public", "O");
    ownThread["reply_to_own_post"] = true;
    rig.answer = [all, ownThread](const std::string&) -> std::optional<ToolResult> {
        return SocialDigest({SocialItem("m1", "chan-dm", "D"), all, ownThread});
    };

    const auto report = rig.manager.PollSocialChannelNow("mm");
    Assert(report.ok, "refusing to answer is not a failure, error: " + report.error);
    Assert(report.dispatched == 0,
           "no switch is on, so nothing is dispatched, got " +
           std::to_string(report.dispatched));
    Assert(rig.arrivals.empty(), "nothing reached dispatch");
    Assert(rig.pollCount.load() == 1, "the cycle still polled: the adapter's cursor moves on");
}

// (4) listen_channels: everything new in the named channels, addressed or
// not, polled first; then the sweep. One refused poll fails the cycle.
void TestSocialPollListenChannelsThenSweep() {
    std::cout << "[#415 4/9] listen_channels are polled first, then the sweep\n";
    SocialRig rig;
    Json::Value config(Json::objectValue);
    config["agent_id"] = "agent-a";
    config["listen_channels"] = "chan-a, chan-b ,,chan-c";
    rig.Create("mm", config);

    rig.answer = [](const std::string& channelId) -> std::optional<ToolResult> {
        if (channelId == "chan-a") {
            // Everything new in a listened channel is dispatched, addressed
            // or not.
            return SocialDigest({SocialItem("m-a", "chan-a", "O")});
        }
        if (channelId == "chan-b") {
            return SocialQuiet();
        }
        if (channelId == "chan-c") {
            return SocialFailed("403 Forbidden");
        }
        return SocialDigest({SocialItem("m-d", "chan-dm", "D")});
    };

    const auto report = rig.manager.PollSocialChannelNow("mm");

    Assert(rig.calls.size() == 4,
           "three listened channels and the sweep, got " + std::to_string(rig.calls.size()));
    if (rig.calls.size() == 4) {
        Assert(rig.calls[0].channelId == "chan-a" && rig.calls[1].channelId == "chan-b" &&
                   rig.calls[2].channelId == "chan-c",
               "listen_channels are polled first, in order, blanks dropped");
        Assert(rig.calls[3].channelId.empty(), "then the adapter's own sweep");
    }
    Assert(report.dispatched == 2,
           "the listened channel's post and the sweep's direct message, got " +
           std::to_string(report.dispatched));
    Assert(rig.arrivals.size() == 2 &&
               rig.arrivals[0].sessionKey == "wall:mm:m-a" &&
               rig.arrivals[1].sessionKey == "chat:mm:chan-dm",
           "the listened post is a wall arrival, the sweep's a chat arrival");

    Assert(!report.ok, "a poll that fails outright fails the cycle");
    Assert(report.error == "403 Forbidden",
           "the cycle reports the poll's own reason, got: " + report.error);
    Assert(report.consecutiveErrors == 1, "the failed cycle is counted");
    Assert(report.nextAttemptInSeconds == 30,
           "and backs the loop off, though the rest of the cycle was delivered, got " +
           std::to_string(report.nextAttemptInSeconds));
}

// (5) Backoff: 30s more per failed cycle, capped at 300s; a good cycle
// resets it. The interval's default, floor and ceiling.
void TestSocialPollBackoffAndRecovery() {
    std::cout << "[#415 5/9] a failing poll backs off 30s at a time, capped at 300s\n";
    SocialRig rig;
    Json::Value config(Json::objectValue);
    config["poll_interval"] = "5";  // clamped up to the floor
    rig.Create("mm", config);

    int polls = 0;
    rig.answer = [&](const std::string&) -> std::optional<ToolResult> {
        ++polls;
        if (polls <= 12) return SocialFailed("503 Service Unavailable");
        return SocialQuiet();
    };

    for (int n = 1; n <= 12; ++n) {
        const auto report = rig.manager.PollSocialChannelNow("mm");
        Assert(!report.ok, "cycle " + std::to_string(n) + " fails");
        Assert(report.consecutiveErrors == n,
               "failed cycle " + std::to_string(n) + " is counted, got " +
               std::to_string(report.consecutiveErrors));
        Assert(report.nextAttemptInSeconds == std::min(300, 30 * n),
               "failed cycle " + std::to_string(n) + " backs off " +
               std::to_string(std::min(300, 30 * n)) + "s, got " +
               std::to_string(report.nextAttemptInSeconds));
        Assert(report.dispatched == 0, "a failed cycle dispatches nothing");
    }

    const auto recovered = rig.manager.PollSocialChannelNow("mm");
    Assert(recovered.ok, "a good cycle after the failures, error: " + recovered.error);
    Assert(recovered.consecutiveErrors == 0, "a good cycle resets the count");
    Assert(recovered.nextAttemptInSeconds == 15,
           "poll_interval \"5\" is clamped to the 15s floor, got " +
           std::to_string(recovered.nextAttemptInSeconds));
    Assert(rig.arrivals.empty(), "nothing reached dispatch in any cycle");

    SocialRig fresh;
    fresh.Create("mm", Json::Value(Json::objectValue));
    fresh.answer = [](const std::string&) -> std::optional<ToolResult> {
        return SocialQuiet();
    };
    Assert(fresh.manager.PollSocialChannelNow("mm").nextAttemptInSeconds == 60,
           "no poll_interval: the Bluesky loop's cadence, 60s");

    SocialRig high;
    Json::Value ceiling(Json::objectValue);
    ceiling["poll_interval"] = "7200";
    high.Create("mm", ceiling);
    high.answer = [](const std::string&) -> std::optional<ToolResult> {
        return SocialQuiet();
    };
    Assert(high.manager.PollSocialChannelNow("mm").nextAttemptInSeconds == 3600,
           "poll_interval is capped at an hour");
}

// (6) The adapter kept going past a channel that refused the read: what it
// gathered is delivered, the refusal is reported, and the loop is NOT
// backed off — one member channel that stays unreadable must not stretch
// the cadence of every other channel.
void TestSocialPollPartialSweepIsNotAFailure() {
    std::cout << "[#415 6/9] a sweep that skipped unreadable channels is delivered, not backed off\n";
    SocialRig rig;
    rig.Create("mm", Json::Value(Json::objectValue));

    int cycle = 0;
    rig.answer = [&](const std::string&) -> std::optional<ToolResult> {
        ++cycle;
        Json::Value digest(Json::objectValue);
        digest["summary"] = "1 new; 1 channel(s) could not be read";
        Json::Value posts(Json::arrayValue);
        posts.append(SocialItem("m" + std::to_string(cycle), "chan-dm", "D"));
        digest["posts"] = posts;
        Json::Value errors(Json::arrayValue);
        if (cycle == 1) {
            // The adapter's shape: {channel, channel_id, error, http_status}
            Json::Value refused(Json::objectValue);
            refused["channel"] = "locked";
            refused["channel_id"] = "chan-locked";
            refused["error"] = "403 Forbidden";
            refused["http_status"] = 403;
            errors.append(refused);
        } else {
            errors.append("boom");
        }
        digest["errors"] = errors;
        return SocialDigestOf(digest);
    };

    const auto first = rig.manager.PollSocialChannelNow("mm");
    Assert(first.ok, "a channel that refused the read does not fail the cycle");
    Assert(first.dispatched == 1,
           "what the sweep gathered is delivered, got " + std::to_string(first.dispatched));
    Assert(first.error == "403 Forbidden",
           "the refusal is reported on the cycle, got: " + first.error);
    Assert(first.consecutiveErrors == 0 && first.nextAttemptInSeconds == 60,
           "and does not back the loop off");

    const auto second = rig.manager.PollSocialChannelNow("mm");
    Assert(second.ok && second.dispatched == 1,
           "the next cycle at the normal interval gathers again");
    Assert(second.error == "boom",
           "an error entry that is a plain string is read too, got: " + second.error);
    Assert(second.consecutiveErrors == 0, "still no backoff");
}

// (7) No poll for the channel ends the lane cleanly; a result the loop
// cannot read is a failure; a cycle within a cycle is refused, never
// waited on.
void TestSocialPollLaneWithoutPollAndBadResults() {
    std::cout << "[#415 7/9] no poll for the channel, unreadable results, a cycle within a cycle\n";

    // No poller wired into the manager at all.
    {
        HttpClient http;
        ChannelManager bare(http, nullptr, {}, {});
        std::string error;
        Assert(bare.CreateChannel(MakeChannel("mm", "mattermost"), &error),
               "CreateChannel failed: " + error);
        const auto report = bare.PollSocialChannelNow("mm");
        Assert(!report.supported, "with no poller there is no inbound for the channel");
        Assert(report.error == "no social poller is wired into ChannelManager",
               "the report says why, got: " + report.error);
        Assert(report.dispatched == 0, "nothing is dispatched");

        const auto missing = bare.PollSocialChannelNow("nope");
        Assert(!missing.supported && missing.error == "no channel named 'nope'",
               "an unknown channel is named, got: " + missing.error);
    }

    // The kernel side answered that the adapter offers no poll.
    {
        SocialRig rig;  // no answer set
        rig.Create("mm", Json::Value(Json::objectValue));
        const auto report = rig.manager.PollSocialChannelNow("mm");
        Assert(!report.supported, "a plugin without poll is no inbound for the channel");
        Assert(report.error == "the adapter offers no poll for this channel",
               "the report says why, got: " + report.error);
        Assert(report.dispatched == 0, "nothing is dispatched");
    }

    // A type with a loop of its own is not polled here.
    {
        SocialRig rig;
        std::string error;
        Assert(rig.manager.CreateChannel(MakeChannel("blue", "bluesky"), &error),
               "CreateChannel failed: " + error);
        const auto report = rig.manager.PollSocialChannelNow("blue");
        Assert(!report.supported && report.error.find("no social poll loop") != std::string::npos,
               "the report says the type keeps its own loop, got: " + report.error);
        Assert(rig.pollCount.load() == 0, "nothing is polled for a type that keeps its own loop");
    }

    // Results the loop cannot read.
    {
        SocialRig rig;
        rig.Create("mm", Json::Value(Json::objectValue));
        int cycle = 0;
        rig.answer = [&](const std::string&) -> std::optional<ToolResult> {
            ++cycle;
            if (cycle == 5) throw std::runtime_error("boom from the poller");
            ToolResult result;
            result.success = true;
            if (cycle == 1) result.output = "not a digest";
            if (cycle == 2) result.output = R"({"posts": 5})";
            if (cycle == 3) result.output = "{}";                 // an empty Lua table
            if (cycle == 4) result.output = R"({"posts": {}})";
            return result;
        };

        auto report = rig.manager.PollSocialChannelNow("mm");
        Assert(!report.ok && report.error == "the poll returned no digest object",
               "text that is not JSON is a failed cycle, got: " + report.error);
        report = rig.manager.PollSocialChannelNow("mm");
        Assert(!report.ok && report.error == "the digest's posts is not a list",
               "a digest whose posts is not a list is a failed cycle, got: " + report.error);
        report = rig.manager.PollSocialChannelNow("mm");
        Assert(report.ok && report.dispatched == 0,
               "{} — an empty Lua table — is a quiet cycle, error: " + report.error);
        report = rig.manager.PollSocialChannelNow("mm");
        Assert(report.ok && report.dispatched == 0,
               "an empty posts object is a quiet cycle too, error: " + report.error);
        report = rig.manager.PollSocialChannelNow("mm");
        Assert(!report.ok && report.error == "the poll threw: boom from the poller",
               "an exception on the poll side is a failed cycle, not a dead thread, got: " +
               report.error);
        Assert(report.consecutiveErrors == 1,
               "the quiet cycles in between reset the count, got " +
               std::to_string(report.consecutiveErrors));
        Assert(rig.arrivals.empty(), "nothing reached dispatch");
    }

    // A cycle within a cycle — from the poll, and from dispatch (which may
    // call back into this manager). One thread here: a wait would hang.
    {
        SocialRig rig;
        rig.Create("mm", Json::Value(Json::objectValue));
        ChannelManager::SocialPollReport fromPoll;
        ChannelManager::SocialPollReport fromDispatch;
        bool asked = false;
        rig.answer = [&](const std::string&) -> std::optional<ToolResult> {
            if (!asked) {
                asked = true;
                fromPoll = rig.manager.PollSocialChannelNow("mm");
            }
            return SocialDigest({SocialItem("m1", "chan-dm", "D")});
        };
        rig.onArrival = [&]() {
            fromDispatch = rig.manager.PollSocialChannelNow("mm");
        };

        const auto outer = rig.manager.PollSocialChannelNow("mm");
        Assert(outer.ok && outer.dispatched == 1,
               "the outer cycle finishes what it is doing, error: " + outer.error);
        Assert(asked, "the poll ran");
        for (const auto* nested : {&fromPoll, &fromDispatch}) {
            Assert(!nested->ok &&
                   nested->error == "a poll cycle is already running for this channel",
                   "a cycle within the cycle is refused, not run, got: " + nested->error);
            Assert(nested->dispatched == 0, "and dispatches nothing");
        }
        Assert(rig.pollCount.load() == 1, "the refused cycles polled nothing");
        Assert(rig.arrivals.size() == 1, "one arrival");
    }
}

// (8) The loop thread: it starts with the channel, runs its own cycles
// after a manual one, and ends when the channel is removed. The calls are
// the public ones: RestartChannel to start (it stops the channel first, as
// every public start of a stopped channel does) and DeleteChannel to stop,
// which joins the loop. A second start while the loop runs is refused.
void TestSocialPollLoopRunsWithTheChannel() {
    std::cout << "[#415 8/9] the loop starts with the channel, runs its own cycles, ends when the channel is removed\n";
    SocialRig rig;
    Json::Value config(Json::objectValue);
    config["agent_id"] = "agent-a";
    config["poll_interval"] = 3600;  // one cycle inside this test, then a long wait
    rig.Create("mm", config);
    rig.answer = [](const std::string&) -> std::optional<ToolResult> {
        return SocialDigest({SocialItem("m1", "chan-dm", "D")});
    };

    // A manual cycle first, on the registered-but-not-started channel.
    const auto manual = rig.manager.PollSocialChannelNow("mm");
    Assert(manual.ok && manual.dispatched == 1,
           "the manual cycle dispatches the direct message (dispatched " +
           std::to_string(manual.dispatched) + ", error: " + manual.error + ")");
    Assert(rig.pollCount.load() == 1, "one poll so far");

    // The channel starts, and the loop runs on a state of its own.
    std::string error;
    std::string startLog;
    {
        StderrCapture capture;
        if (!rig.manager.RestartChannel("mm", &error)) {
            Assert(false, "RestartChannel failed: " + error);
        }
        startLog = capture.Take();
    }
    Assert(startLog.find("Started social poller: mm") != std::string::npos,
           "starting the channel reports the loop, got: " + startLog);

    Assert(WaitFor([&] { return rig.pollCount.load() >= 2; }, std::chrono::seconds(5)),
           "the loop thread polled once the channel started");
    Assert(WaitFor([&] { return rig.arrivalCount.load() >= 2; }, std::chrono::seconds(5)),
           "the loop's own cycle dispatched what the adapter returned (" +
           std::to_string(rig.arrivalCount.load()) + " arrivals)");

    // Removing the channel ends the loop, and joins it. The join is also
    // what makes the loop's writes safe to read below.
    Assert(rig.manager.DeleteChannel("mm", &error), "DeleteChannel failed: " + error);
    const size_t pollsAtStop = rig.pollCount.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    Assert(rig.pollCount.load() == pollsAtStop, "no poll after the channel was removed");

    // Two arrivals, not one: the kernel's dedup memory lives with a state and
    // does not cross a start. This poller answers the same post every time,
    // unlike the adapter, whose own cursor is what keeps a post from coming
    // back across a start.
    Assert(rig.arrivals.size() == 2,
           "the manual cycle's arrival and the loop's, and no more (" +
           std::to_string(rig.arrivals.size()) + " arrivals)");
    if (rig.arrivals.size() == 2) {
        Assert(rig.arrivals[0].sessionKey == "chat:mm:chan-dm" &&
                   rig.arrivals[1].sessionKey == rig.arrivals[0].sessionKey,
               "the loop's arrival has the manual cycle's shape, got " +
                   rig.arrivals[1].sessionKey);
    }

    // Registered again and started, the loop runs the same way: nothing of
    // the removed channel is left behind to hold it up.
    rig.Create("mm", config);
    if (!rig.manager.RestartChannel("mm", &error)) {
        Assert(false, "RestartChannel failed: " + error);
    }
    Assert(WaitFor([&] { return rig.arrivalCount.load() >= 3; }, std::chrono::seconds(5)),
           "the loop of the registered-again channel dispatched");

    // A second start while that loop runs starts no second loop, and neither
    // hangs nor aborts (replacing a joinable std::thread terminates the
    // process). Initialize() is the one public way to reach StartChannel on
    // a channel that is already running.
    std::string secondStartLog;
    {
        StderrCapture capture;
        rig.manager.Initialize();
        secondStartLog = capture.Take();
    }
    Assert(secondStartLog.find("Not starting a second one") != std::string::npos,
           "a second start on the running loop is refused, got: " + secondStartLog);
    Assert(rig.manager.DeleteChannel("mm", &error),
           "DeleteChannel failed the second time: " + error);
    Assert(rig.arrivals.size() == 3 && rig.arrivals[2].sessionKey == "chat:mm:chan-dm",
           "one loop's worth of arrivals since, in the same shape (" +
           std::to_string(rig.arrivals.size()) + " arrivals)");
}

// (9) What the loop reads from the channel config survives registration:
// with a config store behind the manager, the loop's own settings are
// structural and persist, and the credential is mirrored under the
// channel's agent (#181) — the namespace the adapter's config.get reads on
// that agent's VM.
void TestSocialPollChannelConfigSurvivesRegistration() {
    std::cout << "[#415 9/9] what the loop reads from the channel config survives registration\n";
    const std::string dbPath = "/tmp/animus_channel_mgr_tests_415.db";
    std::remove(dbPath.c_str());
    HttpClient http;
    SqliteDataStore dataStore(dbPath);
    AgentConfigStore configStore(&dataStore);
    ChannelManager manager(http, &configStore, {}, {});
    manager.SetSocialPluginProbe([](const std::string&) { return true; });

    std::vector<SocialPollRecord> polls;
    manager.SetSocialPoller(
        [&](const std::string& agentId, const std::string& type,
            const std::string& name, const std::string& channelId)
            -> std::optional<ToolResult> {
            polls.push_back(SocialPollRecord{agentId, type, name, channelId});
            return SocialQuiet();
        });

    Json::Value config(Json::objectValue);
    config["agent_id"] = "agent-a";
    config["poll_interval"] = "90";
    config["listen_channels"] = "chan-a";
    config["access_token"] = "tok-not-for-the-row";
    ChannelState state = MakeChannel("mm", "mattermost");
    state.config = config;
    std::string error;
    Assert(manager.CreateChannel(state, &error), "CreateChannel failed: " + error);

    // #181: the stored row is structural-only …
    const std::string stored = configStore.GetRaw("", "channel.mm.config");
    Assert(stored.find("tok-not-for-the-row") == std::string::npos,
           "the stored config row must not embed the credential");
    Assert(stored.find("agent-a") != std::string::npos &&
               stored.find("chan-a") != std::string::npos &&
               stored.find("90") != std::string::npos,
           "the loop's own settings are structural and persist, got: " + stored);
    // … the credential is mirrored under the channel's agent …
    Assert(configStore.GetRaw("agent-a", "channels.mattermost:mm.access_token") ==
               "tok-not-for-the-row",
           "the credential is mirrored under the channel's agent");

    // … and the in-memory state keeps all of it, which is what the loop reads.
    const auto live = manager.GetChannel("mm");
    Assert(live.has_value(), "the channel is registered");
    if (live) {
        Assert(live->config["access_token"].asString() == "tok-not-for-the-row",
               "the loop's state keeps the credential for the adapter");
        Assert(live->config["agent_id"].asString() == "agent-a" &&
                   live->config["listen_channels"].asString() == "chan-a" &&
                   live->config["poll_interval"].asString() == "90",
               "the loop's state keeps its own settings");
    }

    const auto report = manager.PollSocialChannelNow("mm");
    Assert(report.ok, "the cycle finished without a failure, error: " + report.error);
    Assert(polls.size() == 2,
           "listen_channels first, then the sweep, got " + std::to_string(polls.size()));
    if (polls.size() == 2) {
        Assert(polls[0].agentId == "agent-a" && polls[0].channelId == "chan-a",
               "the listened channel is polled for the channel's agent");
        Assert(polls[1].channelId.empty(), "then the sweep");
    }
    Assert(report.nextAttemptInSeconds == 90,
           "poll_interval is read from the registered config, got " +
           std::to_string(report.nextAttemptInSeconds));
    std::remove(dbPath.c_str());
}

// ============================================================================
// #181: channel config secret strip — credential-shaped fields must not
// persist in the replicated channel.<name>.config row; they mirror to
// channels.<type:name>.<key> rows (vaulted by the config store's
// interception in production) and merge back on load. Legacy rows with
// embedded secrets are scrubbed on load (migrate-then-strip).
// ============================================================================
void TestChannelConfigSecretStrip() {
    std::cout << "[5/5] #181 secret strip: config row structural-only\n";
    HttpClient http;
    std::remove("/tmp/animus_channel_mgr_tests_181.db");
    SqliteDataStore dataStore("/tmp/animus_channel_mgr_tests_181.db");
    AgentConfigStore configStore(&dataStore);
    ChannelManager manager(http, &configStore, {}, {});

    Json::Value cfg;
    cfg["host"] = "irc.libera.chat";
    cfg["nick"] = "buffett";
    cfg["agent_id"] = "buffett";
    cfg["server_password"] = "s3cret-hunter2";
    ChannelState st;
    st.name = "main";
    st.type = "irc";
    st.enabled = false;
    st.config = cfg;
    std::string err;
    Assert(manager.CreateChannel(st, &err), "create should succeed: " + err);

    // 1. Stored row is structural-only.
    const std::string stored = configStore.GetRaw("", "channel.main.config");
    Assert(stored.find("s3cret-hunter2") == std::string::npos,
           "stored config row must not embed the credential");
    Assert(stored.find("irc.libera.chat") != std::string::npos,
           "structural field (host) must persist");
    Assert(stored.find("buffett") != std::string::npos,
           "structural field (nick/agent_id) must persist");

    // 2. Mirror rows: channel namespace + agent namespace.
    Assert(configStore.GetRaw("", "channels.irc:main.server_password") ==
               "s3cret-hunter2",
           "channel-namespace mirror row holds the credential");
    Assert(configStore.GetRaw("buffett", "channels.irc:main.server_password") ==
               "s3cret-hunter2",
           "agent-namespace mirror row holds the credential");

    // 3. In-memory state keeps the full config (adapter path unchanged).
    auto state = manager.GetChannel("main");
    Assert(state.has_value() &&
               state->config["server_password"].asString() == "s3cret-hunter2",
           "in-memory config keeps the credential for adapters");

    // 4. Load: a legacy embedded-secret row gets scrubbed (migrate-then-
    //    strip); the credential survives via mirror rows; structural
    //    config is untouched.
    Json::Value legacy;
    legacy["host"] = "irc.old.net";
    legacy["nick"] = "oldbird";
    legacy["access_token"] = "legacy-tok-99";
    Json::StreamWriterBuilder wb;
    wb.settings_["indentation"] = "";
    configStore.Set("", "channel.legacy.config",
                    Json::writeString(wb, legacy));
    configStore.Set("", "channel.legacy.type", "irc");
    configStore.Set("", "channel.legacy.enabled", "false");

    manager.LoadChannelsFromConfigStore();

    const std::string scrubbed =
        configStore.GetRaw("", "channel.legacy.config");
    Assert(scrubbed.find("legacy-tok-99") == std::string::npos,
           "legacy row must be scrubbed structural-only");
    Assert(scrubbed.find("irc.old.net") != std::string::npos,
           "legacy structural config survives the scrub");
    auto merged = manager.GetChannel("legacy");
    Assert(merged.has_value() &&
               merged->config["access_token"].asString() == "legacy-tok-99",
           "legacy credential merges back from the mirror row");
    Assert(merged.has_value() &&
               merged->config["host"].asString() == "irc.old.net",
           "legacy structural fields load normally");
    auto remerged = manager.GetChannel("main");
    Assert(remerged.has_value() &&
               remerged->config["server_password"].asString() == "s3cret-hunter2",
           "stripped channel re-merges its credential on load");
}

#ifdef ANIMUS_WITH_CALLS
// ============================================================================
// #361: the calls channel's relay secrets survive a restart. turn_password
// and internal_secret are credential-shaped, so the scrub already strips
// them from the channel.<name>.config row. They were not in
// ChannelCredentialKeys(), so nothing mirrored them and nothing merged them
// back: typed, then gone at the next reload (seen live Dec 3 on Devex:
// turn_user still there, turn_password gone). app_password is the control:
// it already came back.
// ============================================================================
void TestCallsRelaySecretsSurviveReload() {
    std::cout << "[#361] calls relay secrets: scrubbed, mirrored, merged back on load\n";
    HttpClient http;
    std::remove("/tmp/animus_channel_mgr_tests_361.db");
    SqliteDataStore dataStore("/tmp/animus_channel_mgr_tests_361.db");
    AgentConfigStore configStore(&dataStore);
    ChannelManager manager(http, &configStore, {}, {});

    const std::string turnPassword = "test-only-turn-password";
    const std::string internalSecret = "test-only-internal-secret";
    Json::Value cfg;
    cfg["nextcloud_url"] = "https://cloud.example.test";
    cfg["username"] = "seat";
    cfg["app_password"] = "test-only-app-password";
    cfg["turn_server"] = "turn.example.test";
    cfg["turn_user"] = "tuser";
    cfg["turn_password"] = turnPassword;
    cfg["internal_secret"] = internalSecret;
    ChannelState st;
    st.name = "seat";
    st.type = "calls";
    st.enabled = false;
    st.config = cfg;
    std::string err;
    Assert(manager.CreateChannel(st, &err), "#361 create the calls channel: " + err);

    // 1. The config row is structural-only: no secret value rides it, and
    //    the identifiers stay.
    const std::string stored = configStore.GetRaw("", "channel.seat.config");
    Assert(stored.find(turnPassword) == std::string::npos,
           "#361 the stored config row must not embed turn_password");
    Assert(stored.find(internalSecret) == std::string::npos,
           "#361 the stored config row must not embed internal_secret");
    Assert(stored.find("tuser") != std::string::npos &&
               stored.find("turn.example.test") != std::string::npos,
           "#361 turn_user and turn_server are identifiers and stay in the config row");

    // 2. Mirror rows hold both secrets, the way app_password's does.
    Assert(configStore.GetRaw("", "channels.calls:seat.turn_password") == turnPassword,
           "#361 the mirror row must hold turn_password, got: '" +
               configStore.GetRaw("", "channels.calls:seat.turn_password") + "'");
    Assert(configStore.GetRaw("", "channels.calls:seat.internal_secret") == internalSecret,
           "#361 the mirror row must hold internal_secret, got: '" +
               configStore.GetRaw("", "channels.calls:seat.internal_secret") + "'");

    // 3. The restart: a fresh manager loads from the same store. This is
    //    the reload that dropped the TURN password live.
    ChannelManager restarted(http, &configStore, {}, {});
    restarted.LoadChannelsFromConfigStore();
    const auto seat = restarted.GetChannel("seat");
    Assert(seat.has_value(), "#361 the calls channel loads after the restart");
    if (seat.has_value()) {
        Assert(seat->config.get("turn_password", "").asString() == turnPassword,
               "#361 turn_password is gone after the restart");
        Assert(seat->config.get("internal_secret", "").asString() == internalSecret,
               "#361 internal_secret is gone after the restart");
        Assert(seat->config.get("turn_user", "").asString() == "tuser",
               "#361 turn_user survives the restart (the live observation)");
        Assert(seat->config.get("app_password", "").asString() == "test-only-app-password",
               "#361 control: app_password survives the restart");

        // 4. The read-modify-write a client does through the admin API: the
        //    GET shows each relay secret as the mask, and the client sends
        //    that back. The mask has to mean "unchanged".
        Json::Value echo(Json::objectValue);
        echo["turn_password"] = "***";
        echo["internal_secret"] = "***";
        const Json::Value merged = channel_detail::MergeChannelConfigUpdate(seat->config, echo);
        Assert(merged.get("turn_password", "").asString() == turnPassword,
               "#361 an echoed mask must keep the stored TURN password, got: '" +
                   merged.get("turn_password", "").asString() + "'");
        Assert(restarted.UpdateChannelConfig("seat", merged, &err),
               "#361 update with the echoed mask: " + err);
        ChannelManager again(http, &configStore, {}, {});
        again.LoadChannelsFromConfigStore();
        const auto reread = again.GetChannel("seat");
        const std::string after = reread.has_value()
            ? reread->config.get("turn_password", "").asString() : std::string("no channel");
        Assert(reread.has_value() && after == turnPassword &&
                   reread->config.get("internal_secret", "").asString() == internalSecret,
               "#361 the relay secrets did not survive the echoed mask and a restart, got: '" +
                   after + "'");
    }
}
#endif

// A2 channel hardening: unknown nextcloud config keys fail loudly — a
// typo'd key riding the config row while doing nothing was the gap.
// ValidateConfig is a static public seam: no manager or store needed.
void TestNextcloudConfigAllowlist() {
    std::string err;

    Json::Value good;
    good["server_url"] = "https://nextcloud.example.com";
    good["username"] = "agent";
    good["app_password"] = "app-tok";
    good["watch_tokens"] = "d7vv2vaa";
    good["respond_in_dm"] = "true";
    good["respond_in_group_on_mention"] = "true";
    good["group_mention_trigger"] = "@animus";
    good["agent_id"] = "a1b2c3";
    good["poll_interval"] = "30";
    good["stt_url"] = "http://stt:8080";
    // Ticket 114 queueing knobs: the admin UI writes these three on
    // every channel save — the allowlist must accept the UI payload.
    good["min_response_interval"] = "30";
    good["aggregation_window_ms"] = "1200";
    good["allow_interjection"] = "true";
    Assert(ChannelManager::ValidateConfig("nextcloud", good, &err),
           "full known key set + framework knobs should validate: " + err);

    Json::Value typo = good;
    typo["serverurl"] = "https://nextcloud.example.com";  // typo'd key
    err.clear();
    Assert(!ChannelManager::ValidateConfig("nextcloud", typo, &err),
           "typo'd key must be rejected");
    Assert(err.find("Unknown nextcloud channel config key") != std::string::npos,
           "rejection must name the gap, got: " + err);
}

// #324 voice inbound: DetectVoiceNote against the live Talk 25 payload
// captured Nov 17 (petrel's voice note id 166 in animus-lab) plus the
// variants that must NOT wake the voice path.
void TestNextcloudVoiceDetection() {
    const char* voiceFixture = R"({
      "id": 166, "actorType": "users", "actorId": "petrel",
      "actorDisplayName": "Petrel", "message": "Petrel",
      "messageParameters": {
        "actor": {"type": "user", "id": "petrel", "name": "Petrel",
                  "mention-id": "petrel"},
        "file": {"type": "file", "id": "652",
                 "name": "tts-9536e16ca1.wav", "size": "208940",
                 "path": "Talk/tts-9536e16ca1.wav",
                 "mimetype": "audio/wav", "preview-available": "no"}
      },
      "systemMessage": "", "messageType": "voice-message"
    })";
    std::string name, mime;
    Json::Value voice = channel_detail::ParseJson(voiceFixture);
    Assert(NextcloudAdapter::DetectVoiceNote(voice, name, mime),
           "live voice-message fixture must detect as voice");
    Assert(name == "tts-9536e16ca1.wav",
           "voice file name must carry through, got: " + name);
    Assert(mime == "audio/wav",
           "voice mimetype must carry through, got: " + mime);

    // Audio file share (no voice-message marker) — same treatment.
    Json::Value share = voice;
    share["messageType"] = "comment";
    name.clear(); mime.clear();
    Assert(NextcloudAdapter::DetectVoiceNote(share, name, mime),
           "audio/* file share must detect as voice");
    Assert(name == "tts-9536e16ca1.wav",
           "share file name must carry through, got: " + name);

    // Non-audio file share — not voice.
    Json::Value doc = share;
    doc["messageParameters"]["file"]["mimetype"] = "text/plain";
    doc["messageParameters"]["file"]["name"] = "notes.txt";
    name.clear();
    Assert(!NextcloudAdapter::DetectVoiceNote(doc, name, mime),
           "text/plain file share must NOT detect as voice");

    // Plain text with the PHP empty-array quirk ([] params) — not voice.
    Json::Value text = channel_detail::ParseJson(R"({
      "id": 170, "actorType": "users", "actorId": "melvin",
      "message": "hello room", "messageParameters": [],
      "systemMessage": "", "messageType": "comment"
    })");
    Assert(!NextcloudAdapter::DetectVoiceNote(text, name, mime),
           "plain text ([] params quirk) must NOT detect as voice");
}

// #324 acceptance fix: composer voice notes share the sender's per-room
// FOLDER (room share type 10 + per-user derivations) — the wav is a child
// of the mount. Fixture captured live Nov 18 (animus-lab acceptance test,
// received-shares list as animus-agent).
void TestNextcloudVoiceShareResolution() {
    const char* sharesFixture = R"([
      {"id": "14", "share_type": 10, "uid_file_owner": "petrel",
       "file_target": "/Talk/probe-1794949732.txt",
       "mimetype": "text/plain"},
      {"id": "16", "share_type": 10, "uid_file_owner": "petrel",
       "file_target": "/Talk/tts-9536e16ca1.wav",
       "mimetype": "audio/wav"},
      {"id": "21", "share_type": 10, "uid_file_owner": "Melvin Sommer",
       "file_target": "/Talk/animus-lab-xe86d93n/Melvin-Melvin Sommer",
       "mimetype": "httpd/unix-directory"}
    ])";
    Json::Value shares = channel_detail::ParseJson(sharesFixture);

    // Composer voice note (Nov 18 acceptance): only the folder mount can
    // serve it — resolution must descend into the mount.
    const std::string voiceWav =
        "Voice message 2026-10-03 15-00-55 (animus-lab).wav";
    std::vector<std::string> targets =
        NextcloudAdapter::ResolveShareGetTargets(shares, voiceWav);
    Assert(targets.size() == 1,
           "folder share must resolve via child path, got "
           + std::to_string(targets.size()) + " targets");
    Assert(targets[0] ==
               "/Talk/animus-lab-xe86d93n/Melvin-Melvin Sommer/" + voiceWav,
           "child path must be mount + file name, got: " + targets[0]);

    // Direct file share: basename match outranks folder children
    // (petrel's TTS notes). The folder mount still offers a fallback
    // child candidate — fetched only if the direct GET fails (share
    // propagation races), so order is the contract, not count.
    targets = NextcloudAdapter::ResolveShareGetTargets(
        shares, "tts-9536e16ca1.wav");
    Assert(targets.size() == 2
               && targets[0] == "/Talk/tts-9536e16ca1.wav"
               && targets[1] == "/Talk/animus-lab-xe86d93n/"
                                "Melvin-Melvin Sommer/tts-9536e16ca1.wav",
           "direct file share must resolve by basename, ranked first");

    // Both shapes at once: direct target first, folder child after.
    Json::Value both = shares;
    both[1]["file_target"] = "/Talk/" + voiceWav;
    both[1]["mimetype"] = "audio/wav";
    targets = NextcloudAdapter::ResolveShareGetTargets(both, voiceWav);
    Assert(targets.size() == 2 && targets[0] == "/Talk/" + voiceWav,
           "direct match must outrank folder child, got "
           + std::to_string(targets.size()) + " targets");
}

// #328: tool-submission default + migration pin resolution (metadata >
// config delivery_mode > default false) and allowlist acceptance.
void TestDeliveryModeResolution() {
    // delivery_mode must pass the strict nextcloud allowlist.
    std::string err;
    Json::Value nc;
    nc["server_url"] = "https://nextcloud.example.com";
    nc["username"] = "agent";
    nc["app_password"] = "app-tok";
    nc["watch_tokens"] = "d7vv2vaa";
    nc["delivery_mode"] = "auto";
    Assert(ChannelManager::ValidateConfig("nextcloud", nc, &err),
           "delivery_mode must pass the nextcloud allowlist: " + err);

    HttpClient http;
    ChannelManager manager(http, nullptr, {}, {});

    // 1. #328 default: no pin, no metadata -> tool submission.
    Assert(!manager.ResolveAutoDelivery("main", "{}"),
           "default must be tool delivery");

    // 2. Channel pin auto -> legacy auto.
    ChannelState st;
    st.name = "main";
    st.type = "irc";
    st.enabled = false;
    st.config = Json::Value(Json::objectValue);
    st.config["host"] = "irc.example.com";
    st.config["nick"] = "seat";
    st.config["agent_id"] = "seat";
    st.config["delivery_mode"] = "auto";
    err.clear();
    Assert(manager.CreateChannel(st, &err), "create should succeed: " + err);
    Assert(manager.ResolveAutoDelivery("main", "{}"),
           "delivery_mode=auto pin must resolve auto");

    // 3. Metadata tool overrides the pin.
    Assert(!manager.ResolveAutoDelivery("main", R"({"delivery":"tool"})"),
           "metadata tool must override the config pin");

    // 4. Metadata auto overrides channel absence.
    Assert(manager.ResolveAutoDelivery("nosuch", R"({"delivery":"auto"})"),
           "metadata auto must resolve auto without a channel");

    // 5. Garbage metadata falls through to the config pin.
    Assert(manager.ResolveAutoDelivery("main", "not-json"),
           "garbage metadata must fall back to the config pin");
}

} // namespace

int main() {
    TestMadeUpTypeWithoutImplementationWarns();
    TestPluginBackedTypeWithPluginRegisteredIsQuiet();
    TestPluginBackedTypeWithPluginAbsentWarns();
    TestProbelessManagerWarnsOnUnknownType();
    TestChannelConfigSecretStrip();
#ifdef ANIMUS_WITH_CALLS
    TestCallsRelaySecretsSurviveReload();
#endif
    TestNextcloudConfigAllowlist();
    TestNextcloudVoiceDetection();
    TestNextcloudVoiceShareResolution();
    TestDeliveryModeResolution();
    TestSocialPollTypeIsMattermostOnly();
    TestSocialPollCycleDispatchesDirectAndAddressed();
    TestSocialPollCycleHonoursTheSwitches();
    TestSocialPollListenChannelsThenSweep();
    TestSocialPollBackoffAndRecovery();
    TestSocialPollPartialSweepIsNotAFailure();
    TestSocialPollLaneWithoutPollAndBadResults();
    TestSocialPollLoopRunsWithTheChannel();
    TestSocialPollChannelConfigSurvivesRegistration();

    if (g_failures == 0) {
        std::cout << "ChannelManagerTests: ALL PASSED\n";
        return 0;
    }
    std::cout << "ChannelManagerTests: " << g_failures << " FAILURE(S)\n";
    return 1;
}
