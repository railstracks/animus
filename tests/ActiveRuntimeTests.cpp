// #295 active mode, increment 1: the loop's runtime half (ActiveRuntime).
//
// ActiveLoop decides when a step runs; ActiveRuntime performs it. It keeps one
// worker per agent whose active switch is on, and each worker owns that
// agent's Active session (docs/design/active-mode.md :58-70, :107-111).
//
// What these tests pin down, on a virtual clock unless a test says otherwise:
//   1. The mission: the session's one user message, stored by the runtime on
//      a session that has never carried a chain — once, and never rewritten
//      by a later step, a changed mission text, or a compaction.
//   2. The bounds: the pilot's defaults, the completion cap on the wire, the
//      step cap, the day's budget, and what a change of fields does to a
//      worker that is waiting.
//   3. One writer: a chain asked to store a user message on an Active
//      session refuses; a Replace-mode archive import refuses while one is
//      live, and no import switches a loop on.
//   4. Reconcile: a worker per enabled agent; a refusal until a target
//      resolves; the last target kept while one does not; switched off
//      archives, on again starts fresh; a kernel stop leaves the session
//      live and the next start resumes it.
//   5. Outcomes: a model error, an empty reply and a thinking-only reply are
//      each a charged step that takes the backoff.
//   6. The row: nothing is written onto an Active session whose row was
//      removed or replaced behind the store's back — not at a step boundary,
//      not at the end, and not by a later flush of the id.
//   7. Threads: Start runs workers, Stop joins a worker whose chain is
//      running, and a Stop asked for from inside a chain does not join its
//      own thread.
//
// Not here: a chain run that makes several model calls, which is a tool
// loop. The chain reads tool calls from one place only, the side channel
// LLMProviderBase fills from its own HTTP-backed calls (ChainRunner.cpp,
// CallLLM), so a provider built on ILLMProvider alone cannot carry one.
// Nothing in the runtime counts the calls inside a chain run: it calls the
// chain once per step and reads one result back. A tool loop on an Active
// session is the chain's own ground; it stores a tool result as a tool
// turn, in one place (ChainRunner.cpp, ProcessResponse). A local listener
// has precedent in tests/LLMProviderTests.cpp (RetryTestServer).
#include "animus_kernel/ActiveLoop.h"
#include "animus_kernel/ActiveRuntime.h"
#include "animus_kernel/AgentArchive.h"
#include "animus_kernel/AgentStore.h"
#include "animus_kernel/ChainRunner.h"
#include "animus_kernel/CompactionService.h"
#include "animus_kernel/DefaultSessionRouter.h"
#include "animus_kernel/GallivantingStore.h"
#include "animus_kernel/MemoryFileStore.h"
#include "animus_kernel/MemoryStore.h"
#include "animus_kernel/OntologyStore.h"
#include "animus_kernel/PromptAssembler.h"
#include "animus_kernel/Session.h"
#include "animus_kernel/SessionManager.h"
#include "animus_kernel/SessionReportStore.h"
#include "animus_kernel/SqliteDataStore.h"
#include "animus_kernel/SqliteSessionStore.h"
#include "animus_kernel/admin/DiaryManager.h"
#include "animus_kernel/consolidation/ConsolidationStore.h"
#include "animus_kernel/lua/ScriptStore.h"
#include "animus_kernel/scheduler/ScheduleStore.h"
#include "animus_kernel/llm/LLMTypes.h"
#include "animus_kernel/tools/ToolRegistry.h"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace animus::kernel;

namespace {

int g_failures = 0;
int g_instances = 0;

// How long a thread test waits for something another thread does.
constexpr std::chrono::seconds kWait{5};

const char* const kIdentity = "You are the instance.";

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

std::string Num(std::size_t value) { return std::to_string(value); }

std::string Join(const std::vector<std::string>& parts) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += ",";
        out += parts[i];
    }
    return out;
}

// Where two strings first differ, for a mismatch message.
std::string FirstDiff(const std::string& a, const std::string& b) {
    std::size_t at = 0;
    while (at < a.size() && at < b.size() && a[at] == b[at]) ++at;
    return "first difference at byte " + Num(at) + " of " + Num(a.size()) +
           " and " + Num(b.size());
}

// ---------------------------------------------------------------------------
// The provider: records every request, answers from a script, can be held
// inside a call, and can run a hook on its own thread.
// ---------------------------------------------------------------------------

// What one model call put on the wire: roles and contents in order, plus
// what the request asked for.
struct Wire {
    bool stream{false};
    int maxTokens{-1};
    std::string model;
    std::vector<std::string> roles;
    std::vector<std::string> contents;
};

struct Script {
    std::vector<llm::LLMMessage> replies;  // one per model call, in order
    std::vector<std::string> errors;       // parallel: non-empty = the call fails
    // Never run out: a call past the script's end gets the last reply.
    bool repeatLast{false};

    // With the gate on, every call waits for Release(): how a test holds a
    // chain inside its model call.
    bool gated{false};
    bool released{false};

    // With this on, a call that has run its hook waits for Release() as
    // well: how a test keeps a worker on its own thread after a Stop it
    // asked for itself.
    bool holdAfterHook{false};
    int entered{0};

    // Run on the provider's thread at the start of a call, after the gate.
    std::function<void()> onCall;

    std::vector<Wire> Wires() {
        std::lock_guard<std::mutex> lock(mutex);
        return wires;
    }

    std::size_t Calls() {
        std::lock_guard<std::mutex> lock(mutex);
        return wires.size();
    }

    void Release() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        gate.notify_all();
    }

    bool WaitUntilEntered(int n) {
        std::unique_lock<std::mutex> lock(mutex);
        return enteredCv.wait_for(lock, kWait, [&] { return entered >= n; });
    }

    // Everything below is guarded by mutex.
    std::mutex mutex;
    std::condition_variable gate;
    std::condition_variable enteredCv;
    std::vector<Wire> wires;  // one per model call answered, in order
};

class ScriptedProvider final : public llm::ILLMProvider {
public:
    explicit ScriptedProvider(std::shared_ptr<Script> script)
        : m_script(std::move(script)) {}

    llm::LLMMessage Complete(const llm::LLMRequest& request,
                             std::string* error) override {
        return Answer(request, error);
    }

    llm::LLMMessage StreamComplete(const llm::LLMRequest& request,
                                   llm::LLMTokenCallback callback,
                                   std::string* error) override {
        llm::LLMMessage reply = Answer(request, error);
        if (error && !error->empty()) {
            return reply;
        }
        if (callback && !reply.content.empty()) {
            llm::LLMToken token;
            token.content = reply.content;
            callback(token);
        }
        return reply;
    }

    std::string ProviderId() const override { return "scripted"; }
    bool IsAvailable() const override { return true; }

private:
    llm::LLMMessage Answer(const llm::LLMRequest& request, std::string* error) {
        std::function<void()> hook;
        {
            std::unique_lock<std::mutex> lock(m_script->mutex);
            ++m_script->entered;
            m_script->enteredCv.notify_all();
            m_script->gate.wait(lock, [this] {
                return !m_script->gated || m_script->released;
            });
            hook = m_script->onCall;
        }
        // Outside the script's mutex: a hook may stop the runtime, which
        // does its own waiting.
        if (hook) hook();
        {
            std::unique_lock<std::mutex> lock(m_script->mutex);
            m_script->gate.wait(lock, [this] {
                return !m_script->holdAfterHook || m_script->released;
            });
        }

        std::lock_guard<std::mutex> lock(m_script->mutex);
        if (m_script->replies.empty()) {
            if (error) *error = "scripted provider: no reply in the script";
            return {};
        }
        std::size_t index = m_script->wires.size();
        if (index >= m_script->replies.size()) {
            if (!m_script->repeatLast) {
                if (error) *error = "scripted provider: no reply left in the script";
                return {};
            }
            index = m_script->replies.size() - 1;
        }

        Wire wire;
        wire.stream = request.stream;
        wire.maxTokens = request.max_tokens;
        wire.model = request.model;
        for (const auto& msg : request.messages) {
            wire.roles.push_back(msg.role);
            wire.contents.push_back(msg.content);
        }
        m_script->wires.push_back(wire);

        if (index < m_script->errors.size() && !m_script->errors[index].empty()) {
            if (error) *error = m_script->errors[index];
            return {};
        }
        llm::LLMMessage reply = m_script->replies[index];
        reply.role = "assistant";
        return reply;
    }

    std::shared_ptr<Script> m_script;
};

llm::LLMMessage Text(const std::string& content) {
    llm::LLMMessage msg;
    msg.role = "assistant";
    msg.content = content;
    return msg;
}

llm::LLMMessage ThinkingOnly(const std::string& thinking) {
    llm::LLMMessage msg;
    msg.role = "assistant";
    msg.thinking_content = thinking;
    return msg;
}

// ---------------------------------------------------------------------------
// What the runtime is told about providers: configurable, and read-only
// from the test's side.
// ---------------------------------------------------------------------------

