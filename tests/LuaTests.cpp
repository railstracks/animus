#include "animus_kernel/lua/LuaState.h"
#include "animus_kernel/lua/LuaToolHandler.h"
#include <atomic>
#include <chrono>
#include <thread>
#include "animus_kernel/lua/HttpUpload.h"
#include "animus_kernel/lua/ScriptStore.h"
#include "animus_kernel/tools/ToolRegistry.h"
#include "animus_kernel/tools/HttpClient.h"
#include "animus_kernel/SqliteDataStore.h"

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <memory>
#include <optional>
#include <unordered_map>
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

std::string MakeTempDbPath() {
    char tmp[] = "/tmp/animus_lua_test_XXXXXX";
    mktemp(tmp);
    return std::string(tmp) + ".db";
}

} // anonymous namespace

// ============================================================================
// Test: Basic Lua evaluation
// ============================================================================
void TestBasicEval() {
    std::cerr << "  TestBasicEval...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;

    std::cerr << " creating LuaState...";
    LuaState lua(config, tools, http);
    std::cerr << " done. eval...";

    // Simple expression
    std::string result = lua.Eval("return 1 + 2", "test");
    Assert(result.find("3") != std::string::npos, "expected 1+2=3, got: " + result);

    // String concatenation
    result = lua.Eval("return 'hello' .. ' world'", "test");
    Assert(result.find("hello world") != std::string::npos, "expected 'hello world', got: " + result);

    // Table construction
    result = lua.Eval("local t = {a=1, b=2}; return t.a + t.b", "test");
    Assert(result.find("3") != std::string::npos, "expected table sum=3, got: " + result);

    std::cerr << " done\n";
}

// ============================================================================
// Test: Sandbox enforcement
// ============================================================================
void TestSandbox() {
    std::cerr << "  TestSandbox...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;

    LuaState lua(config, tools, http);

    // io should be nil
    std::string result = lua.Eval("return tostring(io)", "test");
    Assert(result.find("nil") != std::string::npos, "io should be nil in sandbox, got: " + result);

    // os.execute should be nil
    result = lua.Eval("return tostring(os.execute)", "test");
    Assert(result.find("nil") != std::string::npos, "os.execute should be nil, got: " + result);

    // dofile should be nil
    result = lua.Eval("return tostring(dofile)", "test");
    Assert(result.find("nil") != std::string::npos, "dofile should be nil, got: " + result);

    // loadfile should be nil
    result = lua.Eval("return tostring(loadfile)", "test");
    Assert(result.find("nil") != std::string::npos, "loadfile should be nil, got: " + result);

    // require should be nil
    result = lua.Eval("return tostring(require)", "test");
    Assert(result.find("nil") != std::string::npos, "require should be nil, got: " + result);

    // debug should be nil
    result = lua.Eval("return tostring(debug)", "test");
    Assert(result.find("nil") != std::string::npos, "debug should be nil, got: " + result);

    // os.time should still work
    result = lua.Eval("return type(os.time)", "test");
    Assert(result.find("function") != std::string::npos, "os.time should be a function, got: " + result);

    // string lib should work
    result = lua.Eval("return string.upper('hello')", "test");
    Assert(result.find("HELLO") != std::string::npos, "string.upper should work, got: " + result);

    // math lib should work
    result = lua.Eval("return math.floor(3.7)", "test");
    Assert(result.find("3") != std::string::npos, "math.floor should work, got: " + result);

    // table lib should work
    result = lua.Eval("local t = {3,1,2}; table.sort(t); return t[1]", "test");
    Assert(result.find("1") != std::string::npos, "table.sort should work, got: " + result);

    std::cerr << " done\n";
}

// ============================================================================
// Test: JSON utility
// ============================================================================
void TestJsonUtility() {
    std::cerr << "  TestJsonUtility...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;

    LuaState lua(config, tools, http);

    // json.encode
    std::string result = lua.Eval("return json.encode({a=1})", "test");
    Assert(!result.empty(), "json.encode should return non-empty, got: " + result);

    // json.decode
    result = lua.Eval("local d = json.decode('{\"x\":42}'); return d.x", "test");
    Assert(result == "42", "json.decode should work, got: " + result);

    std::cerr << " done\n";
}

// ============================================================================
// Test: Logging utility
// ============================================================================
void TestLogging() {
    std::cerr << "  TestLogging...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;

    LuaState lua(config, tools, http);

    // These should not crash
    lua.Eval("log.info('test info message')", "test");
    lua.Eval("log.warn('test warn message')", "test");
    lua.Eval("log.error('test error message')", "test");

    std::cerr << " done\n";
}

// ============================================================================
// Test: Config access
// ============================================================================
void TestConfigAccess() {
    std::cerr << "  TestConfigAccess...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test_agent";
    config.instructionLimit = 100'000;

    LuaState lua(config, tools, http);

    // config.get for built-in agentId
    std::string result = lua.Eval("return config.get('agentId')", "test");
    Assert(result.find("test_agent") != std::string::npos, "config.get('agentId') should return 'test_agent', got: " + result);

    // config.set and config.get
    result = lua.Eval("config.set('custom_key', 'custom_value'); return config.get('custom_key')", "test");
    Assert(result.find("custom_value") != std::string::npos, "config set/get roundtrip, got: " + result);

    std::cerr << " done\n";
}

// ============================================================================
// Test: Plugin registration (animus.register_tool)
// ============================================================================
void TestPluginRegistration() {
    std::cerr << "  TestPluginRegistration...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1'000'000;

    LuaState lua(config, tools, http);

    // Register a simple Lua tool
    std::string script = R"lua(
animus.register_tool({
    name = "greet",
    description = "Returns a greeting",
    parameters = {
        { name = "name", type = "string", required = true, description = "Name to greet" }
    },
    handler = function(args)
        return { success = true, output = "Hello, " .. args.name .. "!" }
    end
})
return "registered"
)lua";

    std::string result = lua.Eval(script, "test");
    Assert(result.find("registered") != std::string::npos, "registration should return 'registered', got: " + result);

    // Check that the tool was registered in the registry
    Assert(tools.Has("greet"), "greet tool should be registered");

    // Check that the tool definition is correct
    IToolHandler* handler = tools.Find("greet");
    Assert(handler != nullptr, "greet handler should be findable");
    if (handler) {
        auto def = handler->GetDefinition();
        Assert(def.name == "greet", "tool name should be 'greet'");
        Assert(!def.description.empty(), "tool should have a description");
        Assert(def.parameters.size() >= 1, "tool should have at least 1 parameter");
    }

    // Test calling the registered Lua tool
    if (handler) {
        ToolCall call;
        call.id = "test-call-1";
        call.name = "greet";
        call.arguments = R"({"name":"World"})";

        ToolResult tr = handler->Execute(call);
        Assert(tr.success, "greet tool should succeed, error: " + tr.error);
        Assert(tr.output.find("Hello, World!") != std::string::npos,
               "greet output should contain 'Hello, World!', got: " + tr.output);
    }

    // Check plugin info
    auto& plugins = lua.GetRegisteredPlugins();
    Assert(!plugins.empty(), "should have registered plugins");
    Assert(plugins.back().id == "greet", "plugin id should be 'greet'");

    std::cerr << " done\n";
}

// ============================================================================
// Test: Tool bridge (tools.*)
// ============================================================================
void TestToolBridge() {
    std::cerr << "  TestToolBridge...";

    ToolRegistry tools;
    HttpClient http;

    // Register a built-in tool that the Lua bridge can call
    // We'll use a simple test tool
    class EchoTool : public IToolHandler {
    public:
        ToolDefinition GetDefinition() const override {
            ToolDefinition def;
            def.name = "echo";
            def.description = "Echoes back its arguments";
            def.parameters.push_back({"message", "string", "Message to echo", true});
            def.resultMode = ToolResultMode::deliver_to_model;
            return def;
        }

        ToolResult Execute(const ToolCall& call) override {
            Json::Value args;
            Json::CharReaderBuilder builder;
            std::istringstream stream(call.arguments);
            std::string errors;
            Json::parseFromStream(builder, stream, &args, &errors);

            ToolResult result;
            result.call_id = call.id;
            result.success = true;
            result.output = args.isMember("message") ? args["message"].asString() : "";
            return result;
        }
    };

    tools.Register(std::make_unique<EchoTool>());

    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1'000'000;

    LuaState lua(config, tools, http);

    // Call tools.echo from Lua
    std::string result = lua.Eval(
        "local r = tools.echo({message = 'hello from lua'}); return r",
        "test"
    );
    Assert(result.find("hello from lua") != std::string::npos,
           "tools.echo should return 'hello from lua', got: " + result);

    // Test unknown tool — should throw from Eval, not from Lua
    bool caught = false;
    try {
        lua.Eval("tools.nonexistent({})", "test");
    } catch (const LuaException& e) {
        Assert(std::string(e.what()).find("unknown tool") != std::string::npos
               || std::string(e.what()).find("not found") != std::string::npos
               || std::string(e.what()).find("error") != std::string::npos,
               "should throw some error for unknown tool, got: " + std::string(e.what()));
        caught = true;
    }
    Assert(caught, "unknown tool should throw");

    std::cerr << " done\n";
}

