#pragma once

// #295 active mode, increment 1 — the loop's runtime half.
//
// ActiveLoop decides when a step runs; ActiveRuntime performs it. It keeps
// one worker per agent whose active switch is on, and each worker owns that
// agent's Active session (docs/design/active-mode.md :58-70, :107-111):
//
//   * Enabling creates a dedicated session whose only user message is the
//     mission text. The runtime stores that turn itself, on a session that
//     has never carried a chain.
//   * Every step resubmits the stored history as is, then compacts as on
//     any session.
//   * Disabling archives the session once the chain running has finished:
//     terminated and flushed, never deleted. The step cap ends it the same
//     way, and the agent then stays stopped until its switch has been seen
//     off. A kernel shutdown leaves the session live, and the next start
//     resumes it.
//
// One writer. Nothing else writes an Active session. A chain asked to store
// a user message on one refuses (ChainRunner), and nothing prunes it. A row
// can still be removed or replaced behind the store's back — by SQL, as a
// Replace-mode archive import does (that one refuses while a live Active
// session exists) — so nothing is written onto an Active session without
// first checking that its row is still its own. When it is not, nothing is
// written and the store forgets the object: a flush is an upsert of the
// first object cached for an id, which would bring a removed row back, or
// write over the one there now.
//
// The runtime is told nothing by the code that edits agents. Its
// housekeeping tick reads the agent store and reconciles: every enabled
// agent gets a worker, every worker whose agent is switched off or gone
// stops and archives. That covers every path that writes an agent — the
// admin API, archive import, the agent's own self-edit tool — by
// construction, at the cost of up to one tick of latency. The other side of
// polling: a switch turned off and on again between two ticks is never seen
// off, and the session keeps running. The tick and the watchdog share one
// thread, so a store call that blocks holds the watchdog with it.
//
// A live Active session whose agent is switched off is archived, as the
// design says: by the worker that holds it, once the chain running has
// finished, and by the next tick when no worker holds it — with no worker
// there is no chain to wait for. That is what brings down a session left
// live with its agent switched off (a start whose worker was then refused;
// an archive import), and it is what makes the Replace import's remedy —
// switch off, then import again — true for an agent that has no worker. A
// session whose agent is gone altogether is not looked for: the pass walks
// the agent list.
//
// Threads start only in Start(). Until then Reconcile() and Pump() are plain
// calls, which is how the tests drive a whole session on a virtual clock.
// Stop() ends every worker; the runtime does not reconcile again after it.
// A restart builds a new one.
//
// Stop() may be asked for from inside a worker's own chain — by a tool the
// Active session called. A thread cannot wait for itself, so that Stop()
// returns while the chain finishes; its thread is kept, never detached, and
// the next Stop() waits for it, as the destructor does. Which is why the
// runtime must not be destroyed from inside a chain.

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "animus_kernel/ActiveLoop.h"
#include "animus_kernel/Session.h"

namespace animus::kernel {

class ActiveClock;
struct Agent;
class AgentStore;
class ChainRunner;
class CompactionService;
class ProviderThrottle;
class SessionManager;

// The kernel's default mission text: docs/design/active-mode.md :41-54,
// "Mission text — kernel default", carried byte for byte
// (ActiveRuntimeTests compares the two).
extern const char* const kDefaultActiveMission;

// What a chain needs to know about a provider instance.
struct ActiveProviderInfo {
    // The id ChainRunner's provider registry knows: the provider type when
    // the instance has state, otherwise the id itself.
    std::string registryKey;
    std::string defaultModel;  // empty when the provider names none
};

// Where the runtime reads provider facts. One implementation lives in
// AgentKernel, over the admin server's provider state; tests supply their own.
class ActiveProviderSource {
public:
    virtual ~ActiveProviderSource() = default;

    // The instance's default provider id; empty when it has none.
    virtual std::string DefaultProviderId() const = 0;

    // Never fails: an id with no state on this instance resolves to itself,
    // as a channel dispatch's does.
    virtual ActiveProviderInfo Provider(const std::string& providerId) const = 0;

    // The context window for a model on a provider, for this agent: the
    // provider's window clamped to the agent's own cap. Never 0.
    virtual std::uint32_t ContextWindow(const std::string& agentId,
                                        const std::string& providerId,
                                        const std::string& model) const = 0;
};

class ActiveRuntime {
public:
    // What the tests and diagnostics read.
    struct WorkerStatus {
        std::string agentId;
        SessionId sessionId{0};
        bool resumed{false};  // bound to a session an earlier start left live
        // What the next chain runs on, as last resolved.
        std::string providerId;
        std::string model;
        std::size_t contextWindow{0};
        ActiveLoop::Snapshot loop;
    };

    // Why an enabled agent has no worker, or why a running one keeps the
    // target it had. Logged once per cause.
    struct Refusal {
        std::string agentId;
        std::string reason;
    };

