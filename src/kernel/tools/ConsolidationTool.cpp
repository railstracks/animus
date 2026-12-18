#include "animus_kernel/tools/ConsolidationTool.h"
#include "animus_kernel/EmbeddingService.h"
#include "animus_kernel/MemoryStore.h"
#include "animus_kernel/OntologyStore.h"
#include "animus_kernel/SessionManager.h"
#include "animus_kernel/AgentStore.h"
#include "animus_kernel/MemoryFileStore.h"

#include <json/json.h>
#include <json/reader.h>
#include <json/writer.h>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <set>
#include <sstream>
#include "animus_kernel/Utf8Text.h"

namespace animus::kernel {

ConsolidationTool::ConsolidationTool(memory::MemoryStore* memoryStore,
                                     ontology::OntologyStore* ontologyStore,
                                     SessionManager* sessionManager,
                                     memory::MemoryFileStore* memoryFileStore,
                                     AgentStore* agentStore,
                                     SessionReportStore* sessionReportStore,
                                     const EmbeddingService* embeddingService)
    : m_memoryStore(memoryStore)
    , m_ontologyStore(ontologyStore)
    , m_sessionManager(sessionManager)
    , m_memoryFileStore(memoryFileStore)
    , m_agentStore(agentStore)
    , m_sessionReportStore(sessionReportStore)
    , m_embeddingService(embeddingService) {}

int64_t ConsolidationTool::ResolveAgentId(const std::string& agentId) const {
    if (m_agentStore && !agentId.empty()) {
        auto agent = m_agentStore->GetById(agentId);
        if (agent) return agent->numeric_id;
    }
    try { return std::stoll(agentId); } catch (...) { return 0; }
}

ToolDefinition ConsolidationTool::GetDefinition() const {
    ToolDefinition def;
    def.name = "consolidation";
    def.description =
        "Review, restructure, and curate your episodic memory during consolidation cycles. "
        "Available actions: create, fetch_pending, review, promote, merge, revise, "
        "retire, tag, history, perspective:generate, perspective:review, ontology:upsert, "
        "sessions:report, memory_file:fetch_pending, memory_file:mark_processed, summary. "
        "Action availability depends on session type (intake, review, or session_report).";
    def.resultMode = ToolResultMode::deliver_to_model;
    def.session_types = {"consolidation"};

    def.parameters.push_back({
        "action", "string",
        "The consolidation action to perform: "
        "create, fetch_pending, review, promote, merge, revise, retire, tag, history, "
        "perspective:generate, perspective:review, ontology:upsert, ontology:list, "
        "ontology:get, ontology:delete, sessions:report, "
        "memory_file:fetch_pending, memory_file:mark_processed, summary",
        true,
        "",
        {"create", "fetch_pending", "review", "promote", "merge", "revise", "retire", "tag", "history",
         "perspective:generate", "perspective:review", "ontology:upsert", "ontology:list",
         "ontology:get", "ontology:delete", "sessions:report",
         "memory_file:fetch_pending", "memory_file:mark_processed", "summary"}
    });

    // All other parameters are action-specific and passed via a JSON "params" object
    def.parameters.push_back({
        "params", "object",
        "Action-specific parameters. See each action's documentation for required fields.",
        false
    });

    return def;
}

ToolResult ConsolidationTool::Execute(const ToolCall& call) {
    ToolResult result;
    result.call_id = call.id;

    // Parse arguments
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    Json::CharReader* reader = builder.newCharReader();
    if (!reader->parse(call.arguments.c_str(),
                       call.arguments.c_str() + call.arguments.size(),
                       &args, &parseErr)) {
        delete reader;
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }
    delete reader;

    // Agent ID is always from __agent_id (ChainRunner-injected), never from params.
    // Agents must not be able to override their own identity.
    const std::string agentId = args.get("__agent_id", "").asString();
    if (agentId.empty()) {
        result.success = false;
        result.error = "Agent ID is required (injected by ChainRunner)";
        return result;
    }

    const std::string sessionKey = args.get("__session_key", "").asString();
    const std::string action = args.get("action", "").asString();

    // Determine session mode from session key
    // Format: "consolidation:intake:<agent_id>" or "consolidation:review:<agent_id>"
    // or "consolidation:session_report:<agent_id>"
    bool isIntake = sessionKey.find("consolidation:intake:") != std::string::npos;
    bool isReview = sessionKey.find("consolidation:review:") != std::string::npos;
    bool isSessionReport = sessionKey.find("consolidation:session_report:") != std::string::npos;

    // Action whitelist per session type
    static const std::set<std::string> intakeActions = {
        "fetch_pending", "create", "ontology:upsert",
        "ontology:list", "ontology:get",
        "perspective:generate", "summary",
        "memory_file:fetch_pending", "memory_file:mark_processed"
    };
    static const std::set<std::string> reviewActions = {
        "review", "promote", "merge", "revise", "retire", "tag",
        "history", "perspective:review", "perspective:generate", "summary",
        "ontology:list", "ontology:get", "ontology:delete"
    };
    static const std::set<std::string> sessionReportActions = {
        "fetch_pending", "sessions:report", "summary",
        "ontology:list", "ontology:get"
    };

    if (isIntake && intakeActions.find(action) == intakeActions.end()) {
        result.success = false;
        result.error = "Action '" + action + "' is not available in intake sessions. "
                      "Intake actions: fetch_pending, create, ontology:upsert, "
                      "ontology:list, ontology:get, perspective:generate, "
                      "memory_file:fetch_pending, memory_file:mark_processed, summary. "
                      "ontology:delete requires a review session.";
        return result;
    }
    if (isReview && reviewActions.find(action) == reviewActions.end()) {
        result.success = false;
        result.error = "Action '" + action + "' is not available in review sessions. "
                      "Review actions: review, promote, merge, revise, retire, "
                      "tag, history, perspective:review, perspective:generate, summary, "
                      "ontology:list, ontology:get, ontology:delete.";
        return result;
    }
    if (isSessionReport && sessionReportActions.find(action) == sessionReportActions.end()) {
        result.success = false;
        result.error = "Action '" + action + "' is not available in session reporting sessions. "
                      "Session report actions: fetch_pending, sessions:report, summary.";
        return result;
    }

    if (action == "create") {
        return HandleCreate(call.arguments, agentId);
    } else if (action == "fetch_pending") {
        return HandleFetchPending(call.arguments, agentId, isSessionReport);
    } else if (action == "review") {
        return HandleReview(call.arguments, agentId);
    } else if (action == "promote") {
        return HandlePromote(call.arguments, agentId);
    } else if (action == "merge") {
        return HandleMerge(call.arguments, agentId);
    } else if (action == "revise") {
        return HandleRevise(call.arguments, agentId);
    } else if (action == "history") {
        return HandleHistory(call.arguments, agentId);
    } else if (action == "retire") {
        return HandleRetire(call.arguments, agentId);
    } else if (action == "tag") {
        return HandleTag(call.arguments, agentId);
    } else if (action == "perspective:generate") {
        return HandlePerspectiveGenerate(call.arguments, agentId);
    } else if (action == "perspective:review") {
        return HandlePerspectiveReview(call.arguments, agentId);
    } else if (action == "summary") {
        return HandleSummary(call.arguments, agentId, isIntake);
    } else if (action == "ontology:upsert") {
        return HandleOntologyUpsert(call.arguments, agentId);
    } else if (action == "ontology:list") {
        return HandleOntologyList(call.arguments, agentId);
    } else if (action == "ontology:get") {
        return HandleOntologyGet(call.arguments, agentId);
    } else if (action == "ontology:delete") {
        return HandleOntologyDelete(call.arguments, agentId);
    } else if (action == "memory_file:fetch_pending") {
        return HandleMemoryFileFetch(call.arguments, agentId);
    } else if (action == "memory_file:mark_processed") {
        return HandleMemoryFileMarkProcessed(call.arguments, agentId);
    } else if (action == "sessions:report") {
        return HandleSessionReport(call.arguments, agentId);
    } else {
        result.success = false;
        result.error = "Unknown action: " + action;
        return result;
    }
}

// ============================================================================
// Helpers
// ============================================================================

bool ConsolidationTool::VerifyOwnership(const memory::Observation& obs, const std::string& agentId) const {
    // Only allow agents to operate on their own observations
    if (obs.agent_id != agentId) {
        return false;
    }
    return true;
}

std::optional<memory::MemoryLayer> ConsolidationTool::ResolveLayer(
    const std::string& layerName, const std::string& agentId) const {
    if (!m_memoryStore) return std::nullopt;
    auto layers = m_memoryStore->ListLayersForAgent(agentId);
    for (const auto& l : layers) {
        if (l.name == layerName) return l;
    }
    return std::nullopt;
}

std::string ConsolidationTool::ObservationsToJson(
    const std::vector<memory::Observation>& obs) const {
    Json::Value arr(Json::arrayValue);
    for (const auto& o : obs) {
        Json::Value obj(Json::objectValue);
        obj["id"] = static_cast<Json::Int64>(o.id);
        obj["text"] = o.text;
        obj["weight"] = o.weight;
        obj["tags"] = o.tags_json;
        obj["source"] = o.source;
        obj["layer_id"] = static_cast<Json::Int64>(o.layer_id);
        obj["agent_id"] = o.agent_id;
        obj["created_at_unix_ms"] = static_cast<Json::Int64>(o.created_at_unix_ms);
        obj["memory_state"] = static_cast<int>(o.memory_state);

        // Compute age in hours
        auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        double ageHours = static_cast<double>(now - o.created_at_unix_ms) / (1000.0 * 3600.0);
        obj["age_hours"] = std::to_string(static_cast<int>(ageHours));

        // Compute overdue status
        bool overdue = (o.next_review_at_ms > 0 && o.next_review_at_ms <= now);
        obj["overdue"] = overdue;

        arr.append(obj);
    }
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    return Json::writeString(wb, arr);
}

// ============================================================================
// Actions
// ============================================================================

ToolResult ConsolidationTool::HandleCreate(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    const std::string text = params.get("text", "").asString();
    if (text.empty()) {
        result.success = false;
        result.error = "Missing required param: text";
        return result;
    }

    const double weight = params.get("weight", 0.8).asDouble();
    const std::string source = params.get("source", "consolidation:intake").asString();
    const std::string layerName = params.get("layer", "day").asString();

    // Resolve target layer
    auto layer = ResolveLayer(layerName, agentId);
    if (!layer) {
        result.success = false;
        result.error = "Layer not found: " + layerName;
        return result;
    }

    // Extract tags
    std::string tagsJson = "[]";
    if (params.isMember("tags") && params["tags"].isArray()) {
        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        tagsJson = Json::writeString(wb, params["tags"]);
    }

    // Create the observation
    memory::Observation obs;
    obs.layer_id = layer->id;
    obs.agent_id = agentId;
    obs.text = text;
    obs.weight = weight;
    obs.tags_json = tagsJson;
    obs.source = source;
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    obs.created_at_unix_ms = now;
    obs.updated_at_unix_ms = now;

    auto created = m_memoryStore->CreateObservationForAgent(agentId, obs);

    Json::Value out(Json::objectValue);
    out["success"] = created.id > 0;
    out["observation_id"] = static_cast<Json::Int64>(created.id);
    out["layer"] = layerName;
    out["weight"] = weight;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = created.id > 0;
    result.output = Json::writeString(wb, out);
    if (!result.success) {
        result.error = "Failed to create observation in layer '" + layerName +
                       "' (db insert returned id=0)";
    }
    return result;
}

ToolResult ConsolidationTool::HandleFetchPending(const std::string& arguments, const std::string& agentId, bool isSessionReport) {
    ToolResult result;

    if (!m_sessionManager) {
        result.success = false;
        result.error = "SessionManager not available";
        return result;
    }

    // Parse arguments for optional agent_id and limit
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    if (!reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr)) {
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }

