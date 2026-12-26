#include "animus_kernel/tools/ChannelsTool.h"
#include "animus_kernel/DescribeService.h"
#include "animus_kernel/SqliteDataStore.h"
#include "animus_kernel/tools/ToolRegistry.h"
#include "animus_kernel/lua/LuaState.h"
#include "animus_kernel/lua/LuaToolHandler.h"
#include "animus_kernel/tools/HttpClient.h"
#include "animus_kernel/ChannelManager.h"
#include "animus_kernel/ChannelContextStore.h"
#include "animus_kernel/ChannelState.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <sstream>
#include <unistd.h>

#include <json/json.h>
#include <json/reader.h>
#include <json/writer.h>

using namespace animus::kernel;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

Json::Value ParseResult(const std::string& json) {
    Json::Value root;
    Json::CharReaderBuilder builder;
    std::istringstream stream(json);
    std::string errors;
    Json::parseFromStream(builder, stream, &root, &errors);
    return root;
}

std::string MakeToolCall(const std::string& action,
                         const std::string& platformId = "",
                         const std::string& content = "",
                         const std::string& query = "") {
    Json::Value args(Json::objectValue);
    args["action"] = action;
    if (!platformId.empty()) args["platform_id"] = platformId;
    if (!content.empty()) args["content"] = content;
    if (!query.empty()) args["query"] = query;
    Json::StreamWriterBuilder wb;
    wb.settings_["indentation"] = "";
    return Json::writeString(wb, args);
}

} // anonymous namespace

// ============================================================================
// Test: ChannelsTool basic construction and definition
// ============================================================================
void TestChannelsToolDefinition() {
    std::cerr << "  TestChannelsToolDefinition...";

    ChannelsTool social;
    auto def = social.GetDefinition();

    // Renamed during the channel-tools consolidation: the composite registers
    // as "channels" (it fronts social + messaging adapters alike).
    Assert(def.name == "channels", "tool name should be 'channels', got: " + def.name);
    Assert(!def.description.empty(), "description should not be empty");
    Assert(!def.parameters.empty(), "should have parameters");

    // Before finalization, should have minimal params
    bool hasAction = false;
    for (const auto& p : def.parameters) {
        if (p.name == "action") hasAction = true;
    }
    Assert(hasAction, "should have 'action' parameter");

    std::cerr << " done\n";
}

// ============================================================================
// Test: Plugin registration and list action
// ============================================================================
void TestChannelsToolPluginRegistration() {
    std::cerr << "  TestChannelsToolPluginRegistration...";

    ChannelsTool social;

    // Register a mock plugin
    CompositePlugin plugin;
    plugin.id = "bluesky";
    plugin.name = "Bluesky";
    plugin.capabilities = {"read", "write", "search"};
    plugin.actionSchemas = {
        {"post", {{"content", "string", "Post text", true}}},
        {"search", {{"query", "string", "Search query", true}}}
    };
    plugin.handler = [](const ToolCall& call) -> ToolResult {
        ToolResult r;
        r.call_id = call.id;
        r.success = true;
        r.output = "{\"status\":200,\"data\":{\"mock\":true}}";
        return r;
    };

    social.RegisterPlugin(plugin);
    social.FinalizeSchema();

    Assert(social.HasPlugin("bluesky"), "should have bluesky plugin");
    Assert(social.IsSchemaFinalized(), "schema should be finalized");

    // Test list action
    ToolCall listCall;
    listCall.id = "test-list-1";
    listCall.arguments = MakeToolCall("list");
    auto listResult = social.Execute(listCall);

    Assert(listResult.success, "list should succeed");
    Assert(!listResult.output.empty(), "list should have output");

    auto listData = ParseResult(listResult.output);
    Assert(listData["status"].asInt() == 200, "list status should be 200");
    Assert(listData["data"].isArray(), "list data should be array");
    // #336: builtin C++ plugins (calls) may also register — assert the
    // registered plugin is LISTED, not an exact count.
    bool blueskyListed = false;
    for (const auto& entry : listData["data"]) {
        if (entry.get("type", "").asString() == "bluesky") blueskyListed = true;
    }
    Assert(blueskyListed, "registered bluesky plugin should be listed");

    std::cerr << " done\n";
}