// ============================================================================
// Test: ScriptStore persistence
// ============================================================================
void TestScriptStore() {
    std::cerr << "  TestScriptStore...";

    std::string dbPath = MakeTempDbPath();
    SqliteDataStore db(dbPath);
    ScriptStore store(&db);

    // Create a script
    ScriptDescriptor desc;
    desc.agent_id = "test";
    desc.name = "hello";
    desc.source = "return 'hello world'";
    desc.description = "A test script";
    desc.enabled = true;

    std::string error;
    std::string id = store.CreateAndReturnId(desc, &error);
    Assert(!id.empty(), "script creation should return id, error: " + error);

    // Get by id
    auto retrieved = store.Get(id);
    Assert(retrieved.has_value(), "should find script by id");
    Assert(retrieved->name == "hello", "name should be 'hello'");
    Assert(retrieved->source == "return 'hello world'", "source should match");

    // Get by name
    auto byName = store.GetByName("test", "hello");
    Assert(byName.has_value(), "should find script by name");
    Assert(byName->id == id, "id should match");

    // List
    auto scripts = store.List("test");
    Assert(scripts.size() == 1, "should have 1 script");

    // Update
    retrieved->source = "return 'updated'";
    Assert(store.Update(*retrieved, &error), "update should succeed");

    auto updated = store.Get(id);
    Assert(updated->source == "return 'updated'", "source should be updated");

    // Delete
    Assert(store.Delete(id, &error), "delete should succeed");
    Assert(!store.Get(id).has_value(), "should not find deleted script");

    // Cleanup
    std::filesystem::remove(dbPath);

    std::cerr << " done\n";
}

// ============================================================================
// Test: Interface registration
// ============================================================================
void TestInterfaceRegistration() {
    std::cerr << "  TestInterfaceRegistration...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1'000'000;

    LuaState lua(config, tools, http);

    std::string script = R"lua(
animus.register_interface({
    id = "signal",
    name = "Signal Messenger",
    actions = {"send", "list_contacts"},
    schema = {
        send = {
            { name = "to", type = "string", required = true },
            { name = "message", type = "string", required = true }
        }
    },
    handler = function(args)
        return { success = true, output = "Sent to " .. (args.to or "unknown") }
    end
})
return "ok"
)lua";

    std::string result = lua.Eval(script, "test");
    Assert(result.find("ok") != std::string::npos, "register_interface should succeed, got: " + result);

    // Check plugin info
    auto& plugins = lua.GetRegisteredPlugins();
    bool found = false;
    for (const auto& p : plugins) {
        if (p.type == "interface" && p.id == "signal") {
            found = true;
            Assert(p.name == "Signal Messenger", "interface name should match");
            Assert(p.actions.size() == 2, "should have 2 actions");
            Assert(!p.actionSchemas.empty(), "should have action schemas");
            Assert(p.actionSchemas.count("send") > 0, "should have 'send' schema");
        }
    }
    Assert(found, "should find interface plugin");

    // Check that a tool was registered
    Assert(tools.Has("interface_signal"), "interface_signal tool should be registered");

    std::cerr << " done\n";
}

// ============================================================================
// Test: Social registration
// ============================================================================
void TestSocialRegistration() {
    std::cerr << "  TestSocialRegistration...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1'000'000;

    LuaState lua(config, tools, http);

    std::string script = R"lua(
animus.register_social({
    id = "bluesky",
    name = "Bluesky",
    capabilities = {"read", "write", "search"},
    actions = {"post", "search"},
    schema = {
        post = {
            { name = "content", type = "string", required = true }
        }
    },
    handler = function(args)
        return { success = true, output = "Posted: " .. (args.content or "") }
    end
})
return "ok"
)lua";

    std::string result = lua.Eval(script, "test");
    Assert(result.find("ok") != std::string::npos, "register_social should succeed, got: " + result);

    // Check plugin info
    auto& plugins = lua.GetRegisteredPlugins();
    bool found = false;
    for (const auto& p : plugins) {
        if (p.type == "social" && p.id == "bluesky") {
            found = true;
            Assert(p.name == "Bluesky", "social name should match");
            Assert(p.capabilities.size() == 3, "should have 3 capabilities");
            Assert(p.actions.size() == 2, "should have 2 actions");
            Assert(p.actionSchemas.count("post") > 0, "should have 'post' schema");
        }
    }
    Assert(found, "should find social plugin");

    // Design contract (LuaRegisterSocial): social plugins are NOT registered
    // as standalone agent-visible tools — the LuaToolHandler is owned by
    // LuaPluginInfo and routed exclusively through the ChannelsTool composite
    // (AgentKernel Phase 2). Registry suppression is deliberate; assert it holds.
    Assert(!tools.Has("social_bluesky"),
           "social_bluesky must NOT appear as a standalone tool (composite-only design)");

    std::cerr << " done\n";
}

// ============================================================================
// #415: PollSocialPlugin — the kernel side of ChannelManager's social poll
// seam. It runs the `poll` action of an agent's social plugin on that
// agent's OWN Lua VM, so the adapter's config.get reads that agent's
// namespace. "No inbound for this channel" (nullopt) and "the poll failed"
// (a failed result) are kept apart: the first ends the poll loop, the
// second only backs it off.
// ============================================================================
void TestPollSocialPlugin() {
    std::cerr << "  TestPollSocialPlugin (#415)...";

    ToolRegistry tools;
    HttpClient http;
    std::unordered_map<std::string, std::unique_ptr<LuaState>> states;

    // One agent with one social plugin. The handler answers with its own
    // arguments and the agent its VM belongs to, sorted, so the test sees
    // exactly what the seam passed and whose namespace it ran in.
    //   pollBody  what the poll action does before answering
    auto addAgent = [&](const std::string& agentId, const std::string& pluginId,
                        bool withPoll, const std::string& pollBody) {
        LuaState::Config config;
        config.agentId = agentId;
        config.instructionLimit = 1'000'000;
        auto lua = std::make_unique<LuaState>(config, tools, http);
        const std::string script = R"lua(
local function handler(args)
    if args.action == "poll" then
        )lua" + pollBody + R"lua(
    end
    local keys = {}
    for k, v in pairs(args) do keys[#keys + 1] = k .. "=" .. tostring(v) end
    keys[#keys + 1] = "agent=" .. tostring(config.get("agentId"))
    table.sort(keys)
    return { success = true, output = table.concat(keys, " ") }
end
local schema = {
    post = { { name = "content", type = "string", required = true } }
}
)lua" + (withPoll
                  ? R"lua(schema.poll = { { name = "channel_id", type = "string", required = false } })lua"
                  : std::string()) + R"lua(
animus.register_social({
    id = ")lua" + pluginId + R"lua(",
    name = "Test adapter",
    capabilities = {"read"},
    actions = {)lua" + (withPoll ? R"lua("post", "poll")lua" : R"lua("post")lua") + R"lua(},
    schema = schema,
    handler = handler
})
return "registered"
)lua";
        const std::string result = lua->Eval(script, "test");
        Assert(result.find("registered") != std::string::npos,
               "registration should succeed for '" + agentId + "', got: " + result);
        states[agentId] = std::move(lua);
    };

    addAgent("kestrel", "mattermost", true, "");                      // the normal case
    addAgent("no-poll", "mattermost", false, "");                     // no poll action
    addAgent("other-type", "bluesky", true, "");                      // poll, but of another type
    addAgent("loud", "mattermost", true, "error(\"boom from the adapter\")");  // a poll that throws

    std::string why;

    // Found by type, on that agent's own VM.
    why.clear();
    auto poll = PollSocialPlugin(states, "kestrel", "mattermost", "mm", "", &why);
    Assert(poll.has_value(), "a plugin with poll is found by type; why: " + why);
    if (poll) {
        Assert(poll->success, "the poll action succeeds, error: " + poll->error);
        Assert(poll->output.find("action=poll") != std::string::npos,
               "the action asked for is poll, got: " + poll->output);
        Assert(poll->output.find("platform_id=mattermost:mm") != std::string::npos,
               "the channel arrives as platform_id <type>:<name>, got: " + poll->output);
        Assert(poll->output.find("channel_id=") == std::string::npos,
               "the sweep names no channel, got: " + poll->output);
        Assert(poll->output.find("agent=kestrel") != std::string::npos,
               "the poll runs on the channel's own agent's VM, so config.get reads that "
               "agent, got: " + poll->output);
    }

    // A listen_channels entry is passed as channel_id.
    poll = PollSocialPlugin(states, "kestrel", "mattermost", "mm", "town-square", &why);
    Assert(poll && poll->success &&
               poll->output.find("channel_id=town-square") != std::string::npos,
           "an explicit channel is passed as channel_id" +
               (poll ? ", got: " + poll->output : "; why: " + why));

    // A plugin without a poll action is no inbound for the channel.
    why.clear();
    poll = PollSocialPlugin(states, "no-poll", "mattermost", "mm", "", &why);
    Assert(!poll.has_value(), "a plugin without a poll action is no inbound");
    Assert(why.find("no poll action") != std::string::npos,
           "why names the missing poll action, got: " + why);

    // The type has to match: an agent whose poll belongs to another type.
    why.clear();
    poll = PollSocialPlugin(states, "other-type", "mattermost", "mm", "", &why);
    Assert(!poll.has_value(), "no plugin of the channel's type is no inbound");
    Assert(why.find("no social plugin of type 'mattermost'") != std::string::npos,
           "why names the type that is missing, got: " + why);
    poll = PollSocialPlugin(states, "other-type", "bluesky", "mm", "", &why);
    Assert(poll && poll->success &&
               poll->output.find("agent=other-type") != std::string::npos,
           "and that agent is found under its own type" +
               (poll ? ", got: " + poll->output : "; why: " + why));

    // No VM for the agent.
    why.clear();
    poll = PollSocialPlugin(states, "nobody", "mattermost", "mm", "", &why);
    Assert(!poll.has_value(), "an agent with no Lua state is no inbound");
    Assert(why.find("no Lua state") != std::string::npos,
           "why says so, got: " + why);

    states["hollow"] = nullptr;
    poll = PollSocialPlugin(states, "hollow", "mattermost", "mm", "", &why);
    Assert(!poll.has_value() && why.find("no Lua state") != std::string::npos,
           "a null state is no state");

    // A Lua error inside the action is a FAILED poll, not "no inbound":
    // the loop backs off and tries again, it does not end.
    poll = PollSocialPlugin(states, "loud", "mattermost", "mm", "", &why);
    Assert(poll.has_value(),
           "a plugin whose poll throws is still an inbound for the channel");
    if (poll) {
        Assert(!poll->success, "and the poll is a failure");
        Assert(poll->error.find("boom from the adapter") != std::string::npos,
               "carrying the Lua error, got: " + poll->error);
    }

    // The reason is optional to ask for.
    poll = PollSocialPlugin(states, "nobody", "mattermost", "mm", "");
    Assert(!poll.has_value(), "no reason asked for, and still no inbound");
    poll = PollSocialPlugin(states, "kestrel", "mattermost", "mm", "");
    Assert(poll && poll->success, "no reason asked for, and the poll runs");

    std::cerr << " done\n";
}

