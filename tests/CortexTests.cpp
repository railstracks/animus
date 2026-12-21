// CortexTests — #394 cortex kernel seam: registry, ingest frames, tool.
//
// Loopback shape: the tests drive CortexManager with the exact frames a
// driver node sends over /ws/node (the register frame's "devices" array and
// "cortex_reading" messages), then read the state back through CortexTool.
// No hardware, no WebSocket — the WS controller forwards frames to the same
// manager entry points these tests call.
//
// Covers:
//   - declaration + reading stream lifecycle (passthrough, staleness)
//   - honest staleness: silence and disconnect read stale, never current
//   - ring buffer cap and eviction order
//   - drop rules: no node, no device id, no values, wrong-node reading
//   - re-declaration resets live state; cross-node rebind re-owns the device
//   - auto-registration of undeclared devices (observables inferred)
//   - tool surface: list/read rendering, errors, missing manager
//   - per-agent gating via allowed_nodes, same semantics as nodes

#include "animus_kernel/CortexManager.h"
#include "animus_kernel/NodeManager.h"
#include "animus_kernel/AgentStore.h"
#include "animus_kernel/SqliteDataStore.h"
#include "animus_kernel/tools/CortexTool.h"

#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>

#include <json/json.h>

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
    char tmp[] = "/tmp/animus_cortex_test_XXXXXX";
    int fd = mkstemp(tmp);
    if (fd >= 0) close(fd);
    return std::string(tmp) + ".db";
}

Json::Value ParseJson(const std::string& s) {
    Json::Value v;
    Json::CharReaderBuilder b;
    std::string err;
    auto reader = std::unique_ptr<Json::CharReader>(b.newCharReader());
    reader->parse(s.c_str(), s.c_str() + s.size(), &v, &err);
    return v;
}

ToolCall MakeCall(const std::string& args) {
    ToolCall call;
    call.id = "call_cortex_test";
    call.name = "cortex";
    call.arguments = args;
    return call;
}

// The devices[] array exactly as the driver's register frame would carry it.
Json::Value MakeDevicesValue(const std::string& id) {
    Json::Value devices(Json::arrayValue);
    Json::Value d(Json::objectValue);
    d["id"] = id;
    d["rate_hz"] = 12.5;
    d["stale_after_ms"] = 1500;
    Json::Value obs(Json::arrayValue);
    const char* accel[3] = {"accel_x", "accel_y", "accel_z"};
    const char* mag[3] = {"mag_x", "mag_y", "mag_z"};
    for (const char* n : accel) {
        Json::Value o(Json::objectValue);
        o["name"] = n;
        o["unit"] = "mg";
        obs.append(o);
    }
    for (const char* n : mag) {
        Json::Value o(Json::objectValue);
        o["name"] = n;
        o["unit"] = "mgauss";
        obs.append(o);
    }
    d["observables"] = obs;
    devices.append(d);
    return devices;
}

// One cortex_reading frame, as the driver sends it.
Json::Value MakeReadingValue(const std::string& device, int seq) {
    Json::Value r(Json::objectValue);
    r["type"] = "cortex_reading";
    r["device"] = device;
    r["seq"] = seq;
    r["timestamp"] = static_cast<Json::Int64>(1700000000000LL + seq * 80);  // 12.5 Hz cadence
    Json::Value vals(Json::objectValue);
    vals["accel_x"] = 1293.0 + seq;
    vals["accel_y"] = -6151.0;
    vals["accel_z"] = 15934.0;
    vals["mag_x"] = -1531.0;
    vals["mag_y"] = 1244.0;
    vals["mag_z"] = -1908.0;
    r["values"] = vals;
    return r;
}