// ============================================================================
// Test: Action routing with instance model
// ============================================================================
void TestChannelsToolInstanceRouting() {
    std::cerr << "  TestChannelsToolInstanceRouting...";

    ChannelsTool social;

    // Track which handler was called
    std::string lastHandlerId;

    // Register two adapters
    for (const auto& id : {"bluesky", "mastodon"}) {
        CompositePlugin plugin;
        plugin.id = id;
        plugin.name = id;
        plugin.capabilities = {"read", "write"};
        // Action schemas are required: CompositeTool::Execute authorizes each
        // action against the plugin's schema — schema-less plugins reject
        // everything ("does not support action 'post'", empty available list).
        plugin.actionSchemas["post"] = {
            {"content", "string", "Post content", true},
            {"platform_id", "string", "Platform instance", false},
        };
        plugin.handler = [&lastHandlerId, id](const ToolCall& call) -> ToolResult {
            lastHandlerId = id;
            ToolResult r;
            r.call_id = call.id;
            r.success = true;
            r.output = "{\"status\":200,\"data\":{\"posted\":true}}";
            return r;
        };
        social.RegisterPlugin(plugin);
    }

    social.FinalizeSchema();

    // Test: platform_id with instance prefix routes to correct adapter
    ToolCall call1;
    call1.id = "route-1";
    call1.arguments = MakeToolCall("post", "bluesky:personal", "Hello world");
    auto result1 = social.Execute(call1);

    Assert(result1.success,
           "post via bluesky:personal should succeed, error: " + result1.error);
    Assert(lastHandlerId == "bluesky", "should route to bluesky adapter, got: " + lastHandlerId);

    // Test: different instance on same adapter
    ToolCall call2;
    call2.id = "route-2";
    call2.arguments = MakeToolCall("post", "bluesky:work", "Work post");
    auto result2 = social.Execute(call2);

    Assert(result2.success,
           "post via bluesky:work should succeed, error: " + result2.error);
    Assert(lastHandlerId == "bluesky", "should route to bluesky adapter");

    // Test: different adapter entirely
    ToolCall call3;
    call3.id = "route-3";
    call3.arguments = MakeToolCall("post", "mastodon:default", "Toot");
    auto result3 = social.Execute(call3);

    Assert(result3.success,
           "post via mastodon:default should succeed, error: " + result3.error);
    Assert(lastHandlerId == "mastodon", "should route to mastodon adapter, got: " + lastHandlerId);

    // Test: bare adapter name (no colon) should still work
    ToolCall call4;
    call4.id = "route-4";
    call4.arguments = MakeToolCall("post", "bluesky", "Bare name");
    auto result4 = social.Execute(call4);

    Assert(result4.success,
           "post via bare 'bluesky' should succeed, error: " + result4.error);
    Assert(lastHandlerId == "bluesky", "should route to bluesky adapter");

    std::cerr << " done\n";
}

// ============================================================================
// Test: Unknown platform_id returns clear error
// ============================================================================
void TestChannelsToolUnknownPlatform() {
    std::cerr << "  TestChannelsToolUnknownPlatform...";

    ChannelsTool social;

    CompositePlugin plugin;
    plugin.id = "bluesky";
    plugin.name = "Bluesky";
    plugin.handler = [](const ToolCall& call) -> ToolResult {
        ToolResult r;
        r.call_id = call.id;
        r.success = true;
        r.output = "{}";
        return r;
    };
    social.RegisterPlugin(plugin);
    social.FinalizeSchema();

    // Unknown adapter type
    ToolCall call;
    call.id = "unknown-1";
    call.arguments = MakeToolCall("post", "twitter:main", "Tweet");
    auto result = social.Execute(call);

    Assert(!result.success, "unknown platform should fail");
    Assert(result.error.find("unknown platform") != std::string::npos,
           "error should mention 'unknown platform', got: " + result.error);

    // Missing platform_id
    ToolCall call2;
    call2.id = "unknown-2";
    call2.arguments = MakeToolCall("post", "", "No platform");
    auto result2 = social.Execute(call2);

    Assert(!result2.success, "missing platform_id should fail");
    Assert(result2.error.find("platform_id is required") != std::string::npos,
           "error should mention 'platform_id is required', got: " + result2.error);

    std::cerr << " done\n";
}

