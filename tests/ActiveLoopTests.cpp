// #295 active mode, increment 1: the loop's decisions, driven on a virtual
// clock.
//
// ActiveLoop (include/animus_kernel/ActiveLoop.h) decides when an Active
// session's prompt chain runs next and when it stops. It owns no thread and
// reads time only through an injected clock, so these tests move the clock
// by hand and script every outcome.
//
// What they pin down:
//   1. The first run starts at once, whatever the cooldown.
//   2. The cooldown is measured from the chain's end, not its start.
//   3. A cooldown of 0 is the continuous form.
//   4. The step cap stops the loop, and a denied step is never charged.
//   5. Failed runs count toward the cap like any other.
//   6. The daily budget denies, waits for the next UTC day, then resumes.
//   7. Backoff doubles per consecutive failure, is capped, never shortens
//      the cooldown, and is cleared by progress; an empty run takes it too.
//   8. A stop request ends the loop at the next decision.
//   9. A run never reported counts as a failure; a report with nothing open
//      is refused.
//  10. The watchdog predicate: idle past twice the natural period, and only
//      when the loop is neither running nor waiting by choice.
//  11. Typical chain time follows the chains that reached the model.
//  12. The ledger: per agent, per UTC day, 0 unlimited, rollover, reset.
//  13. The calendar helpers, midnight and the epoch included.
//  14. Reconfigure: a pending wait is measured again with the new cooldown
//      from the last chain's end; a backoff is never shortened; a raised
//      budget is asked again at once; a step in flight takes the new
//      fields when it closes.

#include "animus_kernel/ActiveLoop.h"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

using namespace animus::kernel;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

void Assert(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  ASSERT FAILED: " << msg << "\n";
        g_failures++;
    }
}

std::string Milliseconds(ActiveLoop::SteadyDuration d) {
    return std::to_string(
               std::chrono::duration_cast<std::chrono::milliseconds>(d).count()) +
           " ms";
}

// Time stands still until a test moves it. The steady and wall clocks move
// together; the wall clock alone can be placed to choose a UTC day.
class FakeClock final : public ActiveClock {
public:
    std::chrono::steady_clock::time_point SteadyNow() const override { return m_steady; }
    std::chrono::system_clock::time_point WallNow() const override { return m_wall; }

    void Advance(ActiveLoop::SteadyDuration by) {
        m_steady += by;
        m_wall += by;
    }

    // Day 100 after the epoch, 12:00 UTC by default: far from midnight.
    void SetWall(std::chrono::system_clock::time_point wall) { m_wall = wall; }

private:
    std::chrono::steady_clock::time_point m_steady{};
    std::chrono::system_clock::time_point m_wall{};
};

std::chrono::system_clock::time_point WallAt(std::int64_t hoursSinceEpoch) {
    return std::chrono::system_clock::time_point(std::chrono::hours(hoursSinceEpoch));
}

void TestFirstRunStartsAtOnce() {
    std::cout << "[ActiveLoopTests] first run starts at once\n";
    FakeClock clock;
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-first", ActiveLoop::Config{120000U, 0U, 0U});

    const auto decision = loop.OpenStep();
    Assert(decision.run, "the first OpenStep opens a run despite a 120 s cooldown");
    Assert(decision.stop == ActiveLoop::StopReason::kNone, "the first decision is not a stop");
    Assert(decision.wait == ActiveLoop::WaitReason::kNone, "the first decision is not a wait");
    Assert(loop.Status().chainRunning, "a chain is running after the first OpenStep");
    Assert(loop.Status().stepsTaken == 1, "the first run is charged (stepsTaken 1)");
    Assert(!loop.IsOverdue(), "a running chain is not overdue");
}

void TestCooldownCountsFromTheChainEnd() {
    std::cout << "[ActiveLoopTests] cooldown counts from the chain's end\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-cooldown", ActiveLoop::Config{120000U, 0U, 0U});
    const auto start = clock.SteadyNow();

    Assert(loop.OpenStep().run, "run 1 opens");
    clock.Advance(30s);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");

    // 119.999 s after the chain ended. A cooldown counted from the chain's
    // START would have elapsed 30 s ago.
    clock.Advance(119999ms);
    const auto waiting = loop.OpenStep();
    Assert(!waiting.run, "no run 119.999 s after the chain ended");
    Assert(waiting.wait == ActiveLoop::WaitReason::kCooldown, "the wait is the cooldown");
    Assert(waiting.notBefore == start + 150s,
           "the next run may start exactly cooldown after the chain's end");
    Assert(loop.Status().stepsTaken == 1, "a denied OpenStep charges nothing");
    Assert(!loop.IsOverdue(), "not overdue during the cooldown wait");

    clock.Advance(1ms);
    Assert(loop.OpenStep().run, "run 2 opens exactly cooldown after the chain ended");
}

