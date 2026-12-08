#pragma once

#include "autoqa/Plan.h"
#include "autoqa/Report.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace autoqa
{
// The hardware loopback tests, and separately the firmware round trip, run on
// the auto-QA worker thread while the app shows a status screen and leaves the
// board alone. The round trip runs last of all, after the screenshot tour: it is
// the step most likely to break the USB link (re-enumeration through the DFU
// bootloader), so a failure there costs only its own result.
// Wiring assumed and verified by hw.wiring.*: SG1 drives scope input CH1, SG2
// drives CH2. Every test sets the PSU, both generators and the scope itself, so
// none depends on what an earlier one left behind.

// The hardware tests (group hw) and the firmware round trip (group firmware) in the
// suite's order, with the parameters of a run at `level`. Needs no board.
std::vector<TestSpec> hardwareTestSpecs(Level level);
std::vector<TestSpec> firmwareTestSpecs(Level level);

// The exploration tests (group hw) map how the board and librador behave across state
// transitions, for a campaign that gathers data before anything is fixed. They are never
// part of a level's run: one exists only when a --auto-qa-tests item names it exactly, and
// its id carries its parameters:
//   explore.tour.<from>-<to>          edges [from, to) of an Euler circuit through every
//                                     one-action transition between this platform's
//                                     stream states (mode x transport x gain x each
//                                     generator's sample count)
//   explore.soak.<kind>.<reps>        kind transport | mode | sglen: every ordered pair of
//                                     that kind's settings, <reps> times over
//   explore.flash.<n>                 <n> firmware round trips through the DFU bootloader
//   explore.edges                     generator, PSU and digital-output boundary settings,
//                                     each followed by a check that the stream survived
bool isExploreId(const std::string& id);
// The spec of exploration test `id`. Throws UsageError when `id` is malformed or asks for
// something this platform can't do (a range past the end of its tour, a transport soak
// on macOS).
TestSpec exploreSpec(const std::string& id);

// Runs planned hardware and firmware tests. One object serves the whole run.
class HardwareTests
{
  public:
    // Declares the hardware tests' conditions on `runner`.
    HardwareTests(Runner& runner, std::string out_dir, Level level, std::function<void(const std::string&)> status);
    ~HardwareTests();

    // Drops the device session and what was learnt about the board, so the next
    // iteration starts where the first one did.
    void startIteration();
    // Runs these planned tests (all hw, or all firmware) in order on the calling thread.
    // librador must be shut down (librador_exit) first: the tests open their own
    // sessions, one per transport, and close them again.
    void run(const std::vector<PlannedTest>& planned);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace autoqa