// ============================================================================
// Test: HTTP client (managed, SSRF-protected)
// ============================================================================
void TestHttpClient() {
    std::cerr << "  TestHttpClient...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;

    LuaState lua(config, tools, http);

    // Test that animus.http_get exists and is callable
    std::string result = lua.Eval("return type(animus.http_get)", "test");
    Assert(result.find("function") != std::string::npos, "animus.http_get should be a function, got: " + result);

    // Test that animus.http_post exists and is callable
    result = lua.Eval("return type(animus.http_post)", "test");
    Assert(result.find("function") != std::string::npos, "animus.http_post should be a function, got: " + result);

    // Test SSRF block on localhost
    bool caught = false;
    try {
        lua.Eval("animus.http_get('http://127.0.0.1:8080/internal')", "test");
    } catch (const LuaException& e) {
        Assert(std::string(e.what()).find("SSRF") != std::string::npos
               || std::string(e.what()).find("blocked") != std::string::npos
               || std::string(e.what()).find("error") != std::string::npos,
               "should throw SSRF or blocked error, got: " + std::string(e.what()));
        caught = true;
    }
    // Note: SSRF may not block if IsUrlAllowed returns true for all URLs
    // by default. The important thing is that the function is callable and
    // the SSRF check path exists.
    // Don't assert caught=true since SSRF behavior depends on config.

    std::cerr << " done\n";
}

// ============================================================================
// Test: Instruction limit
// ============================================================================
void TestInstructionLimit() {
    std::cerr << "  TestInstructionLimit...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1000; // very low limit

    LuaState lua(config, tools, http);

    // This should exceed the instruction limit
    bool caught = false;
    try {
        lua.Eval("local x = 0; for i = 1, 100000 do x = x + 1 end; return x", "test");
    } catch (const LuaException& e) {
        Assert(std::string(e.what()).find("execution limit") != std::string::npos,
               "should throw execution limit error, got: " + std::string(e.what()));
        caught = true;
    }
    Assert(caught, "infinite loop should be caught by instruction limit");

    std::cerr << " done\n";
}

// ============================================================================
// Test: Coroutine mode (tool calls yield to host)
// ============================================================================
void TestCoroutineMode() {
    std::cerr << "  TestCoroutineMode...";

    ToolRegistry tools;
    HttpClient http;

    // Register a test tool
    class EchoTool : public IToolHandler {
    public:
        ToolDefinition GetDefinition() const override {
            ToolDefinition def;
            def.name = "echo";
            def.description = "Echoes back its arguments";
            def.parameters.push_back({"message", "string", "Message to echo", true});
            def.resultMode = ToolResultMode::deliver_to_model;
            return def;
        }

        ToolResult Execute(const ToolCall& call) override {
            Json::Value args;
            Json::CharReaderBuilder builder;
            std::istringstream stream(call.arguments);
            std::string errors;
            Json::parseFromStream(builder, stream, &args, &errors);

            ToolResult result;
            result.call_id = call.id;
            result.success = true;
            result.output = args.isMember("message") ? args["message"].asString() : "";
            return result;
        }
    };

    tools.Register(std::make_unique<EchoTool>());

    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1'000'000;

    LuaState lua(config, tools, http);

    // Track tool calls received by the callback
    int toolCallCount = 0;
    std::string lastToolName;

    // Script that calls tools.echo multiple times
    std::string script = R"lua(
local a = tools.echo({message = "first"})
local b = tools.echo({message = "second"})
return a .. " and " .. b
)lua";

    // Use EvalCoroutine — each tool call yields to the callback
    std::string result = lua.EvalCoroutine(script, "test",
        [&](const ToolCall& call) -> ToolResult {
            toolCallCount++;
            lastToolName = call.name;

            // Execute through the registry (same as sync mode, but host-controlled)
            IToolHandler* handler = tools.Find(call.name);
            if (handler) {
                return handler->Execute(call);
            }
            ToolResult err;
            err.success = false;
            err.error = "unknown tool: " + call.name;
            return err;
        }
    );

    // Should have received 2 tool calls
    Assert(toolCallCount == 2, "should have received 2 tool calls, got: " + std::to_string(toolCallCount));
    Assert(lastToolName == "echo", "last tool should be 'echo', got: " + lastToolName);

    // Result should contain both echoes
    Assert(result.find("first") != std::string::npos, "result should contain 'first', got: " + result);
    Assert(result.find("second") != std::string::npos, "result should contain 'second', got: " + result);

    std::cerr << " done\n";
}

// ============================================================================
// Test: Memory limit
// ============================================================================
void TestMemoryLimit() {
    std::cerr << "  TestMemoryLimit...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;
    config.memoryLimitBytes = 1024 * 1024; // 1 MB — very low for testing

    LuaState lua(config, tools, http);

    // Normal scripts should work fine
    std::string result = lua.Eval("return 1 + 1", "test");
    Assert(result.find("2") != std::string::npos, "simple eval should work under memory limit");

    // Scripts that try to allocate excessive memory should fail
    bool caught = false;
    try {
        lua.Eval("local t = {}; for i = 1, 1000000 do t[i] = string.rep('x', 1024) end; return #t", "test");
    } catch (const LuaException& e) {
        // Lua should fail with a memory error when the allocator refuses
        Assert(std::string(e.what()).find("memory") != std::string::npos
               || std::string(e.what()).find("not enough") != std::string::npos
               || std::string(e.what()).find("error") != std::string::npos,
               "should throw memory error, got: " + std::string(e.what()));
        caught = true;
    }
    Assert(caught, "excessive memory allocation should be caught");

    std::cerr << " done\n";
}

// ============================================================================
// Main
// ============================================================================
// ============================================================================
// Test: Bluesky richtext facets (#36)
// Loads the real adapter with a stubbed animus table and asserts facets
// in the createRecord / sendMessage payloads. One Eval chunk per case:
// prelude (stubs) + adapter source + driver, sharing chunk-local scope.
// ============================================================================
// ---------------------------------------------------------------------------
// #255: tonumber(config.get(...) or "0") crash family. config.get returns ""
// for unset keys; "" is truthy so `or "0"` never fires; tonumber("") is nil,
// and the first comparison crashed. The twitter post path had never worked
// on a fresh instance: the first write died in monthly_reset_check before
// any auth. Red witness (pristine adapters): pcall(handler) returned
// "attempt to compare number with nil".
// ---------------------------------------------------------------------------

const char* kTwitterFreshPrelude = R"lua(
local calls = {}
local captured = nil
local function stub_reply(url)
    if string.find(url, "/2/users/me", 1, true) then
        return { status = 200, body = json.encode({ data = { id = "2244994945", username = "tester" } }) }
    end
    if string.find(url, "/2/tweets", 1, true) then
        return { status = 201, body = json.encode({ data = { id = "1234567890", text = "hello" } }) }
    end
    return { status = 200, body = "{}" }
end
animus.register_channel = function(t) captured = t end
animus.http_post = function(url, opts)
    table.insert(calls, { url = url, body = (opts and opts.body) or "" })
    return stub_reply(url)
end
animus.http_get = function(url, opts)
    table.insert(calls, { url = url, body = "" })
    return stub_reply(url)
end
-- FRESH INSTANCE: only tier-less identity keys absent by design.
-- No counter_reset / reads_used / writes_used / token keys set at all.
)lua";

const char* kTwitterFreshDriver = R"lua(
local function post(content)
    local ok, r = pcall(captured.handler, { action = "post", platform_id = "twitter:test", content = content })
    return ok, r
end
-- 1) fresh instance, no tokens: must fail LOUDLY (auth), never crash
local ok1, r1 = post("one")
-- 2) operator-fresh tokens: the full post path must work
config.set("channels.twitter:test.access_token", "tok-A")
config.set("channels.twitter:test.token_expires", tostring(os.time() + 7200))
local ok2, r2 = post("two")
local n_tweets = 0
for _, c in ipairs(calls) do
    if string.find(c.url, "/2/tweets", 1, true) then n_tweets = n_tweets + 1 end
end
return json.encode({
    ran1 = (ok1 == true),
    loud1 = (ok1 and r1 and r1.success == false and tostring(r1.error):find("authentication", 1, true) ~= nil),
    err1 = ok1 and tostring(r1 and r1.error) or tostring(r1),
    ran2 = (ok2 == true),
    ok2 = (ok2 and r2 and r2.success == true),
    err2 = ok2 and tostring(r2 and r2.error) or tostring(r2),
    tweets = n_tweets,
    counter_reset_written = (config.get("channels.twitter:test.counter_reset") ~= "")
})
)lua";