class FakeSource final : public ActiveProviderSource {
public:
    std::string DefaultProviderId() const override { return defaultProvider; }

    ActiveProviderInfo Provider(const std::string& providerId) const override {
        ActiveProviderInfo info;
        const auto it = registryKeys.find(providerId);
        info.registryKey = it == registryKeys.end() ? providerId : it->second;
        info.defaultModel = defaultModel;
        return info;
    }

    std::uint32_t ContextWindow(const std::string&, const std::string&,
                                const std::string&) const override {
        return window;
    }

    // An instance with no defaults of its own: every provider is registered
    // under its own id, and every model has a 128k window.
    std::string defaultProvider;
    std::string defaultModel;
    std::map<std::string, std::string> registryKeys;
    std::uint32_t window{128000};
};

// The loop's time, moved only by the test.
class FakeClock final : public ActiveClock {
public:
    std::chrono::steady_clock::time_point SteadyNow() const override { return m_steady; }
    std::chrono::system_clock::time_point WallNow() const override { return m_wall; }

    template <typename Rep, typename Period>
    void Advance(std::chrono::duration<Rep, Period> by) {
        m_steady += by;
        m_wall += by;
    }

    // 08:00 UTC on a fixed day: no test can start near a UTC midnight.
    std::chrono::steady_clock::time_point m_steady{std::chrono::milliseconds{1000000}};
    std::chrono::system_clock::time_point m_wall{std::chrono::seconds{1800000000}};
};

// The tables a running instance has, beyond the agent and session
// stores: an archive export reads them, and an import cleans and fills
// them. Each store makes its own schema as it is built.
void EnsureInstanceSchema(IDataStore* store) {
    memory::MemoryStore{store};
    memory::MemoryFileStore{store};
    DiaryStore{store};
    ScriptStore{store};
    ontology::OntologyStore{store};
    ConsolidationStore{store};
    SessionReportStore{store};
    GallivantingStore{store};
    ScheduleStore{store};
}

// Whether another thread got there inside the wait.
bool WaitUntilFlag(const std::atomic<bool>& flag) {
    const auto deadline = std::chrono::steady_clock::now() + kWait;
    while (!flag.load()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

std::string Shape(const Wire& wire) { return Join(wire.roles); }

int CountRole(const std::vector<std::string>& roles, const std::string& role) {
    int count = 0;
    for (const auto& r : roles) {
        if (r == role) ++count;
    }
    return count;
}

std::vector<std::string> RoleList(const Session& session) {
    std::vector<std::string> roles;
    for (const auto& turn : session.Turns()) roles.push_back(turn.role);
    return roles;
}

std::string Roles(const Session& session) { return Join(RoleList(session)); }

// "(none)" in place of a crash when a session a test expected is missing.
std::string Roles(const std::shared_ptr<Session>& session) {
    return session ? Roles(*session) : std::string("(none)");
}

std::string Refusals(const std::vector<ActiveRuntime::Refusal>& refusals) {
    std::vector<std::string> parts;
    for (const auto& refusal : refusals) {
        parts.push_back(refusal.agentId + ": " + refusal.reason);
    }
    return Join(parts);
}

// What a test changes about the fixture. Nearly every test runs on the
// defaults.
struct FixtureOptions {
    bool realClock{false};    // threads wait in real time: give them the system clocks
    bool compaction{false};   // a real CompactionService, as the kernel wires one
};

struct Fixture {
    explicit Fixture(const FixtureOptions& options = {}) : m_realClock(options.realClock) {
        namespace fs = std::filesystem;
        dbPath = fs::temp_directory_path() /
                 ("animus_295_runtime_" + std::to_string(::getpid()) + "_" +
                  std::to_string(++g_instances) + ".db");
        std::error_code ec;
        fs::remove(dbPath, ec);
        dataStore = std::make_unique<SqliteDataStore>(dbPath.string());
        manager = std::make_unique<SessionManager>(
            std::make_unique<SqliteSessionStore>(dataStore.get()),
            std::make_unique<DefaultSessionRouter>());
        agents = std::make_unique<AgentStore>(dataStore.get());
        source = std::make_unique<FakeSource>();
        script = std::make_shared<Script>();
        const auto factory = [s = script](const llm::LLMProviderConfig&) {
            return std::make_unique<ScriptedProvider>(s);
        };
        registry.Register("prov", factory);
        registry.Register("other", factory);
        runner = std::make_unique<ChainRunner>(registry, *manager, tools, nullptr);
        // As AgentKernel wires it: the chain reads the agent's own settings.
        runner->SetAgentStore(agents.get());
        if (options.compaction) {
            compaction = std::make_unique<CompactionService>(
                dataStore.get(), manager.get(), CompactionService::CompactionConfig{});
        }
        runtime = MakeRuntime();
    }

    ~Fixture() {
        runtime.reset();  // joins every thread before anything it uses goes
        std::error_code ec;
        std::filesystem::remove(dbPath, ec);
    }

    std::unique_ptr<ActiveRuntime> MakeRuntime() {
        auto runtime = std::make_unique<ActiveRuntime>(
            *runner, *manager, agents.get(), nullptr, compaction.get(),
            m_realClock ? nullptr : &clock);
        runtime->SetProviderSource(source.get());
        runtime->SetIdentity(kIdentity);
        return runtime;
    }

    // An agent on "prov"/"agent-model", switched on, with the defaults for
    // everything else: no cooldown, no cap, no budget.
    Agent MakeAgent(const std::string& name, bool enabled = true) {
        Agent agent;
        agent.name = name;
        agent.default_provider = "prov";
        agent.default_model = "agent-model";
        agent.active.enabled = enabled;
        return agents->Create(agent);
    }

    void Update(const Agent& agent) {
        Assert(agents->Update(agent), "agent updated: " + agent.name);
    }

    // A session by hand, as something other than the runtime would leave one:
    // live, with one turn, flushed.
    SessionId MakeSession(const std::string& agentId, const std::string& key,
                          const std::string& text, const std::string& type = "") {
        auto session = manager->GetOrCreate(SessionKey{"test", key, ""});
        session->SetAgentId(agentId);
        if (!type.empty()) session->SetSessionType(type);
        SessionAccess access(session, SessionAccessMode::ReadWrite);
        SessionTurn turn;
        turn.role = "user";
        turn.content = text;
        access.AddTurn(std::move(turn));
        manager->FlushSession(session->Id());
        return session->Id();
    }

    // One housekeeping tick, as the thread would run it.
    void Tick() {
        runtime->Reconcile();
        runtime->CheckWatchdog();
    }

    // What a shutdown flush does: persist every object the store still
    // holds. A session it has forgotten is not among them.
    void FlushEverythingCached() {
        for (auto& session : manager->GetStore().List()) {
            manager->FlushSession(session->Id());
        }
    }

    std::vector<ActiveRuntime::WorkerStatus> Workers() { return runtime->Workers(); }

    std::vector<std::string> CappedAgents() { return runtime->CappedAgents(); }

    std::vector<ActiveRuntime::Refusal> Refusals() { return runtime->Refusals(); }

    bool HasWorker(const std::string& agentId) {
        for (const auto& worker : Workers()) {
            if (worker.agentId == agentId) return true;
        }
        return false;
    }

    // The worker's session id; 0 when the agent has no worker.
    SessionId SessionOf(const std::string& agentId) {
        for (const auto& worker : Workers()) {
            if (worker.agentId == agentId) return worker.sessionId;
        }
        return 0;
    }

    // The worker's loop as it stands; a fresh loop's snapshot when the agent
    // has no worker.
    ActiveLoop::Snapshot Loop(const std::string& agentId) {
        for (const auto& worker : Workers()) {
            if (worker.agentId == agentId) return worker.loop;
        }
        return ActiveLoop::Snapshot{};
    }

    std::shared_ptr<Session> LiveSession(const std::string& agentId) {
        return manager->GetStore().FindLiveByTypeAndAgent(kActiveSessionType, agentId);
    }

    std::shared_ptr<Session> SessionById(SessionId id) {
        return manager->GetStore().GetById(id);
    }

    std::vector<Wire> Wires() { return script->Wires(); }
    std::size_t Calls() { return script->Calls(); }

    std::int64_t Count(const std::string& sql) {
        auto stmt = dataStore->Prepare(sql);
        if (!stmt) return -1;
        return stmt->Step() ? stmt->ColumnInt64(0) : -1;
    }

    std::string Scalar(const std::string& sql) {
        auto stmt = dataStore->Prepare(sql);
        if (!stmt || !stmt->Step()) return "(no row)";
        return stmt->ColumnText(0);
    }

    void Exec(const std::string& sql) { dataStore->Exec(sql); }

    std::int64_t LiveActiveRows() {
        return Count("SELECT COUNT(*) FROM sessions WHERE session_type = 'active' "
                     "AND terminated = 0");
    }

    // Declaration order is destruction order reversed: the runtime first,
    // the data store last.
    std::filesystem::path dbPath;
    ToolRegistry tools;
    FakeClock clock;
    std::unique_ptr<SqliteDataStore> dataStore;
    std::unique_ptr<SessionManager> manager;
    std::unique_ptr<AgentStore> agents;
    std::unique_ptr<FakeSource> source;
    std::shared_ptr<Script> script;
    llm::LLMProviderRegistry registry;
    std::unique_ptr<ChainRunner> runner;
    std::unique_ptr<CompactionService> compaction;
    std::unique_ptr<ActiveRuntime> runtime;
    bool m_realClock{false};
};

std::string ById(SessionId id) { return std::to_string(id); }

// ---------------------------------------------------------------------------
// 1. The bounds an agent starts with are the pilot's
// ---------------------------------------------------------------------------

void TestDefaultBoundsAreThePilotBounds() {
    const AgentActiveConfig defaults;
    Assert(!defaults.enabled, "active mode is off until it is switched on");
    Assert(defaults.maxSteps == 20, "max_steps defaults to 20 per session");
    Assert(defaults.dailyStepBudget == 200, "daily_step_budget defaults to 200");
    Assert(defaults.maxCompletionTokens == 2000,
           "max_completion_tokens defaults to 2000");
    Assert(defaults.cooldownMs == 0 && defaults.model.empty() &&
               defaults.missionText.empty(),
           "cooldown, model and mission start empty: the continuous form on "
           "the kernel's mission");

    // And they survive the agent store, which is where the runtime reads them.
    Fixture f;
    const Agent created = f.MakeAgent("defaults");
    const auto loaded = f.agents->GetById(created.id);
    Assert(loaded.has_value(), "the agent loads back");
    if (!loaded) return;
    Assert(loaded->active.enabled, "the switch round-trips");
    Assert(loaded->active.maxSteps == 20 && loaded->active.dailyStepBudget == 200 &&
               loaded->active.maxCompletionTokens == 2000,
           "the three bounds round-trip");
    Assert(loaded->active.cooldownMs == 0 && loaded->active.model.empty() &&
               loaded->active.missionText.empty(),
           "and the rest");
}

// ---------------------------------------------------------------------------
// 2. The mission literal is the design doc's, byte for byte
// ---------------------------------------------------------------------------

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// The blockquote under the design doc's "Mission text" heading, with the
// quote markers removed.
std::string MissionFromDesignDoc() {
    const std::filesystem::path path =
        std::filesystem::path(ANIMUS_SOURCE_DIR) / "docs/design/active-mode.md";
    const std::string doc = ReadFile(path);
    const std::size_t heading = doc.find("Mission text");
    if (heading == std::string::npos) return {};

    std::string mission;
    bool inQuote = false;
    std::size_t line = doc.find('\n', heading);
    while (line != std::string::npos) {
        const std::size_t start = line + 1;
        line = doc.find('\n', start);
        std::string text = doc.substr(start, line == std::string::npos
                                                   ? std::string::npos
                                                   : line - start);
        if (!text.empty() && text.back() == '\r') text.pop_back();
        if (text.empty() || text[0] != '>') {
            if (inQuote) break;  // the blockquote has ended
            continue;            // still between the heading and it
        }
        inQuote = true;
        text.erase(0, 1);
        if (!text.empty() && text.front() == ' ') text.erase(0, 1);
        if (!mission.empty()) mission += '\n';
        mission += text;
    }
    return mission;
}

void TestMissionLiteralMatchesTheDesignDoc() {
    const std::string doc = MissionFromDesignDoc();
    Assert(!doc.empty(), "the design doc's mission blockquote was found");
    Assert(doc.find("You are the Active session of this Animus instance.") == 0,
           "and starts where the mission starts");
    const std::string code(kDefaultActiveMission);
    Assert(doc == code, "kDefaultActiveMission is the design doc's mission text, "
                        "byte for byte: " + FirstDiff(doc, code));
}

// ---------------------------------------------------------------------------
// 3. The first step stores the mission once
// ---------------------------------------------------------------------------

void TestFirstStepStoresTheMissionOnce() {
    Fixture f;
    f.script->replies = {Text("first note"), Text("second note")};
    const Agent agent = f.MakeAgent("mission-once");
    f.Tick();

    Assert(f.Workers().size() == 1, "reconcile starts a worker for the enabled agent");
    const SessionId id = f.SessionOf(agent.id);
    Assert(id != 0, "the worker holds a session");
    {
        const auto session = f.LiveSession(agent.id);
        Assert(session != nullptr, "the session is live in the store");
        if (session) {
            Assert(session->SessionType() == kActiveSessionType, "typed active");
            Assert(session->AgentId() == agent.id, "bound to its agent");
            Assert(session->Turns().empty(),
                   "nothing is stored at creation: the mission waits for a "
                   "session that has never carried a chain");
        }
        Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(id) +
                       " AND terminated=0 AND session_type='active'") == 1,
               "its row is written at creation");
    }

    Assert(f.runtime->Pump(agent.id), "the first pump runs, and the worker stays");
    Assert(f.Calls() == 1, "one chain: one model call");
    if (f.Calls() == 1) {
        const Wire wire = f.Wires()[0];
        Assert(Shape(wire) == "system,user,system",
               "identity, mission, step context — got " + Shape(wire));
        Assert(wire.contents[0] == kIdentity,
               "the chain's system prompt is the instance identity");
        Assert(wire.contents[1] == kDefaultActiveMission,
               "the one user message is the mission text");
        Assert(wire.contents[2].rfind("## STEP CONTEXT", 0) == 0,
               "the step context closes the request");
        Assert(wire.model == "agent-model", "on the agent's model");
        Assert(wire.maxTokens == 2000, "with the default completion cap");
    }
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant",
           "the mission and the reply are stored — got " + Roles(f.LiveSession(agent.id)));

    Assert(f.runtime->Pump(agent.id), "the second pump runs");
    Assert(f.Calls() == 2, "a second chain");
    if (f.Calls() == 2) {
        Assert(Shape(f.Wires()[1]) == "system,user,assistant,system",
               "the next step resubmits the history as it stands — got " +
                   Shape(f.Wires()[1]));
    }
    const auto session = f.LiveSession(agent.id);
    Assert(Roles(session) == "user,assistant,assistant",
           "each step stores its reply — got " + Roles(session));
    Assert(session && CountRole(RoleList(*session), "user") == 1,
           "the mission is the session's one user turn — got " + Roles(session));
    Assert(f.Loop(agent.id).stepsTaken == 2, "two steps charged");
}