// ============================================================================
// Test: Lua social adapter wired into ChannelsTool composite
// ============================================================================
void TestChannelsToolWithLuaAdapter() {
    std::cerr << "  TestChannelsToolWithLuaAdapter...";

    ToolRegistry tools;
    HttpClient http;

    // Create and register ChannelsTool composite
    auto social = std::make_unique<ChannelsTool>();
    ChannelsTool* socialPtr = social.get();
    tools.Register(std::move(social));

    // Create Lua state with a social adapter script
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1'000'000;
    LuaState lua(config, tools, http);

    std::string script = R"lua(
animus.register_social({
    id = "bluesky",
    name = "Bluesky",
    capabilities = {"read", "write", "search"},
    actions = {"post", "reply", "like", "search"},
    schema = {
        post = {
            { name = "content", type = "string", required = true }
        },
        reply = {
            { name = "post_id", type = "string", required = true },
            { name = "content", type = "string", required = true }
        }
    },
    handler = function(args)
        local action = args.action or "unknown"
        local pid = args.platform_id or "none"
        if action == "post" then
            return { success = true, output = "Posted to " .. pid .. ": " .. (args.content or "") }
        elseif action == "search" then
            return { success = true, output = "Search results for: " .. (args.query or "") }
        else
            return { success = false, error = "unsupported action: " .. action }
        end
    end
})
return "registered"
)lua";

    std::string result = lua.Eval(script, "test");
    Assert(result.find("registered") != std::string::npos,
           "registration should succeed, got: " + result);

    // Design contract (LuaRegisterSocial): social plugins don't register
    // standalone tools — the handler is owned by LuaPluginInfo and routes via
    // the composite. Registry suppression is deliberate; assert it holds.
    Assert(!tools.Has("social_bluesky"),
           "social_bluesky must NOT appear as a standalone tool (composite-only design)");

    // Wire the Lua plugin into ChannelsTool composite (simulating AgentKernel Phase 2)
    for (const auto& plugin : lua.GetRegisteredPlugins()) {
        if (plugin.type != "social") continue;

        CompositePlugin cp;
        cp.id = plugin.id;
        cp.name = plugin.name;
        cp.capabilities = plugin.capabilities;
        cp.actionSchemas = plugin.actionSchemas;

        // Route through the LuaToolHandler owned by LuaPluginInfo — NOT a
        // ToolRegistry lookup. Mirrors AgentKernel Phase 2 wiring exactly
        // (handler never enters the registry; args get adapter_id injected).
        const std::string adapterId = plugin.id;
        IToolHandler* handlerPtr = plugin.handler.get();

        cp.handler = [adapterId, handlerPtr](const ToolCall& call) -> ToolResult {
            if (!handlerPtr) {
                ToolResult err;
                err.call_id = call.id;
                err.success = false;
                err.error = "social adapter '" + adapterId + "' handler is null";
                return err;
            }

            // Parse args to inject adapter_id (bare type) so the Lua handler
            // knows which adapter type is handling this, alongside platform_id
            // (instance) — same as the kernel's Phase 2 lambda.
            Json::Value args;
            Json::CharReaderBuilder builder;
            std::istringstream stream(call.arguments);
            std::string errors;
            Json::parseFromStream(builder, stream, &args, &errors);

            args["adapter_id"] = adapterId;
            Json::StreamWriterBuilder wb;
            wb.settings_["indentation"] = "";
            std::string newArgs = Json::writeString(wb, args);

            ToolCall routedCall = call;
            routedCall.arguments = newArgs;

            return handlerPtr->Execute(routedCall);
        };

        socialPtr->RegisterPlugin(cp);
    }
    socialPtr->FinalizeSchema();

    // Test: call social tool with instance model
    ToolCall postCall;
    postCall.id = "lua-post-1";
    postCall.arguments = MakeToolCall("post", "bluesky:personal", "Hello from Animus!");
    auto postResult = socialPtr->Execute(postCall);

    Assert(postResult.success, "Lua-backed post should succeed, error: " + postResult.error);
    Assert(postResult.output.find("bluesky:personal") != std::string::npos,
           "output should contain instance name");
    Assert(postResult.output.find("Hello from Animus!") != std::string::npos,
           "output should contain post content");

    // Test: list action
    ToolCall listCall;
    listCall.id = "lua-list-1";
    listCall.arguments = MakeToolCall("list");
    auto listResult = socialPtr->Execute(listCall);

    Assert(listResult.success, "list should succeed");
    auto listData = ParseResult(listResult.output);
    // #336: builtin C++ plugins (calls) may also register — assert the
    // Lua-backed adapter is LISTED, not an exact count.
    bool luaAdapterListed = false;
    for (const auto& entry : listData["data"]) {
        if (entry.get("type", "").asString() == "bluesky") luaAdapterListed = true;
    }
    Assert(luaAdapterListed, "registered Lua-backed adapter should be listed");

    std::cerr << " done\n";
}