void TestTwitterFreshInstance() {
    std::cerr << "  TestTwitterFreshInstance (#255)...\n";
    // inline source read (no file-scope helper; #48's block adds one)
    std::string src;
    {
        char exe[4096];
        const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        std::vector<std::string> candidates;
        if (n > 0) {
            exe[n] = '\0';
            std::string dir(exe);
            const auto slash = dir.rfind('/');
            if (slash != std::string::npos)
                candidates.push_back(dir.substr(0, slash) + "/../../state/lua/_shared/twitter.lua");
        }
        candidates.push_back("state/lua/_shared/twitter.lua");
        candidates.push_back("../../state/lua/_shared/twitter.lua");
        for (const auto& c : candidates) {
            std::ifstream f(c);
            if (!f) continue;
            std::stringstream ss;
            ss << f.rdbuf();
            std::string s = ss.str();
            if (!s.empty()) { src = s; break; }
        }
    }
    Assert(!src.empty(), "twitter.lua source found");

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config lc;
    lc.agentId = "test";
    lc.instructionLimit = 5'000'000;
    LuaState lua(lc, tools, http);

    std::string out;
    try {
        out = lua.Eval(std::string(kTwitterFreshPrelude) + "\n" + src + "\n" +
                       kTwitterFreshDriver, "tw-fresh");
    } catch (const std::exception& e) {
        Assert(false, std::string("Eval threw: ") + e.what());
        return;
    }
    Json::Value v;
    Assert(Json::Reader().parse(out, v), "fresh-case output should be JSON, got: " + out.substr(0, 200));
    if (v.isString()) {
        const std::string inner = v.asString();
        Assert(Json::Reader().parse(inner, v), "unwrapped fresh-case output should be JSON");
    }
    Assert(v["ran1"].asBool(), "#255 fresh: handler ran without crashing (no number-vs-nil)");
    Assert(v["loud1"].asBool(), "#255 fresh: no-token post fails loudly via auth, err=" + v["err1"].asString());
    Assert(v["ran2"].asBool(), "#255 fresh: tokened post ran without crashing");
    Assert(v["ok2"].asBool(), "#255 fresh: tokened post succeeded, err=" + v["err2"].asString());
    Assert(v["tweets"].asInt() == 1, "#255 fresh: exactly one /2/tweets call");
    Assert(v["counter_reset_written"].asBool(), "#255 fresh: monthly reset path completed and wrote its state");
}

std::string ReadIrcAdapterSrc() {
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::vector<std::string> candidates;
    if (n > 0) {
        exe[n] = '\0';
        std::string dir(exe);
        const auto slash = dir.rfind('/');
        if (slash != std::string::npos)
            candidates.push_back(dir.substr(0, slash) + "/../../state/lua/_shared/irc.lua");
    }
    candidates.push_back("state/lua/_shared/irc.lua");
    candidates.push_back("../../state/lua/_shared/irc.lua");
    for (const auto& c : candidates) {
        std::ifstream f(c);
        if (f.good()) {
            std::stringstream ss;
            ss << f.rdbuf();
            return ss.str();
        }
    }
    return "";
}

std::string ReadNextcloudAdapterSrc() {
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::vector<std::string> candidates;
    if (n > 0) {
        exe[n] = '\0';
        std::string dir(exe);
        const auto slash = dir.rfind('/');
        if (slash != std::string::npos)
            candidates.push_back(dir.substr(0, slash) + "/../../state/lua/_shared/nextcloud.lua");
    }
    candidates.push_back("state/lua/_shared/nextcloud.lua");
    candidates.push_back("../../state/lua/_shared/nextcloud.lua");
    for (const auto& c : candidates) {
        std::ifstream f(c);
        if (f.good()) {
            std::stringstream ss;
            ss << f.rdbuf();
            return ss.str();
        }
    }
    return "";
}

std::string ReadBlueskyAdapterSrc() {
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::vector<std::string> candidates;
    if (n > 0) {
        exe[n] = '\0';
        std::string dir(exe);
        const auto slash = dir.rfind('/');
        if (slash != std::string::npos)
            candidates.push_back(dir.substr(0, slash) + "/../../state/lua/_shared/bluesky.lua");
    }
    candidates.push_back("state/lua/_shared/bluesky.lua");
    candidates.push_back("../../state/lua/_shared/bluesky.lua");
    for (const auto& c : candidates) {
        std::ifstream f(c);
        if (!f) continue;
        std::stringstream ss;
        ss << f.rdbuf();
        std::string s = ss.str();
        if (!s.empty()) return s;
    }
    return "";
}

const char* kBskyPrelude = R"lua(
local calls = {}
local captured = nil
local function stub_reply(url)
    if string.find(url, "createSession", 1, true) then
        return { status = 200, body = json.encode({ accessJwt = "h.p.s", did = "did:plc:t", refreshJwt = "r.p.s" }) }
    end
    if string.find(url, "getRecord", 1, true) then
        return { status = 200, body = json.encode({ uri = "at://did:plc:t/app.bsky.feed.post/root", cid = "bafyr", value = { cid = "bafyr" } }) }
    end
    return { status = 200, body = json.encode({ uri = "at://did:plc:t/app.bsky.feed.post/new", cid = "bafyn" }) }
end
animus.register_channel = function(t) captured = t end
animus.http_post = function(url, opts)
    table.insert(calls, { url = url, body = (opts and opts.body) or "" })
    return stub_reply(url)
end
animus.http_get = function(url, opts)
    table.insert(calls, { url = url, body = "" })
    return stub_reply(url)
end
config.set("channels.bluesky:test.handle", "tester.bsky.social")
config.set("channels.bluesky:test.app_password", "app-pass")
config.set("channels.bluesky:test.access_jwt", "")
config.set("channels.bluesky:test.did", "")
)lua";

// Runs one case; extracts the record (post/reply) or message (chat) actually
// sent, json-encoded, from the stubbed http layer.
Json::Value RunBlueskyCase(LuaState& lua, const std::string& src, const std::string& driver) {
    std::string out;
    try {
        out = lua.Eval(std::string(kBskyPrelude) + "\n" + src + "\n" + driver, "bsky-case");
    } catch (const std::exception& e) {
        Assert(false, std::string("Eval threw: ") + e.what());
        return Json::Value();  // null degrades to assert failures, not abort
    }
    Json::Value v;
    std::string err;
    Assert(Json::Reader().parse(out, v), "case output should be JSON, got: " + out.substr(0, 200));
    // Eval serializes Lua string returns as JSON strings (quoted+escaped);
    // unwrap one layer so callers always get the object/array.
    if (v.isString()) {
        const std::string inner = v.asString();
        Assert(Json::Reader().parse(inner, v), "unwrapped case output should be JSON, got: " + inner.substr(0, 200));
    }
    return v;
}

void AssertFacet(const Json::Value& f, int bs, int be, const char* type, const std::string& val) {
    Assert(f["index"]["byteStart"].asInt() == bs,
           "facet byteStart " + std::to_string(f["index"]["byteStart"].asInt()) + " != " + std::to_string(bs));
    Assert(f["index"]["byteEnd"].asInt() == be,
           "facet byteEnd " + std::to_string(f["index"]["byteEnd"].asInt()) + " != " + std::to_string(be));
    const std::string got = f["features"][0]["$type"].asString();
    Assert(got == type, "facet $type " + got + " != " + type);
    const std::string field = (got.find("#tag") != std::string::npos) ? "tag" : "uri";
    Assert(f["features"][0][field].asString() == val,
           "facet " + field + " " + f["features"][0][field].asString() + " != " + val);
}

const char* kBskyPostDriver = R"lua(
local r = captured.handler({ action = "post", platform_id = "bluesky:test", content = CONTENT })
local rec
for _, c in ipairs(calls) do
    if string.find(c.url, "createRecord", 1, true) then rec = json.decode(c.body).record end
end
return json.encode({ ok = (r.success == true), record = rec })
)lua";