// ---------------------------------------------------------------------------
// 4. A mission text of the agent's replaces the kernel's
// ---------------------------------------------------------------------------

void TestCustomMissionTextReplacesTheDefault() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note")};
    Agent agent = f.MakeAgent("custom-mission");
    agent.active.missionText = "Keep the garden watered.";
    f.Update(agent);
    f.Tick();

    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 1, "the first step ran");
    if (f.Calls() == 1) {
        Assert(f.Wires()[0].contents[1] == "Keep the garden watered.",
               "the agent's mission text is the session's user message");
    }

    // Changed after the first step: history is not rewritten.
    agent.active.missionText = "Also weed the path.";
    f.Update(agent);
    f.Tick();
    f.runtime->Pump(agent.id);
    const auto session = f.LiveSession(agent.id);
    Assert(session && CountRole(RoleList(*session), "user") == 1,
           "one user turn — got " + Roles(session));
    Assert(session && session->Turns()[0].content == "Keep the garden watered.",
           "a mission text changed mid-session leaves the stored mission as it was");
}

// ---------------------------------------------------------------------------
// 5. The completion cap goes on the wire
// ---------------------------------------------------------------------------

void TestCompletionCapGoesOnTheWire() {
    Fixture f;
    f.script->replies = {Text("a"), Text("b"), Text("c")};
    Agent agent = f.MakeAgent("cap");
    f.Tick();

    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 1 && f.Wires()[0].maxTokens == 2000,
           "the default cap of 2000 is on every request");
    agent.active.maxCompletionTokens = 0;
    f.Update(agent);
    f.Tick();
    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 2 && f.Wires()[1].maxTokens == -1,
           "0 asks for the provider's own default");
    agent.active.maxCompletionTokens = 777;
    f.Update(agent);
    f.Tick();
    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 3 && f.Wires()[2].maxTokens == 777,
           "a set cap is applied at the next step");
}

// ---------------------------------------------------------------------------
// 6. Where the target comes from
// ---------------------------------------------------------------------------

void TestTargetComesFromTheAgentThenTheInstance() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note")};
    f.source->registryKeys["inst"] = "prov";

    // The agent names a provider instance and no model: the provider's default.
    Agent agent = f.MakeAgent("target");
    agent.default_provider = "inst";
    agent.default_model.clear();
    f.Update(agent);
    f.source->defaultModel = "prov-default-model";
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].providerId == "inst",
           "the agent's provider instance");
    Assert(f.Workers().size() == 1 && f.Workers()[0].model == "prov-default-model",
           "no model on the agent: the provider's default");
    Assert(f.Workers().size() == 1 && f.Workers()[0].contextWindow == 128000,
           "the window the source names");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1,
           "the chain ran: the instance id was resolved to the id the registry knows");
    Assert(f.Calls() == 1 && f.Wires()[0].model == "prov-default-model", "on that model");

    // The agent names nothing: the instance's default provider.
    Agent bare = f.MakeAgent("bare");
    bare.default_provider.clear();
    bare.default_model.clear();
    f.source->defaultProvider = "prov";
    f.Update(bare);
    f.Tick();
    Assert(f.Workers().size() == 2, "a second worker for the second agent");
    Assert(f.SessionOf(bare.id) != 0, "it holds a session");
    Assert(f.Calls() == 1, "a worker starts idle: its first step waits for the loop");
}