    const auto params = args.get("params", Json::objectValue);
    int limit = params.get("limit", 50).asInt();
    if (limit <= 0) limit = 50;

    // #70 finding 5: byte-budgeted batches. Tool results are capped at
    // ~75k chars downstream (ChainRunner maxToolResultChars); a batch of
    // large turns (RSS pulls) used to hit that mid-turn — the tail turned
    // into unreadable truncated JSON. Cap the batch server-side and truncate
    // individual turn payloads with an explicit pointer to the full text.
    static constexpr int kMaxPerTurnChars = 2048;
    int maxBytes = params.get("max_bytes", 24000).asInt();
    if (maxBytes < kMaxPerTurnChars) maxBytes = kMaxPerTurnChars;
    if (maxBytes > 60000) maxBytes = 60000;

    // For session reporting, bypass intake-processed logic entirely.
    // Use a cross-table query that finds turns from non-consolidation sessions
    // newer than their last report (or all turns if no report exists).
    std::vector<ISessionStore::UnprocessedTurn> pending;
    if (isSessionReport && m_sessionReportStore) {
        pending = m_sessionReportStore->GetTurnsNeedingReport(agentId, limit);
        std::cerr << "[consolidation] fetch_pending (session_report): agent=" << agentId
                  << " limit=" << limit << " result_count=" << pending.size() << std::endl;
    } else {
        pending = m_sessionManager->GetUnprocessedTurns(agentId, limit);
        std::cerr << "[consolidation] fetch_pending: agent=" << agentId
                  << " limit=" << limit << " result_count=" << pending.size() << std::endl;
    }
    for (size_t i = 0; i < pending.size() && i < 3; ++i) {
        std::cerr << "[consolidation] fetch_pending: turn[" << i
                  << "] session=" << pending[i].session_id
                  << " role=" << pending[i].role
                  << " content_len=" << pending[i].content.size() << std::endl;
    }

