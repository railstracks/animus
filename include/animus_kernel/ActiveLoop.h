#pragma once

// #295 active mode, increment 1 — the loop's decisions, and nothing else.
//
// docs/design/active-mode.md :62-64: when the agent's prompt chain ends,
// wait cooldown_ms, then resubmit the prompt chain as is. :110: after a
// crash or model error, restart with backoff. :111: alert when no chain has
// run in ~2x the natural period. The pilot plan (devex-pilot-plan.md) adds
// the hard bounds, a per-session step cap and a per-day step budget, so a
// session switched on with nothing else changed still runs bounded.
//
// ActiveLoop makes those decisions and performs none of them. It owns no
// thread, never sleeps, logs nothing and touches no session: it reads time
// only through an injected ActiveClock and spends budget only through an
// ActiveStepBudget, so a test drives a whole session on a virtual clock.
// The worker in AgentKernel (the runtime half) asks it what to do next and
// reports how the chain went.
//
// One ActiveLoop belongs to one worker thread. Every method takes the
// loop's mutex, so the watchdog thread can read a snapshot while a chain
// runs.

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

namespace animus::kernel {

// The loop's time source. Every duration (cooldown, backoff, chain time) is
// measured on the steady clock; the wall clock only names the UTC day the
// budget is counted against.
class ActiveClock {
public:
    virtual ~ActiveClock() = default;
    virtual std::chrono::steady_clock::time_point SteadyNow() const = 0;
    virtual std::chrono::system_clock::time_point WallNow() const = 0;
};

class SystemActiveClock final : public ActiveClock {
public:
    std::chrono::steady_clock::time_point SteadyNow() const override;
    std::chrono::system_clock::time_point WallNow() const override;
};

// The UTC calendar day `wall` falls in, counted from the epoch. Rounds
// down, so an instant before the epoch lands on a negative day.
std::int64_t UtcDayOf(std::chrono::system_clock::time_point wall) noexcept;

// The first instant of the UTC day after the one `wall` falls in — also
// when `wall` is itself exactly on midnight.
std::chrono::system_clock::time_point NextUtcMidnight(
    std::chrono::system_clock::time_point wall) noexcept;

// The loop's spending side of the daily budget.
class ActiveStepBudget {
public:
    virtual ~ActiveStepBudget() = default;
    // Reserve one chain run for `agentId` on UTC day `utcDay`. A budget of 0
    // is unlimited. False when that day's budget is already spent.
    virtual bool TryConsume(const std::string& agentId, std::int64_t utcDay,
                            std::uint32_t budget) = 0;
};

// The instance's count of chain runs, per agent per UTC day. One object
// serves every Active loop on the instance. It lives in memory: a restart
// starts every agent's day at zero.
class ActiveDailyLedger final : public ActiveStepBudget {
public:
    bool TryConsume(const std::string& agentId, std::int64_t utcDay,
                    std::uint32_t budget) override;

    // Chain runs charged to `agentId` on `utcDay`; 0 when none.
    std::uint32_t Used(const std::string& agentId, std::int64_t utcDay) const;

    // Forget every count.
    void Reset();

private:
    struct Entry {
        std::int64_t utcDay{0};
        std::uint32_t used{0};
    };

    mutable std::mutex m_mutex;
    std::map<std::string, Entry> m_entries;  // guarded by m_mutex
};

class ActiveLoop {
public:
    using SteadyDuration = std::chrono::steady_clock::duration;

    // After a failed or empty run, the next one waits for the backoff when
    // that is longer than the cooldown: it doubles per consecutive failure
    // from one second, up to five minutes.
    static constexpr std::chrono::seconds kBackoffBase{1};
    static constexpr std::chrono::seconds kBackoffCap{300};

    // "Typical chain time" until the first chain has run (design :111).
    static constexpr std::chrono::seconds kTypicalChainDefault{30};

    // The shortest idle the watchdog reports as overdue, so a continuous
    // loop with sub-second chains is not called stalled on scheduling
    // jitter.
    static constexpr std::chrono::seconds kMinOverdueIdle{30};

    // How long past UTC midnight the loop waits before it asks for the new
    // day's budget, so a boundary read cannot come back with the old day.
    static constexpr std::chrono::milliseconds kDayRolloverSlack{2000};

    // The agent's active governor fields, as stored: cooldown_ms,
    // max_steps, daily_step_budget. Zero means continuous on the cooldown
    // and unlimited on the two bounds.
    struct Config {
        std::uint32_t cooldownMs{0};
        std::uint32_t maxSteps{0};
        std::uint32_t dailyStepBudget{0};
    };