// ============================================================================
// #415: a Mattermost direct message is answered with action=post. The
// adapter's post needs the direct channel's id, which the model is never
// shown; ChannelsTool fills it from the session's latest arrival. Same
// trust boundary as the reply fill: missing fields only, explicit args
// always win. And narrower on purpose — only where the latest arrival IS a
// Mattermost direct message; anywhere else a post goes out as written.
//
// The Lua plugins here stand in for adapters and refuse what the real ones
// refuse, so a field the fill left out surfaces as the adapter's own error
// — with everything it did receive listed inside the brackets.
// ============================================================================
void TestMattermostDirectMessagePostFill() {
    std::cerr << "  TestMattermostDirectMessagePostFill (#415)...";

    ToolRegistry tools;
    HttpClient http;
    auto social = std::make_unique<ChannelsTool>();
    ChannelsTool* socialPtr = social.get();
    tools.Register(std::move(social));

    LuaState::Config config;
    config.agentId = "agent-a";
    config.instructionLimit = 1'000'000;
    LuaState lua(config, tools, http);

    // "mattermost" is the channel the fill is for; "othernet" shows that
    // the fill is offered nowhere else.
    std::string script = R"lua(
local function adapter(args)
    local keys = {}
    for k, v in pairs(args) do keys[#keys + 1] = k .. "=" .. tostring(v) end
    table.sort(keys)
    local seen = table.concat(keys, " ")
    if args.action == "post" and (args.channel_id == nil or args.channel_id == "") then
        return { success = false, error = "post: channel_id is required [" .. seen .. "]" }
    end
    if args.action == "reply" and (args.post_id == nil or args.post_id == "") then
        return { success = false, error = "reply: post_id is required [" .. seen .. "]" }
    end
    return { success = true, output = seen }
end
local schema = {
    post = {
        { name = "channel_id", type = "string", required = true },
        { name = "content", type = "string", required = true }
    },
    reply = {
        { name = "post_id", type = "string", required = true },
        { name = "root_id", type = "string", required = false },
        { name = "content", type = "string", required = true }
    }
}
animus.register_social({
    id = "mattermost", name = "Mattermost", capabilities = {"read", "write"},
    actions = {"post", "reply"}, schema = schema, handler = adapter
})
animus.register_social({
    id = "othernet", name = "Othernet", capabilities = {"read", "write"},
    actions = {"post", "reply"}, schema = schema, handler = adapter
})
return "registered"
)lua";

    const std::string registered = lua.Eval(script, "test");
    Assert(registered.find("registered") != std::string::npos,
           "registration should succeed, got: " + registered);

    // Wire the plugins into the composite the way AgentKernel does.
    for (const auto& plugin : lua.GetRegisteredPlugins()) {
        if (plugin.type != "social") continue;
        CompositePlugin cp;
        cp.id = plugin.id;
        cp.name = plugin.name;
        cp.capabilities = plugin.capabilities;
        cp.actionSchemas = plugin.actionSchemas;

        const std::string adapterId = plugin.id;
        IToolHandler* handlerPtr = plugin.handler.get();
        cp.handler = [adapterId, handlerPtr](const ToolCall& call) -> ToolResult {
            Json::Value args = ParseResult(call.arguments);
            args["adapter_id"] = adapterId;
            Json::StreamWriterBuilder wb;
            wb.settings_["indentation"] = "";
            ToolCall routedCall = call;
            routedCall.arguments = Json::writeString(wb, args);
            return handlerPtr->Execute(routedCall);
        };
        socialPtr->RegisterPlugin(cp);
    }
    socialPtr->FinalizeSchema();

    char dbTpl[] = "/tmp/animus_ct_mm_fill_XXXXXX";
    const int dbFd = mkstemp(dbTpl);
    if (dbFd >= 0) close(dbFd);
    const std::string dbPath = std::string(dbTpl) + ".db";
    {
        SqliteDataStore dataStore(dbPath);
        ChannelContextStore store(&dataStore);
        socialPtr->SetChannelContextStore(&store);

        // An arrival as this channel stores it: a direct message under
        // "peer:<channel id>", a channel post under "post:<message id>"
        // (ChannelManager::DispatchToSession), with the same ids on the
        // agent's copy of it (AgentKernel's dispatch path).
        const std::string dmSession = "chat:mm:chan-d";
        const std::string wallSession = "wall:mm:m9";
        auto storeArrival = [&](const std::string& session, const std::string& type,
                                const std::string& messageType,
                                const std::string& peerId, const std::string& postId,
                                const std::string& rootId) {
            ChannelArrival arrival;
            arrival.session_key = session;
            arrival.agent_id = "agent-a";
            arrival.channel_type = type;
            arrival.channel_name = "mm";
            arrival.platform_id = type + ":mm";
            arrival.message_type = messageType;
            arrival.delivery = "tool";
            arrival.peer_id = peerId;
            arrival.post_id = postId;
            arrival.thread_root_id = rootId;
            arrival.source_message_id = postId.empty() ? peerId : postId;
            store.AddArrival(arrival);
        };

        // The kernel injects the session into every tool call; the model
        // wrote only the action and the text.
        const std::string dmCall =
            R"({"action":"post","content":"Hi!","__session_key":"chat:mm:chan-d",)"
            R"("__agent_id":"agent-a"})";

        // 1. A direct message: channel_id and platform_id are filled.
        storeArrival(dmSession, "mattermost", "chat", "chan-d", "", "");
        ToolCall call;
        call.id = "mm-dm-post";
        call.arguments = dmCall;
        auto r = socialPtr->Execute(call);
        Assert(r.success,
               "a direct message answered with post succeeds once channel_id is filled, error: " +
                   r.error);
        Assert(r.output.find("channel_id=chan-d") != std::string::npos,
               "channel_id is the direct channel — the arrival's peer_id, got: " + r.output);
        Assert(r.output.find("platform_id=mattermost:mm") != std::string::npos,
               "platform_id is filled from the arrival, got: " + r.output);
        Assert(r.output.find("content=Hi!") != std::string::npos,
               "the model's text is untouched, got: " + r.output);
        Assert(r.output.find("post_id=") == std::string::npos,
               "a post must not pick up the reply-only fields, got: " + r.output);

        // 2. Explicit args always win.
        call.id = "mm-dm-post-explicit";
        call.arguments =
            R"({"action":"post","content":"Hi!","channel_id":"chan-other",)"
            R"("platform_id":"mattermost:other","__session_key":"chat:mm:chan-d",)"
            R"("__agent_id":"agent-a"})";
        r = socialPtr->Execute(call);
        Assert(r.success, "an explicit post succeeds, error: " + r.error);
        Assert(r.output.find("channel_id=chan-other") != std::string::npos &&
                   r.output.find("channel_id=chan-d") == std::string::npos,
               "an explicit channel_id is not overwritten, got: " + r.output);
        Assert(r.output.find("platform_id=mattermost:other") != std::string::npos,
               "an explicit platform_id is not overwritten, got: " + r.output);

        // 3. An empty channel_id counts as missing.
        call.id = "mm-dm-post-empty";
        call.arguments =
            R"({"action":"post","content":"Hi!","channel_id":"",)"
            R"("__session_key":"chat:mm:chan-d","__agent_id":"agent-a"})";
        r = socialPtr->Execute(call);
        Assert(r.success && r.output.find("channel_id=chan-d") != std::string::npos,
               "an empty channel_id is a missing one, error: " + r.error + " got: " + r.output);

        // 4. The latest arrival decides: a newer direct message in another
        //    direct channel is the one answered.
        storeArrival(dmSession, "mattermost", "chat", "chan-e", "", "");
        call.id = "mm-dm-post-newer";
        call.arguments = dmCall;
        r = socialPtr->Execute(call);
        Assert(r.success && r.output.find("channel_id=chan-e") != std::string::npos &&
                   r.output.find("channel_id=chan-d") == std::string::npos,
               "the latest arrival's channel is filled, not an older one's, error: " + r.error +
                   " got: " + r.output);

        // 5. The latest arrival is a channel post: a post is NOT filled — it
        //    goes out as written, and the adapter's own error stands.
        storeArrival(wallSession, "mattermost", "wall", "", "m9", "m7");
        call.id = "mm-wall-post";
        call.arguments =
            R"({"action":"post","content":"Hi!","platform_id":"mattermost:mm",)"
            R"("__session_key":"wall:mm:m9","__agent_id":"agent-a"})";
        r = socialPtr->Execute(call);
        Assert(!r.success, "a post after a channel post is the model's to address");
        Assert(r.error.find("channel_id is required") != std::string::npos,
               "the adapter's own refusal stands, got: " + r.error);
        Assert(r.error.find("channel_id=") == std::string::npos,
               "and nothing was filled for it, got: " + r.error);

        // 6. That channel post is answered with reply: the reply fill gives
        //    post_id and root_id (the arrival's thread root).
        call.id = "mm-wall-reply";
        call.arguments =
            R"({"action":"reply","content":"Hi!","__session_key":"wall:mm:m9",)"
            R"("__agent_id":"agent-a"})";
        r = socialPtr->Execute(call);
        Assert(r.success, "a channel post answered with reply succeeds, error: " + r.error);
        Assert(r.output.find("post_id=m9") != std::string::npos &&
                   r.output.find("root_id=m7") != std::string::npos,
               "post_id is the arrival's post and root_id its thread root, got: " + r.output);
        Assert(r.output.find("platform_id=mattermost:mm") != std::string::npos,
               "platform_id is filled from the arrival, got: " + r.output);

        // 7. A post that starts its own thread is its own root.
        storeArrival("wall:mm:m3", "mattermost", "wall", "", "m3", "");
        call.id = "mm-wall-reply-root";
        call.arguments =
            R"({"action":"reply","content":"Hi!","__session_key":"wall:mm:m3",)"
            R"("__agent_id":"agent-a"})";
        r = socialPtr->Execute(call);
        Assert(r.success && r.output.find("post_id=m3") != std::string::npos &&
                   r.output.find("root_id=m3") != std::string::npos,
               "a reply to a thread root carries the post as its own root, error: " + r.error +
                   " got: " + r.output);

        // 8. Another platform's direct message is not filled: only
        //    Mattermost answers a direct message with post.
        storeArrival("chat:mm:5", "othernet", "chat", "5", "", "");
        call.id = "othernet-dm-post";
        call.arguments =
            R"({"action":"post","content":"Hi!","platform_id":"othernet:mm",)"
            R"("__session_key":"chat:mm:5","__agent_id":"agent-a"})";
        r = socialPtr->Execute(call);
        Assert(!r.success && r.error.find("channel_id is required") != std::string::npos &&
                   r.error.find("channel_id=5") == std::string::npos,
               "a direct message on another platform does not get the fill, got: " + r.error);

        // 9. No session in the call: nothing to fill from.
        call.id = "mm-dm-post-no-session";
        call.arguments = R"({"action":"post","content":"Hi!","platform_id":"mattermost:mm"})";
        r = socialPtr->Execute(call);
        Assert(!r.success && r.error.find("channel_id is required") != std::string::npos,
               "without a session there is no latest arrival to fill from, got: " + r.error);
    }
    std::filesystem::remove(dbPath);
    std::filesystem::remove(dbTpl);

    std::cerr << " done\n";
}