int TestLoopbackLifecycle() {
    std::cerr << "  [cortex] loopback: declare, stream, read back...\n";
    CortexManager mgr;

    mgr.DeclareDevices("cortex-driver", MakeDevicesValue("lsm303d"));

    auto rec0 = mgr.GetDevice("lsm303d");
    Assert(rec0.has_value(), "declared device exists");
    Assert(rec0->declared, "device marked declared");
    Assert(rec0->connected, "device connected at declaration");
    Assert(rec0->node == "cortex-driver", "device bound to its node");
    Assert(rec0->stale_after_ms == 1500, "declared stale_after honored");
    Assert(rec0->rate_hz == 12.5, "declared rate honored");
    Assert(rec0->observables.size() == 6, "six observables");
    Assert(rec0->observables[0].unit == "mg", "declared unit honored");
    Assert(rec0->buffer.empty(), "no readings yet");

    for (int i = 1; i <= 3; ++i) {
        Json::Value r = MakeReadingValue("lsm303d", i);
        r["values"]["bogus_text"] = "not a number";  // must be skipped, not stored
        mgr.RecordReading("cortex-driver", r);
    }

    auto rec = mgr.GetDevice("lsm303d");
    Assert(rec->buffer.size() == 3, "three readings buffered");
    Assert(rec->buffer.back().seq == 3, "newest reading is seq 3");
    Assert(rec->last_seen_unix_ms > 0, "last_seen stamped");

    const CortexReading& newest = rec->buffer.back();
    Assert(newest.timestamp_unix_ms == 1700000000000LL + 240,
           "driver timestamp passthrough");
    Assert(newest.values.size() == 6, "six numeric values (text skipped)");
    bool foundAx = false;
    for (const auto& kv : newest.values) {
        if (kv.first == "accel_x") {
            foundAx = true;
            Assert(kv.second == 1296.0, "accel_x value exact passthrough");
        }
        Assert(kv.first != "bogus_text", "non-numeric value not stored");
    }
    Assert(foundAx, "accel_x present");
    Assert(!CortexManager::IsStale(*rec, rec->last_seen_unix_ms),
           "fresh reading is live");
    return 0;
}

int TestStaleness() {
    std::cerr << "  [cortex] staleness: silence and disconnect read stale...\n";
    CortexManager mgr;

    mgr.RecordReading("driver-a", MakeReadingValue("silent-sensor", 1));

    auto rec = mgr.GetDevice("silent-sensor");
    Assert(rec.has_value(), "auto-registered device exists");
    Assert(!rec->declared, "auto-registered device is undeclared");
    Assert(rec->node == "driver-a", "auto-registered device bound to sender");
    Assert(rec->observables.size() == 6, "observables inferred from reading");
    Assert(rec->observables[0].unit.empty(), "inferred observable has no unit");
    Assert(rec->stale_after_ms == CortexManager::kDefaultStaleAfterMs,
           "default staleness window applied");

    int64_t seen = rec->last_seen_unix_ms;
    Assert(!CortexManager::IsStale(*rec, seen + 4999), "within window is live");
    Assert(CortexManager::IsStale(*rec, seen + 5001), "beyond window is stale");

    // Disconnect overrides freshness: never current while the node is gone.
    mgr.MarkNodeDisconnected("driver-a");
    auto rec2 = mgr.GetDevice("silent-sensor");
    Assert(!rec2->connected, "device disconnected with its node");
    Assert(CortexManager::IsStale(*rec2, rec2->last_seen_unix_ms),
           "disconnected reads stale even at age 0");
    Assert(rec2->buffer.size() == 1, "readings kept for inspection after disconnect");
    return 0;
}

int TestRingCap() {
    std::cerr << "  [cortex] ring buffer: cap and eviction order...\n";
    CortexManager mgr;
    mgr.RecordReading("driver-a", MakeReadingValue("dev", 1));
    for (int i = 2; i <= 40; ++i) {
        mgr.RecordReading("driver-a", MakeReadingValue("dev", i));
    }

    auto rec = mgr.GetDevice("dev");
    Assert(rec->buffer.size() == CortexManager::kBufferCap, "buffer capped at 32");
    Assert(rec->buffer.front().seq == 9, "oldest surviving reading is seq 9");
    Assert(rec->buffer.back().seq == 40, "newest reading is seq 40");
    return 0;
}