    // How the chain run the worker just finished went.
    enum class Outcome {
        kProgress,    // the history the next request replays grew
        kNoProgress,  // succeeded, but stored nothing replayable (empty or thinking-only reply)
        kError,       // the chain failed (model or tool error)
    };

    enum class StopReason {
        kNone,
        kStopRequested,  // disabled or shut down: the loop stops once no chain is running
        kStepCap,        // the session's step cap is reached
    };

    enum class WaitReason {
        kNone,
        kCooldown,
        kBackoff,
        kDailyBudget,  // today's budget is spent: wait for the next UTC day
    };

    struct Decision {
        // true: a step is open. Run the chain, then call RecordRun.
        bool run{false};
        StopReason stop{StopReason::kNone};  // terminal once set
        WaitReason wait{WaitReason::kNone};  // why no run, when run is false
        std::chrono::steady_clock::time_point notBefore{};  // earliest start of a run
        std::uint32_t consecutiveFailures{0};
    };

    // What the watchdog and the admin API read.
    struct Snapshot {
        std::uint32_t stepsTaken{0};
        std::uint32_t consecutiveFailures{0};
        bool chainRunning{false};
        bool stopRequested{false};
        StopReason stop{StopReason::kNone};
        WaitReason wait{WaitReason::kNone};
        std::chrono::steady_clock::time_point notBefore{};
        // The last chain's start: the worker's start until the first chain
        // begins.
        std::chrono::steady_clock::time_point lastChainStart{};
        // The last chain's end: the epoch until the first chain ends.
        std::chrono::steady_clock::time_point lastChainEnd{};
        SteadyDuration typicalChain{};
        SteadyDuration naturalPeriod{};  // cooldown + typical chain time
    };

    ActiveLoop(ActiveClock& clock, ActiveStepBudget& budget,
               const std::string& agentId, const Config& config);

    // Open the next step. This is the only call that counts: when it
    // returns run == true the step is already charged to the session's cap
    // and to the day's budget, and the caller owes it a RecordRun. Every
    // opened run is charged, failed and empty ones included.
    //
    // The cap counts the runs of this loop, which is the worker the kernel
    // starts for one Active session; a restart begins a new count.
    Decision OpenStep();

    // Close the step OpenStep opened, and decide when the next one may
    // start. Returns false when no step was open: that run was never
    // counted, which the caller should log.
    bool RecordRun(Outcome outcome);

    // Stop at the next decision. A chain that is running finishes and
    // still reports; nothing starts after it.
    void RequestStop();

    // Apply the agent's governor fields as they stand now. The bounds apply
    // at the next decision. A wait that was already scheduled was measured
    // with the old cooldown, so a pending cooldown or backoff wait is
    // measured again from the last chain's end; a wait for the next day's
    // budget ends when the budget has changed, and the next decision asks
    // the budget again. A step in flight takes the new fields when it closes.
    void Reconfigure(const Config& config);

    // design :111 — no chain has started in ~2x the natural period, and
    // the loop is neither running a chain nor waiting for a reason it
    // chose (cooldown, backoff, the day's budget). A stopped loop is never
    // overdue: it is reported as stopped.
    bool IsOverdue() const;

    Snapshot Status() const;

private:
    void CloseOpenStepLocked(Outcome outcome);
    SteadyDuration NaturalPeriodLocked() const;
    static SteadyDuration BackoffFor(std::uint32_t consecutiveFailures);

    ActiveClock& m_clock;
    ActiveStepBudget& m_budget;
    const std::string m_agentId;
    Config m_config;  // rewritten by Reconfigure, under m_mutex

    mutable std::mutex m_mutex;
    std::uint32_t m_stepsTaken{0};
    std::uint32_t m_failures{0};
    bool m_running{false};
    bool m_stopRequested{false};
    bool m_typicalChainMeasured{false};
    StopReason m_stopReason{StopReason::kNone};
    WaitReason m_waitReason{WaitReason::kNone};
    std::chrono::steady_clock::time_point m_nextNotBefore{};
    std::chrono::steady_clock::time_point m_stepStart{};
    std::chrono::steady_clock::time_point m_lastChainStart{};
    std::chrono::steady_clock::time_point m_lastChainEnd{};
    SteadyDuration m_typicalChain{};
};

}  // namespace animus::kernel