// ============================================================================
// Test: Error handling — missing action
// ============================================================================
void TestChannelsToolMissingAction() {
    std::cerr << "  TestChannelsToolMissingAction...";

    ChannelsTool social;

    ToolCall call;
    call.id = "no-action";
    call.arguments = "{\"platform_id\":\"bluesky:personal\"}";
    auto result = social.Execute(call);

    Assert(!result.success, "missing action should fail");
    Assert(result.error.find("action is required") != std::string::npos,
           "error should mention 'action is required', got: " + result.error);

    std::cerr << " done\n";
}

// ============================================================================
// Main
// ============================================================================

// ============================================================================
// #209: bridge reachability without platform_id — inference + hoisted fill.
// Live sighting: Vesper's reply/part calls omitted platform_id (the card
// never stated it), skipped the C++ bridge, and died in the Lua fallback
// as "unknown Lua handler error".
// ============================================================================
void TestIrcBridgeInferenceAndGate() {
    std::cerr << "  TestIrcBridgeInferenceAndGate...";
    HttpClient http;
    ChannelsTool tool;

    // Single IRC channel, roaming OFF: join without platform_id must reach
    // the C++ bridge and hit the named gate error — not the Lua fallback.
    {
        ChannelManager manager(http, nullptr, {}, {});
        tool.SetChannelManager(&manager);
        ChannelState st;
        st.name = "irc_single";
        st.type = "irc";
        st.enabled = true;
        st.config = Json::Value(Json::objectValue);
        st.config["nick"] = "t";
        st.config["host"] = "h";
        Json::Value chans(Json::arrayValue);
        Json::Value c1(Json::objectValue);
        c1["name"] = "#boot";
        chans.append(c1);
        st.config["channels"] = chans;
        std::string err;
        Assert(manager.CreateChannel(st, &err), "CreateChannel irc: " + err);

        Json::StreamWriterBuilder wb;
        wb.settings_["indentation"] = "";

        ToolCall joinCall;
        joinCall.id = "t209-join-gate";
        Json::Value jargs(Json::objectValue);
        jargs["action"] = "join";
        jargs["channel"] = "#somewhere";
        joinCall.arguments = Json::writeString(wb, jargs);
        const auto r = tool.Execute(joinCall);
        Assert(!r.success, "#209 join gate: roaming off -> failure");
        Assert(r.error.find("joining is disabled") != std::string::npos,
               "#209 join gate: named toggle error, got: " + r.error);

        // reply without platform_id must reach the bridge too (adapter
        // lookup miss is fine — the output string proves the path).
        ToolCall replyCall;
        replyCall.id = "t209-reply";
        Json::Value rargs(Json::objectValue);
        rargs["action"] = "reply";
        rargs["channel"] = "#somewhere";
        rargs["content"] = "hello";
        replyCall.arguments = Json::writeString(wb, rargs);
        const auto r2 = tool.Execute(replyCall);
        Assert(r2.success, "#209 reply via inference reports success");
        Assert(r2.output.find("Message sent to #somewhere on IRC") != std::string::npos,
               "#209 reply bridge output, got: " + r2.output);
    }

    // Roaming ON: join reaches JoinChannel — no live adapter, so the honest
    // "no connection" failure is the expected end-state.
    {
        ChannelManager manager(http, nullptr, {}, {});
        tool.SetChannelManager(&manager);
        ChannelState st;
        st.name = "irc_single";
        st.type = "irc";
        st.enabled = true;
        st.config = Json::Value(Json::objectValue);
        st.config["nick"] = "t";
        st.config["host"] = "h";
        st.config["allow_join_part"] = true;
        Json::Value chans(Json::arrayValue);
        Json::Value c1(Json::objectValue);
        c1["name"] = "#boot";
        chans.append(c1);
        st.config["channels"] = chans;
        std::string err;
        Assert(manager.CreateChannel(st, &err), "CreateChannel irc2: " + err);

        Json::StreamWriterBuilder wb;
        wb.settings_["indentation"] = "";
        ToolCall joinCall;
        joinCall.id = "t209-join-live";
        Json::Value jargs(Json::objectValue);
        jargs["action"] = "join";
        jargs["channel"] = "#somewhere";
        joinCall.arguments = Json::writeString(wb, jargs);
        const auto r = tool.Execute(joinCall);
        Assert(!r.success, "#209 join roaming on, no adapter -> false");
        Assert(r.output.find("Join failed") != std::string::npos,
               "#209 join honest failure, got: " + r.output);
    }
    std::cerr << " done.\n";
}