void TestZeroCooldownIsContinuous() {
    std::cout << "[ActiveLoopTests] a cooldown of 0 is continuous\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-continuous", ActiveLoop::Config{0U, 0U, 0U});

    Assert(loop.OpenStep().run, "run 1 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    const auto status = loop.Status();
    Assert(status.wait == ActiveLoop::WaitReason::kCooldown, "the wait after a run is named the cooldown");
    Assert(status.notBefore == status.lastChainEnd,
           "with cooldown 0 the next run may start when the last one ended");
    Assert(loop.OpenStep().run, "run 2 opens at the same instant");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 2 is reported");
    Assert(loop.Status().stepsTaken == 2, "two runs charged");
}

void TestStepCapStopsTheLoop() {
    std::cout << "[ActiveLoopTests] the step cap stops the loop\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-cap", ActiveLoop::Config{0U, 3U, 0U});

    for (std::uint32_t i = 1; i <= 3U; ++i) {
        const auto n = std::to_string(i);
        Assert(loop.OpenStep().run, "run " + n + " opens under a cap of 3");
        Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run " + n + " is reported");
    }

    const auto capped = loop.OpenStep();
    Assert(!capped.run, "the fourth OpenStep opens nothing");
    Assert(capped.stop == ActiveLoop::StopReason::kStepCap, "the fourth decision stops on the step cap");
    Assert(capped.wait == ActiveLoop::WaitReason::kNone, "a stop is not a wait");
    Assert(loop.OpenStep().stop == ActiveLoop::StopReason::kStepCap, "the loop stays stopped");
    Assert(loop.Status().stepsTaken == 3, "the denied step was never charged (stepsTaken 3)");
    Assert(ledger.Used("agent-cap", UtcDayOf(clock.WallNow())) == 3,
           "the ledger saw exactly the three runs");
    Assert(!loop.IsOverdue(), "a loop stopped by the cap is not overdue");
}

void TestFailedRunsCountTowardTheCap() {
    std::cout << "[ActiveLoopTests] failed runs count toward the cap\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-cap-errors", ActiveLoop::Config{0U, 2U, 0U});

    Assert(loop.OpenStep().run, "run 1 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 1 is reported as failed");
    clock.Advance(1s);
    Assert(loop.OpenStep().run, "run 2 opens after the 1 s backoff");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 2 is reported as failed");
    clock.Advance(2s);

    const auto capped = loop.OpenStep();
    Assert(!capped.run, "a third run opens nothing under a cap of 2");
    Assert(capped.stop == ActiveLoop::StopReason::kStepCap, "two failed runs exhaust a cap of 2");
    Assert(loop.Status().stepsTaken == 2, "both failed runs were charged");
}