int TestDropRules() {
    std::cerr << "  [cortex] drop rules: malformed and wrong-node readings...\n";
    CortexManager mgr;

    // Reading with no node (before register): dropped.
    mgr.RecordReading("", MakeReadingValue("ghost", 1));
    Assert(!mgr.GetDevice("ghost").has_value(), "no-node reading dropped");

    // Reading without a device id: dropped.
    Json::Value noId = MakeReadingValue("x", 1);
    noId.removeMember("device");
    mgr.RecordReading("driver-a", noId);
    Assert(!mgr.GetDevice("x").has_value(), "no-device reading dropped");

    // Reading without values: dropped.
    Json::Value noVals = MakeReadingValue("empty", 1);
    noVals.removeMember("values");
    mgr.RecordReading("driver-a", noVals);
    Assert(!mgr.GetDevice("empty").has_value(), "no-values reading dropped");

    // Reading with only non-numeric values: dropped.
    Json::Value textOnly = MakeReadingValue("texty", 1);
    textOnly["values"] = Json::Value(Json::objectValue);
    textOnly["values"]["note"] = "words";
    mgr.RecordReading("driver-a", textOnly);
    Assert(!mgr.GetDevice("texty").has_value(), "text-only reading dropped");

    // Reading for another node's device: dropped, ownership unchanged.
    mgr.DeclareDevices("owner-node", MakeDevicesValue("shared"));
    mgr.RecordReading("other-node", MakeReadingValue("shared", 1));
    auto rec = mgr.GetDevice("shared");
    Assert(rec->node == "owner-node", "device keeps its owner node");
    Assert(rec->buffer.empty(), "wrong-node reading dropped");

    // DeclareDevices with a non-array: ignored, no crash.
    mgr.DeclareDevices("driver-a", Json::Value(Json::objectValue));
    return 0;
}

int TestRedeclareResets() {
    std::cerr << "  [cortex] re-declaration: reset and cross-node rebind...\n";
    CortexManager mgr;

    mgr.RecordReading("node-a", MakeReadingValue("dev1", 1));
    mgr.RecordReading("node-a", MakeReadingValue("dev1", 2));
    Assert(mgr.GetDevice("dev1")->buffer.size() == 2, "two readings buffered");

    // Same-node re-declaration resets live state.
    mgr.DeclareDevices("node-a", MakeDevicesValue("dev1"));
    auto rec = mgr.GetDevice("dev1");
    Assert(rec->declared, "re-declared device is declared");
    Assert(rec->connected, "re-declared device is connected");
    Assert(rec->buffer.empty(), "re-declaration resets the buffer");
    Assert(rec->last_seen_unix_ms == 0, "re-declaration resets last_seen");

    // Cross-node re-declaration re-owns the device.
    mgr.DeclareDevices("node-b", MakeDevicesValue("dev1"));
    Assert(mgr.GetDevice("dev1")->node == "node-b", "cross-node rebind re-owns");
    return 0;
}