// ---------------------------------------------------------------------------
// 7. The active model override
// ---------------------------------------------------------------------------

void TestActiveModelOverride() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note"), Text("note")};
    Agent agent = f.MakeAgent("override");
    agent.active.model = "other/other-model";
    f.Update(agent);
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].providerId == "other" &&
               f.Workers()[0].model == "other-model",
           "\"provider/model\" names both");
    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 1 && f.Wires()[0].model == "other-model",
           "and the chain runs on them");

    agent.active.model = "solo";
    f.Update(agent);
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].providerId == "prov" &&
               f.Workers()[0].model == "solo",
           "a bare model stays on the agent's provider");
    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 2 && f.Wires()[1].model == "solo", "on that model");

    agent.active.model.clear();
    f.Update(agent);
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].model == "agent-model",
           "cleared: the agent's default again");
}

// ---------------------------------------------------------------------------
// 8. The context window reaches the chain
// ---------------------------------------------------------------------------

void TestContextWindowFallsBackAndRetargets() {
    Fixture f;
    f.source->window = 0;
    const Agent agent = f.MakeAgent("window");
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].contextWindow == 128000,
           "a source that names no window gets the 128k fallback");

    f.source->window = 100;  // smaller than the mission alone
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].contextWindow == 100,
           "a changed window is picked up by the next tick");
    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 0, "the chain refused before the model was called: the prompt does not fit");
    Assert(f.Loop(agent.id).stepsTaken == 1 && f.Loop(agent.id).consecutiveFailures == 1,
           "and that is a failed step");
}

// ---------------------------------------------------------------------------
// 9. One writer: a chain stores no user message on an Active session
// ---------------------------------------------------------------------------

void TestChainRefusesAUserMessageOnAnActiveSession() {
    Fixture f;
    // Three replies: the step, the resubmit, and the control's own run.
    f.script->replies = {Text("note"), Text("note"), Text("note")};
    const Agent agent = f.MakeAgent("one-writer");
    f.Tick();
    f.runtime->Pump(agent.id);
    const std::string before = Roles(f.LiveSession(agent.id));
    const std::size_t calls = f.Calls();
    const std::string message = "the word this message carries is xyzzy";

    const auto session = f.LiveSession(agent.id);
    Assert(session != nullptr, "the worker's session is live");
    if (!session) return;
    SessionAccess access(session, SessionAccessMode::ReadWrite);
    const ExecutionRequest req =
        f.runner->BuildResolvedRequest(access, "sys", "prov", "prov", "agent-model", 128000);

    const ChainResult plain = f.runner->ExecuteOnSession(access, message, req);
    Assert(!plain.success, "the ordinary entry refuses");
    Assert(plain.error.find("takes no user message") != std::string::npos,
           "and says why: " + plain.error);
    Assert(plain.error.find("xyzzy") == std::string::npos,
           "the refused message is not echoed into the error");

    std::string streamed;
    const auto onToken = [&streamed](const llm::LLMToken& token) { streamed += token.content; };
    const ChainResult stream = f.runner->ExecuteStreamingOnSession(access, message, req, onToken);
    Assert(!stream.success && stream.error.find("takes no user message") != std::string::npos,
           "the streaming entry refuses the same way: " + stream.error);

    Assert(f.Calls() == calls, "no model call was made for either");
    Assert(Roles(f.LiveSession(agent.id)) == before, "and nothing was stored");

    // The resubmit entries set the flag; through the ordinary entry it reads
    // the same: no user message, the history as it stands.
    ExecutionRequest resubmit = req;
    resubmit.skipUserTurn = true;
    const ChainResult ok = f.runner->ExecuteOnSession(access, "", resubmit);
    Assert(ok.success, "a request that skips the user turn is let through: " + ok.error);
    Assert(Roles(f.LiveSession(agent.id)) == before + ",assistant",
           "it stored its reply and no user turn — got " + Roles(f.LiveSession(agent.id)));

    // Control: an ordinary session still takes one.
    const auto control = f.manager->GetOrCreate(SessionKey{"test", "one-writer-control", ""});
    SessionAccess controlAccess(control, SessionAccessMode::ReadWrite);
    const ExecutionRequest controlReq = f.runner->BuildResolvedRequest(
        controlAccess, "sys", "prov", "prov", "agent-model", 128000);
    const ChainResult stored = f.runner->ExecuteOnSession(controlAccess, message, controlReq);
    Assert(stored.success && Roles(control) == "user,assistant",
           "an ordinary session stores the message and the reply — got " + Roles(control));
}

// ---------------------------------------------------------------------------
// 10. Reconcile: a worker per enabled agent
// ---------------------------------------------------------------------------

void TestReconcileStartsAWorkerPerEnabledAgent() {
    Fixture f;
    const Agent off = f.MakeAgent("off", false);
    const Agent on = f.MakeAgent("on", true);
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].agentId == on.id,
           "one worker, for the agent that is on");
    Assert(f.LiveSession(off.id) == nullptr, "a switched-off agent gets no session");
    Assert(f.Refusals().empty(), "and nothing is refused: " + Refusals(f.Refusals()));

    f.Tick();
    f.Tick();
    Assert(f.Workers().size() == 1, "a later tick adds no second worker");
    Assert(f.Count("SELECT COUNT(*) FROM sessions") == 1,
           "and creates no second session");
}

// ---------------------------------------------------------------------------
// 11. Reconcile refuses until a target resolves, and says why once
// ---------------------------------------------------------------------------

void TestReconcileRefusesUntilATargetResolves() {
    Fixture f;
    f.script->replies = {Text("note")};
    Agent agent = f.MakeAgent("no-target");
    agent.default_provider.clear();
    agent.default_model.clear();
    f.Update(agent);
    f.Tick();
    Assert(f.Workers().empty(), "no provider, no worker");
    Assert(f.Refusals().size() == 1 &&
               f.Refusals()[0].reason.find("no provider to run on") != std::string::npos,
           "refused, and the cause named: " + Refusals(f.Refusals()));
    Assert(f.Count("SELECT COUNT(*) FROM sessions") == 0, "a refusal creates no session");
    f.Tick();
    Assert(f.Refusals().size() == 1, "said once per cause");

    f.source->defaultProvider = "prov";
    f.Tick();
    Assert(f.Workers().empty(), "a provider and still no model: still no worker");
    Assert(f.Refusals().size() == 1 &&
               f.Refusals()[0].reason.find("no model to run") != std::string::npos,
           "with the cause that stands now: " + Refusals(f.Refusals()));

    f.source->defaultModel = "prov-default-model";
    f.Tick();
    Assert(f.Workers().size() == 1, "a worker once a target resolves");
    Assert(f.Refusals().empty(), "which clears the refusal");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1 && f.Wires()[0].model == "prov-default-model",
           "the step runs on the instance's defaults");
}

// ---------------------------------------------------------------------------
// 12. Reconcile keeps the last target while the new one does not resolve
// ---------------------------------------------------------------------------

void TestReconcileKeepsTheLastTargetWhenTheNewOneDoesNotResolve() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note")};
    Agent agent = f.MakeAgent("keep-target");
    f.Tick();
    f.runtime->Pump(agent.id);

    agent.default_provider.clear();
    agent.default_model.clear();
    f.Update(agent);
    f.Tick();
    Assert(f.Workers().size() == 1, "the worker is not dropped");
    Assert(f.Workers().size() == 1 && f.Workers()[0].providerId == "prov" &&
               f.Workers()[0].model == "agent-model",
           "it keeps the target it had");
    Assert(f.Refusals().size() == 1 &&
               f.Refusals()[0].reason.find("keeps its last target") != std::string::npos,
           "said once: " + Refusals(f.Refusals()));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2 && f.Wires()[1].model == "agent-model",
           "and the step runs on the target it kept");

    agent.default_provider = "prov";
    agent.default_model = "agent-model";
    f.Update(agent);
    f.Tick();
    Assert(f.Refusals().empty(), "resolved again: the refusal is cleared");
}

// ---------------------------------------------------------------------------
// 13. Switched off archives; on again starts a new session
// ---------------------------------------------------------------------------

