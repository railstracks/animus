#include "animus_kernel/ActiveLoop.h"

#include <algorithm>
#include <limits>

namespace animus::kernel {

namespace {

using SteadyDuration = ActiveLoop::SteadyDuration;

std::uint32_t SaturatedIncrement(std::uint32_t value) {
    return value == std::numeric_limits<std::uint32_t>::max() ? value : value + 1;
}

SteadyDuration ToSteady(std::chrono::milliseconds d) {
    return std::chrono::duration_cast<SteadyDuration>(d);
}

}  // namespace

// ---------------------------------------------------------------------------
// Clock and calendar
// ---------------------------------------------------------------------------

std::chrono::steady_clock::time_point SystemActiveClock::SteadyNow() const {
    return std::chrono::steady_clock::now();
}

std::chrono::system_clock::time_point SystemActiveClock::WallNow() const {
    return std::chrono::system_clock::now();
}

std::int64_t UtcDayOf(std::chrono::system_clock::time_point wall) noexcept {
    return std::chrono::floor<std::chrono::days>(wall.time_since_epoch()).count();
}

std::chrono::system_clock::time_point NextUtcMidnight(
    std::chrono::system_clock::time_point wall) noexcept {
    return std::chrono::floor<std::chrono::days>(wall) + std::chrono::days{1};
}

// ---------------------------------------------------------------------------
// ActiveDailyLedger
// ---------------------------------------------------------------------------

bool ActiveDailyLedger::TryConsume(const std::string& agentId, std::int64_t utcDay,
                                   std::uint32_t budget) {
    std::lock_guard<std::mutex> lock(m_mutex);

    // A day that is over is spent. Drop its counts here, where the day is
    // known, so the map stays the size of the agent set.
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        if (it->second.utcDay < utcDay) {
            it = m_entries.erase(it);
        } else {
            ++it;
        }
    }

    Entry& entry = m_entries[agentId];
    if (entry.utcDay != utcDay) {
        entry.utcDay = utcDay;
        entry.used = 0;
    }
    if (budget != 0U && entry.used >= budget) {
        return false;
    }
    entry.used = SaturatedIncrement(entry.used);
    return true;
}

std::uint32_t ActiveDailyLedger::Used(const std::string& agentId,
                                       std::int64_t utcDay) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_entries.find(agentId);
    if (it == m_entries.end() || it->second.utcDay != utcDay) {
        return 0;
    }
    return it->second.used;
}

void ActiveDailyLedger::Reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_entries.clear();
}

// ---------------------------------------------------------------------------
// ActiveLoop
// ---------------------------------------------------------------------------

ActiveLoop::ActiveLoop(ActiveClock& clock, ActiveStepBudget& budget,
                       const std::string& agentId, const Config& config)
    : m_clock(clock),
      m_budget(budget),
      m_agentId(agentId),
      m_config(config),
      m_lastChainStart(clock.SteadyNow()),
      m_typicalChain(std::chrono::duration_cast<SteadyDuration>(kTypicalChainDefault)) {}

ActiveLoop::Decision ActiveLoop::OpenStep() {
    std::lock_guard<std::mutex> lock(m_mutex);

    // A step still open here was never reported. It counts as a failed run
    // rather than vanishing from the cap and the backoff.
    if (m_running) {
        CloseOpenStepLocked(Outcome::kError);
    }

    Decision decision;
    decision.consecutiveFailures = m_failures;
    decision.notBefore = m_nextNotBefore;

    if (m_stopRequested) {
        m_stopReason = StopReason::kStopRequested;
        m_waitReason = WaitReason::kNone;
        decision.stop = m_stopReason;
        return decision;
    }
    if (m_config.maxSteps != 0U && m_stepsTaken >= m_config.maxSteps) {
        m_stopReason = StopReason::kStepCap;
        m_waitReason = WaitReason::kNone;
        decision.stop = m_stopReason;
        return decision;
    }

    const auto now = m_clock.SteadyNow();
    if (now < m_nextNotBefore) {
        decision.wait = m_waitReason;
        return decision;
    }

    const auto wall = m_clock.WallNow();
    if (!m_budget.TryConsume(m_agentId, UtcDayOf(wall), m_config.dailyStepBudget)) {
        const auto toMidnight = NextUtcMidnight(wall) - wall;
        m_nextNotBefore =
            now + std::chrono::duration_cast<SteadyDuration>(toMidnight) + kDayRolloverSlack;
        m_waitReason = WaitReason::kDailyBudget;
        decision.wait = m_waitReason;
        decision.notBefore = m_nextNotBefore;
        return decision;
    }

    ++m_stepsTaken;
    m_running = true;
    m_stepStart = now;
    m_lastChainStart = now;
    m_waitReason = WaitReason::kNone;
    decision.run = true;
    return decision;
}