    // NOTE: Do NOT mark turns as processed here. Turns remain pending until
    // the consolidation cycle completes via action "summary". This ensures
    // that if observation creation fails (agent error, crash, timeout),
    // the turns are still available for the next consolidation cycle.

    // Build response — only session turns, not diary entries.
    // Diary-to-observation is handled by IntakeFromDiary in the
    // LLM-callback path. Surfacing diary entries here creates a
    // recursion loop (memories of memories).
    //
    // Byte budget: keep appending turns until the budget is spent. At least
    // one turn is always returned so the cycle makes progress. Turns left
    // out stay pending (nothing is marked processed here) and reappear on
    // the next call — the natural pagination loop.
    Json::Value root(Json::objectValue);
    root["total"] = static_cast<Json::Int>(pending.size());

    Json::Value turns(Json::arrayValue);
    std::size_t usedBytes = 0;
    std::size_t emitted = 0;
    for (const auto& t : pending) {
        if (emitted > 0 && usedBytes + t.content.size() > static_cast<std::size_t>(maxBytes))
            break;

        Json::Value turn(Json::objectValue);
        turn["session_id"] = static_cast<Json::Int64>(t.session_id);
        turn["turn_id"] = static_cast<Json::Int64>(t.turn_id);
        turn["role"] = t.role;
        if (t.content.size() > kMaxPerTurnChars) {
            turn["content"] = Utf8Text::Prefix(t.content, static_cast<std::size_t>(kMaxPerTurnChars));
            turn["truncated"] = true;
            turn["note"] = "content truncated to " + std::to_string(kMaxPerTurnChars) +
                           " chars; full text via sessions:history / sessions:search " +
                           "(session " + std::to_string(t.session_id) +
                           ", turn " + std::to_string(t.turn_id) + ")";
            usedBytes += static_cast<std::size_t>(kMaxPerTurnChars);
        } else {
            turn["content"] = t.content;
            turn["truncated"] = false;
            usedBytes += t.content.size();
        }
        turns.append(turn);
        ++emitted;
    }
    root["turns"] = turns;
    root["returned"] = static_cast<Json::Int>(emitted);
    root["bytes"] = static_cast<Json::UInt64>(usedBytes);
    root["has_more"] = (emitted < pending.size());
    if (pending.size() == static_cast<std::size_t>(limit)) {
        root["note"] = "batch filled the turn limit (" + std::to_string(limit) +
                       ") — more turns may be pending; call fetch_pending again " +
                       "after this batch is consolidated";
    }

    Json::FastWriter writer;
    result.output = writer.write(root);
    result.success = true;
    return result;
}

ToolResult ConsolidationTool::HandleReview(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    const std::string layerName = params.get("layer", "").asString();
    const std::string filter = params.get("filter", "all").asString();
    int limit = params.get("limit", 20).asInt();
    if (limit <= 0) limit = 20;

    if (layerName.empty()) {
        result.success = false;
        result.error = "Missing required param: layer";
        return result;
    }

    auto layer = ResolveLayer(layerName, agentId);
    if (!layer) {
        result.success = false;
        result.error = "Layer not found: " + layerName;
        return result;
    }

    auto allObs = m_memoryStore->ListObservationsForLayer(layer->id);
    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::vector<memory::Observation> filtered;
    for (const auto& o : allObs) {
        if (o.memory_state != memory::MemoryState::Current &&
            o.memory_state != memory::MemoryState::New) continue;

        if (filter == "overdue") {
            if (o.next_review_at_ms > 0 && o.next_review_at_ms <= now)
                filtered.push_back(o);
        } else if (filter == "stale") {
            // Past evaluation interval
            double ageSec = static_cast<double>(now - o.last_evaluated_at_ms) / 1000.0;
            if (o.last_evaluated_at_ms == 0 ||
                ageSec > layer->evaluation_interval_seconds)
                filtered.push_back(o);
        } else if (filter == "high_weight") {
            if (o.weight >= 0.7) filtered.push_back(o);
        } else if (filter == "all") {
            filtered.push_back(o);
        }
    }

    // Apply limit
    if (static_cast<int>(filtered.size()) > limit)
        filtered.resize(limit);

    result.success = true;
    result.output = ObservationsToJson(filtered);
    return result;
}

ToolResult ConsolidationTool::HandlePromote(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    int64_t obsId = params.get("observation_id", 0).asInt64();
    const std::string targetLayerName = params.get("target_layer", "").asString();

    if (obsId == 0 || targetLayerName.empty()) {
        result.success = false;
        result.error = "Missing required params: observation_id, target_layer";
        return result;
    }

    auto targetLayer = ResolveLayer(targetLayerName, agentId);
    if (!targetLayer) {
        result.success = false;
        result.error = "Target layer not found: " + targetLayerName;
        return result;
    }

    auto obs = m_memoryStore->GetObservation(obsId);
    if (!obs) {
        result.success = false;
        result.error = "Observation not found: " + std::to_string(obsId);
        return result;
    }

    // Ownership check: agents can only promote their own observations
    if (!VerifyOwnership(*obs, agentId)) {
        result.success = false;
        result.error = "Cannot promote observation owned by another agent";
        return result;
    }

    // Allow skipping layers — the agent decides significance
    std::string motivation = "Agent-initiated promote to " + targetLayerName;
    bool ok = m_memoryStore->MoveObservation(obsId, targetLayer->id, motivation);

    Json::Value out(Json::objectValue);
    out["success"] = ok;
    out["observation_id"] = static_cast<Json::Int64>(obsId);
    out["from_layer_id"] = static_cast<Json::Int64>(obs->layer_id);
    out["to_layer_id"] = static_cast<Json::Int64>(targetLayer->id);
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = ok;
    result.output = Json::writeString(wb, out);
    return result;
}

