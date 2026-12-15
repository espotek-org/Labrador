#include "autoqa/UiTests.h"

#include "app/App.h"
#include "autoqa/HwTests.h"
#include "autoqa/Png.h"

#include "SignalStats.h"
#include "librador.h"
#include "librador_platform.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace autoqa
{
namespace
{
// The app streams both inputs at this rate in its default scope mode.
constexpr double SAMPLE_RATE_HZ = 375000;
// The generators the run starts the app with (LABRADOR_SG1 and LABRADOR_SG2 in AutoQa.cpp):
// an 891 Hz sine of 2 V peak to peak on SG1 and a 557 Hz square of 1.5 V on SG2.
constexpr double SG1_HZ = 891, SG1_VPP = 2.0;
constexpr double SG2_HZ = 557, SG2_VPP = 1.5;
// These tests check that what the user did reached the board, not the generators' accuracy,
// which the hardware tests judge. So the limits are wide: the generator's timer rounding
// (at most 1.05 %) with room to spare, and the swing within 0.6 V of the request, which also
// holds the single-sample spikes a square's edges put on the inputs.
constexpr double FREQUENCY_TOLERANCE = 0.015;
constexpr double VPP_TOLERANCE_V = 0.6;
constexpr double CAPTURE_S = 0.1;
// The firmware dialog (App::drawFirmwarePopup) and its buttons.
const char* const FIRMWARE_DIALOG = "Flash Firmware";
// The gain steps the up and down keys move through (OSCControl::GainValues).
constexpr double GAINS[] = {0.5, 1, 2, 4, 8, 16, 32, 64};
constexpr int GAIN_COUNT = 8;

std::string text(double v)
{
    char s[32];
    std::snprintf(s, sizeof s, "%g", v);
    return s;
}

std::string version(unsigned v, unsigned variant)
{
    char s[40];
    std::snprintf(s, sizeof s, "0x%04x variant %u", v, variant);
    return s;
}

UiStep frameStep(const std::string& what, double timeout_s, std::function<bool(App&, TestContext&)> fn)
{
    return UiStep{what, timeout_s, std::move(fn), nullptr};
}

UiStep once(const std::string& what, std::function<void(App&, TestContext&)> fn)
{
    return frameStep(what, 5, [fn](App& app, TestContext& ctx) {
        fn(app, ctx);
        return true;
    });
}

UiStep waitFor(const std::string& what, double timeout_s, std::function<bool(App&)> condition)
{
    return frameStep(what, timeout_s, [condition](App& app, TestContext&) { return condition(app); });
}

UiStep holdFor(const std::string& what, double seconds)
{
    auto start = std::make_shared<double>(-1);
    return frameStep(what, seconds + 5, [start, seconds](App&, TestContext&) {
        if (*start < 0)
            *start = nowSeconds();
        return nowSeconds() - *start >= seconds;
    });
}

UiStep workerStep(const std::string& what, std::function<void(TestContext&)> fn)
{
    return UiStep{what, 0, nullptr, std::move(fn)};
}

// A key pressed and released, through ImGui's input queue as the platform backend feeds it:
// the app sees it from the next frame, in the same handlers a user's key press reaches.
void pressKey(ImGuiKey key)
{
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(key, true);
    io.AddKeyEvent(key, false);
}

bool dialogOpen(const char* dialog)
{
    const ImGuiWindow* w = ImGui::FindWindowByName(dialog);
    return w && w->Active;
}

// Presses a button of an open dialog the way keyboard navigation does: the button's own
// code sees it pressed in the next frame. Labels are the buttons' full ImGui labels.
void pressButton(const char* dialog, const char* label)
{
    const ImGuiWindow* w = ImGui::FindWindowByName(dialog);
    if (!w || !w->Active)
        throw std::runtime_error(std::string("the dialog \"") + dialog + "\" is not open to press \"" + label + "\" in");
    ImGui::ActivateItemByID(ImGui::GetIDWithSeed(label, nullptr, w->ID));
}

bool streaming(App& app)
{
    return app.isConnected() && librador_iso_thread_is_active();
}

uint64_t framesLostOrCorrupt()
{
    uint64_t ok = 0, bad = 0, dropped = 0, unvalidated = 0;
    librador_get_frame_stats(&ok, &bad, &dropped, &unvalidated);
    return bad + dropped;
}

// The last `seconds` of input `ch` from the app's own session.
std::vector<double> appSamples(int ch, double seconds)
{
    const std::vector<double>* data = librador_get_analog_data_by_rate(ch, seconds, SAMPLE_RATE_HZ, 0, 0);
    if (!data || data->empty())
        throw std::runtime_error("librador returned no samples for CH" + std::to_string(ch));
    return *data;
}

// The app on its desktop layout with the board streaming: where each test starts.
std::vector<UiStep> desktopStreaming()
{
    return {
        once("show the desktop layout",
             [](App& app, TestContext&) {
                 app.setLayoutMode(App::LayoutMode::Desktop);
                 app.setThemeId("classic-dark");
                 app.setFontScale(1.0f);
                 app.setWindowSize(1280, 720);
                 app.showSidePanelPage(0);
             }),
        waitFor("the board streaming in the app", 20, streaming),
        holdFor("the stream settling", 1.5),
    };
}

// Both inputs over the last CAPTURE_S in the app's session, judged against the generators
// the run started it with, and no USB frame lost or corrupt while they arrived.
std::vector<UiStep> measureGenerators(const std::string& when)
{
    auto lost_before = std::make_shared<uint64_t>(0);
    return {
        once("count the USB frames lost so far", [lost_before](App&, TestContext&) { *lost_before = framesLostOrCorrupt(); }),
        holdFor("a fresh window of samples", CAPTURE_S + 0.15),
        once("measure both inputs " + when,
             [lost_before, when](App&, TestContext& ctx) {
                 const double gain = librador_get_oscilloscope_gain();
                 const double lsb = scopeLsbVolts(gain);
                 const std::vector<double> v1 = appSamples(1, CAPTURE_S), v2 = appSamples(2, CAPTURE_S);
                 // Kept with the results: a failed swing or frequency can only be explained
                 // from the samples it was judged on.
                 std::string name = when;
                 std::replace(name.begin(), name.end(), ' ', '_');
                 const std::string csv = ctx.file("captures", "ui_" + name + ".csv");
                 {
                     std::ofstream out(ctx.absolute(csv), std::ios::binary | std::ios::trunc);
                     out << "sample,ch1_V,ch2_V\n";
                     for (size_t i = 0; i < std::min(v1.size(), v2.size()); i++)
                         out << i << ',' << v1[i] << ',' << v2[i] << '\n';
                     if (!out)
                         throw std::runtime_error("writing " + csv + " failed");
                 }
                 ctx.artifact(csv, "csv", when + ": both inputs, newest sample first as librador returns them, gain " +
                                              text(gain) + "x");
                 const ChannelStats ch1 = analyseChannel(v1, SAMPLE_RATE_HZ, lsb);
                 const ChannelStats ch2 = analyseChannel(v2, SAMPLE_RATE_HZ, lsb);
                 ctx.measure(when + ": USB frames lost or corrupt while the samples arrived", "",
                             static_cast<double>(framesLostOrCorrupt() - *lost_before), 0, std::nullopt, 0);
                 const struct
                 {
                     const char* name;
                     const ChannelStats& s;
                     double hz, vpp;
                 } inputs[] = {{"CH1 (SG1)", ch1, SG1_HZ, SG1_VPP}, {"CH2 (SG2)", ch2, SG2_HZ, SG2_VPP}};
                 for (const auto& in : inputs)
                 {
                     const std::string n = when + ": " + in.name;
                     ctx.measure(n + " periodic (1: yes)", "", in.s.periodic ? 1 : 0, 1, 1, 1);
                     ctx.measure(n + " frequency", "Hz", in.s.periodic ? in.s.frequency_hz : 0, in.hz,
                                 in.hz * (1 - FREQUENCY_TOLERANCE), in.hz * (1 + FREQUENCY_TOLERANCE));
                     ctx.measure(n + " peak to peak", "V", in.s.vpp, in.vpp, in.vpp - VPP_TOLERANCE_V,
                                 in.vpp + VPP_TOLERANCE_V);
                 }
             }),
    };
}

std::vector<UiStep> concat(std::vector<UiStep> a, const std::vector<UiStep>& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// Waits up to 2 s for both inputs' capture to be `paused`; on a timeout the failure says
// what each input's pause is and which ImGui item held the keyboard, so a missed key press
// tells whether the key reached the app's shortcut handler.
UiStep waitForPaused(const std::string& what, bool paused)
{
    constexpr double TIMEOUT_S = 2;
    auto start = std::make_shared<double>(-1);
    return frameStep(what, TIMEOUT_S + 5, [start, what, paused](App&, TestContext& ctx) {
        if (*start < 0)
            *start = nowSeconds();
        const bool ch1 = librador_get_paused(1), ch2 = librador_get_paused(2);
        if (ch1 == paused && ch2 == paused)
            return true;
        if (nowSeconds() - *start < TIMEOUT_S)
            return false;
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        char state[200];
        std::snprintf(state, sizeof state,
                      "CH1 paused %d, CH2 paused %d; ImGui active item 0x%08x, nav item 0x%08x in \"%s\", "
                      "%d popups open",
                      ch1, ch2, g.ActiveId, g.NavId, g.NavWindow ? g.NavWindow->Name : "no window",
                      g.OpenPopupStack.Size);
        ctx.fail("timed out after 2 s waiting for " + what + " (" + state + ")");
    });
}

// --- the tests -----------------------------------------------------------------

// Space stops the scope (the board's capture pause) and starts it again.
UiTest spacePausesScope()
{
    auto frozen = std::make_shared<std::vector<double>>();
    const auto changed = [frozen]() {
        const std::vector<double> now = appSamples(1, 0.02);
        size_t n = 0;
        for (size_t i = 0; i < std::min(now.size(), frozen->size()); i++)
            n += now[i] != (*frozen)[i];
        return static_cast<double>(n + (now.size() > frozen->size() ? now.size() - frozen->size()
                                                                     : frozen->size() - now.size()));
    };
    UiTest t;
    t.steps = concat(desktopStreaming(), {
        once("press Space", [](App&, TestContext&) { pressKey(ImGuiKey_Space); }),
        waitForPaused("the capture paused on both inputs", true),
        once("keep the frozen trace", [frozen](App&, TestContext&) { *frozen = appSamples(1, 0.02); }),
        holdFor("half a second while paused", 0.5),
        once("compare the trace with the frozen one",
             [changed](App&, TestContext& ctx) {
                 ctx.measure("CH1 samples that changed while paused (of the last 20 ms)", "", changed(), 0, 0, 0);
             }),
        once("press Space again", [](App&, TestContext&) { pressKey(ImGuiKey_Space); }),
        waitForPaused("the capture running again on both inputs", false),
        holdFor("half a second running", 0.5),
        once("compare the trace with the frozen one",
             [changed](App&, TestContext& ctx) {
                 ctx.measure("CH1 samples that changed after running again (of the last 20 ms)", "", changed(),
                             std::nullopt, 1);
             }),
    });
    t.cleanup = {once("leave the scope running", [](App&, TestContext&) {
        if (librador_get_paused(1))
            pressKey(ImGuiKey_Space);
    })};
    return t;
}

// Esc resets the USB connection; the app reconnects by itself with both generators still on.
UiTest escReconnects()
{
    auto went_offline = std::make_shared<bool>(false);
    UiTest t;
    t.steps = concat(desktopStreaming(), {
        once("press Esc", [](App&, TestContext&) { pressKey(ImGuiKey_Escape); }),
        frameStep("the reset taking the board offline", 3,
                  [went_offline](App&, TestContext&) {
                      *went_offline = *went_offline || !librador_is_connected();
                      return *went_offline;
                  }),
        waitFor("the app connected and streaming again", 15, streaming),
        holdFor("the stream settling", 1.5),
    });
    t.steps = concat(t.steps, measureGenerators("after the reset"));
    return t;
}

// The up and down keys step the scope's hardware gain and stop at either end.
UiTest gainKeys()
{
    // Presses `key` once a frame, n times, then waits for the board's gain to be `gain`.
    const auto press = [](const char* name, ImGuiKey key, int n, double gain) {
        auto done = std::make_shared<int>(0);
        return std::vector<UiStep>{
            frameStep("press " + std::string(name) + " " + std::to_string(n) + " times", 5,
                      [done, key, n](App&, TestContext&) {
                          pressKey(key);
                          return ++*done >= n;
                      }),
            frameStep("the board's scope gain at " + text(gain), 3,
                      [gain](App&, TestContext&) { return librador_get_oscilloscope_gain() == gain; }),
            once("record the gain",
                 [name, n, gain](App&, TestContext& ctx) {
                     ctx.measure("board's scope gain after " + std::string(name) + " x" + std::to_string(n), "x",
                                 librador_get_oscilloscope_gain(), gain, gain, gain);
                 }),
        };
    };
    UiTest t;
    // Down from wherever it is to the bottom, all the way up, and back to 4x.
    t.steps = desktopStreaming();
    t.steps = concat(t.steps, press("Down", ImGuiKey_DownArrow, GAIN_COUNT, GAINS[0]));
    t.steps = concat(t.steps, press("Up", ImGuiKey_UpArrow, GAIN_COUNT, GAINS[GAIN_COUNT - 1]));
    t.steps = concat(t.steps, press("Down", ImGuiKey_DownArrow, 4, GAINS[3]));
    t.steps = concat(t.steps, {holdFor("the stream settling at the new gain", 0.5)});
    t.steps = concat(t.steps, measureGenerators("at 4x set by the keys"));
    return t;
}

// #507: the app finds a board on old firmware, the user accepts the update in its dialog,
// and the app flashes the bundled firmware and streams from it again; with `generators`,
// both generators are then still making what the app shows them making.
UiTest firmwareUpdateDialog(bool generators)
{
    UiTest t;
    t.steps = concat(desktopStreaming(), {
        // The app meets the board on 0x0007 as a newly plugged-in board: its USB is off
        // while the board is flashed, and the frontend sees it disconnected first (it
        // reads the board's stored calibration when a board connects).
        once("switch the app's USB off", [](App& app, TestContext&) { app.disableUsb(); }),
        holdFor("the app drawing without a board", 0.5),
        workerStep("take the board down to firmware 0x0007", [](TestContext& ctx) { flashFirmware0007(ctx); }),
        once("switch the app's USB on, as when the board is plugged in", [](App& app, TestContext&) { app.enableUsb(); }),
        waitFor("the app's firmware dialog for the board on 0x0007", 20,
                [](App&) { return dialogOpen(FIRMWARE_DIALOG); }),
        holdFor("the dialog open while the user reads it", 3),
        once("press Yes",
             [](App&, TestContext& ctx) {
                 ctx.measure("librador connected to the board when Yes is pressed (1: yes; the update "
                             "can send only a connected board to its bootloader)",
                             "", librador_is_connected() ? 1 : 0, 1, 1, 1);
                 pressButton(FIRMWARE_DIALOG, " Yes ");
             }),
        waitFor("the flash starting", 5, [](App& app) { return app.isFlashing(); }),
        waitFor("the flash finishing", 150, [](App& app) { return !app.isFlashing() && app.flashFinished(); }),
        once("read the dialog's result and press OK",
             [](App& app, TestContext& ctx) {
                 ctx.measure("update result in the dialog (0: updated and connected)", "", app.flashResult(), 0, 0, 0);
                 if (app.flashResult() != 0)
                     ctx.fail("the firmware dialog's update failed with code " + std::to_string(app.flashResult()) +
                              " (see the app's log: -1 is \"Board never appeared in bootloader mode\")");
                 pressButton(FIRMWARE_DIALOG, " OK ");
             }),
        waitFor("the dialog closed", 5, [](App&) { return !dialogOpen(FIRMWARE_DIALOG); }),
        waitFor("the app connected and streaming again", 20, streaming),
        once("read the board's firmware",
             [](App&, TestContext& ctx) {
                 ctx.measureText("firmware after the update",
                                 version(librador_get_device_firmware_version(), librador_get_device_firmware_variant()),
                                 version(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT));
             }),
    });
    if (generators)
    {
        t.steps.push_back(holdFor("the stream settling", 1.5));
        t.steps = concat(t.steps, measureGenerators("after the update"));
    }
    t.cleanup = {
        once("switch the app's USB on", [](App& app, TestContext&) { app.enableUsb(); }),
        waitFor("any flash the dialog started to finish", 180, [](App& app) { return !app.isFlashing(); }),
        frameStep("the firmware dialog closed", 5,
                  [](App& app, TestContext&) {
                      if (!dialogOpen(FIRMWARE_DIALOG))
                          return true;
                      pressButton(FIRMWARE_DIALOG, app.flashFinished() ? " OK " : " Cancel ");
                      return false;
                  }),
        workerStep("leave the board on the bundled firmware", [](TestContext& ctx) { leaveBoardOnBundledFirmware(ctx); }),
    };
    return t;
}

// The window as the app draws it, saved with the test's results: one step asks for the
// capture and the next takes it, since a frame is captured after it has been rendered.
std::vector<UiStep> screenshot(const std::string& name, const std::string& caption)
{
    return {
        once("ask for a capture of the window", [](App& app, TestContext&) { app.requestFrameCapture(); }),
        frameStep("the capture of the window", 5,
                  [name, caption](App& app, TestContext& ctx) {
                      int w = 0, h = 0;
                      std::vector<unsigned char> rgb;
                      if (!app.takeFrameCapture(&w, &h, &rgb))
                          return false;
                      const std::string png = ctx.file("screenshots", name + ".png");
                      writePngRgb(ctx.absolute(png), w, h, rgb);
                      ctx.artifact(png, "png", caption);
                      return true;
                  }),
    };
}

// #507: the user cancels the update dialog of a board on old firmware. The app must go on
// showing that board as one that needs an update, leave it alone, and still offer Device >
// Reflash firmware, which then updates it. (With the app connected only to boards on the
// bundled firmware, such a board was shown as absent and the menu item was disabled.)
UiTest firmwareReflashAfterCancel()
{
    UiTest t;
    t.steps = concat(desktopStreaming(), {
        once("switch the app's USB off", [](App& app, TestContext&) { app.disableUsb(); }),
        holdFor("the app drawing without a board", 0.5),
        workerStep("take the board down to firmware 0x0007", [](TestContext& ctx) { flashFirmware0007(ctx); }),
        once("switch the app's USB on, as when the board is plugged in", [](App& app, TestContext&) { app.enableUsb(); }),
        waitFor("the app's firmware dialog for the board on 0x0007", 20,
                [](App&) { return dialogOpen(FIRMWARE_DIALOG); }),
        holdFor("the dialog open while the user reads it", 1),
        once("press Cancel", [](App&, TestContext&) { pressButton(FIRMWARE_DIALOG, " Cancel "); }),
        waitFor("the dialog closed", 5, [](App&) { return !dialogOpen(FIRMWARE_DIALOG); }),
        // Long enough for a request the board's old firmware would stall to have dropped
        // librador's connection, which is how #507 lost the board.
        holdFor("the app left with the board it was told not to update", 5),
        once("read what the app makes of the board",
             [](App& app, TestContext& ctx) {
                 ctx.measure("the app shows the board as needing a firmware update (1: yes)", "",
                             app.boardNeedsFirmware() ? 1 : 0, 1, 1, 1);
                 ctx.measure("the instruments are connected to the board (0: no)", "", app.isConnected() ? 1 : 0, 0, 0, 0);
                 ctx.measure("librador still holds the board 5 s after Cancel (1: yes)", "",
                             librador_is_connected() ? 1 : 0, 1, 1, 1);
                 ctx.measureText("firmware the app reads from the board",
                                 version(librador_get_device_firmware_version(), librador_get_device_firmware_variant()),
                                 version(7, 2));
                 ctx.measure("Device > Reflash firmware is offered (1: yes)", "", app.canReflashFirmware() ? 1 : 0, 1, 1,
                             1);
             }),
    });
    t.steps = concat(t.steps, screenshot("ui.firmware.reflash_after_cancel.needs_update",
                                         "The desktop layout with a board on firmware 0x0007 whose update was cancelled"));
    t.steps = concat(t.steps, {
        // What Device > Reflash firmware does when it is chosen (it is drawn enabled by
        // App::canReflashFirmware(), measured above).
        once("choose Device > Reflash firmware",
             [](App& app, TestContext& ctx) {
                 if (!app.canReflashFirmware())
                     ctx.fail("Device > Reflash firmware is disabled for the board on 0x0007");
                 app.requestFirmwareReflash();
             }),
        waitFor("the firmware dialog opened from the menu", 5, [](App&) { return dialogOpen(FIRMWARE_DIALOG); }),
        holdFor("the dialog open while the user reads it", 1),
        once("press Yes", [](App&, TestContext&) { pressButton(FIRMWARE_DIALOG, " Yes "); }),
        waitFor("the flash starting", 5, [](App& app) { return app.isFlashing(); }),
        waitFor("the flash finishing", 150, [](App& app) { return !app.isFlashing() && app.flashFinished(); }),
        once("read the dialog's result and press OK",
             [](App& app, TestContext& ctx) {
                 ctx.measure("update result in the dialog (0: updated and connected)", "", app.flashResult(), 0, 0, 0);
                 if (app.flashResult() != 0)
                     ctx.fail("the firmware dialog's update failed with code " + std::to_string(app.flashResult()));
                 pressButton(FIRMWARE_DIALOG, " OK ");
             }),
        waitFor("the dialog closed", 5, [](App&) { return !dialogOpen(FIRMWARE_DIALOG); }),
        waitFor("the app connected and streaming again", 20, streaming),
        once("read the board's firmware",
             [](App& app, TestContext& ctx) {
                 ctx.measureText("firmware after the update",
                                 version(librador_get_device_firmware_version(), librador_get_device_firmware_variant()),
                                 version(EXPECTED_FIRMWARE_VERSION, DEFINED_EXPECTED_VARIANT));
                 ctx.measure("the app still shows the board as needing an update (0: no)", "",
                             app.boardNeedsFirmware() ? 1 : 0, 0, 0, 0);
             }),
        holdFor("the stream settling", 1.5),
    });
    t.steps = concat(t.steps, measureGenerators("after the reflash"));
    t.cleanup = {
        once("switch the app's USB on", [](App& app, TestContext&) { app.enableUsb(); }),
        waitFor("any flash the dialog started to finish", 180, [](App& app) { return !app.isFlashing(); }),
        frameStep("the firmware dialog closed", 5,
                  [](App& app, TestContext&) {
                      if (!dialogOpen(FIRMWARE_DIALOG))
                          return true;
                      pressButton(FIRMWARE_DIALOG, app.flashFinished() ? " OK " : " Cancel ");
                      return false;
                  }),
        workerStep("leave the board on the bundled firmware", [](TestContext& ctx) { leaveBoardOnBundledFirmware(ctx); }),
    };
    return t;
}

struct UiTestDef
{
    TestSpec spec;
    std::function<UiTest()> make;
};

std::vector<UiTestDef> definitions()
{
    const std::vector<std::string> board = {"board"};
    // Space first: keyboard navigation is on, and once an arrow key has given an item the
    // navigation focus, Space would also press that item.
    return {
        {{"ui.keys.space_pauses_scope", "ui", "Space stops the scope's capture on the board and starts it again",
          board, {}},
         spacePausesScope},
        {{"ui.keys.esc_reconnects", "ui",
          "Esc resets the USB connection and the app reconnects with both generators still running", board, {}},
         escReconnects},
        {{"ui.keys.gain_up_down", "ui",
          "The up and down keys step the board's scope gain through every step and stop at either end", board, {}},
         gainKeys},
        {{"ui.firmware.update_dialog_from_0x0007", "ui",
          "On a board running firmware 0x0007 the app's dialog updates it to the bundled firmware and streams "
          "again (#507)",
          board, {}},
         [] { return firmwareUpdateDialog(false); }},
        {{"ui.firmware.generators_after_update", "ui",
          "After the app's dialog has updated a board from firmware 0x0007, both generators make what the app "
          "shows them making",
          board, {}},
         [] { return firmwareUpdateDialog(true); }},
        {{"ui.firmware.reflash_after_cancel", "ui",
          "A board on firmware 0x0007 whose update dialog was cancelled is shown as needing an update, is left "
          "alone, and is updated by Device > Reflash firmware (#507)",
          board, {}},
         firmwareReflashAfterCancel},
    };
}
} // namespace

std::vector<TestSpec> uiTestSpecs()
{
    std::vector<TestSpec> specs;
    for (const UiTestDef& d : definitions())
        specs.push_back(d.spec);
    return specs;
}

UiTest makeUiTest(const std::string& id)
{
    for (const UiTestDef& d : definitions())
        if (d.spec.id == id)
            return d.make();
    throw std::logic_error("the plan holds " + id + ", which is not a UI test");
}
} // namespace autoqa