bool ActiveLoop::RecordRun(Outcome outcome) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_running) {
        return false;
    }
    CloseOpenStepLocked(outcome);
    return true;
}

void ActiveLoop::RequestStop() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stopRequested = true;
}

void ActiveLoop::Reconfigure(const Config& config) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const Config previous = m_config;
    m_config = config;
    // A step in flight takes the new fields when it closes.
    if (m_running) return;

    if (m_waitReason == WaitReason::kDailyBudget) {
        // A raised budget may admit a step now; a lowered one is refused
        // again. Either way the next decision asks the budget again.
        if (config.dailyStepBudget != previous.dailyStepBudget) {
            m_nextNotBefore = std::chrono::steady_clock::time_point{};
        }
        return;
    }
    if (config.cooldownMs == previous.cooldownMs) return;
    if (m_waitReason != WaitReason::kCooldown && m_waitReason != WaitReason::kBackoff) {
        return;
    }
    auto wait = ToSteady(std::chrono::milliseconds(config.cooldownMs));
    if (m_waitReason == WaitReason::kBackoff) {
        // The backoff is the failure's, not the cooldown's: it stays.
        wait = std::max(wait, BackoffFor(m_failures));
    }
    m_nextNotBefore = m_lastChainEnd + wait;
}

bool ActiveLoop::IsOverdue() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopReason != StopReason::kNone) {
        return false;
    }
    if (m_running) {
        return false;
    }
    const auto now = m_clock.SteadyNow();
    if (now < m_nextNotBefore) {
        return false;
    }
    const auto threshold = std::max(2 * NaturalPeriodLocked(), ToSteady(kMinOverdueIdle));
    return now - m_lastChainStart > threshold;
}

ActiveLoop::Snapshot ActiveLoop::Status() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    Snapshot snapshot;
    snapshot.stepsTaken = m_stepsTaken;
    snapshot.consecutiveFailures = m_failures;
    snapshot.chainRunning = m_running;
    snapshot.stopRequested = m_stopRequested;
    snapshot.stop = m_stopReason;
    snapshot.wait = m_waitReason;
    snapshot.notBefore = m_nextNotBefore;
    snapshot.lastChainStart = m_lastChainStart;
    snapshot.lastChainEnd = m_lastChainEnd;
    snapshot.typicalChain = m_typicalChain;
    snapshot.naturalPeriod = NaturalPeriodLocked();
    return snapshot;
}

void ActiveLoop::CloseOpenStepLocked(Outcome outcome) {
    const auto now = m_clock.SteadyNow();
    auto chainDuration = now - m_stepStart;
    m_running = false;
    m_lastChainEnd = now;

    // A chain that reached the model measures "typical chain time" even
    // when it stored nothing. A failed one says nothing about it.
    if (outcome != Outcome::kError) {
        if (chainDuration < SteadyDuration::zero()) {
            chainDuration = SteadyDuration::zero();
        }
        m_typicalChain = m_typicalChainMeasured ? (m_typicalChain + chainDuration) / 2
                                                 : chainDuration;
        m_typicalChainMeasured = true;
    }

    auto wait = ToSteady(std::chrono::milliseconds(m_config.cooldownMs));
    if (outcome == Outcome::kProgress) {
        // design :62: the gap between one chain run's end and the next
        // resubmission.
        m_failures = 0;
        m_waitReason = WaitReason::kCooldown;
    } else {
        // design :110: restart with backoff. An empty run takes it too: the
        // next request would repeat this one word for word.
        m_failures = SaturatedIncrement(m_failures);
        wait = std::max(wait, BackoffFor(m_failures));
        m_waitReason = WaitReason::kBackoff;
    }
    m_nextNotBefore = now + wait;
}

ActiveLoop::SteadyDuration ActiveLoop::NaturalPeriodLocked() const {
    return ToSteady(std::chrono::milliseconds(m_config.cooldownMs)) + m_typicalChain;
}

ActiveLoop::SteadyDuration ActiveLoop::BackoffFor(std::uint32_t consecutiveFailures) {
    SteadyDuration wait = std::chrono::duration_cast<SteadyDuration>(kBackoffBase);
    for (std::uint32_t doublings = 1;
         doublings < consecutiveFailures && wait < std::chrono::duration_cast<SteadyDuration>(kBackoffCap);
         ++doublings) {
        wait *= 2;
    }
    return std::min(wait, std::chrono::duration_cast<SteadyDuration>(kBackoffCap));
}

}  // namespace animus::kernel