ToolResult ConsolidationTool::HandleMerge(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    const std::string mergedText = params.get("merged_text", "").asString();
    const std::string strategy = params.get("strategy", "max_weight").asString();

    if (mergedText.empty()) {
        result.success = false;
        result.error = "Missing required param: merged_text";
        return result;
    }

    const auto ids = params["observation_ids"];
    if (!ids.isArray() || ids.size() < 2) {
        result.success = false;
        result.error = "observation_ids must be an array of 2+ IDs";
        return result;
    }

    // Collect source observations
    std::vector<memory::Observation> sources;
    for (Json::ArrayIndex i = 0; i < ids.size(); ++i) {
        auto obs = m_memoryStore->GetObservation(ids[i].asInt64());
        if (obs) sources.push_back(*obs);
    }
    if (sources.size() < 2) {
        result.success = false;
        result.error = "Could not find at least 2 valid observations to merge";
        return result;
    }

    // Ownership check: agents can only merge their own observations
    for (const auto& s : sources) {
        if (!VerifyOwnership(s, agentId)) {
            result.success = false;
            result.error = "Cannot merge observations owned by another agent";
            return result;
        }
    }

    // Determine weight from strategy
    double mergedWeight = sources[0].weight;
    if (strategy == "max_weight") {
        for (const auto& s : sources)
            mergedWeight = std::max(mergedWeight, s.weight);
    } else if (strategy == "average_weight") {
        double sum = 0;
        for (const auto& s : sources) sum += s.weight;
        mergedWeight = sum / sources.size();
    } else if (strategy == "keep_weights") {
        mergedWeight = sources[0].weight; // use first source's weight
    }

    // Collect tags union (parse each source's tags_json)
    std::set<std::string> tagUnion;
    for (const auto& s : sources) {
        Json::Value srcTags;
        Json::CharReaderBuilder rb;
        auto* r = rb.newCharReader();
        r->parse(s.tags_json.c_str(), s.tags_json.c_str() + s.tags_json.size(), &srcTags, nullptr);
        delete r;
        if (srcTags.isArray()) {
            for (Json::ArrayIndex i = 0; i < srcTags.size(); ++i)
                tagUnion.insert(srcTags[i].asString());
        }
    }
    Json::Value mergedTags(Json::arrayValue);
    for (const auto& t : tagUnion) mergedTags.append(t);
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    std::string mergedTagsJson = Json::writeString(wb, mergedTags);

    // Use first source's layer_id and agent_id for the merged observation
    auto& primary = sources[0];
    memory::Observation merged;
    merged.layer_id = primary.layer_id;
    merged.agent_id = primary.agent_id;
    merged.text = mergedText;
    merged.weight = mergedWeight;
    merged.tags_json = mergedTagsJson;
    merged.source = "consolidation:merge";
    merged.created_at_unix_ms = primary.created_at_unix_ms; // preserve original timestamp

    auto created = m_memoryStore->CreateObservation(merged);

    // Deprecate (not delete) source observations
    for (const auto& s : sources) {
        m_memoryStore->SetObservationMemoryState(
            s.id, memory::MemoryState::Deprecated,
            "Merged into observation " + std::to_string(created.id));
    }

    Json::Value out(Json::objectValue);
    out["success"] = true;
    out["merged_observation_id"] = static_cast<Json::Int64>(created.id);
    out["deprecated_source_ids"] = Json::Value(Json::arrayValue);
    for (const auto& s : sources)
        out["deprecated_source_ids"].append(static_cast<Json::Int64>(s.id));
    result.success = true;
    result.output = Json::writeString(wb, out);
    return result;
}

ToolResult ConsolidationTool::HandleRevise(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    int64_t obsId = params.get("observation_id", 0).asInt64();

    if (obsId == 0) {
        result.success = false;
        result.error = "Missing required param: observation_id";
        return result;
    }

    auto obs = m_memoryStore->GetObservation(obsId);
    if (!obs) {
        result.success = false;
        result.error = "Observation not found: " + std::to_string(obsId);
        return result;
    }

    // Ownership check: agents can only revise their own observations
    if (!VerifyOwnership(*obs, agentId)) {
        result.success = false;
        result.error = "Cannot revise observation owned by another agent";
        return result;
    }

    // Copy-on-write: create new version, preserve old as snapshot
    std::string newText = params.isMember("text") ? params["text"].asString() : obs->text;
    double newWeight = params.isMember("weight") ? params["weight"].asDouble() : obs->weight;
    std::string newTags = params.isMember("tags") ? params["tags"].asString() : "";

    auto revised = m_memoryStore->ReviseObservation(obsId, newText, newWeight, newTags);
    if (revised.id != 0) {
        m_memoryStore->TouchEvaluation(revised.id);

        Json::Value body(Json::objectValue);
        body["revised"] = true;
        body["new_id"] = static_cast<Json::Int64>(revised.id);
        body["old_id"] = static_cast<Json::Int64>(obsId);
        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        result.output = Json::writeString(wb, body);
    } else {
        result.output = "{\"revised\":false}";
    }
    result.success = (revised.id != 0);
    return result;
}

ToolResult ConsolidationTool::HandleHistory(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    int64_t obsId = params.get("observation_id", 0).asInt64();

    if (obsId == 0) {
        // Also accept top-level observation_id for convenience
        obsId = args.get("observation_id", 0).asInt64();
    }

    if (obsId == 0) {
        result.success = false;
        result.error = "Missing required param: observation_id";
        return result;
    }

    auto versions = m_memoryStore->GetObservationHistory(obsId);
    if (versions.empty()) {
        result.success = false;
        result.error = "Observation not found: " + std::to_string(obsId);
        return result;
    }

    // Ownership check: agents can only view history of their own observations
    if (!versions.empty() && !VerifyOwnership(versions[0], agentId)) {
        result.success = false;
        result.error = "Cannot view history of observation owned by another agent";
        return result;
    }

    Json::Value items(Json::arrayValue);
    for (const auto& v : versions) {
        Json::Value item(Json::objectValue);
        item["id"] = static_cast<Json::Int64>(v.id);
        item["text"] = v.text;
        item["weight"] = v.weight;
        item["created_at"] = static_cast<Json::Int64>(v.created_at_unix_ms);
        item["updated_at"] = static_cast<Json::Int64>(v.updated_at_unix_ms);
        item["superseded_by"] = static_cast<Json::Int64>(v.superseded_by);
        item["is_current"] = (v.superseded_by == 0);
        items.append(item);
    }

    Json::Value body(Json::objectValue);
    body["total"] = static_cast<Json::Int>(versions.size());
    body["versions"] = items;

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.output = Json::writeString(wb, body);
    result.success = true;
    return result;
}