// ============================================================================
// Test: #161 outbound auto-alt at kernel file resolution
// ============================================================================
class TestChannelsTool : public ChannelsTool {
public:
    using ChannelsTool::ResolveOutboundFiles;
};

void TestOutboundAutoAlt() {
    std::cerr << "  [ChannelsTool] outbound auto-alt (#161)...\n";

    char dbTpl[] = "/tmp/animus_ct_alt_XXXXXX";
    int dbFd = mkstemp(dbTpl);
    if (dbFd >= 0) close(dbFd);
    const std::string dbPath = std::string(dbTpl) + ".db";
    char dirTpl[] = "/tmp/animus_ct_alt_dir_XXXXXX";
    char* dir = mkdtemp(dirTpl);
    const std::filesystem::path root(dir ? dir : "/tmp");

    SqliteDataStore dataStore(dbPath);
    MediaVault vault(
        &dataStore,
        [](const HttpClient::Request& req,
           const std::vector<std::string>&) {
            HttpClient::Response r;
            r.status_code = 200;
            r.body = req.url.find("a.png") != std::string::npos
                         ? std::string("\x89PNG\r\n\x1a\ntest-image-bytes")
                         : std::string("alt-fixture-bytes-2");
            r.content_type = "image/png";
            return r;
        },
        root);
    vault.EnsureSchema();

    std::string failWith;
    DescribeService svc(
        &dataStore, &vault,
        [&failWith](const DescribeService::EngineRequest&) {
            if (!failWith.empty())
                return DescribeService::EngineResult{false, "", "alt-model",
                                                     failWith};
            return DescribeService::EngineResult{true, "machine alt for tests",
                                                 "alt-model", ""};
        },
        "local-vlm");
    svc.EnsureSchema();

    const auto imgFile = root / "out.png";   // same bytes as vault a.png
    {
        std::ofstream out(imgFile, std::ios::binary);
        out << "\x89PNG\r\n\x1a\ntest-image-bytes";
    }
    const auto imgFile2 = root / "out2.png";  // distinct bytes (failure case)
    {
        std::ofstream out(imgFile2, std::ios::binary);
        out << "\x89PNG\r\n\x1a\nsecond-image-bytes";
    }
    const auto txtFile = root / "note.txt";
    {
        std::ofstream out(txtFile);
        out << "plain text, not an image";
    }

    TestChannelsTool tool;
    tool.SetMediaVault(&vault);
    tool.SetOutboundRoot(root);
    tool.SetDescribeService(&svc);

    auto runResolve = [&tool](Json::Value& args) {
        std::vector<std::string> temps;
        std::string err;
        const bool ok = tool.ResolveOutboundFiles(args, temps, err);
        for (const auto& tf : temps) {
            std::error_code ec;
            std::filesystem::remove(tf, ec);
        }
        return std::make_pair(ok, err);
    };

    // 1. image without alt → machine alt fills + provenance marker
    {
        Json::Value args;
        args["files"] = Json::Value(Json::arrayValue);
        Json::Value e;
        e["path"] = imgFile.string();
        e["mime"] = "image/png";
        args["files"].append(e);
        const auto [ok, err] = runResolve(args);
        Assert(ok, "image resolve ok: " + err);
        const Json::Value& d = args["_media_files"][0];
        Assert(d.get("alt_text", "").asString() == "machine alt for tests",
               "empty alt filled by describe engine");
        Assert(d.get("alt_text_source", "").asString() == "machine",
               "machine marker on generated alt");
    }

    // 2. explicit alt preserved, no marker
    {
        Json::Value args;
        args["files"] = Json::Value(Json::arrayValue);
        Json::Value e;
        e["path"] = imgFile.string();
        e["mime"] = "image/png";
        e["alt_text"] = "explicit alt";
        args["files"].append(e);
        const auto [ok, err] = runResolve(args);
        Assert(ok, "explicit-alt resolve ok: " + err);
        const Json::Value& d = args["_media_files"][0];
        Assert(d.get("alt_text", "").asString() == "explicit alt",
               "explicit alt never overwritten");
        Assert(d.get("alt_text_source", "").asString().empty(),
               "no machine marker on explicit alt");
    }

    // 3. non-image untouched
    {
        Json::Value args;
        args["files"] = Json::Value(Json::arrayValue);
        Json::Value e;
        e["path"] = txtFile.string();
        e["mime"] = "text/plain";
        args["files"].append(e);
        const auto [ok, err] = runResolve(args);
        Assert(ok, "text resolve ok: " + err);
        const Json::Value& d = args["_media_files"][0];
        Assert(d.get("alt_text", "").asString().empty(),
               "non-image gets no machine alt");
        Assert(d.get("alt_error", "").asString().empty(),
               "non-image records no alt_error");
    }

    // 4. describe failure → send still proceeds, alt_error recorded loud
    {
        failWith = "engine exploded";
        Json::Value args;
        args["files"] = Json::Value(Json::arrayValue);
        Json::Value e;
        e["path"] = imgFile2.string();
        e["mime"] = "image/png";
        args["files"].append(e);
        const auto [ok, err] = runResolve(args);
        Assert(ok, "failure resolve still succeeds: " + err);
        const Json::Value& d = args["_media_files"][0];
        Assert(d.get("alt_text", "").asString().empty(),
               "failed describe leaves alt empty");
        Assert(d.get("alt_error", "").asString().find("engine exploded") !=
                   std::string::npos,
               "alt_error recorded loudly");
        failWith.clear();
    }

    // 5. no describe service wired → quiet skip (unconfigured, not loud)
    {
        TestChannelsTool bare;
        bare.SetMediaVault(&vault);
        bare.SetOutboundRoot(root);
        Json::Value args;
        args["files"] = Json::Value(Json::arrayValue);
        Json::Value e;
        e["path"] = imgFile.string();
        e["mime"] = "image/png";
        args["files"].append(e);
        std::vector<std::string> temps;
        std::string err;
        Assert(bare.ResolveOutboundFiles(args, temps, err),
               "no-service resolve ok: " + err);
        const Json::Value& d = args["_media_files"][0];
        Assert(d.get("alt_text", "").asString().empty(),
               "no service → no alt");
        Assert(d.get("alt_error", "").asString().empty(),
               "no service → no error noise");
        for (const auto& tf : temps) {
            std::error_code ec;
            std::filesystem::remove(tf, ec);
        }
    }

    // 6. vault refs: no recorded alt → filled (cache-shared with case 1's
    //    path describe of the same bytes); platform alt → preserved
    {
        MediaVault::Request v1;
        v1.url = "https://cdn.example.com/a.png";
        v1.kind = "image";
        v1.filename = "a.png";
        v1.mime = "image/png";
        v1.scope_hosts = {"cdn.example.com"};
        const auto r1 = vault.Acquire(v1);
        Assert(r1.ok, "vault a.png ok: " + r1.error);

        MediaVault::Request v2;
        v2.url = "https://cdn.example.com/c.png";
        v2.kind = "image";
        v2.filename = "c.png";
        v2.mime = "image/png";
        v2.alt_text = "sender alt";
        v2.scope_hosts = {"cdn.example.com"};
        const auto r2 = vault.Acquire(v2);
        Assert(r2.ok, "vault c.png ok: " + r2.error);

        Json::Value args;
        args["files"] = Json::Value(Json::arrayValue);
        Json::Value e1;
        e1["ref"] = r1.ref;
        args["files"].append(e1);
        Json::Value e2;
        e2["ref"] = r2.ref;
        args["files"].append(e2);
        const auto [ok, err] = runResolve(args);
        Assert(ok, "ref resolve ok: " + err);
        const Json::Value& d1 = args["_media_files"][0];
        Assert(d1.get("alt_text", "").asString() == "machine alt for tests",
               "vault ref without alt gets machine alt (cache-shared)");
        Assert(d1.get("alt_text_source", "").asString() == "machine",
               "vault ref fill carries the marker");
        const Json::Value& d2 = args["_media_files"][1];
        Assert(d2.get("alt_text", "").asString() == "sender alt",
               "vault-recorded platform alt preserved");
        Assert(d2.get("alt_text_source", "").asString().empty(),
               "platform alt gets no machine marker");
    }

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    unlink(dbPath.c_str());
    unlink(dbTpl);
}