void TestDailyBudgetWaitsForTheNextUtcDay() {
    std::cout << "[ActiveLoopTests] the daily budget waits for the next UTC day\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));  // day 100, 12:00 UTC
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-budget", ActiveLoop::Config{0U, 0U, 2U});

    Assert(loop.OpenStep().run, "run 1 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    Assert(loop.OpenStep().run, "run 2 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 2 is reported");

    const auto denied = loop.OpenStep();
    Assert(!denied.run, "the third run is denied under a budget of 2");
    Assert(denied.wait == ActiveLoop::WaitReason::kDailyBudget, "the wait is for the daily budget");
    Assert(denied.notBefore == clock.SteadyNow() + 12h + ActiveLoop::kDayRolloverSlack,
           "the next run may start just after UTC midnight, 12 h away; notBefore is " +
               Milliseconds(denied.notBefore - clock.SteadyNow()) + " from now");
    Assert(loop.Status().stepsTaken == 2, "the denied step was never charged");
    Assert(ledger.Used("agent-budget", 100) == 2, "two runs are charged to day 100");
    Assert(!loop.IsOverdue(), "not overdue while waiting for the day's budget");

    const auto stillDenied = loop.OpenStep();
    Assert(!stillDenied.run, "asking again the same day is denied again");
    Assert(loop.Status().stepsTaken == 2, "a second denied OpenStep charges nothing");

    clock.Advance(12h + ActiveLoop::kDayRolloverSlack);
    Assert(UtcDayOf(clock.WallNow()) == 101, "the clock has crossed into day 101");
    Assert(loop.OpenStep().run, "run 3 opens on the next UTC day");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 3 is reported");
    Assert(ledger.Used("agent-budget", 101) == 1, "one run is charged to day 101");
    Assert(ledger.Used("agent-budget", 100) == 0, "day 100's count is dropped once day 101 begins");
}

void TestDailyBudgetWaitsOnlyUntilMidnight() {
    std::cout << "[ActiveLoopTests] the daily budget waits no longer than midnight\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 23) + 59min);  // day 100, 23:59 UTC
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-budget-soon", ActiveLoop::Config{0U, 0U, 1U});

    Assert(loop.OpenStep().run, "run 1 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");

    const auto denied = loop.OpenStep();
    Assert(!denied.run, "run 2 is denied under a budget of 1");
    Assert(denied.wait == ActiveLoop::WaitReason::kDailyBudget, "the wait is for the daily budget");
    Assert(denied.notBefore == clock.SteadyNow() + 1min + ActiveLoop::kDayRolloverSlack,
           "one minute to midnight: the wait is that minute plus the rollover slack, got " +
               Milliseconds(denied.notBefore - clock.SteadyNow()));

    clock.Advance(1min + ActiveLoop::kDayRolloverSlack);
    Assert(loop.OpenStep().run, "run 2 opens just after midnight");
}

void TestErrorBackoffDoublesAndCaps() {
    std::cout << "[ActiveLoopTests] error backoff doubles and caps\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-backoff", ActiveLoop::Config{0U, 0U, 0U});

    static constexpr std::chrono::seconds kExpected[] = {
        1s, 2s, 4s, 8s, 16s, 32s, 64s, 128s, 256s, 300s, 300s, 300s};
    constexpr std::size_t kRuns = sizeof(kExpected) / sizeof(kExpected[0]);
    for (std::size_t i = 0; i < kRuns; ++i) {
        const auto n = std::to_string(i + 1);
        Assert(loop.OpenStep().run, "run " + n + " opens once the previous backoff has elapsed");
        Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run " + n + " is reported as failed");

        const auto status = loop.Status();
        Assert(status.wait == ActiveLoop::WaitReason::kBackoff, "after an error the wait is backoff");
        Assert(status.consecutiveFailures == i + 1, "run " + n + ": consecutive failures " +
                                                         std::to_string(status.consecutiveFailures));
        const auto backoff = status.notBefore - status.lastChainEnd;
        Assert(backoff == kExpected[i], "run " + n + ": backoff " + Milliseconds(kExpected[i]) +
                                            ", got " + Milliseconds(backoff));
        Assert(!loop.IsOverdue(), "a backoff wait is the loop's own choice, not a stall");

        clock.Advance(kExpected[i]);
    }
}

void TestBackoffNeverShortensTheCooldown() {
    std::cout << "[ActiveLoopTests] backoff never shortens the cooldown\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-backoff-cooldown", ActiveLoop::Config{120000U, 0U, 0U});

    Assert(loop.OpenStep().run, "run 1 opens");
    clock.Advance(5s);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 1 is reported as failed");

    const auto status = loop.Status();
    Assert(status.wait == ActiveLoop::WaitReason::kBackoff, "after an error the wait is backoff");
    Assert(status.consecutiveFailures == 1, "one failure so far");
    const auto backoff = status.notBefore - status.lastChainEnd;
    Assert(backoff == 120s, "a 1 s backoff under a 120 s cooldown waits the cooldown, got " +
                                Milliseconds(backoff));

    // The 8th consecutive failure backs off 128 s, which now exceeds the cooldown.
    for (std::uint32_t i = 2; i <= 8U; ++i) {
        clock.Advance(120s);
        Assert(loop.OpenStep().run, "run " + std::to_string(i) + " opens after the cooldown");
        Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run " + std::to_string(i) + " fails");
    }
    const auto late = loop.Status();
    Assert(late.consecutiveFailures == 8, "eight consecutive failures");
    const auto lateBackoff = late.notBefore - late.lastChainEnd;
    Assert(lateBackoff == 128s, "the 8th failure backs off 128 s, now longer than the cooldown, got " +
                                    Milliseconds(lateBackoff));
}

void TestProgressClearsTheBackoff() {
    std::cout << "[ActiveLoopTests] progress clears the backoff\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-recover", ActiveLoop::Config{0U, 0U, 0U});

    Assert(loop.OpenStep().run, "run 1 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 1 fails");
    clock.Advance(1s);
    Assert(loop.OpenStep().run, "run 2 opens after 1 s");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 2 fails");
    Assert(loop.Status().consecutiveFailures == 2, "two consecutive failures");

    clock.Advance(2s);
    Assert(loop.OpenStep().run, "run 3 opens after 2 s");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 3 makes progress");
    const auto recovered = loop.Status();
    Assert(recovered.consecutiveFailures == 0, "progress clears the failure count");
    Assert(recovered.wait == ActiveLoop::WaitReason::kCooldown, "the wait is the cooldown again");

    Assert(loop.OpenStep().run, "run 4 opens at once");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 4 fails");
    const auto again = loop.Status();
    Assert(again.consecutiveFailures == 1, "the count starts over at one");
    Assert(again.notBefore - again.lastChainEnd == 1s,
           "the backoff starts over at 1 s, got " + Milliseconds(again.notBefore - again.lastChainEnd));
}