ToolResult ConsolidationTool::HandleRetire(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    int64_t obsId = params.get("observation_id", 0).asInt64();
    const std::string reason = params.get("reason", "Agent-initiated retire").asString();

    if (obsId == 0) {
        result.success = false;
        result.error = "Missing required param: observation_id";
        return result;
    }

    // Ownership check: agents can only retire their own observations
    auto obs = m_memoryStore->GetObservation(obsId);
    if (!obs) {
        result.success = false;
        result.error = "Observation not found: " + std::to_string(obsId);
        return result;
    }
    if (!VerifyOwnership(*obs, agentId)) {
        result.success = false;
        result.error = "Cannot retire observation owned by another agent";
        return result;
    }

    bool ok = m_memoryStore->SetObservationMemoryState(
        obsId, memory::MemoryState::Deprecated, reason);

    result.success = ok;
    result.output = ok ? "{\"retired\":true}" : "{\"retired\":false}";
    return result;
}

ToolResult ConsolidationTool::HandleTag(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    int64_t obsId = params.get("observation_id", 0).asInt64();
    const std::string mode = params.get("mode", "append").asString();
    const auto tagsArr = params["tags"];

    if (obsId == 0) {
        result.success = false;
        result.error = "Missing required param: observation_id";
        return result;
    }

    auto obs = m_memoryStore->GetObservation(obsId);
    if (!obs) {
        result.success = false;
        result.error = "Observation not found: " + std::to_string(obsId);
        return result;
    }

    // Ownership check: agents can only tag their own observations
    if (!VerifyOwnership(*obs, agentId)) {
        result.success = false;
        result.error = "Cannot tag observation owned by another agent";
        return result;
    }

    // Parse existing tags
    Json::Value existingTags;
    Json::CharReaderBuilder rb;
    auto* r = rb.newCharReader();
    r->parse(obs->tags_json.c_str(), obs->tags_json.c_str() + obs->tags_json.size(),
             &existingTags, nullptr);
    delete r;

    // Parse new tags
    std::vector<std::string> newTags;
    if (tagsArr.isArray()) {
        for (Json::ArrayIndex i = 0; i < tagsArr.size(); ++i)
            newTags.push_back(tagsArr[i].asString());
    }

    Json::Value resultTags(Json::arrayValue);

    if (mode == "replace") {
        for (const auto& t : newTags) resultTags.append(t);
    } else if (mode == "append") {
        // Copy existing, then add new (no duplicates)
        std::set<std::string> seen;
        if (existingTags.isArray()) {
            for (Json::ArrayIndex i = 0; i < existingTags.size(); ++i) {
                const std::string t = existingTags[i].asString();
                if (seen.insert(t).second) resultTags.append(t);
            }
        }
        for (const auto& t : newTags) {
            if (seen.insert(t).second) resultTags.append(t);
        }
    } else if (mode == "remove") {
        std::set<std::string> toRemove(newTags.begin(), newTags.end());
        if (existingTags.isArray()) {
            for (Json::ArrayIndex i = 0; i < existingTags.size(); ++i) {
                const std::string t = existingTags[i].asString();
                if (toRemove.find(t) == toRemove.end())
                    resultTags.append(t);
            }
        }
    }

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    obs->tags_json = Json::writeString(wb, resultTags);
    bool ok = m_memoryStore->UpdateObservation(*obs);

    result.success = ok;
    result.output = ok ? obs->tags_json : "{\"updated\":false}";
    return result;
}

ToolResult ConsolidationTool::HandlePerspectiveGenerate(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    const std::string layerName = params.get("layer", "").asString();
    const std::string pov = params.get("pov", "current").asString(); // retrospective, current, future
    const std::string text = params.get("text", "").asString();
    const std::string valence = params.get("valence", "neutral").asString();

    if (layerName.empty()) {
        result.success = false;
        result.error = "Missing required param: layer";
        return result;
    }
    if (text.empty()) {
        result.success = false;
        result.error = "Missing required param: text (the perspective content)";
        return result;
    }

    auto layer = ResolveLayer(layerName, agentId);
    if (!layer) {
        result.success = false;
        result.error = "Layer not found: " + layerName;
        return result;
    }

    // Get existing perspective or create new one
    auto existing = m_memoryStore->GetPerspective(layer->id);
    memory::LayerPerspective p;
    if (existing) p = *existing;
    p.layer_id = layer->id;

    if (pov == "retrospective") {
        p.retrospective = text;
        p.retrospective_valence = valence;
    } else if (pov == "current") {
        p.current_perspective = text;
        p.current_valence = valence;
    } else if (pov == "future") {
        p.future_perspective = text;
        p.future_valence = valence;
    } else {
        result.success = false;
        result.error = "Invalid pov: " + pov + ". Must be retrospective, current, or future";
        return result;
    }

    if (!m_memoryStore->SetPerspective(p)) {
        result.success = false;
        result.error = "Failed to persist perspective for layer '" + layerName +
                       "' — write not confirmed. Do not report the perspective as updated.";
        return result;
    }

    result.success = true;
    result.output = "{\"generated\":true}";
    return result;
}

ToolResult ConsolidationTool::HandlePerspectiveReview(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto* reader = builder.newCharReader();
    reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr);
    delete reader;

    const auto params = args.get("params", Json::objectValue);
    const std::string layerName = params.get("layer", "").asString();

    if (layerName.empty()) {
        result.success = false;
        result.error = "Missing required param: layer";
        return result;
    }

    auto layer = ResolveLayer(layerName, agentId);
    if (!layer) {
        result.success = false;
        result.error = "Layer not found: " + layerName;
        return result;
    }

    auto perspective = m_memoryStore->GetPerspective(layer->id);
    if (!perspective) {
        result.success = true;
        result.output = "{\"perspectives\":null}";
        return result;
    }

    Json::Value out(Json::objectValue);
    Json::Value perspectives(Json::objectValue);

    Json::Value retro(Json::objectValue);
    retro["text"] = perspective->retrospective;
    retro["valence"] = perspective->retrospective_valence;
    perspectives["retrospective"] = retro;

    Json::Value current(Json::objectValue);
    current["text"] = perspective->current_perspective;
    current["valence"] = perspective->current_valence;
    perspectives["current"] = current;

    Json::Value future(Json::objectValue);
    future["text"] = perspective->future_perspective;
    future["valence"] = perspective->future_valence;
    perspectives["future"] = future;

    out["perspectives"] = perspectives;
    out["layer"] = layerName;

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, out);
    return result;
}