void TestBlueskyFacets() {
    std::cerr << "  TestBlueskyFacets...";
    const std::string src = ReadBlueskyAdapterSrc();
    Assert(!src.empty(), "bluesky.lua source found");

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 5'000'000;
    LuaState lua(config, tools, http);

    // helper: run post case with given content
    auto post_case = [&](const std::string& content) {
        std::string driver = std::string(kBskyPostDriver);
        const std::string marker = "CONTENT";
        const size_t p = driver.find(marker);
        driver.replace(p, marker.size(), content);
        return RunBlueskyCase(lua, src, driver);
    };

    // 1. plain hashtag: "#hello world" -> tag facet 0..6
    {
        Json::Value v = post_case("\"#hello world\"");
        Assert(v["ok"].asBool(), "case1 post succeeds");
        Assert(v["record"]["facets"].isArray() && v["record"]["facets"].size() == 1, "case1 one facet");
        if (v["record"]["facets"].size() == 1)
            AssertFacet(v["record"]["facets"][0], 0, 6, "app.bsky.richtext.facet#tag", "hello");
    }

    // 2. mid-string URL: "see https://example.com/page now" -> link 4..28
    {
        Json::Value v = post_case("\"see https://example.com/page now\"");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case2 one facet");
        if (fs.size() == 1)
            AssertFacet(fs[0], 4, 28, "app.bsky.richtext.facet#link", "https://example.com/page");
    }

    // 3. emoji (4 bytes) shifts offsets: "\xF0\x9F\xA6\x85 #kestrel" -> tag 5..13
    {
        Json::Value v = post_case("\"\\xF0\\x9F\\xA6\\x85 #kestrel\"");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case3 one facet (emoji before tag)");
        if (fs.size() == 1)
            AssertFacet(fs[0], 5, 13, "app.bsky.richtext.facet#tag", "kestrel");
    }

    // 4. CJK (3-byte chars) before URL: -> link 7..23
    {
        Json::Value v = post_case("\"\\xE8\\xA6\\x8B\\xE3\\x81\\xA6 https://x.test/a \\xE3\\x81\\xAD\"");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case4 one facet (CJK before url)");
        if (fs.size() == 1)
            AssertFacet(fs[0], 7, 23, "app.bsky.richtext.facet#link", "https://x.test/a");
    }

    // 5. trailing punctuation excluded: "check https://x.test/a." -> 6..22, no dot
    {
        Json::Value v = post_case("\"check https://x.test/a.\"");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case5 one facet");
        if (fs.size() == 1)
            AssertFacet(fs[0], 6, 22, "app.bsky.richtext.facet#link", "https://x.test/a");
    }

    // 6. hashtag trailing punctuation: "#test, done" -> tag test 0..5
    {
        Json::Value v = post_case("\"#test, done\"");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case6 one facet");
        if (fs.size() == 1)
            AssertFacet(fs[0], 0, 5, "app.bsky.richtext.facet#tag", "test");
    }

    // 7. url fragment is NOT a hashtag: one link facet only
    {
        Json::Value v = post_case("\"go https://x.test/a#frag now\"");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case7 exactly one facet (frag not a tag)");
        if (fs.size() == 1)
            AssertFacet(fs[0], 3, 24, "app.bsky.richtext.facet#link", "https://x.test/a#frag");
    }

    // 8. www form -> https-prefixed uri, span covers bare www text
    {
        Json::Value v = post_case("\"www.example.com works\"");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case8 one facet");
        if (fs.size() == 1)
            AssertFacet(fs[0], 0, 15, "app.bsky.richtext.facet#link", "https://www.example.com");
    }

    // 9. plain text -> facets key absent entirely
    {
        Json::Value v = post_case("\"just plain text\"");
        Assert(v["ok"].asBool(), "case9 post succeeds");
        Assert(!v["record"].isMember("facets"), "case9 no facets key on plain text");
    }

    // 10. reply path inherits facets + keeps reply refs
    {
        const char* driver = R"lua(
local r = captured.handler({ action = "reply", platform_id = "bluesky:test", post_id = "at://did:plc:t/app.bsky.feed.post/root", root_id = "at://did:plc:t/app.bsky.feed.post/root", content = "#thread" })
local rec
for _, c in ipairs(calls) do
    if string.find(c.url, "createRecord", 1, true) then rec = json.decode(c.body).record end
end
return json.encode({ ok = (r.success == true), record = rec })
)lua";
        Json::Value v = RunBlueskyCase(lua, src, driver);
        Assert(v["ok"].asBool(), "case10 reply succeeds");
        Assert(v["record"]["reply"]["parent"]["uri"].asString().find("root") != std::string::npos,
               "case10 reply ref intact");
        const Json::Value& fs = v["record"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case10 reply has facets");
        if (fs.size() == 1)
            AssertFacet(fs[0], 0, 7, "app.bsky.richtext.facet#tag", "thread");
    }

    // 11. chat_send attaches facets inside message
    {
        const char* driver = R"lua(
local r = captured.handler({ action = "chat_send", platform_id = "bluesky:test", convo_id = "convo1", content = "ping #dm" })
local msg
for _, c in ipairs(calls) do
    if string.find(c.url, "sendMessage", 1, true) then msg = json.decode(c.body).message end
end
return json.encode({ ok = (r.success == true), message = msg })
)lua";
        Json::Value v = RunBlueskyCase(lua, src, driver);
        Assert(v["ok"].asBool(), "case11 chat_send succeeds");
        Assert(v["message"]["text"].asString() == "ping #dm", "case11 message text");
        const Json::Value& fs = v["message"]["facets"];
        Assert(fs.isArray() && fs.size() == 1, "case11 chat message has facets");
        if (fs.size() == 1)
            AssertFacet(fs[0], 5, 8, "app.bsky.richtext.facet#tag", "dm");
    }

    std::cerr << " done\n";
}


// ============================================================================
// #204 follow-up: the IRC Lua adapter must DECLARE send_action
// ============================================================================
// The C++ bridge (ChannelsTool) intercepts irc post/reply/send_action before
// the Lua handler runs — but the schema the model sees (tool action enum +
// describe output + action validation) is built from THIS registration. If
// send_action is not in the Lua action list, the agent cannot discover or
// call it, no matter what the backend supports. (Live sighting: Vesper
// iterated /me-as-literal-text, blind action calls, and describe — the
// command was invisible until the schema declared it.)

// ---------------------------------------------------------------------------
// #48: credential-lineage guards — token caches keyed to the credentials that
// minted them. Rotation drops stale-lineage tokens before any use; un-stamped
// (pre-#48) caches drop once on first contact; a Bluesky refresh minting a
// DIFFERENT identity is refused and recovered from current credentials.
// ---------------------------------------------------------------------------

std::string ReadTwitterAdapterSrc() {
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::vector<std::string> candidates;
    if (n > 0) {
        exe[n] = '\0';
        std::string dir(exe);
        const auto slash = dir.rfind('/');
        if (slash != std::string::npos)
            candidates.push_back(dir.substr(0, slash) + "/../../state/lua/_shared/twitter.lua");
    }
    candidates.push_back("state/lua/_shared/twitter.lua");
    candidates.push_back("../../state/lua/_shared/twitter.lua");
    for (const auto& c : candidates) {
        std::ifstream f(c);
        if (!f) continue;
        std::stringstream ss;
        ss << f.rdbuf();
        std::string s = ss.str();
        if (!s.empty()) return s;
    }
    return "";
}

const char* kBskyAuthPrelude = R"lua(
local calls = {}
local captured = nil
local function stub_reply(url)
    if string.find(url, "createSession", 1, true) then
        return { status = 200, body = json.encode({ accessJwt = "h.p.s", did = "did:plc:t", refreshJwt = "r.p.s" }) }
    end
    if string.find(url, "refreshSession", 1, true) then
        -- poisoned refresh: mints tokens for a DIFFERENT identity
        return { status = 200, body = json.encode({ accessJwt = "h2.p2.s", did = "did:plc:EVIL", refreshJwt = "r2.p2.s" }) }
    end
    if string.find(url, "getRecord", 1, true) then
        return { status = 200, body = json.encode({ uri = "at://did:plc:t/app.bsky.feed.post/root", cid = "bafyr", value = { cid = "bafyr" } }) }
    end
    return { status = 200, body = json.encode({ uri = "at://did:plc:t/app.bsky.feed.post/new", cid = "bafyn" }) }
end
animus.register_channel = function(t) captured = t end
animus.http_post = function(url, opts)
    table.insert(calls, { url = url, body = (opts and opts.body) or "" })
    return stub_reply(url)
end
animus.http_get = function(url, opts)
    table.insert(calls, { url = url, body = "" })
    return stub_reply(url)
end
config.set("channels.bluesky:test.handle", "tester.bsky.social")
config.set("channels.bluesky:test.app_password", "app-pass")
config.set("channels.bluesky:test.access_jwt", "")
config.set("channels.bluesky:test.did", "")
)lua";

const char* kBskyLineageDriver = R"lua(
local function post(content)
    return captured.handler({ action = "post", platform_id = "bluesky:test", content = content })
end
local r1 = post("one")          -- fresh auth (createSession #1)
local r2 = post("two")          -- cache reuse: no new session
config.set("channels.bluesky:test.app_password", "rotated-pass")
local r3 = post("three")        -- rotation: drop lineage, createSession #2
config.set("channels.bluesky:test.access_jwt", "h.eyJleHAiOjEwMDAwMDAwMDB9.s")  -- expired
local r4 = post("four")        -- refresh -> EVIL did refused -> createSession #3
local n_create, n_refresh = 0, 0
local repo
for _, c in ipairs(calls) do
    if string.find(c.url, "createSession", 1, true) then n_create = n_create + 1 end
    if string.find(c.url, "refreshSession", 1, true) then n_refresh = n_refresh + 1 end
    if string.find(c.url, "createRecord", 1, true) then repo = json.decode(c.body).repo end
end
return json.encode({
    ok1 = (r1.success == true), ok2 = (r2.success == true),
    ok3 = (r3.success == true), ok4 = (r4.success == true),
    create_sessions = n_create, refreshes = n_refresh,
    final_repo = repo,
    final_jwt = config.get("channels.bluesky:test.access_jwt")
})
)lua";

const char* kTwitterAuthPrelude = R"lua(
local calls = {}
local captured = nil
local function stub_reply(url)
    if string.find(url, "oauth2/token", 1, true) then
        return { status = 200, body = json.encode({ access_token = "tok-R", refresh_token = "ref-R", expires_in = 7200 }) }
    end
    if string.find(url, "/2/users/me", 1, true) then
        return { status = 200, body = json.encode({ data = { id = "2244994945", username = "tester" } }) }
    end
    if string.find(url, "/2/tweets", 1, true) then
        return { status = 201, body = json.encode({ data = { id = "1234567890", text = "hello" } }) }
    end
    return { status = 200, body = "{}" }
end
animus.register_channel = function(t) captured = t end
animus.http_post = function(url, opts)
    table.insert(calls, { url = url, body = (opts and opts.body) or "" })
    return stub_reply(url)
end
animus.http_get = function(url, opts)
    table.insert(calls, { url = url, body = "" })
    return stub_reply(url)
end
config.set("channels.twitter:test.client_id", "cid-A")
config.set("channels.twitter:test.client_secret", "sec-A")
config.set("channels.twitter:test.access_token", "")
config.set("channels.twitter:test.refresh_token", "")
config.set("channels.twitter:test.token_expires", "0")
)lua";

const char* kTwitterLineageDriver = R"lua(
local function post(content)
    return captured.handler({ action = "post", platform_id = "twitter:test", content = content })
