#pragma once

// The updater's decisions as pure code (no network, clock or threads), so that
// tests/update_tests.cpp can drive them. From the 56 Controller Tester's
// src/update_policy.*, without its bench-specific prompt.

#include "update/Manifest.h"

#include <cstdint>
#include <optional>
#include <string>

namespace update
{

enum class Phase
{
    Disabled,    // not a packaged release build, or a QA run
    Checking,
    UpToDate,
    Available,
    Downloading,
    Installing,  // verified; replacing this copy
    Restarting,  // the new build (or Windows' installer) waits for this one to quit
    Failed,
};

struct Status
{
    Phase phase = Phase::Disabled;
    std::string commit;  // the build on offer or being installed
    std::string version; // its version
    std::string error;   // in Phase::Failed
    bool install_failed = false; // Phase::Failed is about an install, not only a check
    uint64_t bytes = 0;  // downloaded so far
};

// ---- When to look for updates while the app stays open

constexpr double kInterval = 30 * 60;  // between checks
constexpr double kTick = 60;           // the longest wait between looks at the clocks
constexpr double kSleepGap = 120;      // a look this much later than kTick: the computer slept
constexpr double kWakeSettle = 20;     // after a wake, time for the network to return
constexpr double kMinSpacing = 5 * 60; // never check again sooner than this

// Two readings of "now", in seconds. Which of them stops while the computer
// sleeps differs by OS, and the wall clock can be set back, so the schedule
// takes time passed as whichever moved more.
struct Clocks
{
    double mono; // std::chrono::steady_clock
    double wall; // std::chrono::system_clock
};

class Schedule
{
  public:
    explicit Schedule(Clocks now) : m_last_check(now), m_last_look(now) {}

    // Each time the updater's thread wakes from a wait.
    void look(Clocks now);
    // The thread was busy (a download takes minutes), which is not sleep.
    void busyUntil(Clocks now) { m_last_look = now; }
    void checked(Clocks now);

    bool due(Clocks now) const;
    // How long the thread may wait before its next look.
    double wait(Clocks now) const;

  private:
    double sinceCheck(Clocks now) const;
    Clocks m_last_check;
    Clocks m_last_look;
    std::optional<double> m_woke_at; // mono time a wake was noticed, until the next check
};

// ---- What a finished check does

struct Build
{
    std::string commit;
    int64_t time = 0; // the commit's time, Unix seconds
};

struct State
{
    Status st;
    Manifest manifest; // what a download is checked against
};

enum class Trigger
{
    Asked,     // at launch or from the menu: a failure is recorded
    Scheduled, // in the background: a failure keeps the last good state
};

// Whether a scheduled check may start: never while an update is under way.
bool mayCheck(Phase phase);
// Whether somebody may ask for a check now.
bool mayAsk(Phase phase);

// A check found `found`, whose signature is already verified. Only a build
// newer than `self` is offered, so an old manifest served again offers nothing.
State afterCheck(State s, Trigger trigger, Manifest found, const Build& self);
State afterFailedCheck(State s, Trigger trigger, const std::string& error);

} // namespace update