ToolResult ConsolidationTool::HandleOntologyUpsert(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    if (!m_ontologyStore) {
        result.success = false;
        result.error = "ontology store not available";
        return result;
    }

    Json::Value args;
    Json::CharReaderBuilder rb;
    std::istringstream stream(arguments);
    std::string parseErr;
    if (!Json::parseFromStream(rb, stream, &args, &parseErr)) {
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }

    // Extract params sub-object (agents nest args under "params"),
    // falling back to top-level keys for direct callers.
    const auto params = args.get("params", Json::objectValue);
    const std::string rootCategory = params.get("root_category",
        args.get("root_category", "")).asString();
    const std::string path = params.get("path",
        args.get("path", "")).asString();
    // agentId comes from ChainRunner-injected __agent_id, not params
    const std::string motivation = params.get("motivation",
        args.get("motivation", "")).asString();

    if (path.empty()) {
        result.success = false;
        result.error = "path is required for ontology:upsert";
        return result;
    }

    if (rootCategory.empty()) {
        // #70 finding 4: the old default was the singular "concept" — an
        // INVALID value the model never sent. When params dropped the field
        // (nesting mismatch, truncated payloads), the call failed blaming a
        // value the caller didn't provide. Require it explicitly instead.
        result.success = false;
        result.error = "root_category is required. Valid: persons, concepts, "
                       "procedures, events, locations, organizations, projects";
        return result;
    }
    auto category = ontology::OntologyStore::RootCategoryFromString(rootCategory);
    if (!category.has_value()) {
        result.success = false;
        result.error = "Invalid root_category: " + rootCategory +
            ". Valid: persons, concepts, procedures, events, locations, organizations, projects";
        return result;
    }

    // Strip root category prefix from path if present.
    // e.g. path="persons/Kestrel" with root_category="persons" → "Kestrel"
    std::string relativePath = path;
    const std::string categoryPrefix = ontology::OntologyStore::RootCategoryToString(*category) + "/";
    if (relativePath.find(categoryPrefix) == 0) {
        relativePath = relativePath.substr(categoryPrefix.size());
    } else if (relativePath == ontology::OntologyStore::RootCategoryToString(*category)) {
        // Path is just the root category name — create the root itself
        relativePath = "";
    }

    // Ensure the entity path exists (creates intermediates as needed)
    auto entityOpt = m_ontologyStore->EnsureEntityPath(
        *category, relativePath, motivation, agentId);

    if (!entityOpt.has_value()) {
        result.success = false;
        result.error = "Failed to create entity path: " + path;
        return result;
    }

    auto entity = entityOpt.value();

    Json::Value out(Json::objectValue);
    out["id"] = static_cast<Json::Int64>(entity.id);
    out["root_category"] = rootCategory;
    out["path"] = entity.full_path;
    out["name"] = entity.name;

    // Upsert any properties provided
    const Json::Value& props = params.get("properties",
        args.get("properties", Json::objectValue));
    if (props.isObject() && props.size() > 0) {
        Json::Value upsertedProps(Json::arrayValue);
        for (const auto& key : props.getMemberNames()) {
            const Json::Value& pv = props[key];
            const std::string value = pv.get("value", "").asString();
            const std::string valueType = pv.get("value_type", "text").asString();
            const std::string propMotivation = pv.get("motivation", motivation).asString();

            auto propType = ontology::OntologyStore::PropertyTypeFromString(valueType);
            if (!propType.has_value()) {
                continue; // skip invalid type
            }

            ontology::OntologyProperty prop;
            prop.entity_id = entity.id;
            prop.key = key;
            prop.value = value;
            prop.value_type = *propType;
            if (!agentId.empty()) prop.agent_id = agentId;

            m_ontologyStore->SetProperty(prop, propMotivation);
            upsertedProps.append(key);
        }
        out["properties_set"] = upsertedProps;
    }

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, out);
    return result;
}

// ============================================================================
// #70 finding 1: ontology curation verbs. The store layer had full read and
// delete capability; the tool never exposed it — junk entities were
// enumerable via memory search but unreachable for curation ("Unknown
// action"). Reads are available in every session type (and live sessions,
// which bypass these gates); deletes are review+live only, agent-scoped,
// and require an explicit motivation (logged as an ontology mutation).
// ============================================================================

ToolResult ConsolidationTool::HandleOntologyList(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    if (!m_ontologyStore) {
        result.success = false;
        result.error = "ontology store not available";
        return result;
    }

    Json::Value args;
    Json::CharReaderBuilder rb;
    std::istringstream stream(arguments);
    std::string parseErr;
    if (!Json::parseFromStream(rb, stream, &args, &parseErr)) {
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }
    const auto params = args.get("params", Json::objectValue);

    std::optional<ontology::RootCategory> category;
    const std::string categoryStr = params.get("category", "").asString();
    if (!categoryStr.empty()) {
        category = ontology::OntologyStore::RootCategoryFromString(categoryStr);
        if (!category.has_value()) {
            result.success = false;
            result.error = "Invalid category: " + categoryStr +
                ". Valid: persons, concepts, procedures, events, locations, organizations, projects";
            return result;
        }
    }

    const int64_t parentId = params.get("parent_id", 0).asInt64();
    const std::string nameContains = params.get("name_contains", "").asString();
    int limit = params.get("limit", 50).asInt();
    if (limit < 1) limit = 50;
    if (limit > 200) limit = 200;
    const int offset = std::max(0, params.get("offset", 0).asInt());

    std::vector<ontology::OntologyEntity> entities =
        (parentId > 0) ? m_ontologyStore->ListChildren(parentId, agentId)
                       : m_ontologyStore->ListEntities(category, agentId);

    // Optional case-insensitive name/path filter (applied before pagination
    // so offset/limit describe the filtered set).
    std::vector<ontology::OntologyEntity> filtered;
    if (nameContains.empty()) {
        filtered = std::move(entities);
    } else {
        std::string needle;
        for (char c : nameContains)
            needle += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (auto& e : entities) {
            std::string hay;
            for (char c : e.name + "/" + e.full_path)
                hay += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (hay.find(needle) != std::string::npos)
                filtered.push_back(std::move(e));
        }
    }

    const int total = static_cast<int>(filtered.size());
    Json::Value arr(Json::arrayValue);
    int emitted = 0;
    for (int i = offset; i < total && emitted < limit; ++i, ++emitted) {
        const auto& e = filtered[static_cast<size_t>(i)];
        Json::Value obj(Json::objectValue);
        obj["id"] = static_cast<Json::Int64>(e.id);
        obj["name"] = e.name;
        obj["full_path"] = e.full_path;
        obj["root_category"] = ontology::OntologyStore::RootCategoryToString(e.root_category);
        obj["parent_id"] = e.parent_id.has_value()
            ? Json::Value(static_cast<Json::Int64>(*e.parent_id)) : Json::Value();
        obj["updated_at_unix_ms"] = static_cast<Json::Int64>(e.updated_at_unix_ms);
        arr.append(obj);
    }

    Json::Value out(Json::objectValue);
    out["count"] = emitted;
    out["total"] = total;
    out["entities"] = arr;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, out);
    return result;
}