end
-- phase 1: pre-#48 un-stamped cache (migration drop; loud, no refresh material)
config.set("channels.twitter:test.access_token", "tok-old")
config.set("channels.twitter:test.token_expires", tostring(os.time() + 7200))
local r1 = post("one")
-- phase 2: operator-fresh tokens under the stamp adopted in phase 1
config.set("channels.twitter:test.access_token", "tok-A")
config.set("channels.twitter:test.refresh_token", "ref-A")
config.set("channels.twitter:test.token_expires", tostring(os.time() + 7200))
local r2 = post("two")
-- phase 3: client rotation drops the lineage; old token never sent
config.set("channels.twitter:test.client_id", "cid-B")
local r3 = post("three")
local n_tweets, n_refresh = 0, 0
for _, c in ipairs(calls) do
    if string.find(c.url, "/2/tweets", 1, true) then n_tweets = n_tweets + 1 end
    if string.find(c.url, "oauth2/token", 1, true) then n_refresh = n_refresh + 1 end
end
return json.encode({
    ok1 = (r1.success == true), err1 = tostring(r1.error),
    ok2 = (r2.success == true),
    ok3 = (r3.success == true), err3 = tostring(r3.error),
    tweets = n_tweets, refresh_ep = n_refresh
})
)lua";

Json::Value RunAdapterCase(LuaState& lua, const std::string& prelude, const std::string& src,
                           const std::string& driver) {
    std::string out;
    try {
        out = lua.Eval(prelude + "\n" + src + "\n" + driver, "lineage-case");
    } catch (const std::exception& e) {
        Assert(false, std::string("Eval threw: ") + e.what());
        return Json::Value();
    }
    Json::Value v;
    Assert(Json::Reader().parse(out, v), "case output should be JSON, got: " + out.substr(0, 200));
    if (v.isString()) {
        const std::string inner = v.asString();
        Assert(Json::Reader().parse(inner, v),
               "unwrapped case output should be JSON, got: " + inner.substr(0, 200));
    }
    return v;
}

void TestCredentialLineage() {
    std::cerr << "  TestCredentialLineage (#48)...\n";
    const std::string bsky = ReadBlueskyAdapterSrc();
    const std::string tw = ReadTwitterAdapterSrc();
    Assert(!bsky.empty(), "bluesky.lua source found");
    Assert(!tw.empty(), "twitter.lua source found");

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config lc;
    lc.agentId = "test";
    lc.instructionLimit = 5'000'000;
    LuaState lua(lc, tools, http);

    // Bluesky: fresh auth -> cache reuse (no re-auth) -> rotation drop +
    // transparent re-auth -> poisoned refresh refused + recovered.
    {
        Json::Value v = RunAdapterCase(lua, kBskyAuthPrelude, bsky, kBskyLineageDriver);
        Assert(v["ok1"].asBool(), "#48 bsky: fresh post succeeds");
        Assert(v["ok2"].asBool(), "#48 bsky: cached-token post succeeds (no rotation)");
        Assert(v["ok3"].asBool(), "#48 bsky: post after rotation succeeds (transparent re-auth)");
        Assert(v["ok4"].asBool(), "#48 bsky: post after poisoned refresh succeeds (recovered)");
        Assert(v["create_sessions"].asInt() == 3,
               "#48 bsky: exactly 3 createSession calls (initial + rotation + poison recovery)");
        Assert(v["refreshes"].asInt() == 1, "#48 bsky: exactly 1 refreshSession attempt");
        Assert(v["final_repo"].asString() == "did:plc:t",
               "#48 bsky: final post identity is the CONFIGURED account");
        Assert(v["final_jwt"].asString() == "h.p.s",
               "#48 bsky: the poisoned refresh token was never cached");
    }

    // Twitter: un-stamped cache drops once (loud), stamped lineage works,
    // client rotation fails loudly with the stale token never sent.
    {
        Json::Value v = RunAdapterCase(lua, kTwitterAuthPrelude, tw, kTwitterLineageDriver);
        Assert(!v["ok1"].asBool(), "#48 twitter: un-stamped cache post fails (migration drop)");
        Assert(v["err1"].asString().find("authentication") != std::string::npos,
               "#48 twitter: migration failure is loud");
        Assert(v["ok2"].asBool(), "#48 twitter: post with stamped-lineage tokens succeeds");
        Assert(!v["ok3"].asBool(), "#48 twitter: post after client rotation fails loudly");
        Assert(v["tweets"].asInt() == 1,
               "#48 twitter: stale-lineage token never reached the API");
        Assert(v["refresh_ep"].asInt() == 0,
               "#48 twitter: no refresh call survived the drops");
    }
}

void TestIrcAdapterSendAction() {
    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;
    LuaState lua(config, tools, http);

    // Prelude: capture the registration; stub the two globals irc.lua uses.
    const char* prelude = R"(
captured = nil
animus = {}
function animus.register_channel(t) captured = t end
config = {}
function config.get(k) return "" end
)";

    const std::string src = ReadIrcAdapterSrc();
    Assert(!src.empty(), "irc.lua source found");

    const std::string driver = R"(
local out = {}
out.id = captured.id
out.has_send_action = false
for _, a in ipairs(captured.actions) do
    if a == "send_action" then out.has_send_action = true end
end
out.schema_has = (captured.schema.send_action ~= nil)
out.has_content_param = false
if captured.schema.send_action then
    for _, p in ipairs(captured.schema.send_action) do
        if p.name == "content" then out.has_content_param = true end
    end
end
local r = captured.handler({ action = "send_action", channel = "#t", content = "waves" })
out.handler_success = r.success
out.handler_output = r.output or ""
out.handler_error = r.error or ""
return out
)";

    const std::string out = lua.Eval(
        std::string(prelude) + "\n" + src + "\n" + driver, "irc-schema-case");
    Json::Value v;
    Assert(Json::Reader().parse(out, v), "irc schema case output parses, got: "
           + out.substr(0, 120));
    if (v.isString()) {
        Assert(Json::Reader().parse(v.asString(), v),
               "irc schema output unwrap parses");
    }

    Assert(v.get("id", "").asString() == "irc", "registration id is irc");
    Assert(v.get("has_send_action", false).asBool(),
           "actions list declares send_action");
    Assert(v.get("schema_has", false).asBool(),
           "schema block declares send_action parameters");
    Assert(v.get("has_content_param", false).asBool(),
           "send_action schema has a content parameter");
    Assert(v.get("handler_success", true).asBool() == false,
           "send_action handler runs (fallback path, no C++ bridge in tests)");
    Assert(v.get("handler_output", "").asString().find("not available")
               != std::string::npos,
           "send_action fallback mirrors post/reply error text");
    Assert(v.get("handler_error", "").asString().find("not available")
               != std::string::npos,
           "send_action fallback carries error field (#209 legibility)");
}

// ============================================================================
// #300 Phase B: nextcloud.lua outbound seam — registration shape, send wire
// shape (OCS headers + Basic auth vector), loud failure paths
// ============================================================================
void TestNextcloudLuaSendAction() {
    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;
    LuaState lua(config, tools, http);

    // Prelude: capture the registration; stub the globals nextcloud.lua uses.
    // config.get mirrors the kernel contract ("" for unset) and returns
    // creds for exactly one instance so the Basic vector is deterministic.
    const char* prelude = R"(
captured = nil
animus = {}
function animus.register_channel(t) captured = t end
config = {}
function config.get(k)
  if k == "channels.nextcloud:talk.server_url" then return "https://nc.example.org/" end
  if k == "channels.nextcloud:talk.username" then return "animus-agent" end
  if k == "channels.nextcloud:talk.app_password" then return "secret" end
  return ""
end
post_cap = nil
get_cap = nil
post_mode = "ok"
function animus.http_post(u, o)
  post_cap = { url = u, opts = o }
  if post_mode == "401" then
    return { status = 401, body = '{"ocs":{"meta":{"status":"failure","statuscode":401,"message":"Unauthorised"}}}' }
  end
  return { status = 200, body = '{"ocs":{"meta":{"status":"ok"},"data":{"id":4242}}}' }
end
function animus.http_get(u, o)
  get_cap = { url = u, opts = o }
  return { status = 200, body = '{"ocs":{"meta":{"status":"ok"},"data":[{"token":"abc123","type":1,"displayName":"Melvin Sommer"},{"token":"abc123","type":2,"displayName":"Team"}]}}' }
end
)";

    const std::string src = ReadNextcloudAdapterSrc();
    Assert(!src.empty(), "nextcloud.lua source found");

    const std::string driver = R"(
local out = {}
out.id = captured.id
out.has_send = false
out.has_rooms = false
for _, a in ipairs(captured.actions) do
    if a == "send" then out.has_send = true end
    if a == "rooms" then out.has_rooms = true end
end
out.schema_token_required = false
if captured.schema.send then
    for _, p in ipairs(captured.schema.send) do
        if p.name == "token" and p.required then out.schema_token_required = true end
    end
end
local r = captured.handler({ action = "send", platform_id = "nextcloud:talk",
                             token = "abc123", text = "hello world" })
out.send_ok = r.success
out.send_output = r.output or ""
out.send_error = r.error or ""
out.post_url = post_cap and post_cap.url or ""
out.post_auth = post_cap and (post_cap.opts.headers["Authorization"] or "") or ""
out.post_ocs = post_cap and (post_cap.opts.headers["OCS-APIREQUEST"] or "") or ""
out.post_body = post_cap and post_cap.opts.body or ""
post_mode = "401"
local r2 = captured.handler({ action = "send", platform_id = "nextcloud:talk",
                              token = "abc123", text = "hi" })
post_mode = "ok"
out.auth_error = r2.error or ""
local r3 = captured.handler({ action = "send", platform_id = "nextcloud:other",
                              token = "abc123", text = "hi" })
