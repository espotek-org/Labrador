#pragma once

// --auto-qa's UI phase: tests that drive the running app the way a user does, through
// its own input handling (keys fed to ImGui's input queue, dialog buttons activated as
// keyboard navigation would), and check what reaches the board. They run last, after the
// firmware round trip, because the firmware update test leaves the board for the run's
// board check to repair when the app cannot update it (docs/auto-qa.md).

#include "autoqa/Plan.h"
#include "autoqa/Report.h"

#include <functional>
#include <string>
#include <vector>

class App;

namespace autoqa
{
// One step of a UI test. A frame step is called once a frame, at the end of the app's
// frame, until it returns true; one that has not returned true after timeout_s fails the
// test. A worker step (worker set, frame empty) runs once on the auto-QA worker thread
// with the app's librador session set aside, while the app draws only its status screen.
struct UiStep
{
    std::string what; // what the step does or waits for: progress lines and timeouts name it
    double timeout_s = 0;
    std::function<bool(App&, TestContext&)> frame;
    std::function<void(TestContext&)> worker;
};

struct UiTest
{
    std::vector<UiStep> steps;
    // Run after the steps whether they passed or not. A cleanup step that fails is
    // recorded and the next one still runs.
    std::vector<UiStep> cleanup;
};

// The UI phase's tests (group ui) in order. Needs no window.
std::vector<TestSpec> uiTestSpecs();
// A fresh copy of the test with this id: its steps share state of their own.
UiTest makeUiTest(const std::string& id);
} // namespace autoqa
