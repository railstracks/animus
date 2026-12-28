#include "animus_kernel/SqliteSessionStore.h"
#include "animus_kernel/IDataStore.h"
#include "animus_kernel/SchemaHelpers.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include <json/json.h>

namespace animus::kernel {

// ============================================================================
// Helpers: Session ↔ SQLite row
// ============================================================================

static void BindSessionKey(IStatement& stmt, int startIdx, const SessionKey& key) {
    stmt.BindText(startIdx,     key.connector);
    stmt.BindText(startIdx + 1, key.conversation_id);
    stmt.BindText(startIdx + 2, key.thread_id);
}

static void WriteTurns(IDataStore& store, SessionId sessionId, const std::vector<SessionTurn>& turns) {
    for (const auto& t : turns) {
        auto stmt = store.Prepare(
            "INSERT INTO session_turns "
            "(session_id, turn_id, role, content, unix_ms, is_summary, compacted_from, "
            " thinking_content, tool_calls, tool_call_id, tool_name, "
            " intake_processed, intake_processed_at_unix_ms, token_count, is_compacted, metadata, author) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        if (!stmt) continue;
        stmt->BindInt64(1, sessionId);
        stmt->BindInt64(2, t.turn_id);
        stmt->BindText(3, t.role);
        stmt->BindText(4, t.content);
        stmt->BindInt64(5, t.unix_ms);
        stmt->BindInt(6, t.is_summary ? 1 : 0);

        // compacted_from as JSON array
        Json::Value fromArr(Json::arrayValue);
        for (auto id : t.compacted_from) {
            fromArr.append(static_cast<Json::UInt64>(id));
        }
        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        stmt->BindText(7, Json::writeString(wb, fromArr));

        // thinking_content
        stmt->BindText(8, t.thinking_content);

        // tool_calls as JSON array
        Json::Value tcArr(Json::arrayValue);
        for (const auto& tc : t.tool_calls) {
            Json::Value tcObj(Json::objectValue);
            tcObj["id"] = tc.id;
            tcObj["name"] = tc.name;
            tcObj["arguments"] = tc.arguments;
            tcArr.append(tcObj);
        }
        stmt->BindText(9, Json::writeString(wb, tcArr));

        // tool_call_id, tool_name
        stmt->BindText(10, t.tool_call_id);
        stmt->BindText(11, t.tool_name);
        stmt->BindInt(12, t.intake_processed ? 1 : 0);
        stmt->BindInt64(13, static_cast<int64_t>(t.intake_processed_at_unix_ms));
        stmt->BindInt64(14, static_cast<int64_t>(t.token_count));
        stmt->BindInt(15, t.is_compacted ? 1 : 0);
        stmt->BindText(16, t.metadata);
        stmt->BindText(17, t.author);

        stmt->ExecDML();
    }
}

// Shared row -> SessionTurn hydration (used by LoadTurns and the
// paginated history path). Template: statement wrapper type varies by store.
template <typename StmtPtr>
static SessionTurn HydrateTurnRow(const StmtPtr& stmt) {
    SessionTurn turn;
    turn.turn_id  = stmt->ColumnInt64(0);
    turn.role     = stmt->ColumnText(1);
    turn.content  = stmt->ColumnText(2);
    turn.unix_ms  = stmt->ColumnInt64(3);
    turn.is_summary = stmt->ColumnInt64(4) != 0;

    // Parse compacted_from JSON
    std::string fromJson = stmt->ColumnText(5);
    if (!fromJson.empty() && fromJson != "[]") {
        Json::Value root;
        Json::CharReaderBuilder builder;
        std::string err;
        std::istringstream iss(fromJson);
        if (Json::parseFromStream(builder, iss, &root, &err) && root.isArray()) {
            for (const auto& v : root) {
                turn.compacted_from.push_back(v.asUInt64());
            }
        }
    }

    // New columns (with safe defaults for old rows)
    turn.thinking_content = stmt->ColumnText(6);

    std::string tcJson = stmt->ColumnText(7);
    if (!tcJson.empty() && tcJson != "[]") {
        Json::Value tcRoot;
        Json::CharReaderBuilder tcBuilder;
        std::string tcErr;
        std::istringstream tcIss(tcJson);
        if (Json::parseFromStream(tcBuilder, tcIss, &tcRoot, &tcErr) && tcRoot.isArray()) {
            for (const auto& tcv : tcRoot) {
                ToolCall tc;
                tc.id = tcv.get("id", "").asString();
                tc.name = tcv.get("name", "").asString();
                tc.arguments = tcv.get("arguments", "").asString();
                turn.tool_calls.push_back(std::move(tc));
            }
        }
    }

    turn.tool_call_id = stmt->ColumnText(8);
    turn.tool_name    = stmt->ColumnText(9);
    turn.intake_processed = !stmt->IsColumnNull(10) && stmt->ColumnInt64(10) != 0;
    turn.intake_processed_at_unix_ms = stmt->IsColumnNull(11)
        ? 0
        : static_cast<std::uint64_t>(stmt->ColumnInt64(11));
    turn.token_count = stmt->IsColumnNull(12)
        ? 0
        : static_cast<std::size_t>(stmt->ColumnInt64(12));
    turn.is_compacted = !stmt->IsColumnNull(13) && stmt->ColumnInt64(13) != 0;
    turn.metadata = stmt->IsColumnNull(14) ? "{}" : stmt->ColumnText(14);
    turn.author = stmt->IsColumnNull(15) ? "" : stmt->ColumnText(15);

    return turn;
}

static void LoadTurns(IDataStore& store, Session& session) {
    auto stmt = store.Prepare(
        "SELECT turn_id, role, content, unix_ms, is_summary, compacted_from, "
        "       thinking_content, tool_calls, tool_call_id, tool_name, "
        "       intake_processed, intake_processed_at_unix_ms, token_count, is_compacted, metadata, author "
        "FROM session_turns WHERE session_id=? ORDER BY turn_id ASC");
    if (!stmt) return;
    stmt->BindInt64(1, session.Id());

    while (stmt->Step()) {
        session.AddTurn(HydrateTurnRow(stmt));
    }
}

static void LoadCompactionSummary(IDataStore& store, Session& session) {
    auto stmt = store.Prepare(
        "SELECT turn_id, role, content, unix_ms, is_summary "
        "FROM session_compaction_summaries WHERE session_id=?");
    if (!stmt) return;
    stmt->BindInt64(1, session.Id());

    if (stmt->Step()) {
        SessionTurn cs;
        cs.turn_id    = stmt->ColumnInt64(0);
        cs.role       = stmt->ColumnText(1);
        cs.content    = stmt->ColumnText(2);
        cs.unix_ms    = stmt->ColumnInt64(3);
        cs.is_summary = stmt->ColumnInt64(4) != 0;
        session.SetCompactionSummary(std::move(cs));
    }
}

// ============================================================================
// JSON migration helpers (reuses FileSessionStore serialization format)
// ============================================================================

static std::shared_ptr<Session> SessionFromJson(const Json::Value& root) {
    SessionKey key;
    key.connector       = root["key"]["connector"].asString();
    key.conversation_id = root["key"]["conversation_id"].asString();
    key.thread_id       = root["key"]["thread_id"].asString();

    SessionId id = root["id"].asUInt64();
    auto session = std::make_shared<Session>(id, key);

    if (root.isMember("provider_id"))
        session->SetProviderId(root["provider_id"].asString());
    if (root.isMember("summary") && root["summary"].isString())
        session->SetSummary(root["summary"].asString());
    if (root.isMember("agent_id") && root["agent_id"].isString())
        session->SetAgentId(root["agent_id"].asString());
    if (root.isMember("session_type") && root["session_type"].isString())
        session->SetSessionType(root["session_type"].asString());
    if (root.get("terminated", false).asBool())
        session->MarkTerminated();

    if (root.isMember("turns") && root["turns"].isArray()) {
        for (const auto& tv : root["turns"]) {
            SessionTurn turn;
            turn.turn_id  = tv["turn_id"].asUInt64();
            turn.role     = tv["role"].asString();
            turn.content  = tv["content"].asString();
            turn.unix_ms  = tv["unix_ms"].asUInt64();
            turn.is_summary = tv.get("is_summary", false).asBool();
            turn.is_compacted = tv.get("is_compacted", false).asBool();
            turn.thinking_content = tv.get("thinking_content", "").asString();
            turn.tool_call_id = tv.get("tool_call_id", "").asString();
            turn.tool_name    = tv.get("tool_name", "").asString();
            turn.intake_processed = tv.get("intake_processed", false).asBool();
            if (tv.isMember("intake_processed_at_unix_ms")) {
                turn.intake_processed_at_unix_ms =
                    static_cast<std::uint64_t>(tv["intake_processed_at_unix_ms"].asUInt64());
            }
            if (tv.isMember("compacted_from") && tv["compacted_from"].isArray()) {
                for (const auto& idv : tv["compacted_from"]) {
                    turn.compacted_from.push_back(idv.asUInt64());
                }
            }
            if (tv.isMember("tool_calls") && tv["tool_calls"].isArray()) {
                for (const auto& tcv : tv["tool_calls"]) {
                    ToolCall tc;
                    tc.id = tcv.get("id", "").asString();
                    tc.name = tcv.get("name", "").asString();
                    tc.arguments = tcv.get("arguments", "").asString();
                    turn.tool_calls.push_back(std::move(tc));
                }
            }
            session->AddTurn(std::move(turn));
        }
    }

    if (root.isMember("compaction_summary")) {
        const auto& csVal = root["compaction_summary"];
        SessionTurn cs;
        cs.turn_id    = csVal["turn_id"].asUInt64();
        cs.role       = csVal["role"].asString();
        cs.content    = csVal["content"].asString();
        cs.unix_ms    = csVal["unix_ms"].asUInt64();
        cs.is_summary = csVal["is_summary"].asBool();
        session->SetCompactionSummary(std::move(cs));
    }

    return session;
}

// ============================================================================
// Construction
// ============================================================================

SqliteSessionStore::SqliteSessionStore(IDataStore* dataStore,
                                       const std::string& legacyJsonPath)
    : m_store(dataStore) {
    EnsureSchema();
    LoadFromDb();

    // One-time migration from sessions.json if DB was empty
    if (m_entries.empty() && !legacyJsonPath.empty()) {
        MigrateFromJson(legacyJsonPath);
    }

    std::cerr << "[session] store ready, " << m_entries.size() << " sessions loaded" << std::endl;
}

// ============================================================================
// Schema
// ============================================================================

void SqliteSessionStore::EnsureSchema() {
    m_store->Exec(R"(
        CREATE TABLE IF NOT EXISTS sessions (
            id INTEGER PRIMARY KEY,
            connector TEXT NOT NULL,
            conversation_id TEXT NOT NULL,
            thread_id TEXT NOT NULL,
            provider_id TEXT NOT NULL DEFAULT '',
            summary TEXT NOT NULL DEFAULT '',
            created_at_unix_ms BIGINT NOT NULL,
            last_active_unix_ms BIGINT NOT NULL,
            terminated INTEGER NOT NULL DEFAULT 0,
            session_type TEXT NOT NULL DEFAULT ''
        );
    )");

    schema::CreateTable(m_store, R"(
        CREATE TABLE IF NOT EXISTS session_turns (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            session_id INTEGER NOT NULL REFERENCES sessions(id) ON DELETE CASCADE,
            turn_id INTEGER NOT NULL,
            role TEXT NOT NULL,
            content TEXT NOT NULL,
            unix_ms INTEGER NOT NULL,
            is_summary INTEGER NOT NULL DEFAULT 0,
            compacted_from TEXT NOT NULL DEFAULT '[]',
            thinking_content TEXT NOT NULL DEFAULT '',
            tool_calls TEXT NOT NULL DEFAULT '[]',
            tool_call_id TEXT NOT NULL DEFAULT '',
            tool_name TEXT NOT NULL DEFAULT '',
            intake_processed INTEGER NOT NULL DEFAULT 0,
            intake_processed_at_unix_ms INTEGER NOT NULL DEFAULT 0,
            is_compacted INTEGER NOT NULL DEFAULT 0
        );
    )");

    // Migration v1: add thinking/tool_call columns to session_turns.
    // SQLite ALTER TABLE ADD COLUMN fails with "duplicate column name" if column
    // already exists, so we check column existence first.
    // On PostgreSQL, ALTER TABLE ADD COLUMN IF NOT EXISTS handles this natively,
    // but we use the same column-existence check for consistency.
    auto HasColumn = [&](const std::string& table, const std::string& col) -> bool {
        return schema::ColumnExists(m_store, table, col);
    };
    if (!HasColumn("session_turns", "thinking_content"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN thinking_content TEXT NOT NULL DEFAULT ''");
    if (!HasColumn("session_turns", "tool_calls"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN tool_calls TEXT NOT NULL DEFAULT '[]'");
    if (!HasColumn("session_turns", "tool_call_id"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN tool_call_id TEXT NOT NULL DEFAULT ''");
    if (!HasColumn("session_turns", "tool_name"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN tool_name TEXT NOT NULL DEFAULT ''");
    if (!HasColumn("session_turns", "intake_processed"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN intake_processed INTEGER NOT NULL DEFAULT 0");
    if (!HasColumn("session_turns", "intake_processed_at_unix_ms"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN intake_processed_at_unix_ms INTEGER NOT NULL DEFAULT 0");
    // Migration v2: add agent_id column to sessions table.
    // Ownership: sessions table is owned by SqliteSessionStore, so the migration
    // lives here regardless of which component originally introduced agent_id.
    if (!HasColumn("sessions", "agent_id"))
        m_store->Exec("ALTER TABLE sessions ADD COLUMN agent_id TEXT NOT NULL DEFAULT 'default'");
    // Migration v3: add session_type column to sessions table.
    if (!HasColumn("sessions", "session_type"))
        m_store->Exec("ALTER TABLE sessions ADD COLUMN session_type TEXT NOT NULL DEFAULT ''");
    // Migration v4: add token_count column to session_turns for caching.
    if (!HasColumn("session_turns", "token_count"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN token_count INTEGER NOT NULL DEFAULT 0");
    // Migration v5b: add is_compacted column to session_turns.
    // Compacted turns are kept in DB (for consolidation + audit) but excluded from prompts.
    if (!HasColumn("session_turns", "is_compacted"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN is_compacted INTEGER NOT NULL DEFAULT 0");
    // Migration v6: add metadata column to session_turns.
    // Stores JSON for adapter-specific data (Bluesky rev IDs, WhatsApp message IDs, etc.).
    // Used for message dedup — query existing metadata to skip already-processed messages.
    if (!HasColumn("session_turns", "metadata"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN metadata TEXT NOT NULL DEFAULT '{}'");
    // Migration v7 (#133): add author column to session_turns —
    // first-class attribution for user turns. Empty for agent-native turns.
    // (Archive author handled after the archive CREATE below — fresh DBs get
    // it there; the ALTER covers archives created before the column existed.)
    if (!HasColumn("session_turns", "author"))
        m_store->Exec("ALTER TABLE session_turns ADD COLUMN author TEXT NOT NULL DEFAULT ''");
    // Migration v5: fix timestamp columns on PostgreSQL (INTEGER → BIGINT).
    // SQLite stores INTEGER as 64-bit natively, so no migration needed there.
    if (m_store->Dialect() == DataStoreDialect::PostgreSQL) {
        m_store->Exec("ALTER TABLE sessions ALTER COLUMN created_at_unix_ms TYPE BIGINT");
        m_store->Exec("ALTER TABLE sessions ALTER COLUMN last_active_unix_ms TYPE BIGINT");
    }
    m_store->Exec(R"(
        CREATE TABLE IF NOT EXISTS session_compaction_summaries (
            session_id INTEGER NOT NULL UNIQUE REFERENCES sessions(id) ON DELETE CASCADE,
            turn_id INTEGER NOT NULL,
            role TEXT NOT NULL,
            content TEXT NOT NULL,
            unix_ms INTEGER NOT NULL,
            is_summary INTEGER NOT NULL DEFAULT 1
        );
    )");

    // Tiered turn storage (Ticket 142): archive table for old turns
    m_store->Exec(R"(
        CREATE TABLE IF NOT EXISTS session_turns_archive (
            id INTEGER PRIMARY KEY,
            session_id INTEGER NOT NULL,
            turn_id INTEGER NOT NULL,
            role TEXT NOT NULL,
            content TEXT NOT NULL,
            unix_ms INTEGER NOT NULL,
            is_summary INTEGER NOT NULL DEFAULT 0,
            compacted_from TEXT NOT NULL DEFAULT '[]',
            thinking_content TEXT NOT NULL DEFAULT '',
            tool_calls TEXT NOT NULL DEFAULT '[]',
            tool_call_id TEXT NOT NULL DEFAULT '',
            tool_name TEXT NOT NULL DEFAULT '',
            intake_processed INTEGER NOT NULL DEFAULT 0,
            intake_processed_at_unix_ms INTEGER NOT NULL DEFAULT 0,
            token_count INTEGER NOT NULL DEFAULT 0,
            is_compacted INTEGER NOT NULL DEFAULT 0,
            metadata TEXT NOT NULL DEFAULT '{}',
            author TEXT NOT NULL DEFAULT ''
        )
    )");
    m_store->Exec(
        "CREATE INDEX IF NOT EXISTS idx_turns_archive_session "
        "ON session_turns_archive(session_id)");
    // #133: author column for archives created before it existed (fresh DBs
    // already have it via the CREATE above — HasColumn makes this a no-op).
    if (!HasColumn("session_turns_archive", "author"))
        m_store->Exec("ALTER TABLE session_turns_archive ADD COLUMN author TEXT NOT NULL DEFAULT ''");
}

// ============================================================================
// Load from DB
// ============================================================================

void SqliteSessionStore::LoadFromDb() {
    auto stmt = m_store->Prepare(
        "SELECT id, connector, conversation_id, thread_id, provider_id, summary, "
        "       agent_id, created_at_unix_ms, last_active_unix_ms, terminated, session_type "
        "FROM sessions ORDER BY id ASC");
    if (!stmt) return;

    SessionId maxId = 0;
    while (stmt->Step()) {
        SessionKey key;
        SessionId id      = stmt->ColumnInt64(0);
        key.connector       = stmt->ColumnText(1);
        key.conversation_id = stmt->ColumnText(2);
        key.thread_id       = stmt->ColumnText(3);

        auto session = std::make_shared<Session>(id, key);
        session->SetProviderId(stmt->ColumnText(4));
        session->SetSummary(stmt->ColumnText(5));
        session->SetAgentId(stmt->ColumnText(6));
        session->SetCreatedUnixMs(static_cast<std::uint64_t>(stmt->ColumnInt64(7)));
        session->SetLastActiveUnixMs(static_cast<std::uint64_t>(stmt->ColumnInt64(8)));
        if (stmt->ColumnInt64(9) != 0) {
            session->MarkTerminated();
        }
        session->SetSessionType(stmt->ColumnText(10));

        LoadTurns(*m_store, *session);
        LoadCompactionSummary(*m_store, *session);

        if (id >= maxId) maxId = id + 1;
        m_entries.push_back({session});
    }
    m_nextId = maxId > 0 ? maxId : 1;
    std::cerr << "[session-store] LoadFromDb: loaded " << m_entries.size()
              << " sessions, nextId=" << m_nextId << std::endl;
}

// ============================================================================
// JSON migration
// ============================================================================

void SqliteSessionStore::MigrateFromJson(const std::string& jsonPath) {
    if (!std::filesystem::exists(jsonPath)) return;

    std::cerr << "[session] migrating from " << jsonPath << " ..." << std::endl;

    std::ifstream in(jsonPath);
    if (!in.is_open()) return;

    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string err;
    if (!Json::parseFromStream(builder, in, &root, &err)) {
        std::cerr << "[session] failed to parse " << jsonPath << ": " << err << std::endl;
        return;
    }

    if (!root.isMember("sessions") || !root["sessions"].isArray()) return;

    SessionId maxId = m_nextId;
    for (const auto& sv : root["sessions"]) {
        auto session = SessionFromJson(sv);
        if (session->Id() >= maxId) maxId = session->Id() + 1;
        PersistSession(*session);
        RebuildAllTurns(*session);
        m_entries.push_back({session});
    }
    m_nextId = maxId;

    std::cerr << "[session] migrated " << m_entries.size() << " sessions from JSON" << std::endl;

    // Rename the old file to mark migration complete
    std::string migratedPath = jsonPath + ".migrated";
    std::filesystem::rename(jsonPath, migratedPath);
    std::cerr << "[session] renamed " << jsonPath << " -> " << migratedPath << std::endl;
}

// ============================================================================
// Persistence
// ============================================================================

void SqliteSessionStore::PersistSession(const Session& s) {
    // Upsert the session row
    std::string sql = schema::UpsertSql(m_store,
        "sessions",
        "id, connector, conversation_id, thread_id, provider_id, summary, "
        "agent_id, created_at_unix_ms, last_active_unix_ms, terminated, session_type",
        "id",
        "connector = EXCLUDED.connector, conversation_id = EXCLUDED.conversation_id, "
        "thread_id = EXCLUDED.thread_id, provider_id = EXCLUDED.provider_id, "
        "summary = EXCLUDED.summary, agent_id = EXCLUDED.agent_id, "
        "last_active_unix_ms = EXCLUDED.last_active_unix_ms, terminated = EXCLUDED.terminated, "
        "session_type = EXCLUDED.session_type");
    auto stmt = m_store->Prepare(sql);
    if (!stmt) {
        std::cerr << "[session-store] PersistSession: could not prepare the session upsert for session "
                  << s.Id() << ": " << m_store->ErrMsg() << std::endl;
        return;
    }

    stmt->BindInt64(1, s.Id());
    stmt->BindText(2, s.Key().connector);
    stmt->BindText(3, s.Key().conversation_id);
    stmt->BindText(4, s.Key().thread_id);
    stmt->BindText(5, s.ProviderId());
    stmt->BindText(6, s.Summary());
    stmt->BindText(7, s.AgentId());
    stmt->BindInt64(8, s.CreatedUnixMs());
    stmt->BindInt64(9, s.LastActiveUnixMs());
    stmt->BindInt64(10, s.IsTerminated() ? 1 : 0);
    stmt->BindText(11, s.SessionType());
    if (!stmt->ExecDML()) {
        std::cerr << "[session-store] PersistSession: upsert failed for session " << s.Id()
                  << ": " << m_store->ErrMsg() << std::endl;
    }

    // --- Append-only turn persistence ---
    // Find the highest turn_id already in DB for this session.
    // Only INSERT turns with turn_id > max_persisted_id.
    SessionTurnId maxPersistedId = 0;
    {
        auto maxStmt = m_store->Prepare(
            "SELECT MAX(turn_id) FROM session_turns WHERE session_id=?");
        if (maxStmt) {
            maxStmt->BindInt64(1, s.Id());
            if (maxStmt->Step()) {
                if (!maxStmt->IsColumnNull(0)) {
                    maxPersistedId = static_cast<SessionTurnId>(maxStmt->ColumnInt64(0));
                }
            }
        }
    }

    // Insert only new turns (those with turn_id > maxPersistedId)
    bool hasNewTurns = false;
    std::size_t appended = 0;
    std::size_t failed = 0;
    for (const auto& t : s.Turns()) {
        if (t.turn_id <= maxPersistedId) continue;
        hasNewTurns = true;

        auto turnStmt = m_store->Prepare(
            "INSERT INTO session_turns "
            "(session_id, turn_id, role, content, unix_ms, is_summary, compacted_from, "
            " thinking_content, tool_calls, tool_call_id, tool_name, "
            " intake_processed, intake_processed_at_unix_ms, token_count, is_compacted, metadata, author) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        if (!turnStmt) {
            // #420: a turn that is not stored exists in memory only. The log
            // used to count every attempt as appended.
            ++failed;
            std::cerr << "[session-store] PersistSession: could not prepare the turn INSERT for session "
                      << s.Id() << " turn " << t.turn_id << ": " << m_store->ErrMsg() << std::endl;
            continue;
        }

        turnStmt->BindInt64(1, s.Id());
        turnStmt->BindInt64(2, t.turn_id);
        turnStmt->BindText(3, t.role);
        turnStmt->BindText(4, t.content);
        turnStmt->BindInt64(5, t.unix_ms);
        turnStmt->BindInt(6, t.is_summary ? 1 : 0);

        // compacted_from as JSON array
        Json::Value fromArr(Json::arrayValue);
        for (auto id : t.compacted_from) {
            fromArr.append(static_cast<Json::UInt64>(id));
        }
        Json::StreamWriterBuilder wb;
        wb["indentation"] = "";
        turnStmt->BindText(7, Json::writeString(wb, fromArr));

        turnStmt->BindText(8, t.thinking_content);

        // tool_calls as JSON array
        Json::Value tcArr(Json::arrayValue);
        for (const auto& tc : t.tool_calls) {
            Json::Value tcObj(Json::objectValue);
            tcObj["id"] = tc.id;
            tcObj["name"] = tc.name;
            tcObj["arguments"] = tc.arguments;
            tcArr.append(tcObj);
        }
        turnStmt->BindText(9, Json::writeString(wb, tcArr));

        turnStmt->BindText(10, t.tool_call_id);
        turnStmt->BindText(11, t.tool_name);
        turnStmt->BindInt(12, t.intake_processed ? 1 : 0);
        turnStmt->BindInt64(13, static_cast<int64_t>(t.intake_processed_at_unix_ms));
        turnStmt->BindInt64(14, static_cast<int64_t>(t.token_count));
        turnStmt->BindInt(15, t.is_compacted ? 1 : 0);
        turnStmt->BindText(16, t.metadata);
        turnStmt->BindText(17, t.author);

        // #420: the result used to be discarded, and a rejected row (PostgreSQL
        // refuses a value that is not valid UTF-8) left memory one turn ahead
        // of the store with nothing in the log.
        if (!turnStmt->ExecDML()) {
            ++failed;
            std::cerr << "[session-store] PersistSession: turn INSERT failed for session " << s.Id()
                      << " turn " << t.turn_id << " (" << t.role << ", " << t.content.size()
                      << " bytes): " << m_store->ErrMsg()
                      << " -- not in the store: in memory only, so a restart loses it"
                      << " unless a later persist stores it"
                      << std::endl;
            continue;
        }
        ++appended;
    }

    if (failed > 0) {
        std::cerr << "[session-store] PersistSession: appended " << appended << " of "
                  << (appended + failed) << " new turns for session " << s.Id()
                  << " (max_persisted was " << maxPersistedId << "), " << failed
                  << " FAILED" << std::endl;
    } else if (hasNewTurns) {
        std::cerr << "[session-store] PersistSession: appended new turns for session " << s.Id()
                  << " (max_persisted was " << maxPersistedId << ")" << std::endl;
    }

    // --- Targeted UPDATE for mutable fields ---
    // is_compacted and intake_processed can change on existing turns.
    // Update them in-place rather than DELETE+re-insert.
    // One line for the whole pass: it runs for every stored turn, so a report
    // per turn could flood the log.
    std::size_t updateFailed = 0;
    std::string firstUpdateError;
    for (const auto& t : s.Turns()) {
        if (t.turn_id > maxPersistedId) continue;  // Just inserted — skip

        auto updStmt = m_store->Prepare(
            "UPDATE session_turns SET is_compacted=?, intake_processed=?, "
            "intake_processed_at_unix_ms=?, token_count=? "
            "WHERE session_id=? AND turn_id=?");
        if (!updStmt) {
            ++updateFailed;
            if (firstUpdateError.empty()) firstUpdateError = m_store->ErrMsg();
            continue;
        }
        updStmt->BindInt(1, t.is_compacted ? 1 : 0);
        updStmt->BindInt(2, t.intake_processed ? 1 : 0);
        updStmt->BindInt64(3, static_cast<int64_t>(t.intake_processed_at_unix_ms));
        updStmt->BindInt64(4, static_cast<int64_t>(t.token_count));
        updStmt->BindInt64(5, s.Id());
        updStmt->BindInt64(6, static_cast<int64_t>(t.turn_id));
        if (!updStmt->ExecDML()) {
            ++updateFailed;
            if (firstUpdateError.empty()) {
                firstUpdateError = "turn " + std::to_string(t.turn_id) + ": " + m_store->ErrMsg();
            }
        }
    }
    if (updateFailed > 0) {
        std::cerr << "[session-store] PersistSession: turn UPDATE failed for " << updateFailed
                  << " turn(s) in session " << s.Id()
                  << " (first: " << firstUpdateError << ")" << std::endl;
    }

    // --- Compaction summary: upsert ---
    // Delete old summary + insert new one (single row, low cost)
    {
        auto delSummary = m_store->Prepare(
            "DELETE FROM session_compaction_summaries WHERE session_id=?");
        if (!delSummary || !delSummary->BindInt64(1, s.Id()) || !delSummary->ExecDML()) {
            std::cerr << "[session-store] PersistSession: deleting the old compaction summary failed for session "
                      << s.Id() << ": " << m_store->ErrMsg() << std::endl;
        }
    }
    const auto* cs = s.GetCompactionSummary();
    if (cs) {
        auto csStmt = m_store->Prepare(
            "INSERT INTO session_compaction_summaries "
            "(session_id, turn_id, role, content, unix_ms, is_summary) VALUES (?,?,?,?,?,?)");
        if (!csStmt || !csStmt->BindInt64(1, s.Id())
            || !csStmt->BindInt64(2, cs->turn_id)
            || !csStmt->BindText(3, cs->role)
            || !csStmt->BindText(4, cs->content)
            || !csStmt->BindInt64(5, cs->unix_ms)
            || !csStmt->BindInt64(6, cs->is_summary ? 1 : 0)
            || !csStmt->ExecDML()) {
            std::cerr << "[session-store] PersistSession: compaction summary INSERT failed for session "
                      << s.Id() << ": " << m_store->ErrMsg() << std::endl;
        }
    }
}

ISessionStore::SessionTurnPage SqliteSessionStore::GetSessionTurnsPage(
    SessionId id, std::size_t page, std::size_t limit) {
    ISessionStore::SessionTurnPage out;

    // Key + existence without hydrating the Session.
    {
        auto stmt = m_store->Prepare(
            "SELECT connector, conversation_id, thread_id FROM sessions WHERE id=?");
        if (!stmt) {
            return out;
        }
        stmt->BindInt64(1, id);
        if (!stmt->Step()) {
            return out;
        }
        out.found = true;
        out.key.connector = stmt->ColumnText(0);
        out.key.conversation_id = stmt->ColumnText(1);
        out.key.thread_id = stmt->ColumnText(2);
    }

    {
        auto stmt = m_store->Prepare(
            "SELECT COUNT(*) FROM session_turns WHERE session_id=?");
        if (stmt) {
            stmt->BindInt64(1, id);
            if (stmt->Step()) {
                out.total = static_cast<std::uint64_t>(stmt->ColumnInt64(0));
            }
        }
    }

    if (page == 0) {
        page = 1;
    }
    const std::size_t offset = (page - 1) * limit;
    if (offset >= static_cast<std::size_t>(out.total)) {
        return out;
    }

    // Newest-first page straight from SQL (#64): no Session materialization.
    auto stmt = m_store->Prepare(
        "SELECT turn_id, role, content, unix_ms, is_summary, compacted_from, "
        "       thinking_content, tool_calls, tool_call_id, tool_name, "
        "       intake_processed, intake_processed_at_unix_ms, token_count, is_compacted, metadata, author "
        "FROM session_turns WHERE session_id=? ORDER BY turn_id DESC LIMIT ? OFFSET ?");
    if (!stmt) {
        return out;
    }
    stmt->BindInt64(1, id);
    stmt->BindInt64(2, static_cast<std::int64_t>(limit));
    stmt->BindInt64(3, static_cast<std::int64_t>(offset));
    while (stmt->Step()) {
        out.items.push_back(HydrateTurnRow(stmt));
    }
    return out;
}

void SqliteSessionStore::RebuildAllTurns(const Session& s) {
    // Legacy path: DELETE all turns + re-insert everything.
    // Used by JSON import and recovery flows.
    {
        auto delTurns = m_store->Prepare(
            "DELETE FROM session_turns WHERE session_id=?");
        if (delTurns) { delTurns->BindInt64(1, s.Id()); delTurns->ExecDML(); }
    }
    WriteTurns(*m_store, s.Id(), s.Turns());
}

void SqliteSessionStore::DeleteSessionFromDb(SessionId id) {
    auto stmt = m_store->Prepare("DELETE FROM sessions WHERE id=?");
    if (stmt) {
        stmt->BindInt64(1, id);
        stmt->ExecDML();
    }
    // ON DELETE CASCADE handles turns + compaction summaries
}

// ============================================================================
// ISessionStore interface
// ============================================================================

std::shared_ptr<Session> SqliteSessionStore::GetOrCreate(const SessionKey& key) {
    std::lock_guard<std::mutex> lock(m_mutex);

    for (auto& entry : m_entries) {
        const auto& k = entry.session->Key();
        if (k.connector == key.connector &&
            k.conversation_id == key.conversation_id &&
            k.thread_id == key.thread_id) {
            return entry.session;
        }
    }

    auto session = std::make_shared<Session>(m_nextId++, key);
    PersistSession(*session);
    m_entries.push_back({session});
    return session;
}

std::shared_ptr<Session> SqliteSessionStore::GetById(SessionId id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& entry : m_entries) {
        if (entry.session->Id() == id) return entry.session;
    }
    // Not in cache — try loading from DB
    auto session = LoadFromDbById(id);
    if (session) {
        m_entries.push_back({session});
        return session;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// #77: persisted-session fallback reads
// ---------------------------------------------------------------------------

std::shared_ptr<Session> SqliteSessionStore::FindByKey(const SessionKey& key) {
    std::lock_guard<std::mutex> lock(m_mutex);

    SessionId id = 0;
    {
        auto stmt = m_store->Prepare(
            "SELECT id FROM sessions "
            "WHERE connector = ? AND conversation_id = ? AND thread_id = ? "
            "ORDER BY last_active_unix_ms DESC LIMIT 1");
        if (!stmt) return nullptr;
        stmt->BindText(1, key.connector);
        stmt->BindText(2, key.conversation_id);
        stmt->BindText(3, key.thread_id);
        if (!stmt->Step()) return nullptr;
        id = static_cast<SessionId>(stmt->ColumnInt64(0));
    }

    auto session = LoadFromDbById(id);
    if (session) m_entries.push_back({session});
    return session;
}

std::shared_ptr<Session> SqliteSessionStore::FindByConversationId(
        const std::string& conversationId) {
    std::lock_guard<std::mutex> lock(m_mutex);

    SessionId id = 0;
    {
        auto stmt = m_store->Prepare(
            "SELECT id FROM sessions WHERE conversation_id = ? "
            "ORDER BY last_active_unix_ms DESC LIMIT 1");
        if (!stmt) return nullptr;
        stmt->BindText(1, conversationId);
        if (!stmt->Step()) return nullptr;
        id = static_cast<SessionId>(stmt->ColumnInt64(0));
    }

    auto session = LoadFromDbById(id);
    if (session) m_entries.push_back({session});
    return session;
}

std::shared_ptr<Session> SqliteSessionStore::FindLiveByTypeAndAgent(
        const std::string& sessionType, const std::string& agentId) {
    std::lock_guard<std::mutex> lock(m_mutex);

    SessionId id = 0;
    {
        auto stmt = m_store->Prepare(
            "SELECT id FROM sessions "
            "WHERE session_type = ? AND agent_id = ? AND terminated = 0 "
            "ORDER BY last_active_unix_ms DESC LIMIT 1");
        if (!stmt) return nullptr;
        stmt->BindText(1, sessionType);
        stmt->BindText(2, agentId);
        if (!stmt->Step()) return nullptr;
        id = static_cast<SessionId>(stmt->ColumnInt64(0));
    }

    // The cached object when there is one. Unlike the reads above, this
    // lookup's caller writes through what it gets, and FlushSession persists
    // the first object it finds for an id: a second object for the same id
    // would take the writes and never be flushed.
    for (auto& entry : m_entries) {
        if (entry.session->Id() == id) return entry.session;
    }

    auto session = LoadFromDbById(id);
    if (session) m_entries.push_back({session});
    return session;
}

std::vector<ISessionStore::TurnHit> SqliteSessionStore::SearchTurns(
        const std::string& agentId,
        const std::string& needle,
        std::size_t limit) {
    std::lock_guard<std::mutex> lock(m_mutex);

    std::vector<TurnHit> hits;
    if (needle.empty()) return hits;

    // LOWER() on both sides keeps this case-insensitive on every dialect
    // (PostgreSQL LIKE is case-sensitive; SQLite LIKE is not). Raw-table
    // scan sees compacted turns too — deliberately: for recovery searches,
    // forensic completeness beats prompt-visibility purity.
    auto stmt = m_store->Prepare(
        "SELECT t.session_id, s.connector, s.conversation_id, s.thread_id, "
        "       t.role, t.content, t.unix_ms "
        "FROM session_turns t JOIN sessions s ON s.id = t.session_id "
        "WHERE s.agent_id = ? AND LOWER(t.content) LIKE LOWER(?) "
        "ORDER BY t.id DESC LIMIT ?");
    if (!stmt) return hits;
    stmt->BindText(1, agentId);
    stmt->BindText(2, "%" + needle + "%");
    stmt->BindInt(3, static_cast<int>(limit));

    while (stmt->Step()) {
        TurnHit hit;
        hit.session_id = static_cast<SessionId>(stmt->ColumnInt64(0));
        SessionKey key;
        key.connector = stmt->ColumnText(1);
        key.conversation_id = stmt->ColumnText(2);
        key.thread_id = stmt->ColumnText(3);
        hit.session_key = key.ToString();
        hit.role = stmt->ColumnText(4);
        hit.content = stmt->ColumnText(5);
        hit.unix_ms = static_cast<std::uint64_t>(stmt->ColumnInt64(6));
        hits.push_back(std::move(hit));
    }
    return hits;
}

std::shared_ptr<Session> SqliteSessionStore::LoadFromDbById(SessionId id) {
    auto stmt = m_store->Prepare(
        "SELECT id, connector, conversation_id, thread_id, provider_id, summary, "
        "       agent_id, created_at_unix_ms, last_active_unix_ms, terminated, session_type "
        "FROM sessions WHERE id = ?");
    if (!stmt) return nullptr;
    stmt->BindInt64(1, static_cast<int64_t>(id));
    if (!stmt->Step()) return nullptr;

    SessionKey key;
    key.connector       = stmt->ColumnText(1);
    key.conversation_id = stmt->ColumnText(2);
    key.thread_id       = stmt->ColumnText(3);

    auto session = std::make_shared<Session>(id, key);
    session->SetProviderId(stmt->ColumnText(4));
    session->SetSummary(stmt->ColumnText(5));
    session->SetAgentId(stmt->ColumnText(6));
    session->SetCreatedUnixMs(static_cast<std::uint64_t>(stmt->ColumnInt64(7)));
    session->SetLastActiveUnixMs(static_cast<std::uint64_t>(stmt->ColumnInt64(8)));
    if (stmt->ColumnInt64(9) != 0) {
        session->MarkTerminated();
    }
    session->SetSessionType(stmt->ColumnText(10));

    LoadTurns(*m_store, *session);
    LoadCompactionSummary(*m_store, *session);

    return session;
}

std::vector<std::shared_ptr<Session>> SqliteSessionStore::List() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::shared_ptr<Session>> result;
    result.reserve(m_entries.size());
    for (auto& entry : m_entries) {
        result.push_back(entry.session);
    }
    return result;
}

// ---------------------------------------------------------------------------
// ListPaginated — server-side pagination + content search
// ---------------------------------------------------------------------------

ISessionStore::ListPage SqliteSessionStore::ListPaginated(
        std::size_t offset, std::size_t limit, const std::string& search) {
    std::lock_guard<std::mutex> lock(m_mutex);
    ListPage page;

    // Build the base WHERE and query.
    // When search is non-empty, join with session_turns and filter on content.
    std::string sql;
    std::string countSql;

    if (search.empty()) {
        sql =
            "SELECT s.id, s.connector, s.conversation_id, s.thread_id, s.provider_id, s.summary, "
            "       s.agent_id, s.created_at_unix_ms, s.last_active_unix_ms, s.terminated, s.session_type, "
            "       (SELECT COUNT(*) FROM session_turns t WHERE t.session_id = s.id) AS turn_count "
            "FROM sessions s ORDER BY s.last_active_unix_ms DESC LIMIT ? OFFSET ?";
        countSql = "SELECT COUNT(*) FROM sessions";
    } else {
        // DISTINCT because multiple turns in one session may match.
        sql =
            "SELECT DISTINCT s.id, s.connector, s.conversation_id, s.thread_id, "
            "       s.provider_id, s.summary, s.agent_id, "
            "       s.created_at_unix_ms, s.last_active_unix_ms, s.terminated, s.session_type, "
            "       (SELECT COUNT(*) FROM session_turns t WHERE t.session_id = s.id) AS turn_count "
            "FROM sessions s "
            "LEFT JOIN session_turns t ON s.id = t.session_id "
            "WHERE t.content LIKE ? "
            "ORDER BY s.last_active_unix_ms DESC LIMIT ? OFFSET ?";
        countSql =
            "SELECT COUNT(DISTINCT s.id) FROM sessions s "
            "LEFT JOIN session_turns t ON s.id = t.session_id "
            "WHERE t.content LIKE ?";
    }

    // Count query
    {
        auto countStmt = m_store->Prepare(countSql);
        if (!countStmt) return page;
        if (!search.empty()) {
            countStmt->BindText(1, "%" + search + "%");
        }
        if (countStmt->Step()) {
            page.total = static_cast<std::size_t>(countStmt->ColumnInt64(0));
        }
    }

    // Page query
    {
        auto stmt = m_store->Prepare(sql);
        if (!stmt) return page;

        int bindIdx = 1;
        if (!search.empty()) {
            stmt->BindText(bindIdx++, "%" + search + "%");
        }
        stmt->BindInt64(bindIdx++, static_cast<std::int64_t>(limit));
        stmt->BindInt64(bindIdx++, static_cast<std::int64_t>(offset));

        while (stmt->Step()) {
            SessionKey key;
            SessionId id = stmt->ColumnInt64(0);
            key.connector       = stmt->ColumnText(1);
            key.conversation_id = stmt->ColumnText(2);
            key.thread_id       = stmt->ColumnText(3);

            auto session = std::make_shared<Session>(id, key);
            session->SetProviderId(stmt->ColumnText(4));
            session->SetSummary(stmt->ColumnText(5));
            session->SetAgentId(stmt->ColumnText(6));
            session->SetCreatedUnixMs(static_cast<std::uint64_t>(stmt->ColumnInt64(7)));
            session->SetLastActiveUnixMs(static_cast<std::uint64_t>(stmt->ColumnInt64(8)));
            if (stmt->ColumnInt64(9) != 0) {
                session->MarkTerminated();
            }
            session->SetSessionType(stmt->ColumnText(10));
            session->SetMessageCountOverride(static_cast<std::size_t>(stmt->ColumnInt64(11)));

            page.sessions.push_back(session);
        }
    }

    return page;
}

bool SqliteSessionStore::DeleteById(SessionId id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
        if (it->session->Id() == id) {
            DeleteSessionFromDb(id);
            m_entries.erase(it);
            return true;
        }
    }
    return false;
}

void SqliteSessionStore::FlushSession(SessionId id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& entry : m_entries) {
        if (entry.session->Id() == id) {
            PersistSession(*entry.session);
            return;
        }
    }
    std::cerr << "[session-store] FlushSession: session " << id << " not found in " << m_entries.size() << " entries\n";
}

bool SqliteSessionStore::ForgetObject(SessionId id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
        if (it->session->Id() == id) {
            m_entries.erase(it);
            return true;
        }
    }
    return false;
}


// ============================================================================
// DB-level queries for consolidation intake (bypasses in-memory cache)
// ============================================================================

std::vector<ISessionStore::UnprocessedTurn> SqliteSessionStore::GetUnprocessedTurns(
        const std::string& agentId, int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<UnprocessedTurn> result;

    std::string sql;
    if (agentId.empty()) {
        sql = "SELECT st.session_id, st.turn_id, st.role, st.content, st.token_count, st.unix_ms "
              "FROM session_turns st "
              "JOIN sessions s ON s.id = st.session_id "
              "WHERE st.intake_processed = 0 AND st.content != '' "
              "AND (s.session_type IS NULL OR s.session_type != 'consolidation') "
              "ORDER BY st.unix_ms ASC LIMIT ?";
    } else {
        sql = "SELECT st.session_id, st.turn_id, st.role, st.content, st.token_count, st.unix_ms "
              "FROM session_turns st "
              "JOIN sessions s ON s.id = st.session_id "
              "WHERE st.intake_processed = 0 AND st.content != '' "
              "AND s.agent_id = ? "
              "AND (s.session_type IS NULL OR s.session_type != 'consolidation') "
              "ORDER BY st.unix_ms ASC LIMIT ?";
    }

    auto stmt = m_store->Prepare(sql);
    if (agentId.empty()) {
        stmt->BindInt(1, limit);
    } else {
        stmt->BindText(1, agentId);
        stmt->BindInt(2, limit);
    }

    int rawRows = 0;
    while (stmt->Step()) {
        ++rawRows;
        UnprocessedTurn t;
        t.session_id = stmt->ColumnInt64(0);
        t.turn_id = stmt->ColumnInt64(1);
        t.role = stmt->ColumnText(2);
        t.content = stmt->ColumnText(3);
        t.token_count = !stmt->IsColumnNull(4)
            ? static_cast<std::size_t>(stmt->ColumnInt64(4))
            : 0;
        t.unix_ms = stmt->ColumnInt64(5);
        result.push_back(std::move(t));
    }

    std::cerr << "[session-store] GetUnprocessedTurns: agent=\"" << agentId
              << "\" limit=" << limit << " raw_rows=" << rawRows
              << " returned=" << result.size() << std::endl;

    return result;
}

std::vector<ISessionStore::UnprocessedTurn> SqliteSessionStore::GetTurnsForSessionReport(
        SessionId sessionId,
        int64_t sinceUnixMs,
        int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<UnprocessedTurn> result;

    auto stmt = m_store->Prepare(
        "SELECT st.session_id, st.turn_id, st.role, st.content, st.token_count, st.unix_ms "
        "FROM session_turns st "
        "WHERE st.session_id = ? AND st.unix_ms > ? AND st.content != '' "
        "ORDER BY st.unix_ms ASC LIMIT ?");
    if (!stmt) return result;

    stmt->BindInt64(1, sessionId);
    stmt->BindInt64(2, sinceUnixMs);
    stmt->BindInt(3, limit);

    while (stmt->Step()) {
        UnprocessedTurn t;
        t.session_id = stmt->ColumnInt64(0);
        t.turn_id = stmt->ColumnInt64(1);
        t.role = stmt->ColumnText(2);
        t.content = stmt->ColumnText(3);
        t.token_count = !stmt->IsColumnNull(4)
            ? static_cast<std::size_t>(stmt->ColumnInt64(4))
            : 0;
        t.unix_ms = stmt->ColumnInt64(5);
        result.push_back(std::move(t));
    }

    return result;
}

void SqliteSessionStore::MarkTurnsProcessed(const std::vector<SessionTurnId>& turnIds) {
    if (turnIds.empty()) return;
    std::lock_guard<std::mutex> lock(m_mutex);

    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    for (const auto& tid : turnIds) {
        m_store->Exec(
            "UPDATE session_turns SET intake_processed = 1, intake_processed_at_unix_ms = "
            + std::to_string(now) + " WHERE turn_id = " + std::to_string(tid));
    }
}

std::vector<std::string> SqliteSessionStore::GetMetadataValues(
    SessionId sessionId,
    const std::string& jsonKey) {
    std::lock_guard<std::mutex> lock(m_mutex);

    auto stmt = m_store->Prepare(
        "SELECT metadata FROM session_turns WHERE session_id=? AND metadata IS NOT NULL AND metadata != '{}'");
    if (!stmt) return {};
    stmt->BindInt64(1, static_cast<int64_t>(sessionId));

    std::vector<std::string> results;
    while (stmt->Step()) {
        std::string metaJson = stmt->ColumnText(0);
        if (metaJson.empty() || metaJson == "{}") continue;

        Json::Value root;
        Json::CharReaderBuilder builder;
        std::string err;
        std::istringstream iss(metaJson);
        if (Json::parseFromStream(builder, iss, &root, &err) && root.isObject()) {
            if (root.isMember(jsonKey)) {
                const auto& val = root[jsonKey];
                if (val.isString()) {
                    std::string s = val.asString();
                    if (!s.empty()) results.push_back(s);
                } else if (val.isArray()) {
                    // Array of values (e.g., batch of rev IDs)
                    for (const auto& item : val) {
                        std::string s = item.asString();
                        if (!s.empty()) results.push_back(s);
                    }
                }
            }
        }
    }
    return results;
}

void SqliteSessionStore::SetLastUserTurnMetadata(
    SessionId sessionId,
    const std::string& metadata) {
    std::lock_guard<std::mutex> lock(m_mutex);

    // Find the last user turn for this session
    auto stmt = m_store->Prepare(
        "SELECT MAX(turn_id) FROM session_turns WHERE session_id=? AND role='user'");
    if (!stmt) return;
    stmt->BindInt64(1, static_cast<int64_t>(sessionId));
    if (!stmt->Step() || stmt->IsColumnNull(0)) return;

    int64_t turnId = stmt->ColumnInt64(0);

    auto update = m_store->Prepare(
        "UPDATE session_turns SET metadata=? WHERE session_id=? AND turn_id=?");
    if (!update) return;
    update->BindText(1, metadata);
    update->BindInt64(2, static_cast<int64_t>(sessionId));
    update->BindInt64(3, turnId);
    update->ExecDML();
}

} // namespace animus::kernel