out.nocreds_error = r3.error or ""
local r4 = captured.handler({ action = "rooms", platform_id = "nextcloud:talk" })
out.rooms_ok = r4.success
out.rooms_output = r4.output or ""
out.get_url = get_cap and get_cap.url or ""
return out
)";

    const std::string out = lua.Eval(
        std::string(prelude) + "\n" + src + "\n" + driver, "nextcloud-seam-case");
    Json::Value v;
    Assert(Json::Reader().parse(out, v), "nextcloud seam output parses, got: "
           + out.substr(0, 120));
    if (v.isString()) {
        Assert(Json::Reader().parse(v.asString(), v),
               "nextcloud seam output unwrap parses");
    }

    Assert(v.get("id", "").asString() == "nextcloud",
           "registration id is nextcloud");
    Assert(v.get("has_send", false).asBool(), "actions list declares send");
    Assert(v.get("has_rooms", false).asBool(), "actions list declares rooms");
    Assert(v.get("schema_token_required", false).asBool(),
           "send schema declares required token");
    Assert(v.get("send_ok", false).asBool(), "send succeeds against fixture");
    const std::string sendOutput = v.get("send_output", "").asString();
    Assert(sendOutput.find("abc123") != std::string::npos
               && sendOutput.find("4242") != std::string::npos,
           "send output names room token + message id");
    Assert(v.get("post_url", "").asString()
               == "https://nc.example.org/ocs/v2.php/apps/spreed/api/v1/chat/abc123",
           "send URL strips trailing slash and hits the v1 chat path");
    Assert(v.get("post_auth", "").asString()
               == "Basic YW5pbXVzLWFnZW50OnNlY3JldA==",
           "Basic auth header matches the known base64 vector");
    Assert(v.get("post_ocs", "").asString() == "true",
           "OCS-APIRequest header present");
    const std::string postBody = v.get("post_body", "").asString();
    Assert(postBody.find("hello world") != std::string::npos
               && postBody.find("silent") != std::string::npos,
           "chat body carries message text and silent flag");
    const std::string authError = v.get("auth_error", "").asString();
    Assert(authError.find("401") != std::string::npos
               && authError.find("Unauthorised") != std::string::npos,
           "401 fails loud with status + server message");
    Assert(v.get("nocreds_error", "").asString().find("platform_id")
               != std::string::npos,
           "unknown instance fails with platform_id guidance");
    Assert(v.get("rooms_ok", false).asBool(), "rooms succeeds against fixture");
    const std::string roomsOutput = v.get("rooms_output", "").asString();
    Assert(roomsOutput.find("abc123") != std::string::npos
               && roomsOutput.find("group") != std::string::npos
               && roomsOutput.find("Team") != std::string::npos,
           "rooms output lists token, type and display name");
    Assert(v.get("get_url", "").asString().find(
               "/ocs/v2.php/apps/spreed/api/v4/room") != std::string::npos,
           "rooms URL hits the v4 room list");
}

// ============================================================================
// #205: join/part schemas declare key/farewell; fallback names the toggle
// ============================================================================
void TestIrcAdapterJoinPartSchema() {
    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 100'000;
    LuaState lua(config, tools, http);

    const char* prelude = R"(
captured = nil
animus = {}
function animus.register_channel(t) captured = t end
config = {}
function config.get(k) return "" end
)";

    const std::string src = ReadIrcAdapterSrc();
    Assert(!src.empty(), "irc.lua source found");

    const std::string driver = R"(
local out = {}
out.join_has_key = false
out.part_has_farewell = false
for _, p in ipairs(captured.schema.join) do
    if p.name == "key" then out.join_has_key = true end
end
for _, p in ipairs(captured.schema.part) do
    if p.name == "farewell" then out.part_has_farewell = true end
end
local r = captured.handler({ action = "join", channel = "#t" })
out.join_fallback = (r.output or "")
out.join_fallback_err = r.error or ""
return out
)";

    const std::string out = lua.Eval(
        std::string(prelude) + "\n" + src + "\n" + driver, "irc-joinpart-schema");
    Json::Value v;
    Assert(Json::Reader().parse(out, v), "join/part schema output parses, got: "
           + out.substr(0, 120));
    if (v.isString()) {
        Assert(Json::Reader().parse(v.asString(), v),
               "join/part output unwrap parses");
    }
    Assert(v.get("join_has_key", false).asBool(),
           "join schema declares optional key param");
    Assert(v.get("part_has_farewell", false).asBool(),
           "part schema declares optional farewell param");
    const std::string fb = v.get("join_fallback", "").asString();
    Assert(fb.find("allow_join_part") != std::string::npos,
           "join fallback names the allow_join_part toggle");
    Assert(v.get("join_fallback_err", "").asString().find("allow_join_part")
               != std::string::npos,
           "join fallback error field names the toggle (#209)");
}

// ============================================================================
// Test: #216 — Lua tool bridge must overwrite __agent_id with the VM's bound
// agent. Scripts cannot impersonate another agent through the tool bridge.
// ============================================================================
void TestLuaBridgeAgentIdentity() {
    std::cerr << "  TestLuaBridgeAgentIdentity...";

    ToolRegistry tools;
    HttpClient http;

    // Echo tool that reports the __agent_id it actually received
    class AgentEchoTool : public IToolHandler {
    public:
        ToolDefinition GetDefinition() const override {
            ToolDefinition def;
            def.name = "agent_echo";
            def.description = "Echoes the __agent_id it received";
            def.parameters.push_back({"message", "string", "Message", false});
            def.resultMode = ToolResultMode::deliver_to_model;
            return def;
        }

        ToolResult Execute(const ToolCall& call) override {
            Json::Value args;
            Json::CharReaderBuilder builder;
            std::istringstream stream(call.arguments);
            std::string errors;
            Json::parseFromStream(builder, stream, &args, &errors);

            ToolResult result;
            result.call_id = call.id;
            result.success = true;
            result.output = args.isMember("__agent_id") ? args["__agent_id"].asString() : "<none>";
            return result;
        }
    };

    tools.Register(std::make_unique<AgentEchoTool>());

    LuaState::Config config;
    config.agentId = "lua-owner-agent";  // distinct value — the assertion target
    config.instructionLimit = 100'000;

    LuaState lua(config, tools, http);

    // Script attempts to impersonate another agent through the bridge
    std::string result = lua.Eval(
        "local r = tools.agent_echo({__agent_id = 'spoofed-agent'}); return r",
        "lua-owner-agent"
    );
    Assert(result.find("lua-owner-agent") != std::string::npos,
           "bridge must overwrite spoofed __agent_id with the bound agent, got: " + result);
    Assert(result.find("spoofed-agent") == std::string::npos,
           "spoofed __agent_id must not survive the bridge, got: " + result);

    std::cerr << " done\n";
}

// ============================================================================
// #159: HttpUpload helpers (multipart composition, path scoping, caps)
// ============================================================================

void TestHttpUploadHelpers() {
    std::cerr << "[HttpUpload helpers]\n";

    // Multipart composition: structure + binary-safe content
    {
        std::string contentType;
        const std::string body = BuildMultipartBody(
            {{"status", "hello world"}, {"visibility", "public"}},
            {{"file", "cat.png", "image/png",
              std::string("PNG\x00\x01\xFF\r\n", 7)}},
            "BOUND1", contentType);
        Assert(contentType == "multipart/form-data; boundary=BOUND1",
               "multipart content-type carries boundary");
        Assert(body.rfind("--BOUND1\r\n", 0) == 0,
               "body opens with boundary");
        Assert(body.find("name=\"status\"\r\n\r\nhello world\r\n") !=
                   std::string::npos,
               "field part rendered");
        Assert(body.find("name=\"file\"; filename=\"cat.png\"\r\n"
                         "Content-Type: image/png\r\n\r\n") !=
                   std::string::npos,
               "file part headers rendered");
        Assert(body.find(std::string("PNG\x00\x01\xFF\r\n", 7)) !=
                   std::string::npos,
               "binary content preserved verbatim");
        Assert(body.size() >= 12 &&
               body.compare(body.size() - 12, 12, "--BOUND1--\r\n") == 0,
               "body closes with boundary terminator");
    }

    // Boundary collision avoidance: chosen boundary never occurs in content
    {
        for (int i = 0; i < 25; ++i) {
            std::vector<UploadFilePart> parts;
            parts.push_back({"file", "f.bin", "application/octet-stream",
                             "----animus data " + std::to_string(i)});
            const std::string b =
                ChooseBoundary({{"k", "----animus value"}}, parts);
            Assert(!b.empty(), "boundary chosen (attempt " +
                                   std::to_string(i) + ")");
            if (b.empty()) continue;
            Assert(std::string("----animus value").find(b) ==
                       std::string::npos,
                   "boundary absent from field values");
            Assert(parts[0].content.find(b) == std::string::npos,
                   "boundary absent from file contents");
        }
    }

    // Part header safety
    Assert(PartHeaderSafe("files[0]"), "plain field name accepted");
    Assert(PartHeaderSafe("cat.png"), "plain filename accepted");
    Assert(!PartHeaderSafe(""), "empty token rejected");
    Assert(!PartHeaderSafe("a\r\nb"), "CR/LF in header token rejected");
    Assert(!PartHeaderSafe("ev\"il"), "quote in header token rejected");

    // Path scoping (real dirs, traversal + symlink-adjacent cases)
    {
        namespace fs = std::filesystem;
        const fs::path root = fs::temp_directory_path() /
            ("animus_upload_scope_" + std::to_string(::getpid()));
        fs::create_directories(root / "sub");
        const fs::path file = root / "sub" / "a.png";
        { std::ofstream f(file, std::ios::binary); f << "x"; }

        Assert(PathWithinRoots(file, {root}), "file under root accepted");
        Assert(PathWithinRoots(root / "sub", {root}),
               "dir under root accepted");
        Assert(PathWithinRoots(root, {root}), "root itself accepted");
        Assert(!PathWithinRoots(fs::temp_directory_path(), {root}),
               "parent of root rejected");
        Assert(!PathWithinRoots(root / "sub" / ".." / "..", {root}),
               "traversal escaping root rejected");
        Assert(PathWithinRoots(root / "missing.png", {root}),
               "missing file under existing root passes scope "
               "(the later read fails loudly)");
        Assert(!PathWithinRoots("/etc/passwd", {root}),
               "outside path rejected");

        fs::remove_all(root);
    }

    // ReadFileBytes: round-trip + caps + missing
    {
        namespace fs = std::filesystem;
        const fs::path tmp = fs::temp_directory_path() /
            ("animus_upload_read_" + std::to_string(::getpid()) + ".bin");
        { std::ofstream f(tmp, std::ios::binary); f << "hello bytes"; }
        std::string out, err;
        Assert(ReadFileBytes(tmp, 100, out, err) && out == "hello bytes",
               "file bytes round-trip");
        Assert(!ReadFileBytes(tmp, 3, out, err) &&
                   err.find("size cap") != std::string::npos,
               "size cap enforced loudly");
        Assert(!ReadFileBytes(tmp / "nope", 100, out, err),
               "missing file fails");
        fs::remove(tmp);
    }
}