void TestSwitchOffArchivesAndSwitchOnStartsANewSession() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note")};
    Agent agent = f.MakeAgent("switch");
    f.Tick();
    f.runtime->Pump(agent.id);
    const SessionId first = f.SessionOf(agent.id);

    agent.active.enabled = false;
    f.Update(agent);
    f.Tick();
    Assert(!f.runtime->Pump(agent.id), "the next decision ends the worker");
    Assert(f.Workers().empty(), "the worker is gone");
    Assert(f.LiveSession(agent.id) == nullptr, "archived: no live Active session is left");
    {
        const auto archived = f.SessionById(first);
        Assert(archived && archived->IsTerminated(), "terminated");
        Assert(archived && archived->Turns().size() == 2,
               "and not deleted: its turns are still there");
    }
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(first) +
                   " AND terminated=1") == 1,
           "the store's row says terminated");

    agent.active.enabled = true;
    f.Update(agent);
    f.Tick();
    Assert(f.Workers().size() == 1, "on again: a worker");
    Assert(f.Workers().size() == 1 && !f.Workers()[0].resumed,
           "on a session that starts fresh");
    Assert(f.SessionOf(agent.id) != first, "a new session");
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE session_type='active'") == 2,
           "two Active sessions in all: the archived one, and the new one");
    Assert(f.SessionById(first) && f.SessionById(first)->IsTerminated(),
           "and the first stays archived");
}

// ---------------------------------------------------------------------------
// 14. A kernel stop leaves the session live; the next start resumes it
// ---------------------------------------------------------------------------

void TestStopLeavesTheSessionLiveAndTheNextStartResumesIt() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note")};
    const Agent agent = f.MakeAgent("stop-resume");
    f.Tick();
    f.runtime->Pump(agent.id);
    const SessionId first = f.SessionOf(agent.id);

    f.runtime->Stop();
    Assert(f.Workers().empty(), "Stop ends every worker");
    {
        const auto session = f.SessionById(first);
        Assert(session && !session->IsTerminated(), "and leaves the session live");
        Assert(session && session->Turns().size() == 2,
               "with what it stored — got " + Num(session ? session->Turns().size() : 0));
    }
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(first) +
                   " AND terminated=0") == 1,
           "its row says live");
    Assert(f.LiveSession(agent.id) != nullptr,
           "so it is still the agent's live Active session");

    f.Tick();
    Assert(f.Workers().empty(),
           "a stopped runtime reconciles no more: a restart builds a new one");
    Assert(f.Calls() == 1, "and nothing ran meanwhile");

    f.runtime = f.MakeRuntime();
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].resumed &&
               f.Workers()[0].sessionId == first,
           "the next start resumes the session the last one left");
    Assert(f.Count("SELECT COUNT(*) FROM sessions") == 1, "and starts no second one");
    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 2, "the next step runs");
    if (f.Calls() == 2) {
        Assert(Shape(f.Wires()[1]) == "system,user,assistant,system",
               "on the history as it was left — got " + Shape(f.Wires()[1]));
    }
    Assert(Roles(f.SessionById(first)) == "user,assistant,assistant",
           "the mission, the old reply and the new one — got " +
               Roles(f.SessionById(first)));

    // A switch seen off just before a stop still archives (design :109).
    Agent other = f.MakeAgent("off-before-stop");
    f.Tick();
    const SessionId otherId = f.SessionOf(other.id);
    Assert(otherId != 0, "a second agent, switched on: a worker");
    other.active.enabled = false;
    f.Update(other);
    f.Tick();
    Assert(f.LiveSession(other.id) != nullptr,
           "switched off: the worker that holds the session archives it at its "
           "next decision");
    f.runtime->Stop();
    {
        const auto archived = f.SessionById(otherId);
        Assert(archived && archived->IsTerminated(),
               "and a stop makes that decision: still archived");
    }
    const auto live = f.SessionById(first);
    Assert(live && !live->IsTerminated(), "while the one still switched on stayed live");
}

// ---------------------------------------------------------------------------
// 15. The step cap archives, and holds the agent until its switch is seen off
// ---------------------------------------------------------------------------

void TestStepCapArchivesAndHoldsTheAgentUntilItsSwitchIsSeenOff() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note"), Text("note")};
    Agent agent = f.MakeAgent("step-cap");
    agent.active.maxSteps = 2;
    f.Update(agent);
    f.Tick();
    const SessionId id = f.SessionOf(agent.id);

    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1, "the first step runs");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2, "and the second: the cap");
    Assert(f.Loop(agent.id).stepsTaken == 2, "two charged");
    Assert(!f.runtime->Pump(agent.id), "the next decision ends the worker");
    Assert(f.Calls() == 2, "and runs no third chain");
    Assert(f.Workers().empty(), "the worker is gone");
    Assert(f.CappedAgents().size() == 1 && f.CappedAgents()[0] == agent.id,
           "and the agent is held");
    Assert(f.LiveSession(agent.id) == nullptr,
           "archived, as a disable archives: no live Active session is left");
    {
        const auto session = f.SessionById(id);
        Assert(session && session->IsTerminated(), "terminated");
        Assert(session && session->Turns().size() == 3,
               "and not deleted: the mission and two replies — got " +
                   Num(session ? session->Turns().size() : 0));
    }
    Assert(f.Refusals().empty(), "the cap is not a refusal: " + Refusals(f.Refusals()));

    f.Tick();
    Assert(f.Workers().empty(), "still switched on, and the next tick starts nothing");
    Assert(f.Calls() == 2 && f.Count("SELECT COUNT(*) FROM sessions") == 1,
           "nothing ran, and no second session was made");

    agent.active.enabled = false;
    f.Update(agent);
    f.Tick();
    Assert(f.CappedAgents().empty(), "the switch seen off lifts the hold");
    Assert(f.Workers().empty(), "and off is off");

    agent.active.enabled = true;
    f.Update(agent);
    f.Tick();
    Assert(f.Workers().size() == 1 && !f.Workers()[0].resumed,
           "on again: a worker on a session that starts fresh");
    Assert(f.SessionOf(agent.id) != id, "a new session");
}

// ---------------------------------------------------------------------------
// 16. The day's budget is spent at midnight, and renewed just past it
// ---------------------------------------------------------------------------

void TestDailyBudgetWaitsForTheNextUtcDay() {
    using namespace std::chrono;
    Fixture f;
    f.script->replies = {Text("note")};
    f.script->repeatLast = true;
    Agent agent = f.MakeAgent("budget");
    agent.active.dailyStepBudget = 2;
    f.Update(agent);
    f.Tick();

    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1, "the first step runs");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2, "and the second: the day's budget");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2, "the third decision runs no chain");
    Assert(f.Loop(agent.id).wait == ActiveLoop::WaitReason::kDailyBudget,
           "and says why: the day's budget is spent");
    Assert(f.Loop(agent.id).stepsTaken == 2 && f.Workers().size() == 1,
           "it is charged nothing, and the worker stays");

    // The clock stands at 08:00 UTC: midnight is 16 h off, and the loop
    // asks for the new day's budget 2 s past it.
    f.clock.Advance(hours(16));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2,
           "midnight itself is not yet the new day");
    f.clock.Advance(seconds(1));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2, "nor one second past");
    f.clock.Advance(seconds(1));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 3,
           "two seconds past: the new day's budget admits the third step");
    Assert(f.Loop(agent.id).stepsTaken == 3 &&
               f.Loop(agent.id).consecutiveFailures == 0,
           "charged to the new day, and no failure of it");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 4, "and its fourth");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 4,
           "then it waits for the next midnight again");
    Assert(f.Loop(agent.id).wait == ActiveLoop::WaitReason::kDailyBudget,
           "with nothing stored that could count against it");
}

// ---------------------------------------------------------------------------
// 17. Reconcile carries changed governor fields to a worker that is waiting
// ---------------------------------------------------------------------------

void TestReconcileRewritesAWaitingWorkersGovernorFields() {
    using namespace std::chrono;
    Fixture f;
    f.script->replies = {Text("note")};
    f.script->repeatLast = true;
    Agent agent = f.MakeAgent("reconfigure");
    agent.active.cooldownMs = 60000;
    f.Update(agent);
    f.Tick();

    f.runtime->Pump(agent.id);
    Assert(f.Calls() == 1 && f.Loop(agent.id).wait == ActiveLoop::WaitReason::kCooldown,
           "the first step runs, and then comes a minute's cooldown");
    f.clock.Advance(seconds(5));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1, "still waiting at 5 s");

    agent.active.cooldownMs = 10000;
    f.Update(agent);
    f.Tick();
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1,
           "shortened to 10 s, measured from the chain's end: waiting at 5 s");
    f.clock.Advance(seconds(4));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1, "and at 9 s");
    f.clock.Advance(seconds(1));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2, "the second step at 10 s");

    agent.active.cooldownMs = 0;
    f.Update(agent);
    f.Tick();
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 3,
           "cooldown removed: the next step runs at once");

    agent.active.cooldownMs = 30000;
    f.Update(agent);
    f.Tick();
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 3,
           "a cooldown added holds the next step");
    f.clock.Advance(seconds(29));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 3, "still waiting at 29 s");
    f.clock.Advance(seconds(1));
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 4, "and the step runs at 30 s");
    Assert(f.Loop(agent.id).stepsTaken == 4, "four steps in all");

    // A raised budget ends a wait for the next day.
    Agent saving = f.MakeAgent("budget-raised");
    saving.active.dailyStepBudget = 1;
    f.Update(saving);
    f.Tick();
    f.runtime->Pump(saving.id);
    Assert(f.runtime->Pump(saving.id) && f.Calls() == 5,
           "its one step of the day spent, it waits");
    Assert(f.Loop(saving.id).wait == ActiveLoop::WaitReason::kDailyBudget, "for midnight");
    saving.active.dailyStepBudget = 3;
    f.Update(saving);
    f.Tick();
    Assert(f.runtime->Pump(saving.id) && f.Calls() == 6,
           "a raised budget admits a step now, with no wait for midnight");
}