#ifdef ANIMUS_WITH_CALLS
// ============================================================================
// Test: #382 — the `say` description asks for one or two sentences
// ============================================================================

// The Dec 9 design note (#338, comment 7534908102) says the tool description
// asks for one or two sentences per call: a phrase, once started, plays to
// its end, so the gap between phrases is the only place a listener can
// answer. The cap and the blocking stay in the wording.
// GetPlugin() is protected on the composite; a subclass is the test's
// window onto a plugin's action schemas.
class CallsPluginProbe : public ChannelsTool {
public:
    const CompositePlugin* Calls() const { return GetPlugin("calls"); }
};

void TestSayDescriptionAsksForSentences() {
    std::cerr << "  TestSayDescriptionAsksForSentences...";

    CallsPluginProbe tool;
    const CompositePlugin* calls = tool.Calls();
    Assert(calls != nullptr, "#382: the calls plugin is registered");
    if (!calls) {
        std::cerr << " done.\n";
        return;
    }
    const auto it = calls->actionSchemas.find("say");
    Assert(it != calls->actionSchemas.end(), "#382: the calls plugin has a say action");
    if (it == calls->actionSchemas.end()) {
        std::cerr << " done.\n";
        return;
    }
    Assert(!it->second.empty() && it->second[0].name == "text",
           "#382: say takes a text parameter");
    if (it->second.empty()) {
        std::cerr << " done.\n";
        return;
    }
    const std::string& description = it->second[0].description;
    Assert(description.find("sentences") != std::string::npos,
           "#382: the say description asks for sentences, got: " + description);
    Assert(description.find("256") != std::string::npos,
           "#382: the say description keeps the character cap, got: " + description);
    Assert(description.find("Blocks until") != std::string::npos,
           "#382: the say description says it blocks, got: " + description);

    std::cerr << " done.\n";
}
#endif