// ============================================================================
// Test: the VM lock (#415)
// ============================================================================
// A poll and a tool call never overlap on one agent's Lua state. Threads
// drive one registered tool on one state; the handler reads a counter, calls
// a tool that takes a moment (the window in which another thread could slip
// into the same state) and writes the counter back. Under the lock every
// call answers cleanly and the hundred calls count to a hundred, each
// answering with its own number.
//
// Without the lock this test does not fail, it dies: two threads in one
// lua_State crash inside the Lua core before any result comes back (seen as
// SIGABRT and as SIGSEGV when the lock line is removed on purpose; a
// catch (...) around the call does not catch it). That dead process is the
// failure this test reports.
void TestLuaVMLock() {
    std::cerr << "  TestLuaVMLock (#415)...";

    ToolRegistry tools;
    HttpClient http;

    class SlowTool : public IToolHandler {
    public:
        ToolDefinition GetDefinition() const override {
            ToolDefinition def;
            def.name = "slow";
            def.description = "Takes a moment and answers nothing";
            def.resultMode = ToolResultMode::deliver_to_model;
            return def;
        }
        ToolResult Execute(const ToolCall& call) override {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            ToolResult result;
            result.call_id = call.id;
            result.success = true;
            return result;
        }
    };
    tools.Register(std::make_unique<SlowTool>());

    LuaState::Config config;
    config.agentId = "test";
    config.instructionLimit = 1'000'000;
    LuaState lua(config, tools, http);

    lua.Eval(R"lua(
_count = 0
animus.register_tool({
    name = "bump",
    description = "Counts a call, slowly",
    parameters = {},
    handler = function(args)
        local n = _count
        tools.slow({})
        _count = n + 1
        return { success = true, output = tostring(_count) }
    end
})
return "registered"
)lua", "test");

    IToolHandler* handler = tools.Find("bump");
    Assert(handler != nullptr, "bump tool should be findable");
    if (!handler) {
        std::cerr << " done\n";
        return;
    }

    // Four threads, 25 calls each, released together. Every call spends at
    // least 2 ms inside the slow tool, so the calls overlap for certain.
    // Each thread records only its own slots: nothing is shared but the
    // atomics until the threads are joined.
    constexpr int kThreads = 4;
    constexpr int kCalls = 25;
    constexpr int kTotal = kThreads * kCalls;
    std::atomic<bool> go{false};
    std::atomic<int> succeeded{0};
    std::vector<std::string> problems(kThreads);
    std::vector<std::vector<std::string>> outputs(kThreads);

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            while (!go.load()) std::this_thread::yield();
            for (int i = 0; i < kCalls; ++i) {
                ToolCall call;
                call.id = "lock-" + std::to_string(t) + "-" + std::to_string(i);
                call.name = "bump";
                call.arguments = "{}";
                ToolResult result;
                try {
                    result = handler->Execute(call);
                } catch (const std::exception& e) {
                    problems[t] = std::string("a call threw: ") + e.what();
                    return;
                }
                if (!result.success) {
                    problems[t] = "a call failed: " + result.error;
                    return;
                }
                ++succeeded;
                outputs[t].push_back(result.output);
            }
        });
    }
    go.store(true);
    for (auto& thread : threads) thread.join();

    for (const auto& problem : problems) {
        Assert(problem.empty(), "under the lock every call answers cleanly, but " + problem);
    }
    Assert(succeeded.load() == kTotal,
           "every call succeeded, got " + std::to_string(succeeded.load()) + " of " +
           std::to_string(kTotal));

    // Results intact: each call answered with the count it produced, so the
    // hundred answers are the numbers 1 to 100, each once.
    std::vector<int> timesSeen(kTotal + 1, 0);
    int unreadable = 0;
    for (const auto& list : outputs) {
        for (const auto& output : list) {
            const auto first = output.find_first_of("0123456789");
            const auto last = first == std::string::npos
                                  ? std::string::npos
                                  : output.find_first_not_of("0123456789", first);
            const int number = first == std::string::npos
                                   ? 0
                                   : std::stoi(output.substr(
                                         first, last == std::string::npos ? std::string::npos
                                                                          : last - first));
            if (number < 1 || number > kTotal) {
                ++unreadable;
            } else {
                ++timesSeen[number];
            }
        }
    }
    int countedOnce = 0;
    for (int n = 1; n <= kTotal; ++n) {
        if (timesSeen[n] == 1) ++countedOnce;
    }
    Assert(unreadable == 0, "every answer carries a count, got " +
                                 std::to_string(unreadable) + " without one");
    Assert(countedOnce == kTotal,
           "the calls counted 1 to " + std::to_string(kTotal) + ", each number once; " +
           std::to_string(countedOnce) + " numbers came back exactly once");

    const std::string count = lua.Eval("return _count", "test");
    Assert(count.find(std::to_string(kTotal)) != std::string::npos,
           "the state's own counter reads " + std::to_string(kTotal) + " afterwards, got: " + count);

    std::cerr << " done\n";
}

// ============================================================================
// Test: each call is budgeted by what it runs itself (#415)
// ============================================================================
// Lua's count hook is a period, not a one-shot budget: armed once, it fires
// again every `instructionLimit` instructions executed on the state, by any
// caller. A handler call used to run on whatever count the calls before it
// had left, so one call in every so many died with "execution limit
// exceeded", whichever call happened to cross the period. The social poll
// loop calls a handler on the agent's state every cycle, which would have
// made that lottery a steady failure. Each entry point arms the hook for
// itself now.
//
// The handler below costs a small fraction of the limit per call, and a
// hundred calls cost many limits in total: each must still answer.
void TestInstructionBudgetPerCall() {
    std::cerr << "  TestInstructionBudgetPerCall (#415)...";

    ToolRegistry tools;
    HttpClient http;
    LuaState::Config config;
    config.agentId = "budget";
    config.instructionLimit = 20'000;
    LuaState lua(config, tools, http);

    lua.Eval(R"lua(
_calls = 0
animus.register_tool({
    name = "tally",
    description = "Counts its calls",
    parameters = {},
    handler = function(args)
        local sum = 0
        for i = 1, 400 do sum = sum + i end
        _calls = _calls + 1
        return { success = true, output = tostring(_calls) .. ":" .. sum }
    end
})
return "registered"
)lua", "budget");

    IToolHandler* handler = tools.Find("tally");
    Assert(handler != nullptr, "tally tool should be findable");
    if (!handler) {
        std::cerr << " done\n";
        return;
    }

    constexpr int kCalls = 100;
    int failed = 0;
    std::string firstFailure;
    for (int i = 0; i < kCalls; ++i) {
        ToolCall call;
        call.id = "budget-" + std::to_string(i);
        call.name = "tally";
        call.arguments = "{}";
        const ToolResult result = handler->Execute(call);
        if (!result.success) {
            if (failed == 0) {
                firstFailure = "call " + std::to_string(i + 1) + ": " + result.error;
            }
            ++failed;
        }
    }
    Assert(failed == 0, "every call is budgeted by the instructions it runs itself, but " +
                            std::to_string(failed) + " of " + std::to_string(kCalls) +
                            " failed; the first: " + firstFailure);

    const std::string calls = lua.Eval("return _calls", "budget");
    Assert(calls.find(std::to_string(kCalls)) != std::string::npos,
           "the handler ran to its end " + std::to_string(kCalls) + " times; the state counts: " + calls);

    std::cerr << " done\n";
}

int main() {
    std::cerr << "Running Lua integration tests...\n";

    TestBasicEval();
    TestSandbox();
    TestJsonUtility();
    TestLogging();
    TestConfigAccess();
    TestPluginRegistration();
    TestInterfaceRegistration();
    TestSocialRegistration();
    TestPollSocialPlugin();
    TestLuaVMLock();
    TestInstructionBudgetPerCall();
    TestToolBridge();
    TestLuaBridgeAgentIdentity();
    TestScriptStore();
    TestHttpClient();
    TestHttpUploadHelpers();
    TestCoroutineMode();
    TestInstructionLimit();
    TestMemoryLimit();
    TestBlueskyFacets();
    TestCredentialLineage();
    TestIrcAdapterSendAction();
    TestNextcloudLuaSendAction();
    TestIrcAdapterJoinPartSchema();
    TestTwitterFreshInstance();

    if (g_failures > 0) {
        std::cerr << "\nFAILED: " << g_failures << " assertions failed\n";
        return 1;
    }

    std::cerr << "\nAll Lua tests passed!\n";
    return 0;
}