void TestEmptyRunTakesTheBackoff() {
    std::cout << "[ActiveLoopTests] an empty run takes the backoff\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-empty", ActiveLoop::Config{0U, 0U, 0U});

    Assert(loop.OpenStep().run, "run 1 opens");
    clock.Advance(10s);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kNoProgress), "run 1 stored nothing replayable");

    const auto status = loop.Status();
    Assert(status.wait == ActiveLoop::WaitReason::kBackoff,
           "an empty run waits for the backoff: the next request would repeat this one");
    Assert(status.consecutiveFailures == 1, "an empty run counts as one failure");
    Assert(status.notBefore - status.lastChainEnd == 1s,
           "its first backoff is 1 s, got " + Milliseconds(status.notBefore - status.lastChainEnd));
    Assert(status.typicalChain == 10s, "an empty run still measured the chain: 10 s");

    clock.Advance(1s);
    Assert(loop.OpenStep().run, "run 2 opens after 1 s");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 2 makes progress");
    Assert(loop.Status().consecutiveFailures == 0, "progress clears it");
}

void TestStopRequestEndsTheLoop() {
    std::cout << "[ActiveLoopTests] a stop request ends the loop\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;

    // A stop before anything ran.
    ActiveLoop idle(clock, ledger, "agent-stop-idle", ActiveLoop::Config{0U, 0U, 5U});
    idle.RequestStop();
    const auto stopped = idle.OpenStep();
    Assert(!stopped.run, "no run opens after a stop request");
    Assert(stopped.stop == ActiveLoop::StopReason::kStopRequested, "the decision is the stop request");
    Assert(stopped.wait == ActiveLoop::WaitReason::kNone, "a stop is not a wait");
    Assert(idle.OpenStep().stop == ActiveLoop::StopReason::kStopRequested, "the loop stays stopped");
    Assert(idle.Status().stepsTaken == 0, "a stopped loop is charged nothing");
    Assert(ledger.Used("agent-stop-idle", 100) == 0, "a stopped loop spends no budget");

    // A stop while a chain is running: the chain finishes and reports.
    ActiveLoop running(clock, ledger, "agent-stop-running", ActiveLoop::Config{0U, 0U, 0U});
    Assert(running.OpenStep().run, "run 1 opens");
    running.RequestStop();
    Assert(running.Status().chainRunning, "the open chain keeps running after a stop request");
    Assert(running.Status().stopRequested, "the snapshot shows the request");
    Assert(running.Status().stop == ActiveLoop::StopReason::kNone, "the loop has not stopped yet");
    Assert(running.RecordRun(ActiveLoop::Outcome::kProgress), "the open chain still reports");
    const auto after = running.OpenStep();
    Assert(!after.run, "no further run opens");
    Assert(after.stop == ActiveLoop::StopReason::kStopRequested, "the loop stops at the first decision after the chain ended");
    Assert(running.Status().stepsTaken == 1, "only the chain that ran is charged");
    Assert(!running.IsOverdue(), "a stopped loop is not overdue");

    // A stop outranks the cap: it is the reason an operator asked for.
    ActiveLoop capped(clock, ledger, "agent-stop-cap", ActiveLoop::Config{0U, 1U, 0U});
    Assert(capped.OpenStep().run, "run 1 opens");
    Assert(capped.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    capped.RequestStop();
    Assert(capped.OpenStep().stop == ActiveLoop::StopReason::kStopRequested,
           "a stop request is reported even where the cap is also reached");
}

void TestUnreportedRunCountsAsAFailure() {
    std::cout << "[ActiveLoopTests] an unreported run counts as a failure\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-unreported", ActiveLoop::Config{0U, 0U, 0U});

    Assert(loop.OpenStep().run, "run 1 opens");
    clock.Advance(10s);

    // run 1 was never reported.
    const auto second = loop.OpenStep();
    Assert(!second.run, "the backoff from the unreported run holds run 2");
    Assert(second.wait == ActiveLoop::WaitReason::kBackoff, "the wait is backoff");
    Assert(second.consecutiveFailures == 1, "the unreported run counts as one failure");
    Assert(loop.Status().stepsTaken == 1, "no second run is charged while the backoff holds");
    Assert(!loop.Status().chainRunning, "no chain is running");

    clock.Advance(1s);
    Assert(loop.OpenStep().run, "run 2 opens after the 1 s backoff");
    Assert(loop.Status().stepsTaken == 2, "two runs charged");
}