ToolResult ConsolidationTool::HandleOntologyGet(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    if (!m_ontologyStore) {
        result.success = false;
        result.error = "ontology store not available";
        return result;
    }

    Json::Value args;
    Json::CharReaderBuilder rb;
    std::istringstream stream(arguments);
    std::string parseErr;
    if (!Json::parseFromStream(rb, stream, &args, &parseErr)) {
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }
    const auto params = args.get("params", Json::objectValue);

    std::optional<ontology::OntologyEntity> entity;
    const int64_t id = params.get("id", 0).asInt64();
    if (id > 0) {
        entity = m_ontologyStore->GetEntity(id);
    } else {
        const std::string path = params.get("path", "").asString();
        const std::string categoryStr = params.get("root_category", "").asString();
        if (!path.empty() && !categoryStr.empty()) {
            auto category = ontology::OntologyStore::RootCategoryFromString(categoryStr);
            if (!category.has_value()) {
                result.success = false;
                result.error = "Invalid root_category: " + categoryStr;
                return result;
            }
            // Stored full_path INCLUDES the category prefix
            // ("persons/JunkTarget"), matching what ontology:list returns.
            entity = m_ontologyStore->FindByPath(*category, path, agentId);
        }
    }

    if (!entity.has_value()) {
        result.success = false;
        result.error = "entity not found (provide id, or path + root_category)";
        return result;
    }
    if (entity->agent_id != agentId) {
        result.success = false;
        result.error = "entity does not belong to this agent";
        return result;
    }

    Json::Value out(Json::objectValue);
    out["id"] = static_cast<Json::Int64>(entity->id);
    out["name"] = entity->name;
    out["full_path"] = entity->full_path;
    out["root_category"] = ontology::OntologyStore::RootCategoryToString(entity->root_category);
    out["parent_id"] = entity->parent_id.has_value()
        ? Json::Value(static_cast<Json::Int64>(*entity->parent_id)) : Json::Value();
    out["agent_id"] = entity->agent_id;
    out["created_at_unix_ms"] = static_cast<Json::Int64>(entity->created_at_unix_ms);
    out["updated_at_unix_ms"] = static_cast<Json::Int64>(entity->updated_at_unix_ms);

    Json::Value props(Json::arrayValue);
    for (const auto& p : m_ontologyStore->ListProperties(entity->id)) {
        Json::Value obj(Json::objectValue);
        obj["id"] = static_cast<Json::Int64>(p.id);
        obj["key"] = p.key;
        obj["value"] = p.value;
        obj["value_type"] = ontology::OntologyStore::PropertyTypeToString(p.value_type);
        obj["memory_state"] = static_cast<int>(p.memory_state);
        props.append(obj);
    }
    out["properties"] = props;
    out["property_count"] = static_cast<Json::Int>(props.size());

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, out);
    return result;
}

ToolResult ConsolidationTool::HandleOntologyDelete(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    if (!m_ontologyStore) {
        result.success = false;
        result.error = "ontology store not available";
        return result;
    }

    Json::Value args;
    Json::CharReaderBuilder rb;
    std::istringstream stream(arguments);
    std::string parseErr;
    if (!Json::parseFromStream(rb, stream, &args, &parseErr)) {
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }
    const auto params = args.get("params", Json::objectValue);

    const int64_t id = params.get("id", 0).asInt64();
    if (id <= 0) {
        result.success = false;
        result.error = "id is required for ontology:delete";
        return result;
    }
    const std::string motivation = params.get("motivation", "").asString();
    if (motivation.empty()) {
        result.success = false;
        result.error = "motivation is required for ontology:delete — curation "
                       "decisions are logged; state why this entity is being removed";
        return result;
    }

    auto entity = m_ontologyStore->GetEntity(id);
    if (!entity.has_value()) {
        result.success = false;
        result.error = "entity not found: " + std::to_string(id);
        return result;
    }
    if (entity->agent_id != agentId) {
        result.success = false;
        result.error = "entity does not belong to this agent";
        return result;
    }

    if (!m_ontologyStore->DeleteEntity(id, motivation)) {
        result.success = false;
        result.error = "delete failed for entity " + std::to_string(id) +
                       " (children may exist — delete or move them first)";
        return result;
    }

    Json::Value out(Json::objectValue);
    out["deleted"] = true;
    out["id"] = static_cast<Json::Int64>(id);
    out["motivation"] = motivation;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, out);
    return result;
}

ToolResult ConsolidationTool::HandleSummary(const std::string& arguments, const std::string& agentId, bool isIntake) {
    // Summary marks the consolidation cycle as complete.
    // Only intake sessions mark turns as processed — session reporting reads
    // turns but must not consume them, since intake still needs to process them.
    // Session reporting uses the session_reports table (updated_at_unix_ms) as
    // its own watermark to determine which sessions have new activity.
    if (isIntake && m_sessionManager) {
        // Mark all remaining unprocessed turns as processed
        auto remaining = m_sessionManager->GetUnprocessedTurns(agentId, 10000);
        if (!remaining.empty()) {
            std::vector<SessionTurnId> ids;
            ids.reserve(remaining.size());
            for (const auto& t : remaining) {
                ids.push_back(t.turn_id);
            }
            m_sessionManager->MarkTurnsProcessed(ids);
        }
    }

    ToolResult result;
    Json::Value out(Json::objectValue);

    if (m_memoryStore) {
        auto layers = m_memoryStore->ListLayersForAgent(agentId);
        Json::Value layerStats(Json::arrayValue);
        for (const auto& l : layers) {
            Json::Value ls(Json::objectValue);
            ls["name"] = l.name;
            ls["id"] = static_cast<Json::Int64>(l.id);
            auto obs = m_memoryStore->ListObservations(l.id);
            ls["observation_count"] = static_cast<Json::UInt>(obs.size());
            layerStats.append(ls);
        }
        out["layers"] = layerStats;
    }

    out["hint"] = "Generate a consolidation summary covering what you reviewed, "
                  "promoted, merged, retired, and any perspectives generated. "
                  "Write this to your diary as a consolidation record.";

    // Auto-mark all remaining unprocessed MemoryFiles as processed.
    // The agent may have read files via file_read rather than fetch_pending,
    // but if the consolidation session is finishing, the files have been
    // available for processing. This prevents files from being stuck
    // in unprocessed state indefinitely.
    if (m_memoryFileStore) {
        int64_t agentNum = ResolveAgentId(agentId);
        auto unprocessed = m_memoryFileStore->ListUnprocessedFiles(agentNum, 1000);
        int markedCount = 0;
        for (const auto& f : unprocessed) {
            if (m_memoryFileStore->MarkProcessed(f.id)) markedCount++;
        }
        if (markedCount > 0) {
            std::cerr << "[consolidation] Auto-marked " << markedCount
                      << " MemoryFiles as processed for agent " << agentNum << std::endl;
        }
    }

    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    result.success = true;
    result.output = Json::writeString(wb, out);
    return result;
}