// ---------------------------------------------------------------------------
// 18. A model error is a charged step, and takes the backoff
// ---------------------------------------------------------------------------

// After a step that failed, or stored nothing the next request can carry:
// charged, counted as a failure, and waiting out the backoff — which
// starts at one second.
void AssertTookTheBackoff(Fixture& f, const std::string& agentId, std::size_t calls) {
    const auto loop = f.Loop(agentId);
    Assert(loop.stepsTaken == 1, "the step is charged to the session");
    Assert(loop.consecutiveFailures == 1, "and counted as a failure");
    Assert(loop.wait == ActiveLoop::WaitReason::kBackoff, "the loop waits out a backoff");
    Assert(f.runtime->Pump(agentId) && f.Calls() == calls, "no chain at once");
    f.clock.Advance(std::chrono::milliseconds(999));
    Assert(f.runtime->Pump(agentId) && f.Calls() == calls,
           "none one millisecond short of a second");
    f.clock.Advance(std::chrono::milliseconds(1));
    Assert(f.runtime->Pump(agentId) && f.Calls() == calls + 1,
           "and the next step when the second is up");
    if (f.Calls() == calls + 1) {
        const Wire next = f.Wires().back();
        Assert(CountRole(next.roles, "assistant") == 0,
               "on a request that carries no reply: this one again");
        Assert(next.contents.size() >= 2 && next.contents[1] == kDefaultActiveMission,
               "mission and all");
    }
}

void TestAModelErrorIsAChargedStepWithBackoff() {
    Fixture f;
    f.script->replies = {Text("unreachable"), Text("note")};
    f.script->errors = {"the model is down", ""};
    const Agent agent = f.MakeAgent("model-error");
    f.Tick();

    Assert(f.runtime->Pump(agent.id), "the step ran");
    Assert(f.Calls() == 1, "the model was called once");
    Assert(Roles(f.LiveSession(agent.id)) == "user",
           "a failed chain stores nothing: the mission is the session's only turn — got " +
               Roles(f.LiveSession(agent.id)));
    AssertTookTheBackoff(f, agent.id, 1);
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant",
           "the step after it stores its reply — got " + Roles(f.LiveSession(agent.id)));
}

// ---------------------------------------------------------------------------
// 19. An empty reply is a charged step, and takes the backoff
// ---------------------------------------------------------------------------

void TestAnEmptyReplyIsAChargedStepWithBackoff() {
    Fixture f;
    f.script->replies = {Text(""), Text("note")};
    const Agent agent = f.MakeAgent("empty-reply");
    f.Tick();

    Assert(f.runtime->Pump(agent.id), "the step ran");
    Assert(f.Calls() == 1, "one model call");
    Assert(Roles(f.LiveSession(agent.id)) == "user",
           "an empty reply stores nothing — got " + Roles(f.LiveSession(agent.id)));
    AssertTookTheBackoff(f, agent.id, 1);
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant",
           "the step after it stores its reply — got " + Roles(f.LiveSession(agent.id)));
}

// ---------------------------------------------------------------------------
// 20. A thinking-only reply is a charged step, and takes the backoff
// ---------------------------------------------------------------------------

void TestAThinkingOnlyReplyIsAChargedStepWithBackoff() {
    Fixture f;
    f.script->replies = {ThinkingOnly("let me think about that"), Text("note")};
    const Agent agent = f.MakeAgent("thinking-only");
    f.Tick();

    Assert(f.runtime->Pump(agent.id), "the step ran");
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant",
           "the thinking is stored, to display — got " + Roles(f.LiveSession(agent.id)));
    AssertTookTheBackoff(f, agent.id, 1);
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant,assistant",
           "the step after it stores a reply that can be carried — got " +
               Roles(f.LiveSession(agent.id)));
}

// ---------------------------------------------------------------------------
// 21. A compaction folds the mission away; the runtime stores no second one
// ---------------------------------------------------------------------------

// What one request costs, by the chain's own estimate, read off its wire.
std::size_t CostOf(const Wire& wire) {
    std::size_t total = 0;
    for (const auto& content : wire.contents) {
        total += CompactionService::EstimateTokens(content) + 4;
    }
    return total;
}

void TestACompactionFoldsTheMissionAwayAndTheRuntimeStoresNoSecondOne() {
    FixtureOptions options;
    options.compaction = true;  // a real CompactionService, as the kernel wires one
    Fixture f(options);
    f.script->replies = {Text("note")};
    f.script->repeatLast = true;
    const Agent agent = f.MakeAgent("compaction");
    f.Tick();

    Assert(f.runtime->Pump(agent.id) && f.Calls() == 1, "the first step ran");
    std::size_t window = 0;
    if (f.Calls() == 1) {
        // A window that holds ten short steps, and not much more, so that
        // the history crosses the compaction threshold on the way. Sized
        // from what the first request really cost.
        const std::size_t perReply = CompactionService::EstimateTokens("note") + 4;
        window = CostOf(f.Wires()[0]) + 9 * perReply + 8;
    }
    if (window > 0) f.source->window = window;
    f.Tick();
    Assert(window > 0 && f.Workers().size() == 1 &&
               f.Workers()[0].contextWindow == window,
           "the next tick carries the window to the worker");

    // Run on until a compaction has run. The chain asks for one once the
    // history is past its threshold; by ten steps it must be.
    int foldedAt = 0;
    for (int step = 2; step <= 10 && foldedAt == 0; ++step) {
        f.runtime->Pump(agent.id);
        const auto session = f.LiveSession(agent.id);
        if (session && session->GetCompactionSummary() != nullptr) foldedAt = step;
    }
    Assert(foldedAt > 0, "a compaction ran on the Active session within ten steps");
    Assert(f.Calls() == static_cast<std::size_t>(foldedAt > 0 ? foldedAt : 10),
           "every step ran its chain: none was refused for want of room");

    const auto session = f.LiveSession(agent.id);
    Assert(session != nullptr, "the session is live");
    if (!session) return;
    Assert(session->Turns().size() == static_cast<std::size_t>(foldedAt) + 1,
           "the mission and one reply per step, and nothing else — got " +
               Num(session->Turns().size()));
    Assert(CountRole(RoleList(*session), "user") == 1,
           "one user turn still: the runtime stored no second mission, before "
           "the fold or after — got " + Roles(*session));
    const SessionTurn& mission = session->Turns()[0];
    Assert(mission.content == kDefaultActiveMission,
           "and the mission is as it was stored, byte for byte: folded is not rewritten");
    Assert(mission.is_compacted,
           "and folded into the summary: the prompt skips it, the store keeps it");

    const std::size_t calls = f.Calls();
    Assert(f.runtime->Pump(agent.id) && f.Calls() == calls + 1,
           "the step after the compaction runs");
    if (f.Calls() == calls + 1) {
        const Wire next = f.Wires().back();
        Assert(CountRole(next.roles, "user") == 0,
               "on the history as it stands: no user message, so no mission sent "
               "twice and no nudge made up — got " + Shape(next));
        Assert(next.contents.size() >= 2 &&
                   next.contents[1].rfind("[Previous conversation summary]", 0) == 0,
               "the summary stands where the mission was — got " + Shape(next));
    }
    Assert(f.Loop(agent.id).consecutiveFailures == 0,
           "and the loop took it all as progress");
}

// ---------------------------------------------------------------------------
// 22. One writer: a Replace-mode import refuses while an Active session is
//     live; and no import switches a loop on
// ---------------------------------------------------------------------------