    // `agents`, `throttle` and `compaction` may be null. `clock` is borrowed
    // when given; otherwise the runtime reads the system clocks.
    ActiveRuntime(ChainRunner& chains, SessionManager& sessions, AgentStore* agents,
                  ProviderThrottle* throttle, CompactionService* compaction,
                  ActiveClock* clock = nullptr);
    ~ActiveRuntime();

    ActiveRuntime(const ActiveRuntime&) = delete;
    ActiveRuntime& operator=(const ActiveRuntime&) = delete;

    // Not owned; must outlive the runtime.
    void SetProviderSource(const ActiveProviderSource* source);

    // The system prompt every chain carries: the instance identity, as a
    // channel dispatch passes it.
    void SetIdentity(const std::string& identity);

    // Start the housekeeping thread, which starts a worker per enabled agent.
    void Start();

    // Stop every worker. A chain that is running ends at its next step
    // boundary; every Active session is flushed and stays live. Returns
    // before its own chain does when called from inside one: the top of
    // this file says what becomes of that thread.
    void Stop();

    // Match workers to the agent store: start, reconfigure, stop, reap.
    // Call it from any thread. The housekeeping thread calls it once a tick.
    void Reconcile();

    // design :111 — warn, once per episode, for each worker that is overdue:
    // no chain has started in about twice the natural period, while the loop
    // is neither running a chain nor waiting for a reason it chose.
    void CheckWatchdog();

    // One iteration of an agent's worker: a decision, at most one chain with
    // its compaction, and the report. Returns false once the worker has
    // ended. With threads off this is how a test drives a loop.
    bool Pump(const std::string& agentId);

    // Workers that have not ended, by agent id.
    std::vector<WorkerStatus> Workers() const;

    // Agents whose Active session ran to its step cap. They stay stopped
    // until their switch has been seen off; the list lives in memory, so a
    // kernel restart starts a new session for them.
    std::vector<std::string> CappedAgents() const;

    std::vector<Refusal> Refusals() const;

private:
    struct Worker;

    // What a step boundary found when it looked for its session's row.
    enum class Standing {
        kMine,      // the row is there and is this session's
        kGone,      // no row has the id
        kReplaced,  // a row has the id but is another session's
    };

    void HousekeepingLoop();
    void WorkerLoop(const std::shared_ptr<Worker>& worker);

    // Everything below called with m_mutex held.
    std::shared_ptr<Worker> CreateWorkerLocked(const Agent& agent,
                                               const ActiveProviderSource& source,
                                               std::string* reason);
    void ReconfigureLocked(Worker& worker, const Agent& agent,
                           const ActiveProviderSource& source);
    void RefuseLocked(const std::string& agentId, const std::string& reason,
                      bool running);
    const ActiveProviderSource& ProviderSourceLocked() const;

    // One row lookup: is the session still in the store, and still the one
    // at its id. It reads the store, not the object. Not under m_mutex.
    Standing InspectRow(const Session& session) const;

    // A write was about to land on a session whose row is gone, or is
    // another session's. Nothing is written: the store forgets the object,
    // so that no later flush of the id — the kernel's shutdown flush
    // included — writes it over what is at the id now. Not under m_mutex.
    void Abandon(const Session& session, Standing standing, const std::string& why);

    void RunStep(Worker& worker, ActiveLoop::Outcome* outcome);
    // End a worker at a decision that stopped its loop: archive the session
    // or leave it live.
    void Finalize(Worker& worker, ActiveLoop::StopReason reason);
    // Archive (terminated, flushed) or leave live; log it; flag the worker
    // done. Not under m_mutex.
    void End(Worker& worker, bool archive, const std::string& why);

    ChainRunner& m_chains;
    SessionManager& m_sessions;
    AgentStore* m_agents;
    ProviderThrottle* m_throttle;
    CompactionService* m_compaction;

    std::unique_ptr<ActiveClock> m_ownedClock;
    ActiveClock& m_clock;
    ActiveDailyLedger m_ledger;

    // Everything after this line is guarded by m_mutex. Lock order is this
    // mutex, then a worker's ActiveLoop mutex; never the other way round.
    mutable std::mutex m_mutex;
    const ActiveProviderSource* m_providerSource{nullptr};
    std::string m_identity;
    std::map<std::string, std::shared_ptr<Worker>> m_workers;
    std::set<std::string> m_capped;
    std::map<std::string, std::string> m_refusals;
    bool m_stopping{false};

    // Wakes idle workers and the housekeeping thread.
    std::condition_variable m_wake;
    std::thread m_housekeeping;

    // The threads Stop() was called from: each is still finishing the chain
    // it was running, and the next Stop() joins it. Guarded by m_mutex.
    // Never detached — detached, it would outlive the call and run on a
    // runtime that may by then be destroyed.
    std::vector<std::thread> m_finishing;
};

}  // namespace animus::kernel