void TestReportWithNothingOpenIsRefused() {
    std::cout << "[ActiveLoopTests] a report with nothing open is refused\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-nothing-open", ActiveLoop::Config{0U, 0U, 0U});

    Assert(!loop.RecordRun(ActiveLoop::Outcome::kProgress), "RecordRun with no open run returns false");
    Assert(!loop.RecordRun(ActiveLoop::Outcome::kError), "likewise for a failure");
    Assert(loop.Status().stepsTaken == 0, "nothing is charged");
    Assert(!loop.Status().chainRunning, "nothing is running");
    Assert(loop.Status().consecutiveFailures == 0, "a stray report is not a failure");

    Assert(loop.OpenStep().run, "run 1 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    Assert(!loop.RecordRun(ActiveLoop::Outcome::kProgress), "a second report of the same run returns false");
    Assert(loop.Status().consecutiveFailures == 0, "the double report changes nothing");
}

void TestOverdueMeansIdleTwoPeriods() {
    std::cout << "[ActiveLoopTests] overdue means idle past twice the natural period\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;

    // Never stepped: measured from the worker's start, on the default chain
    // time of 30 s, so twice the natural period is 60 s.
    {
        ActiveLoop loop(clock, ledger, "agent-overdue-idle", ActiveLoop::Config{0U, 0U, 0U});
        Assert(!loop.IsOverdue(), "not overdue on arrival");
        clock.Advance(59s);
        Assert(!loop.IsOverdue(), "not overdue 59 s after the worker started");
        clock.Advance(1s + 1ms);
        Assert(loop.IsOverdue(), "overdue 60.001 s after the worker started without a run");
    }

    // A chain that runs long is a running chain, never an overdue loop; the
    // idle clock is measured from the chain's start.
    {
        ActiveLoop loop(clock, ledger, "agent-overdue-long", ActiveLoop::Config{0U, 0U, 0U});
        Assert(loop.OpenStep().run, "run 1 opens");
        clock.Advance(5min);
        Assert(!loop.IsOverdue(), "a running chain is not overdue, however long it runs");
        Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported: a 5 min chain");
        clock.Advance(5min);
        Assert(!loop.IsOverdue(), "not overdue at exactly twice the natural period");
        clock.Advance(1ms);
        Assert(loop.IsOverdue(), "overdue past twice the natural period when the next chain never starts");
    }

    // A cooldown wait is the loop's own choice. Once it ends, the natural
    // period is cooldown + typical chain time.
    {
        clock.SetWall(WallAt(24 * 100 + 12));
        ActiveLoop loop(clock, ledger, "agent-overdue-cooldown",
                        ActiveLoop::Config{120000U, 0U, 0U});
        Assert(loop.OpenStep().run, "run 1 opens");
        clock.Advance(10s);
        Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported: a 10 s chain");
        clock.Advance(119s);
        Assert(!loop.IsOverdue(), "not overdue during the cooldown wait");
        clock.Advance(111s);  // 240 s after the chain started, 110 s after the cooldown ended
        Assert(!loop.IsOverdue(), "not overdue 110 s after the cooldown ended (240 s < 2 x 130 s)");
        clock.Advance(20s + 1ms);  // 260.001 s after the chain started
        Assert(loop.IsOverdue(), "overdue once idle past 2 x (cooldown + typical chain), 260 s");
    }

    // A wait for the day's budget is a chosen wait, however long.
    {
        clock.SetWall(WallAt(24 * 100 + 12));
        ActiveLoop loop(clock, ledger, "agent-overdue-budget", ActiveLoop::Config{0U, 0U, 1U});
        Assert(loop.OpenStep().run, "run 1 opens");
        Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
        Assert(loop.OpenStep().wait == ActiveLoop::WaitReason::kDailyBudget, "run 2 is denied");
        clock.Advance(6h);
        Assert(!loop.IsOverdue(), "not overdue six hours into a wait for the next UTC day");
    }

    // A stopped loop is reported as stopped, not as overdue.
    {
        ActiveLoop loop(clock, ledger, "agent-overdue-stopped", ActiveLoop::Config{0U, 0U, 0U});
        loop.RequestStop();
        Assert(loop.OpenStep().stop == ActiveLoop::StopReason::kStopRequested, "the loop stops");
        clock.Advance(1h);
        Assert(!loop.IsOverdue(), "a stopped loop is not overdue, however long it sits");
    }
}