// A file that goes away with the test, as the fixture's database does.
struct TempFile {
    std::filesystem::path path;
    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

void TestArchiveImportNeitherTouchesALiveSessionNorSwitchesALoopOn() {
    Fixture f;
    EnsureInstanceSchema(f.dataStore.get());
    TempFile archive{std::filesystem::path(f.dbPath).replace_extension(".tar.gz")};
    AgentArchiveComponentFlags noSessions;  // the record and its memory: no session travels
    AgentArchiveWriter writer(f.dataStore.get());
    AgentArchiveReader reader(f.dataStore.get());

    // Exported switched ON, with every active field set.
    Agent exported = f.MakeAgent("exported");
    exported.active.cooldownMs = 45000;
    exported.active.model = "prov/source-model";
    exported.active.missionText = "Keep the archive tidy.";
    exported.active.maxSteps = 7;
    exported.active.dailyStepBudget = 30;
    exported.active.maxCompletionTokens = 500;
    f.Update(exported);
    Assert(f.Count("SELECT active_enabled FROM agents WHERE agent_id='" + exported.id + "'") == 1,
           "the archive will say the switch is on");
    const std::string written = writer.Write(exported.id, noSessions, archive.path.string());
    Assert(written.empty(), "the archive was written: " + written);

    // Imported as a new record: the switch is off, as if nothing had been
    // said; the other six fields came across.
    const std::string imported =
        reader.Read(archive.path.string(), ImportMode::New, "imported");
    Assert(imported.empty(), "imported: " + imported);
    const auto landed = f.agents->GetById("imported");
    Assert(landed.has_value(), "the record landed");
    if (landed) {
        Assert(!landed->active.enabled,
               "with its switch off, though the archive says on");
        Assert(landed->active.cooldownMs == 45000 &&
                   landed->active.model == "prov/source-model" &&
                   landed->active.missionText == "Keep the archive tidy." &&
                   landed->active.maxSteps == 7 &&
                   landed->active.dailyStepBudget == 30 &&
                   landed->active.maxCompletionTokens == 500,
               "and the other six active fields travelled with it");
    }

    // Merged into a record that exists: the record's own switch stands.
    const Agent keeper = f.MakeAgent("keeper", false);
    const std::string merged = reader.Read(archive.path.string(), ImportMode::Merge, keeper.id);
    Assert(merged.empty(), "merged: " + merged);
    const auto kept = f.agents->GetById(keeper.id);
    Assert(kept && !kept->active.enabled,
           "a merge leaves the record's switch as it is");
    Assert(kept && kept->active.maxSteps == 7 &&
                   kept->active.missionText == "Keep the archive tidy.",
           "and lays the other fields over it");

    // Neither starts anything. (The exported agent is switched off first:
    // it was only ever a source.)
    exported.active.enabled = false;
    f.Update(exported);
    f.Tick();
    Assert(f.Workers().empty() && f.Count("SELECT COUNT(*) FROM sessions") == 0,
           "reconciled: no worker and no Active session for an imported record");

    // Replace wipes an agent's sessions by SQL. With an Active session live
    // that is refused, before anything is wiped.
    f.script->replies = {Text("note"), Text("note"), Text("note")};
    const Agent live = f.MakeAgent("live");
    f.Tick();
    f.runtime->Pump(live.id);
    const SessionId id = f.SessionOf(live.id);
    Assert(f.Calls() == 1 && id != 0, "an Active session with a step behind it");
    const std::string own = writer.Write(live.id, noSessions, archive.path.string());
    Assert(own.empty(), "an archive of that agent: " + own);
    const std::string refused =
        reader.Read(archive.path.string(), ImportMode::Replace, live.id);
    Assert(refused.find("has a live Active session") != std::string::npos,
           "refused, and says why: " + refused);
    Assert(refused.find("switch active.enabled off") != std::string::npos,
           "and how to clear it");
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(id)) == 1 &&
               f.HasWorker(live.id),
           "nothing was wiped: the row and its worker are as they were");
    Assert(f.runtime->Pump(live.id) && f.Calls() == 2 &&
               Roles(f.LiveSession(live.id)) == "user,assistant,assistant",
           "and the loop never noticed: the next step runs on the same session");

    // The remedy it names holds: switched off, the session archives, and the
    // import goes through.
    Agent off = live;
    off.active.enabled = false;
    f.Update(off);
    f.Tick();
    Assert(!f.runtime->Pump(live.id) && f.LiveSession(live.id) == nullptr,
           "switched off: archived at the worker's next decision");
    const std::string accepted =
        reader.Read(archive.path.string(), ImportMode::Replace, live.id);
    Assert(accepted.empty(), "imported: " + accepted);
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE agent_id='" + live.id + "'") == 0,
           "the wipe ran this time");
    f.Tick();
    Assert(f.Workers().empty() && f.LiveActiveRows() == 0,
           "and it left no loop to resume: the record's switch is still off");
}

// ---------------------------------------------------------------------------
// 23. A row removed behind the store's back is written to no more
// ---------------------------------------------------------------------------

// How many objects the store still holds for an id.
std::size_t CachedCount(Fixture& f, SessionId id) {
    std::size_t count = 0;
    for (const auto& session : f.manager->GetStore().List()) {
        if (session->Id() == id) ++count;
    }
    return count;
}

void TestARowRemovedBehindTheStoresBackIsWrittenToNoMore() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note")};
    const Agent agent = f.MakeAgent("row-gone");
    f.Tick();
    f.runtime->Pump(agent.id);
    const SessionId id = f.SessionOf(agent.id);
    Assert(f.Calls() == 1 &&
               f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(id)) == 1,
           "a step ran, and was flushed");

    // Removed by SQL, as a Replace-mode import removes an agent's sessions:
    // the store is not told, and still holds the object.
    f.Exec("DELETE FROM sessions WHERE id=" + ById(id));
    Assert(CachedCount(f, id) == 1, "the store still holds the object");

    Assert(!f.runtime->Pump(agent.id),
           "the next step looks for its row first, finds it gone, and ends the worker");
    Assert(f.Calls() == 1, "no chain ran");
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(id)) == 0,
           "and nothing wrote the row back");
    Assert(f.Workers().empty() && CachedCount(f, id) == 0,
           "the worker is gone, and the store forgot the object");
    f.FlushEverythingCached();
    Assert(f.Count("SELECT COUNT(*) FROM sessions") == 0,
           "so a later flush — the kernel's shutdown flush included — has "
           "nothing of it to write");

    // Still switched on: the next tick starts over on a new session.
    f.Tick();
    Assert(f.Workers().size() == 1 && !f.Workers()[0].resumed &&
               f.Workers()[0].sessionId != id,
           "a worker on a session that starts fresh");
    Assert(f.runtime->Pump(agent.id) && f.Calls() == 2, "which runs");
    if (f.Calls() == 2) {
        Assert(Shape(f.Wires()[1]) == "system,user,system",
               "from the beginning, the mission stored once on a session that "
               "has never carried a chain — got " + Shape(f.Wires()[1]));
    }
    Assert(f.Count("SELECT COUNT(*) FROM sessions") == 1, "one row: the new session's");

    // The same at the end of a worker: switched off with its row gone.
    Agent other = f.MakeAgent("row-gone-at-end");
    f.Tick();
    const SessionId otherId = f.SessionOf(other.id);
    Assert(otherId != 0 && CachedCount(f, otherId) == 1,
           "a second worker, holding its session");
    f.Exec("DELETE FROM sessions WHERE id=" + ById(otherId));
    other.active.enabled = false;
    f.Update(other);
    f.Tick();
    Assert(!f.runtime->Pump(other.id), "the decision ends the worker");
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(otherId)) == 0 &&
               CachedCount(f, otherId) == 0,
           "archiving a session whose row is gone writes no row, and forgets the object");
    f.FlushEverythingCached();
    Assert(f.Count("SELECT COUNT(*) FROM sessions") == 1,
           "nor does a later flush: the one row is the first agent's new session");
}

// ---------------------------------------------------------------------------
// 24. A row replaced behind the store's back is written to no more
// ---------------------------------------------------------------------------

// Another session's row under `id`, put there by SQL: what a Replace-mode
// import can leave, since SQLite hands a freed integer key out again.
void PutAnotherRowUnder(Fixture& f, SessionId id) {
    f.Exec("DELETE FROM sessions WHERE id=" + ById(id));
    f.Exec("INSERT INTO sessions (id, connector, conversation_id, thread_id, "
           "created_at_unix_ms, last_active_unix_ms) VALUES (" + ById(id) +
           ", 'test', 'someone-elses', '', 1, 1)");
}

// What the store's row for `id` says, as one string to compare.
std::string RowOf(Fixture& f, SessionId id) {
    return f.Scalar("SELECT connector || '|' || conversation_id || '|' || thread_id || "
                    "'|' || terminated || '|' || session_type FROM sessions WHERE id=" +
                    ById(id));
}