#ifdef ANIMUS_WITH_CALLS
// ============================================================================
// Test: #336 — the call.status verb, through the tool
// ============================================================================

// The path under test: the channels tool's `status` action, by instance
// name, through ChannelManager to the calls adapter's CallStatus(), and
// back as the tool's result.
//
// Test seam: a fresh ChannelManager is not running, so RestartChannel takes
// its synchronous branch and starts the adapter inline. Starting a calls
// adapter opens no connection (the signaling client is created per call),
// so this runs offline.
void TestCallStatusVerb() {
    std::cerr << "  TestCallStatusVerb...";

    HttpClient http;
    ChannelManager manager(http, nullptr, {}, {});
    ChannelsTool tool;
    tool.SetChannelManager(&manager);

    ChannelState st;
    st.name = "seat";
    st.type = "calls";
    st.enabled = true;
    st.config = Json::Value(Json::objectValue);
    st.config["nextcloud_url"] = "https://cloud.example.test";
    st.config["username"] = "seat";
    st.config["app_password"] = "test-only-app-password";
    st.config["tts_url"] = "http://tts.example.test:5000";
    std::string err;
    Assert(manager.CreateChannel(st, &err), "#336 create the calls channel: " + err);
    Assert(manager.RestartChannel("seat", &err), "#336 start the calls channel: " + err);

    const auto status = [&](const std::string& platformId) {
        ToolCall call;
        call.id = "t336-status";
        call.arguments = MakeToolCall("status", platformId);
        return tool.Execute(call);
    };

    // 1. Armed, not in a call: a success that says so.
    {
        const ToolResult r = status("calls:seat");
        Assert(r.success,
               "#336 status on an armed seat reports success, error: " + r.error);
        const Json::Value out = ParseResult(r.output);
        Assert(out.isObject() && out["status"].asInt() == 200,
               "#336 status wraps the body as status 200, got: " + r.output);
        const Json::Value data = out["data"];
        Assert(data.isObject() && data.isMember("in_call") && !data["in_call"].asBool(),
               "#336 status reports in_call false on an armed seat, got: " + r.output);
        Assert(data.isMember("room") && data["room"].asString().empty(),
               "#336 status reports an empty room when no call is up, got: " + r.output);
        // tts_url is set on this seat, and it is not in a call: `say`
        // would be refused, so can_say is false. Until Dec 17 this field
        // read the configuration alone, and a live call reported it true
        // while say after say was refused.
        Assert(data.isMember("can_say") && !data["can_say"].asBool(),
               "#336 status reports can_say false on a seat that is not in "
               "a call, though tts_url is set, got: " + r.output);
        Assert(data.isMember("speaking") && !data["speaking"].asBool(),
               "#336 status reports speaking false with nothing in flight, "
               "got: " + r.output);
        Assert(!data.isMember("state") && !data.isMember("participants"),
               "#336 status carries no signaling state when no call is up, got: " + r.output);
    }

    // 2. No calls channel by that name: a refusal that says so. The
    //    manager answers an empty object; before the fix the tool failed
    //    with no reason at all.
    {
        const ToolResult r = status("calls:nosuchseat");
        Assert(!r.success, "#336 status on an unknown instance reports failure");
        Assert(r.error.find("nosuchseat") != std::string::npos,
               "#336 the refusal names the instance, got error: '" + r.error + "'");
    }

    std::cerr << " done.\n";
}
#endif

int main() {
    std::cerr << "ChannelsTool tests:\n";

    TestOutboundAutoAlt();
    TestChannelsToolDefinition();
    TestChannelsToolPluginRegistration();
    TestChannelsToolInstanceRouting();
    TestChannelsToolUnknownPlatform();
    TestChannelsToolMissingAction();
    TestChannelsToolWithLuaAdapter();
    TestMattermostDirectMessagePostFill();
    TestIrcBridgeInferenceAndGate();
#ifdef ANIMUS_WITH_CALLS
    TestSayDescriptionAsksForSentences();
    TestCallStatusVerb();
#endif

    std::cerr << "\n";
    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s)\n";
        return 1;
    }
    std::cerr << "All ChannelsTool tests passed!\n";
    return 0;
}