void TestTypicalChainTimeFollowsRealRuns() {
    std::cout << "[ActiveLoopTests] typical chain time follows the chains that ran\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-typical", ActiveLoop::Config{60000U, 0U, 0U});

    auto status = loop.Status();
    Assert(status.typicalChain == 30s, "typical chain time starts at the 30 s default");
    Assert(status.naturalPeriod == 90s, "natural period is cooldown + typical: 60 s + 30 s");

    Assert(loop.OpenStep().run, "run 1 opens");
    clock.Advance(10s);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    status = loop.Status();
    Assert(status.typicalChain == 10s, "the first chain sets the measure: 10 s");
    Assert(status.naturalPeriod == 70s, "natural period is now 60 s + 10 s");

    clock.Advance(60s);
    Assert(loop.OpenStep().run, "run 2 opens");
    clock.Advance(30s);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kNoProgress), "run 2 is reported as empty");
    status = loop.Status();
    Assert(status.typicalChain == 20s, "an empty chain still counts: (10 s + 30 s) / 2 = 20 s");

    clock.Advance(60s);
    Assert(loop.OpenStep().run, "run 3 opens");
    clock.Advance(500s);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 3 is reported as failed");
    status = loop.Status();
    Assert(status.typicalChain == 20s, "a failed chain leaves the measure alone: still 20 s");
    Assert(status.naturalPeriod == 80s, "natural period is 60 s + 20 s");
}

void TestLedgerCountsPerAgentPerDay() {
    std::cout << "[ActiveLoopTests] the ledger counts per agent per UTC day\n";
    ActiveDailyLedger ledger;

    Assert(ledger.Used("agent-ledger", 100) == 0, "a fresh ledger has no count");
    for (std::uint32_t i = 1; i <= 3U; ++i) {
        Assert(ledger.TryConsume("agent-ledger", 100, 3), "run " + std::to_string(i) + " is charged");
    }
    Assert(!ledger.TryConsume("agent-ledger", 100, 3), "the fourth run is denied under a budget of 3");
    Assert(ledger.Used("agent-ledger", 100) == 3, "three runs charged");
    Assert(ledger.Used("agent-ledger", 101) == 0, "the next day starts at zero");
    Assert(ledger.Used("agent-unknown", 100) == 0, "an agent with no runs has no count");

    Assert(ledger.TryConsume("agent-other", 100, 1), "another agent has a budget of its own");
    Assert(!ledger.TryConsume("agent-other", 100, 1), "and it runs out on its own");
    Assert(!ledger.TryConsume("agent-ledger", 100, 3), "the first agent's denial stands");
}

void TestZeroBudgetIsUnlimited() {
    std::cout << "[ActiveLoopTests] a budget of 0 is unlimited\n";
    ActiveDailyLedger ledger;
    bool all = true;
    for (std::uint32_t i = 0; i < 1000U; ++i) {
        all = ledger.TryConsume("agent-unlimited", 100, 0) && all;
    }
    Assert(all, "every one of 1000 runs is charged under a budget of 0");
    Assert(ledger.Used("agent-unlimited", 100) == 1000, "all 1000 are counted");
}

void TestLedgerRollsOverAndResets() {
    std::cout << "[ActiveLoopTests] the ledger rolls over with the day and resets\n";
    ActiveDailyLedger ledger;

    Assert(ledger.TryConsume("agent-rollover", 100, 1), "day 100: the run is charged");
    Assert(!ledger.TryConsume("agent-rollover", 100, 1), "day 100: the budget is spent");
    Assert(ledger.TryConsume("agent-rollover", 101, 1), "day 101: the budget is fresh");
    Assert(!ledger.TryConsume("agent-rollover", 101, 1), "day 101: spent again");

    Assert(ledger.TryConsume("agent-rollover", 103, 1), "day 103: the budget is fresh again");
    Assert(ledger.Used("agent-rollover", 103) == 1, "day 103 is counted");
    Assert(ledger.Used("agent-rollover", 100) == 0, "days that are over are dropped: day 100");
    Assert(ledger.Used("agent-rollover", 101) == 0, "days that are over are dropped: day 101");

    ledger.Reset();
    Assert(ledger.Used("agent-rollover", 103) == 0, "a reset forgets every count");
    Assert(ledger.TryConsume("agent-rollover", 103, 1), "after a reset the budget is fresh");
}

void TestUtcCalendarHelpers() {
    std::cout << "[ActiveLoopTests] UTC calendar helpers\n";
    const auto noon = WallAt(24 * 100 + 12);
    Assert(UtcDayOf(noon) == 100, "noon on day 100 is day 100");
    Assert(NextUtcMidnight(noon) == WallAt(24 * 101), "the midnight after noon is day 101's start");

    const auto midnight = WallAt(24 * 101);
    Assert(UtcDayOf(midnight) == 101, "midnight is the first instant of the new day");
    Assert(NextUtcMidnight(midnight) == WallAt(24 * 102),
           "the midnight after an exact midnight is a whole day later");

    const auto beforeEpoch = std::chrono::system_clock::time_point(std::chrono::hours(-1));
    Assert(UtcDayOf(beforeEpoch) == -1, "an hour before the epoch is day -1");
    Assert(NextUtcMidnight(beforeEpoch) == std::chrono::system_clock::time_point{},
           "the midnight after it is the epoch itself");

    const auto lastNanos = std::chrono::system_clock::time_point(std::chrono::nanoseconds(-1));
    Assert(UtcDayOf(lastNanos) == -1, "the last nanosecond before the epoch is day -1");
    Assert(NextUtcMidnight(lastNanos) == std::chrono::system_clock::time_point{},
           "and its midnight is the epoch");
}