int TestToolSurface() {
    std::cerr << "  [cortex] tool: list, read, errors...\n";
    const auto dbPath = MakeTempDbPath();
    SqliteDataStore store(dbPath);
    NodeManager nodes(&store);
    CortexManager cortex;
    cortex.DeclareDevices("cortex-driver", MakeDevicesValue("lsm303d"));
    cortex.RecordReading("cortex-driver", MakeReadingValue("lsm303d", 1));

    CortexTool tool(&cortex, &nodes);

    // list (no agent store wired on the NodeManager → legacy allow-all)
    ToolResult listRes = tool.Execute(MakeCall(R"({"action":"list","__agent_id":"agent-x"})"));
    Assert(listRes.success, "list succeeds");
    Json::Value listOut = ParseJson(listRes.output);
    Assert(listOut["total"].asInt() == 1, "one device listed");
    Assert(listOut["devices"][0]["id"].asString() == "lsm303d", "device id in list");
    Assert(listOut["devices"][0]["status"].asString() == "live", "fresh device is live");
    Assert(listOut["devices"][0]["observables"][0]["unit"].asString() == "mg",
           "unit listed");

    // read
    ToolResult readRes = tool.Execute(MakeCall(R"({"action":"read","device":"lsm303d"})"));
    Assert(readRes.success, "read succeeds");
    Json::Value readOut = ParseJson(readRes.output);
    Assert(readOut["id"].asString() == "lsm303d", "read reports device id");
    Assert(readOut["node"].asString() == "cortex-driver", "read reports node");
    Assert(readOut["readings"].size() == 1, "one reading in read");
    Assert(readOut["readings"][0]["seq"].asInt64() == 1, "seq passthrough");
    Assert(readOut["readings"][0]["values"]["accel_z"].asDouble() == 15934.0,
           "value exact passthrough");
    Assert(readOut["stale"].asBool() == false, "not stale");

    // errors
    ToolResult missing = tool.Execute(MakeCall(R"({"action":"read"})"));
    Assert(!missing.success && missing.error.find("required") != std::string::npos,
           "read without device errors");

    ToolResult unknown = tool.Execute(MakeCall(R"({"action":"read","device":"nope"})"));
    Assert(!unknown.success && unknown.error.find("not found") != std::string::npos,
           "unknown device errors");

    ToolResult badAction = tool.Execute(MakeCall(R"({"action":"fly"})"));
    Assert(!badAction.success, "unknown action errors");

    // missing manager
    CortexTool dead(nullptr, nullptr);
    ToolResult noMgr = dead.Execute(MakeCall(R"({"action":"list"})"));
    Assert(!noMgr.success && noMgr.error.find("not available") != std::string::npos,
           "missing manager errors");

    // disconnect surfaces through the tool
    cortex.MarkNodeDisconnected("cortex-driver");
    ToolResult staleRes = tool.Execute(MakeCall(R"({"action":"read","device":"lsm303d"})"));
    Json::Value staleOut = ParseJson(staleRes.output);
    Assert(staleOut["connected"].asBool() == false, "tool reports disconnected");
    Assert(staleOut["stale"].asBool() == true, "tool reports stale after disconnect");
    return 0;
}

int TestGating() {
    std::cerr << "  [cortex] gating: devices follow node visibility...\n";
    const auto dbPath = MakeTempDbPath();
    SqliteDataStore store(dbPath);
    AgentStore agents(&store);
    NodeManager nodes(&store);
    nodes.SetAgentStore(&agents);
    CortexManager cortex;
    cortex.DeclareDevices("cortex-driver", MakeDevicesValue("lsm303d"));
    cortex.RecordReading("cortex-driver", MakeReadingValue("lsm303d", 1));

    CortexTool tool(&cortex, &nodes);

    // Agent restricted to a different node: the device is invisible.
    Agent restricted;
    restricted.name = "restricted-agent";
    restricted.allowed_nodes = {"some-other-node"};
    Agent created = agents.Create(restricted);
    Assert(!created.id.empty(), "restricted agent created");

    ToolResult listRes = tool.Execute(MakeCall(
        "{\"action\":\"list\",\"__agent_id\":\"" + created.id + "\"}"));
    Assert(listRes.success, "list succeeds for restricted agent");
    Json::Value listOut = ParseJson(listRes.output);
    Assert(listOut["total"].asInt() == 0, "restricted agent sees no devices");

    ToolResult readRes = tool.Execute(MakeCall(
        "{\"action\":\"read\",\"device\":\"lsm303d\",\"__agent_id\":\"" + created.id + "\"}"));
    Assert(!readRes.success && readRes.error.find("not visible") != std::string::npos,
           "restricted agent cannot read");

    // Empty allowed_nodes = all nodes.
    Agent open;
    open.name = "open-agent";
    Agent createdOpen = agents.Create(open);
    Assert(!createdOpen.id.empty(), "open agent created");

    ToolResult openList = tool.Execute(MakeCall(
        "{\"action\":\"list\",\"__agent_id\":\"" + createdOpen.id + "\"}"));
    Json::Value openOut = ParseJson(openList.output);
    Assert(openOut["total"].asInt() == 1, "open agent sees devices");
    return 0;
}

} // namespace

int main() {
    std::cerr << "[cortex-tests] running...\n";
    TestLoopbackLifecycle();
    TestStaleness();
    TestRingCap();
    TestDropRules();
    TestRedeclareResets();
    TestToolSurface();
    TestGating();

    if (g_failures > 0) {
        std::cerr << "  " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cerr << "  all cortex tests passed\n";
    return 0;
}