void TestARowReplacedBehindTheStoresBackIsWrittenToNoMore() {
    Fixture f;
    f.script->replies = {Text("note"), Text("note")};
    const Agent agent = f.MakeAgent("row-replaced");
    f.Tick();
    f.runtime->Pump(agent.id);
    const SessionId id = f.SessionOf(agent.id);
    Assert(f.Calls() == 1 &&
               f.Count("SELECT COUNT(*) FROM session_turns WHERE session_id=" + ById(id)) == 2,
           "a step ran: the mission and a reply are under the id");

    PutAnotherRowUnder(f, id);
    Assert(f.Count("SELECT COUNT(*) FROM session_turns WHERE session_id=" + ById(id)) == 0,
           "the replacement starts empty: the old turns went with the old row");
    const std::string row = RowOf(f, id);
    Assert(CachedCount(f, id) == 1, "and the store still holds the old object under the id");

    // The worker ends — switched off — and would archive: a write.
    Agent off = agent;
    off.active.enabled = false;
    f.Update(off);
    f.Tick();
    Assert(!f.runtime->Pump(agent.id), "the decision ends the worker");
    Assert(RowOf(f, id) == row,
           "without writing onto the row that is there now: " + RowOf(f, id));
    Assert(f.Count("SELECT COUNT(*) FROM session_turns WHERE session_id=" + ById(id)) == 0,
           "nor a turn under the id");
    Assert(CachedCount(f, id) == 0, "and the store forgot the old object");
    f.FlushEverythingCached();
    Assert(RowOf(f, id) == row &&
               f.Count("SELECT COUNT(*) FROM session_turns WHERE session_id=" + ById(id)) == 0,
           "so the kernel's shutdown flush cannot write it over the row, either");
    {
        const auto now = f.SessionById(id);
        Assert(now && now->Key().conversation_id == "someone-elses" && now->Turns().empty(),
               "the id now reads as the other session, and nothing else");
    }

    // Found at a step boundary, the agent still switched on: the same.
    Agent other = f.MakeAgent("row-replaced-at-boundary");
    f.Tick();
    const SessionId otherId = f.SessionOf(other.id);
    Assert(otherId != 0, "a second worker");
    PutAnotherRowUnder(f, otherId);
    const std::string otherRow = RowOf(f, otherId);
    const std::size_t calls = f.Calls();
    Assert(!f.runtime->Pump(other.id) && f.Calls() == calls,
           "the step about to run does not: no chain");
    Assert(RowOf(f, otherId) == otherRow && CachedCount(f, otherId) == 0,
           "nothing written, the object forgotten");
    f.Tick();
    Assert(f.Workers().size() == 1 && f.Workers()[0].sessionId != otherId &&
               !f.Workers()[0].resumed,
           "and the next tick starts the loop over on a new session");
    Assert(RowOf(f, otherId) == otherRow,
           "which leaves the row that is not its own alone");
}

// ---------------------------------------------------------------------------
// 25. Threads: Start() runs workers
// ---------------------------------------------------------------------------

void TestStartRunsWorkers() {
    FixtureOptions options;
    options.realClock = true;  // the threads wait in real time
    Fixture f(options);
    f.script->replies = {Text("note")};
    f.script->repeatLast = true;
    // An hour between steps: each worker runs once, and then waits in a way
    // no test has to outlive.
    Agent agent = f.MakeAgent("threaded");
    agent.active.cooldownMs = 3600000;
    f.Update(agent);

    f.runtime->Start();
    f.runtime->Start();
    Assert(f.script->WaitUntilEntered(1),
           "Start() starts the housekeeping thread, which starts a worker, "
           "which runs a step");

    // An agent switched on after Start(): nothing tells the runtime, so this
    // is the tick's doing — the path that covers the admin API, an archive
    // import and the agent's own self-edit tool.
    Agent late = f.MakeAgent("late");
    late.active.cooldownMs = 3600000;
    f.Update(late);
    Assert(f.script->WaitUntilEntered(2),
           "an agent switched on after Start() gets a worker at the next tick");

    f.runtime->Stop();
    Assert(f.Workers().empty(), "Stop() ends both");
    Assert(f.Calls() == 2, "one step each, and then the cooldown: nothing spun");
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant" &&
               Roles(f.LiveSession(late.id)) == "user,assistant",
           "each step stored its reply — got " + Roles(f.LiveSession(agent.id)) +
               " and " + Roles(f.LiveSession(late.id)));
    Assert(f.LiveActiveRows() == 2, "and a stop is not a disable: both sessions stay live");
}

// ---------------------------------------------------------------------------
// 26. Threads: Stop() joins a worker whose chain is running
// ---------------------------------------------------------------------------

void TestStopJoinsAWorkerWhoseChainIsRunning() {
    FixtureOptions options;
    options.realClock = true;
    Fixture f(options);
    f.script->gated = true;  // the model call waits for Release()
    f.script->replies = {Text("note")};
    f.script->repeatLast = true;
    const Agent agent = f.MakeAgent("joined");
    f.runtime->Start();
    Assert(f.script->WaitUntilEntered(1), "the worker is inside its first model call");
    const SessionId id = f.SessionOf(agent.id);

    std::atomic<bool> returned{false};
    std::thread stopper([&] {
        f.runtime->Stop();
        returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Assert(!returned.load(), "Stop() has not returned: it waits for the chain");

    f.script->Release();
    const bool joined = WaitUntilFlag(returned);
    stopper.join();
    Assert(joined, "and returns once the chain has run to the end of its step");
    Assert(f.Calls() == 1, "the call in flight was answered, not cut off");
    Assert(f.Workers().empty(), "and the worker is gone");
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant",
           "with what the chain stored — got " + Roles(f.LiveSession(agent.id)));
    Assert(f.Count("SELECT COUNT(*) FROM sessions WHERE id=" + ById(id) +
                   " AND terminated=0") == 1,
           "the session stays live: a stop is not a disable");
}

// ---------------------------------------------------------------------------
// 27. Threads: a Stop() asked for from inside a chain does not join its own
//     thread
// ---------------------------------------------------------------------------

void TestAStopAskedForFromInsideAChainDoesNotJoinItsOwnThread() {
    FixtureOptions options;
    options.realClock = true;
    Fixture f(options);
    // The first model call asks the runtime to stop — as a tool the Active
    // session called might — and then keeps the chain open.
    std::atomic<bool> asked{false};
    f.script->holdAfterHook = true;
    f.script->onCall = [&] {
        f.runtime->Stop();
        asked.store(true);
    };
    f.script->replies = {Text("note")};
    f.script->repeatLast = true;
    const Agent agent = f.MakeAgent("self-stop");
    f.runtime->Start();
    Assert(f.script->WaitUntilEntered(1) && WaitUntilFlag(asked),
           "a Stop() from inside the chain returns, though the chain is still "
           "running: a thread cannot wait for itself");
    Assert(f.Workers().empty() && f.Calls() == 0,
           "the worker is off the books, and its chain has not finished");

    // Its thread is kept, not detached: the next Stop() waits for it.
    std::atomic<bool> returned{false};
    std::thread stopper([&] {
        f.runtime->Stop();
        returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Assert(!returned.load(), "the next Stop() waits while the chain runs on");

    f.script->Release();
    const bool joined = WaitUntilFlag(returned);
    stopper.join();
    Assert(joined, "and returns once the chain has finished");
    Assert(f.Calls() == 1, "the chain ran to its end: one model call");
    Assert(Roles(f.LiveSession(agent.id)) == "user,assistant",
           "and stored its reply — got " + Roles(f.LiveSession(agent.id)));
    Assert(f.LiveActiveRows() == 1, "the session stays live for the next start");
}

}  // namespace

int main() {
    std::cout << "[ActiveRuntimeTests] the loop's runtime half\n";
    TestDefaultBoundsAreThePilotBounds();
    TestMissionLiteralMatchesTheDesignDoc();
    TestFirstStepStoresTheMissionOnce();
    TestCustomMissionTextReplacesTheDefault();
    TestCompletionCapGoesOnTheWire();
    TestTargetComesFromTheAgentThenTheInstance();
    TestActiveModelOverride();
    TestContextWindowFallsBackAndRetargets();
    TestChainRefusesAUserMessageOnAnActiveSession();
    TestReconcileStartsAWorkerPerEnabledAgent();
    TestReconcileRefusesUntilATargetResolves();
    TestReconcileKeepsTheLastTargetWhenTheNewOneDoesNotResolve();
    TestSwitchOffArchivesAndSwitchOnStartsANewSession();
    TestStopLeavesTheSessionLiveAndTheNextStartResumesIt();
    TestStepCapArchivesAndHoldsTheAgentUntilItsSwitchIsSeenOff();
    TestDailyBudgetWaitsForTheNextUtcDay();
    TestReconcileRewritesAWaitingWorkersGovernorFields();
    TestAModelErrorIsAChargedStepWithBackoff();
    TestAnEmptyReplyIsAChargedStepWithBackoff();
    TestAThinkingOnlyReplyIsAChargedStepWithBackoff();
    TestACompactionFoldsTheMissionAwayAndTheRuntimeStoresNoSecondOne();
    TestArchiveImportNeitherTouchesALiveSessionNorSwitchesALoopOn();
    TestARowRemovedBehindTheStoresBackIsWrittenToNoMore();
    TestARowReplacedBehindTheStoresBackIsWrittenToNoMore();
    TestStartRunsWorkers();
    TestStopJoinsAWorkerWhoseChainIsRunning();
    TestAStopAskedForFromInsideAChainDoesNotJoinItsOwnThread();

    if (g_failures == 0) {
        std::cout << "[ActiveRuntimeTests] ALL PASS\n";
    } else {
        std::cout << "[ActiveRuntimeTests] " << g_failures << " FAILURE(S)\n";
    }
    return g_failures == 0 ? 0 : 1;
}