void TestSystemClockReadsTheRealClocks() {
    std::cout << "[ActiveLoopTests] the system clock reads the real clocks\n";
    const SystemActiveClock clock;
    // Two readings, sequenced. The operands of a comparison are evaluated in
    // an unspecified order, so `a() <= a()` in one expression proves nothing.
    const auto first = clock.SteadyNow();
    const auto second = clock.SteadyNow();
    Assert(first <= second, "steady time does not go back");
    const auto wall = clock.WallNow();
    const auto drift = wall - std::chrono::system_clock::now();
    Assert(drift < 5min && drift > -5min, "wall time is the system clock's");
}

}  // namespace

// ---------------------------------------------------------------------------
// 14. Reconfigure
// ---------------------------------------------------------------------------

void TestReconfigureMeasuresAPendingWaitAgain() {
    std::cout << "[ActiveLoopTests] reconfigure measures a pending wait again\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-reconfigure", ActiveLoop::Config{60000U, 0U, 0U});
    const auto start = clock.SteadyNow();

    Assert(loop.OpenStep().run, "run 1 opens");
    clock.Advance(30s);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    const auto end = start + 30s;

    // 5 s into a 60 s cooldown it drops to 20 s. The wait was scheduled
    // with 60 s; it is measured again from the chain's end, so it is over.
    clock.Advance(5s);
    loop.Reconfigure(ActiveLoop::Config{20000U, 0U, 0U});
    const auto shorter = loop.OpenStep();
    Assert(!shorter.run, "no run 5 s after the chain ended, 20 s cooldown");
    Assert(shorter.wait == ActiveLoop::WaitReason::kCooldown, "the wait is the cooldown");
    Assert(shorter.notBefore == end + 20s,
           "a shortened cooldown is measured again from the chain's end: notBefore is " +
               Milliseconds(shorter.notBefore - end) + " after it");
    Assert(loop.Status().stepsTaken == 1, "a reconfigure charges nothing");
    clock.Advance(15s);
    Assert(loop.OpenStep().run, "run 2 opens 20 s after the chain ended");

    // And the other way: 20 s becomes 60 s, half a second in.
    clock.Advance(500ms);
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 2 is reported");
    const auto end2 = clock.SteadyNow();
    loop.Reconfigure(ActiveLoop::Config{60000U, 0U, 0U});
    const auto longer = loop.OpenStep();
    Assert(!longer.run, "no run right after the chain ended, 60 s cooldown");
    Assert(longer.notBefore == end2 + 60s,
           "a lengthened cooldown holds the next run: notBefore is " +
               Milliseconds(longer.notBefore - end2) + " after the chain's end");
}

void TestReconfigureNeverShortensABackoff() {
    std::cout << "[ActiveLoopTests] reconfigure never shortens a backoff\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-backoff", ActiveLoop::Config{1000U, 0U, 0U});

    // Two failures in a row: the backoff is 2 s, longer than the 1 s cooldown.
    Assert(loop.OpenStep().run, "run 1 opens");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 1 fails");
    clock.Advance(1s);
    Assert(loop.OpenStep().run, "run 2 opens after the first backoff");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kError), "run 2 fails");
    const auto end = clock.SteadyNow();

    // The cooldown drops to 100 ms: the wait is the backoff's, and stays.
    clock.Advance(100ms);
    loop.Reconfigure(ActiveLoop::Config{100U, 0U, 0U});
    auto waiting = loop.OpenStep();
    Assert(!waiting.run, "no run 0.1 s after the second failure");
    Assert(waiting.wait == ActiveLoop::WaitReason::kBackoff, "the wait is the backoff");
    Assert(waiting.notBefore == end + 2s,
           "a shorter cooldown does not shorten the backoff: notBefore is " +
               Milliseconds(waiting.notBefore - end) + " after the chain's end");

    // The cooldown rises past the backoff: it governs.
    loop.Reconfigure(ActiveLoop::Config{5000U, 0U, 0U});
    waiting = loop.OpenStep();
    Assert(!waiting.run && waiting.wait == ActiveLoop::WaitReason::kBackoff,
           "still a backoff wait");
    Assert(waiting.notBefore == end + 5s,
           "a cooldown past the backoff governs: notBefore is " +
               Milliseconds(waiting.notBefore - end) + " after the chain's end");

    clock.Advance(5s);
    Assert(loop.OpenStep().run, "run 3 opens once the longer wait is over");
}