// ============================================================================
// MemoryFile handlers — process unprocessed files during consolidation
// ============================================================================

ToolResult ConsolidationTool::HandleMemoryFileFetch(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    if (!m_memoryFileStore) {
        result.success = false;
        result.error = "MemoryFileStore not available";
        return result;
    }

    // Parse limit from arguments
    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto reader = std::unique_ptr<Json::CharReader>(builder.newCharReader());
    if (!reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr)) {
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }

    const auto params = args.get("params", Json::objectValue);
    int limit = params.get("limit", 10).asInt();
    if (limit <= 0) limit = 10;

    // Parse agent ID to numeric
    int64_t agentNum = 0;
    agentNum = ResolveAgentId(agentId);

    std::cerr << "[consolidation] memory_file:fetch_pending agentId=" << agentId
              << " resolved=" << agentNum << std::endl;

    auto files = m_memoryFileStore->ListUnprocessedFiles(agentNum, limit);

    std::cerr << "[consolidation] memory_file:fetch_pending found " << files.size()
              << " unprocessed files for agent " << agentNum << std::endl;

    // Also count total unprocessed across all agents for diagnostics
    int64_t totalAll = m_memoryFileStore->CountUnprocessed(agentNum);
    std::cerr << "[consolidation] CountUnprocessed(" << agentNum << ")=" << totalAll << std::endl;

    Json::Value root(Json::objectValue);
    root["total"] = static_cast<Json::Int>(files.size());

    Json::Value filesArr(Json::arrayValue);
    for (const auto& f : files) {
        Json::Value fileObj(Json::objectValue);
        fileObj["id"] = static_cast<Json::Int64>(f.id);
        fileObj["source_path"] = f.source_path;
        fileObj["file_type"] = memory::MemoryFileStore::FileTypeToString(f.file_type);
        fileObj["content"] = f.content;
        filesArr.append(fileObj);
    }
    root["files"] = filesArr;

    Json::FastWriter writer;
    result.output = writer.write(root);
    result.success = true;
    return result;
}

ToolResult ConsolidationTool::HandleMemoryFileMarkProcessed(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    if (!m_memoryFileStore) {
        result.success = false;
        result.error = "MemoryFileStore not available";
        return result;
    }

    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    auto reader = std::unique_ptr<Json::CharReader>(builder.newCharReader());
    if (!reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr)) {
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }

    const auto params = args.get("params", Json::objectValue);
    int64_t fileId = params.get("id", 0).asInt64();
    if (fileId == 0) {
        result.success = false;
        result.error = "Missing required param: id";
        return result;
    }

    // Verify ownership: file must belong to this agent or be global (agent_id = 0)
    auto file = m_memoryFileStore->GetFile(fileId);
    if (!file) {
        result.success = false;
        result.error = "File not found";
        return result;
    }

    int64_t agentNum = 0;
    agentNum = ResolveAgentId(agentId);
    if (file->agent_id != 0 && file->agent_id != agentNum) {
        result.success = false;
        result.error = "File does not belong to this agent";
        return result;
    }

    if (m_memoryFileStore->MarkProcessed(fileId)) {
        result.success = true;
        Json::Value out; out["status"] = "processed"; out["id"] = static_cast<Json::Int64>(fileId); Json::FastWriter w; result.output = w.write(out);
    } else {
        result.success = false;
        result.error = "Failed to mark file as processed";
    }
    return result;
}

ToolResult ConsolidationTool::HandleSessionReport(const std::string& arguments, const std::string& agentId) {
    ToolResult result;
    result.call_id = "";

    if (!m_sessionReportStore) {
        result.success = false;
        result.error = "Session report store not available";
        return result;
    }

    Json::Value args;
    Json::CharReaderBuilder builder;
    std::string parseErr;
    Json::CharReader* reader = builder.newCharReader();
    if (!reader->parse(arguments.c_str(), arguments.c_str() + arguments.size(), &args, &parseErr)) {
        delete reader;
        result.success = false;
        result.error = "Failed to parse arguments: " + parseErr;
        return result;
    }
    delete reader;

    // session_id is required
    Json::Value& params = args["params"];
    if (!params.isObject() || !params.isMember("session_id")) {
        result.success = false;
        result.error = "params.session_id is required";
        return result;
    }

    const int64_t sessionId = params["session_id"].asInt64();
    const std::string summary = params.get("summary", "").asString();
    const std::string pastEvents = params.get("past_events", "").asString();
    const std::string currentActivity = params.get("current_activity", "").asString();
    const std::string forwardLook = params.get("forward_look", "").asString();

    if (summary.empty() && pastEvents.empty() && currentActivity.empty() && forwardLook.empty()) {
        result.success = false;
        result.error = "At least one of summary, past_events, current_activity, forward_look must be provided";
        return result;
    }

    auto report = m_sessionReportStore->Upsert(
        sessionId, agentId, summary, pastEvents, currentActivity, forwardLook);

    // Compute and store embedding for relevance-based retrieval (Ticket 094)
    if (m_embeddingService && m_embeddingService->IsAvailable() && report.id != 0) {
        // Build text from all four fields for a rich embedding
        std::string embedText = summary + " " + pastEvents + " " +
                                currentActivity + " " + forwardLook;
        // Truncate to embedding model's sweet spot
        if (embedText.size() > 700) {
            embedText = Utf8Text::Prefix(embedText, 700);
        }
        if (!embedText.empty()) {
            auto emb = m_embeddingService->Embed(embedText);
            if (emb.has_value()) {
                m_sessionReportStore->StoreEmbedding(report.id, *emb);
            }
        }
    }

    Json::Value resp(Json::objectValue);
    resp["success"] = true;
    resp["report"]["id"] = report.id;
    resp["report"]["session_id"] = report.session_id;
    resp["report"]["agent_id"] = report.agent_id;
    resp["report"]["summary"] = report.summary;
    resp["report"]["past_events"] = report.past_events;
    resp["report"]["current_activity"] = report.current_activity;
    resp["report"]["forward_look"] = report.forward_look;
    resp["report"]["updated_at_unix_ms"] = report.updated_at_unix_ms;

    Json::StreamWriterBuilder wb;
    result.output = Json::writeString(wb, resp);
    result.success = true;
    return result;
}

} // namespace animus::kernel