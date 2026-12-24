#include "animus_kernel/tools/CortexTool.h"

#include "animus_kernel/CortexManager.h"
#include "animus_kernel/NodeManager.h"

#include <chrono>
#include <memory>

#include <json/json.h>

namespace animus::kernel {

namespace {

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

Json::Value ObservablesJson(const std::vector<CortexObservable>& observables) {
    Json::Value arr(Json::arrayValue);
    for (const auto& ob : observables) {
        Json::Value o(Json::objectValue);
        o["name"] = ob.name;
        o["unit"] = ob.unit;
        arr.append(o);
    }
    return arr;
}

Json::Value ReadingsJson(const std::deque<CortexReading>& buffer) {
    Json::Value arr(Json::arrayValue);
    for (const auto& r : buffer) {
        Json::Value rj(Json::objectValue);
        rj["seq"] = static_cast<Json::Int64>(r.seq);
        rj["timestamp"] = static_cast<Json::Int64>(r.timestamp_unix_ms);
        rj["received"] = static_cast<Json::Int64>(r.received_unix_ms);
        Json::Value vals(Json::objectValue);
        for (const auto& kv : r.values) {
            vals[kv.first] = kv.second;
        }
        rj["values"] = vals;
        arr.append(rj);
    }
    return arr;
}

} // namespace

CortexTool::CortexTool(CortexManager* cortexManager, NodeManager* nodeManager)
    : m_cortexManager(cortexManager), m_nodeManager(nodeManager) {}

ToolDefinition CortexTool::GetDefinition() const {
    ToolDefinition def;
    def.name = "cortex";
    def.description = "Query the cortex: external devices (e.g. sensors) streaming into this "
                      "instance. Use action 'list' to see devices and their status, 'read' for "
                      "the latest readings of one device. Readings carry a staleness verdict — "
                      "a silent or disconnected device reads as stale, never as current.";
    def.resultMode = ToolResultMode::deliver_to_model;
    def.parameters.push_back({"action", "string",
        "Action: 'list' (show devices) or 'read' (latest readings of one device)", true});
    def.parameters.push_back({"device", "string",
        "Device id (required for the 'read' action)", false});
    return def;
}

ToolResult CortexTool::Execute(const ToolCall& call) {
    ToolResult result;
    result.call_id = call.id;

    if (!m_cortexManager) {
        result.success = false;
        result.error = "cortex manager not available";
        return result;
    }

    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto reader = std::unique_ptr<Json::CharReader>(builder.newCharReader());
    if (!reader->parse(call.arguments.c_str(),
                       call.arguments.c_str() + call.arguments.size(),
                       &args, &parseErr)) {
        result.success = false;
        result.error = "failed to parse arguments: " + parseErr;
        return result;
    }

    std::string agentId = args.get("__agent_id", "").asString();
    std::string action = args.get("action", "").asString();

    if (action == "list") {
        return HandleList(agentId);
    } else if (action == "read") {
        return HandleRead(agentId, call.arguments);
    } else {
        result.success = false;
        result.error = "unknown action: " + action + ". Available: list, read";
        return result;
    }
}

ToolResult CortexTool::HandleList(const std::string& agentId) {
    ToolResult result;
    result.call_id = "";

    int64_t nowMs = NowMs();
    auto devices = m_cortexManager->ListDevices();

    Json::Value root(Json::objectValue);
    Json::Value devicesArr(Json::arrayValue);
    int visible = 0;
    for (const auto& rec : devices) {
        if (m_nodeManager && !m_nodeManager->IsNodeAllowedForAgent(rec.node, agentId)) {
            continue;  // visibility follows the device's node
        }
        ++visible;
        Json::Value d(Json::objectValue);
        d["id"] = rec.id;
        d["node"] = rec.node;
        d["status"] = CortexManager::IsStale(rec, nowMs) ? "stale" : "live";
        d["connected"] = rec.connected;
        d["declared"] = rec.declared;
        d["rate_hz"] = rec.rate_hz;
        d["age_ms"] = rec.last_seen_unix_ms > 0
            ? Json::Value(Json::Int64(nowMs - rec.last_seen_unix_ms))
            : Json::Value();  // null: no reading yet
        d["stale_after_ms"] = static_cast<Json::Int64>(rec.stale_after_ms);
        d["observables"] = ObservablesJson(rec.observables);
        devicesArr.append(d);
    }
    root["total"] = static_cast<Json::UInt>(visible);
    root["devices"] = devicesArr;

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, root);
    return result;
}

ToolResult CortexTool::HandleRead(const std::string& agentId, const std::string& rawArgs) {
    ToolResult result;
    result.call_id = "";

    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto reader = std::unique_ptr<Json::CharReader>(builder.newCharReader());
    reader->parse(rawArgs.c_str(), rawArgs.c_str() + rawArgs.size(), &args, &parseErr);

    std::string id = args.get("device", "").asString();
    if (id.empty()) {
        result.success = false;
        result.error = "required: device";
        return result;
    }

    auto rec = m_cortexManager->GetDevice(id);
    if (!rec) {
        result.success = false;
        result.error = "device not found: " + id;
        return result;
    }
    if (m_nodeManager && !m_nodeManager->IsNodeAllowedForAgent(rec->node, agentId)) {
        result.success = false;
        result.error = "device not visible to this agent: " + id;
        return result;
    }

    int64_t nowMs = NowMs();

    Json::Value root(Json::objectValue);
    root["id"] = rec->id;
    root["node"] = rec->node;
    root["status"] = CortexManager::IsStale(*rec, nowMs) ? "stale" : "live";
    root["connected"] = rec->connected;
    root["declared"] = rec->declared;
    root["rate_hz"] = rec->rate_hz;
    root["stale_after_ms"] = static_cast<Json::Int64>(rec->stale_after_ms);
    root["age_ms"] = rec->last_seen_unix_ms > 0
        ? Json::Value(Json::Int64(nowMs - rec->last_seen_unix_ms))
        : Json::Value();
    root["last_seen"] = rec->last_seen_unix_ms > 0
        ? Json::Value(Json::Int64(rec->last_seen_unix_ms))
        : Json::Value();
    root["stale"] = CortexManager::IsStale(*rec, nowMs);
    root["observables"] = ObservablesJson(rec->observables);
    root["readings"] = ReadingsJson(rec->buffer);

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, root);
    return result;
}

} // namespace animus::kernel