void TestReconfigureDuringAStepAppliesWhenItCloses() {
    std::cout << "[ActiveLoopTests] a step in flight takes new fields when it closes\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-inflight", ActiveLoop::Config{0U, 0U, 0U});

    Assert(loop.OpenStep().run, "run 1 opens");
    loop.Reconfigure(ActiveLoop::Config{30000U, 1U, 0U});
    Assert(loop.Status().chainRunning, "the step is still running");
    Assert(loop.Status().notBefore == std::chrono::steady_clock::time_point{},
           "a step in flight has its schedule left alone");

    clock.Advance(7s);
    const auto end = clock.SteadyNow();
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    Assert(loop.Status().notBefore == end + 30s,
           "the wait that closes the step uses the new cooldown");
    clock.Advance(30s);
    const auto capped = loop.OpenStep();
    Assert(capped.stop == ActiveLoop::StopReason::kStepCap,
           "and the new step cap is applied at the next decision");
    Assert(loop.Status().stepsTaken == 1, "the cap counts the run that was in flight");
}

void TestReconfigureAsksARaisedBudgetAgain() {
    std::cout << "[ActiveLoopTests] a raised budget is asked again\n";
    FakeClock clock;
    clock.SetWall(WallAt(24 * 100 + 12));
    ActiveDailyLedger ledger;
    ActiveLoop loop(clock, ledger, "agent-budget", ActiveLoop::Config{0U, 0U, 1U});

    Assert(loop.OpenStep().run, "run 1 opens on a budget of 1");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 1 is reported");
    const auto spent = loop.OpenStep();
    Assert(!spent.run && spent.wait == ActiveLoop::WaitReason::kDailyBudget,
           "the second run waits for the next day");

    // The same budget again: nothing changes, the wait stands.
    loop.Reconfigure(ActiveLoop::Config{0U, 0U, 1U});
    auto waiting = loop.OpenStep();
    Assert(!waiting.run, "an unchanged budget keeps the wait");
    Assert(waiting.notBefore == spent.notBefore, "and the same deadline");

    // Raised to 3: the wait ends, and the budget — asked again — admits.
    loop.Reconfigure(ActiveLoop::Config{0U, 0U, 3U});
    Assert(loop.OpenStep().run, "a raised budget admits the next run at once");
    Assert(loop.RecordRun(ActiveLoop::Outcome::kProgress), "run 2 is reported");

    // Lowered back under what is spent: refused again, until the next day.
    loop.Reconfigure(ActiveLoop::Config{0U, 0U, 1U});
    const auto denied = loop.OpenStep();
    Assert(!denied.run && denied.wait == ActiveLoop::WaitReason::kDailyBudget,
           "a lowered budget refuses again");
}

int main() {
    std::cout << "[ActiveLoopTests] loop decisions\n";
    TestFirstRunStartsAtOnce();
    TestCooldownCountsFromTheChainEnd();
    TestZeroCooldownIsContinuous();
    TestStepCapStopsTheLoop();
    TestFailedRunsCountTowardTheCap();
    TestDailyBudgetWaitsForTheNextUtcDay();
    TestDailyBudgetWaitsOnlyUntilMidnight();
    TestErrorBackoffDoublesAndCaps();
    TestBackoffNeverShortensTheCooldown();
    TestProgressClearsTheBackoff();
    TestEmptyRunTakesTheBackoff();
    TestStopRequestEndsTheLoop();
    TestUnreportedRunCountsAsAFailure();
    TestReportWithNothingOpenIsRefused();
    TestOverdueMeansIdleTwoPeriods();
    TestTypicalChainTimeFollowsRealRuns();
    TestLedgerCountsPerAgentPerDay();
    TestZeroBudgetIsUnlimited();
    TestLedgerRollsOverAndResets();
    TestUtcCalendarHelpers();
    TestSystemClockReadsTheRealClocks();
    TestReconfigureMeasuresAPendingWaitAgain();
    TestReconfigureNeverShortensABackoff();
    TestReconfigureDuringAStepAppliesWhenItCloses();
    TestReconfigureAsksARaisedBudgetAgain();

    if (g_failures == 0) {
        std::cout << "[ActiveLoopTests] ALL PASS\n";
    } else {
        std::cout << "[ActiveLoopTests] " << g_failures << " FAILURE(S)\n";
    }
    return g_failures == 0 ? 0 : 1;
}
