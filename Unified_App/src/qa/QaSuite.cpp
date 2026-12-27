// Dear ImGui Test Engine integration + the registered test suite.
// Compiled into every build but empty unless LABRADOR_QA is defined (the
// app target globs src/*.cpp unconditionally).
#ifdef LABRADOR_QA

#include "qa/QaSuite.h"

#include "imgui.h"
#include "imgui_internal.h" // IM_PI, ImMin/ImMax
#include "imgui_te_context.h"
#include "imgui_te_engine.h"
#include "imgui_te_ui.h"
#include "app/App.h"
#include "app/FrameCache.h"
#include "app/RateBetaPopup.h"
#include "librador.h"
#include "instruments/util.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
// winbase.h (through libusb.h) defines Yield() as an empty macro, which
// swallows every ImGuiTestContext::Yield(n) below.
#undef Yield
#else
#include <sys/stat.h>
#endif

static ImGuiTestEngine* g_engine = nullptr;
static bool g_headless = false;

// Prediction-QA: a test sets the pending capture path; the render loop dumps
// the next frame to it and clears it (single-shot). Same thread hand-off model
// as the rest of the engine's coroutine/main-loop interplay.
static std::string g_capture_path;
void QaRequestFrameDump(const char* path) { g_capture_path = path ? path : ""; }
const char* QaConsumeFrameDump()
{
    if (g_capture_path.empty())
        return nullptr;
    static std::string taken;
    taken.swap(g_capture_path);
    g_capture_path.clear();
    return taken.c_str();
}

// ---- The test suite ---------------------------------------------------------
// Conventions: tests drive the DESKTOP layout (main() forces it for --qa) and
// interact through the UI like a user would — click by label path, verify
// through menu checkmarks / item existence. Hardware ("hw/") tests talk to
// librador directly and expect the loopback harness: SG1->OSC1, SG2->OSC2.

// Test prologue: everything lives inside "Main Window"; close any popup a
// previous (possibly failed) test left open so item searches see the world.
static void SetMainRef(ImGuiTestContext* ctx)
{
    ctx->PopupCloseAll();
    ctx->SetRef("Main Window");
}

// Park the simulated mouse over the plot area (the app is one fullscreen
// window, so the engine's MouseMoveToVoid has no empty space to use).
static void ParkMouse(ImGuiTestContext* ctx)
{
    ImGuiWindow* window = ctx->GetWindowByRef("//Main Window");
    if (window != nullptr)
    {
        const ImRect r = window->Rect();
        ctx->MouseMoveToPos(ImVec2(r.Min.x + r.GetWidth() * 0.3f,
            r.Min.y + r.GetHeight() * 0.5f));
    }
}

// The app's toggles (ToggleSwitch, toolbar buttons, run/stop) report their
// state through ImGuiItemStatusFlags_Checked, like a checkbox would.
static bool ItemChecked(ImGuiTestContext* ctx, const char* path)
{
    ImGuiTestItemInfo info = ctx->ItemInfo(path);
    return (info.ID != 0) && (info.StatusFlags & ImGuiItemStatusFlags_Checked) != 0;
}

// The side panel toggle lives at the toolbar's right edge; its label flips.
static void EnsureSidePanelVisible(ImGuiTestContext* ctx)
{
    if (ctx->ItemExists("**/Show Panel##tb"))
        ctx->ItemClick("**/Show Panel##tb");
    IM_CHECK_SILENT(ctx->ItemExists("**/Hide Panel##tb"));
}

// ImGui keeps every window it ever saw registered, so a bare GetWindowByRef
// happily returns the desktop's stale "Main Window" while the mobile layout
// is on screen (and clicks under it then go nowhere).
static ImGuiWindow* QaActiveWindow(ImGuiTestContext* ctx, const char* ref)
{
    ImGuiWindow* w = ctx->GetWindowByRef(ref);
    return (w != nullptr && w->WasActive) ? w : nullptr;
}

static void RegisterGuiTests(ImGuiTestEngine* e)
{
    ImGuiTest* t = nullptr;

    t = IM_REGISTER_TEST(e, "gui", "acquisition_watchdog");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        // Phase-locked starts can match forever, even with real conversions.
        // Use the same before/after counts in every frame.
        for (uint8_t marker : {AIO_HDR_MAGIC1_BULK, AIO_HDR_MAGIC1_META})
        {
            AcquisitionWatchdog watchdog;
            const uint8_t moving = marker | aio_dma_status(2, 297, 298, 206, 207);
            const uint8_t stuck = marker | aio_dma_status(2, 297, 298, 206, 298);
            IM_CHECK_EQ(moving, marker);
            IM_CHECK_EQ(stuck, marker | AIO_DMA_IDLE);
            IM_CHECK(aio_header_matches(stuck, marker));
            IM_CHECK(!aio_header_matches(stuck ^ 1, marker));
            for (int i = 0; i < 3000; ++i)
                watchdog.observe(moving);
            IM_CHECK(!watchdog.stalled());
            for (int i = 0; i < 1999; ++i)
                watchdog.observe(stuck);
            IM_CHECK(!watchdog.stalled());
            watchdog.observe(moving);
            watchdog.observe(stuck);
            IM_CHECK(!watchdog.stalled());
            for (int i = 1; i < 2000; ++i)
                watchdog.observe(stuck);
            IM_CHECK(watchdog.stalled());
            watchdog.reset();
            IM_CHECK(!watchdog.stalled());
        }
        for (unsigned mode : {0, 3, 6, 7})
            IM_CHECK_EQ(aio_dma_status(mode, 10, 0, 730, 0), 0); // wrap, CH3 unused
        for (unsigned mode : {1, 2, 4})
            IM_CHECK_EQ(aio_dma_status(mode, 10, 20, 9, 20), AIO_DMA_IDLE);
        IM_CHECK_EQ(aio_dma_status(2, 10, 20, 10, 19), AIO_DMA_IDLE);
        IM_CHECK_EQ(aio_dma_status(0, 10, 0, 10, 0), AIO_DMA_IDLE);
    };

    t = IM_REGISTER_TEST(e, "gui", "frame_cache");
    t->TestFunc = [](ImGuiTestContext*) {
        // What is drawn for a frame, with and without a graphics stack that
        // says how old its buffer is. A frame that changed must never be
        // skipped: the window would stand still, and no capture would show
        // it, because a frame that is read back is drawn whole.
        using Action = FrameCache::Action;
        int age = 1;
        auto plan = [&](FrameCache& cache, bool track_partial, float x) {
            ImDrawList list(ImGui::GetDrawListSharedData());
            list._ResetForNewFrame();
            list.PushTexture(ImGui::GetIO().Fonts->TexRef);
            list.PushClipRect(ImVec2(0, 0), ImVec2(800, 600));
            list.AddRectFilled(ImVec2(x, 100), ImVec2(x + 20, 120), IM_COL32_WHITE);
            ImDrawData data;
            data.DisplaySize = ImVec2(800, 600);
            data.FramebufferScale = ImVec2(1, 1);
            data.AddDrawList(&list);
            const FrameCache::Plan p = cache.plan(&data, 800, 600, ImVec4(0, 0, 0, 1), false, track_partial,
                [](void* a) { return *static_cast<int*>(a); }, &age);
            if (p.action != Action::Skip)
                cache.commitPresent(p.frame_dirty);
            return p;
        };
        for (bool track_partial : {false, true})
        {
            FrameCache cache;
            age = 1;
            IM_CHECK(plan(cache, track_partial, 100).action == Action::Full); // the first
            IM_CHECK(plan(cache, track_partial, 100).action == Action::Skip); // the same again
            FrameCache::Plan p = plan(cache, track_partial, 300);
            IM_CHECK(p.action == (track_partial ? Action::Partial : Action::Full));
            // where it was and where it is now
            IM_CHECK(p.draw_dirty.x0 <= 100 && p.draw_dirty.x1 >= 320 && p.draw_dirty.y0 <= 100 && p.draw_dirty.y1 >= 120);
            age = 2; // the buffer from before the last frame: that one's changes too
            p = plan(cache, track_partial, 310);
            IM_CHECK(p.action == (track_partial ? Action::Partial : Action::Full));
            IM_CHECK(p.draw_dirty.x0 <= 100 && p.draw_dirty.x1 >= 330);
            age = 0; // unknown
            IM_CHECK(plan(cache, track_partial, 400).action == Action::Full);
            cache.invalidate();
            IM_CHECK(plan(cache, track_partial, 400).action == Action::Full); // the same, but uncovered
        }
    };

    // Diagnostic: dump live window names (run with --qa=dbg when a window
    // path in another test stops resolving).
    t = IM_REGISTER_TEST(e, "dbg", "windows");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        for (ImGuiWindow* w : ctx->UiContext->Windows)
            if (w->WasActive)
                ctx->LogInfo("window: '%s'", w->Name);
    };

    // Every side-panel page opens and shows a known control.
    t = IM_REGISTER_TEST(e, "gui", "side_panel_pages");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        // probe_window != null: ID-only ("##...") probes need an exact window
        // path — the engine's "**/" wildcard matches by visible label only.
        struct Page { const char* rail; const char* probe; const char* probe_window; };
        const Page pages[] = {
            { "Scope", "##scope_panel_run", "//Main Window/##sidepanel/Scope" },
            { "Signals", "**/Signal Generator 1", nullptr },
            { "PSU", "##voltage", "//Main Window/##sidepanel/PSU" },
            { "Meter", "**/Switch to multimeter mode", nullptr },
            { "Logic", "**/UART TX", nullptr },
            { "DAQ", "**/Record to File", nullptr },
            { "Analysis", "**/Spectrum Analyser", nullptr },
        };
        // Make sure the side panel is visible first (a rail click on the
        // already-active page collapses it).
        EnsureSidePanelVisible(ctx);
        for (const Page& page : pages)
        {
            // Via the View menu: a rail click on the already-active page
            // deliberately collapses the panel, which isn't wanted here.
            ctx->MenuClick(ImGuiTestRef(
                (std::string("View/Side Panel Page/") + page.rail).c_str()));
            ctx->Yield(2);
            if (page.probe_window != nullptr)
            {
                ImGuiTestItemInfo w = ctx->WindowInfo(page.probe_window);
                IM_CHECK(w.Window != nullptr);
                IM_CHECK(ctx->ItemExists(ctx->GetID(page.probe, w.Window->ID)));
            }
            else
            {
                IM_CHECK(ctx->ItemExists(page.probe));
            }
        }
        ctx->MenuClick("View/Side Panel Page/Scope"); // back to the default
    };

    // Toolbar run/stop button (reports its state via the Checked flag).
    t = IM_REGISTER_TEST(e, "gui", "run_stop");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        const bool was_running = ItemChecked(ctx, "**/###runstop");
        ctx->ItemClick("**/###runstop");
        ctx->Yield(2); // status flags update on the next submitted frame
        IM_CHECK(ItemChecked(ctx, "**/###runstop") == !was_running);
        ctx->ItemClick("**/###runstop");
        ctx->Yield(2);
        IM_CHECK(ItemChecked(ctx, "**/###runstop") == was_running);
    };

    // Toolbar cursor toggles.
    t = IM_REGISTER_TEST(e, "gui", "cursors");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        for (const char* which : { "**/Cursor 1##toolbar", "**/Cursor 2##toolbar" })
        {
            const bool was_on = ItemChecked(ctx, which);
            ctx->ItemClick(which);
            ctx->Yield(2);
            IM_CHECK(ItemChecked(ctx, which) == !was_on);
            ctx->ItemClick(which);
            ctx->Yield(2);
            IM_CHECK(ItemChecked(ctx, which) == was_on);
        }
    };

    // Hide/show the side panel from the toolbar (labels flip, IDs differ).
    t = IM_REGISTER_TEST(e, "gui", "panel_hide_show");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        EnsureSidePanelVisible(ctx);
        ctx->ItemClick("**/Hide Panel##tb");
        IM_CHECK(ctx->ItemExists("**/Show Panel##tb"));
        ctx->ItemClick("**/Show Panel##tb");
        IM_CHECK(ctx->ItemExists("**/Hide Panel##tb"));
    };

    // Cycle every theme (and a couple of text sizes) without crashing, and
    // land back on the defaults.
    t = IM_REGISTER_TEST(e, "gui", "themes_and_text_size");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        const char* themes[] = { "Classic Light", "Phosphor Retro",
            "Phosphor Modern", "Amber Retro", "Amber Modern", "Vector Retro",
            "Vector Modern", "Classic Dark" };
        for (const char* theme : themes)
        {
            ctx->MenuClick(
                ImGuiTestRef((std::string("View/Theme/") + theme).c_str()));
            // Theme switches can swap the font: park the mouse and let the
            // whole layout settle before the next hover chain starts.
            ParkMouse(ctx);
            ctx->Yield(8);
        }
        ctx->MenuClick("View/Text Size/Extra Large");
        ctx->Yield(3);
        ctx->MenuClick("View/Text Size/Normal");
        ctx->Yield(3);
    };

    // Inputs mode combo drives the device mode and the Meter page follows.
    t = IM_REGISTER_TEST(e, "gui", "inputs_mode_multimeter");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
        IM_CHECK(toolbar.Window != nullptr);
        ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
        ctx->ItemClick("//##Combo_00/Multimeter (CH1)");
        ctx->ItemClick("**/rail/Meter");
        ctx->Yield(2);
        ImGuiTestItemInfo meter = ctx->WindowInfo("//Main Window/##sidepanel/Meter");
        IM_CHECK(meter.Window != nullptr);
        IM_CHECK(ctx->ItemExists(ctx->GetID("##mm_mode", meter.Window->ID)));
        ctx->ItemClick("**/Leave multimeter mode");
        ctx->Yield(2);
        IM_CHECK(ctx->ItemExists("**/Switch to multimeter mode"));
        ctx->ItemClick("**/rail/Scope");
    };

    // Device > Sample rate sets the rate tier, librador is told, the fast
    // mode is named with the tier's rate, and a new tier releases a pause
    // (the record it froze was taken at the old rates).
    t = IM_REGISTER_TEST(e, "gui", "rate_tier_menu");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        IM_CHECK(App::running() != nullptr);
        InstrumentState& state = App::running()->state();
        const InstrumentState before = state;
        ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
        IM_CHECK(toolbar.Window != nullptr);

        struct Tier { RateTier tier; const char* menu; const char* fast_mode; double scope_rate; double fast_rate; };
        // A '/' in a label is written "\\/" in a test path.
        const Tier tiers[] = {
            { RateTier::Tier500, "Device/Sample rate/500 kSa\\/s", "//##Combo_00/CH1 oscilloscope, 500 kSps", 250e3, 500e3 },
            { RateTier::Tier1000, "Device/Sample rate/1 MSa\\/s (beta)", "//##Combo_00/CH1 oscilloscope, 1 MSps", 500e3, 1e6 },
            { RateTier::Tier750, "Device/Sample rate/750 kSa\\/s", "//##Combo_00/CH1 oscilloscope, 750 kSps", 375e3, 750e3 },
        };
        for (const Tier& t : tiers)
        {
            // Paused in the app and in librador, as a board's frames would
            // leave it (Board::update sends the pause only to a board).
            state.setPaused(true);
            IM_CHECK_EQ(librador_set_paused(1, true), 0);
            IM_CHECK_EQ(librador_set_paused(2, true), 0);
            ctx->Yield(2);

            ctx->MenuClick(t.menu);
            ctx->Yield(3);
            IM_CHECK(state.rate_tier == t.tier);
            IM_CHECK_EQ(librador_get_rate_tier(), (int)t.tier);
            IM_CHECK_EQ(librador_get_scope_sample_rate(), t.scope_rate);
            IM_CHECK_EQ(librador_get_fast_sample_rate(), t.fast_rate);
            IM_CHECK(!state.paused());
            IM_CHECK(!librador_get_paused(1));
            IM_CHECK(!librador_get_paused(2));

            ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
            IM_CHECK(ctx->ItemExists(t.fast_mode));
            ctx->PopupCloseAll();
            SetMainRef(ctx);
        }
        state = before;
        ctx->Yield(3);
    };

    // The 1 MSa/s beta popup: staying leaves the tier alone, trying sets
    // tier 1000, and either closes it. QA runs never show it by themselves.
    t = IM_REGISTER_TEST(e, "gui", "rate_beta_popup");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        IM_CHECK(App::running() != nullptr);
        IM_CHECK(!App::running()->rateBetaPopupPending());
        InstrumentState& state = App::running()->state();
        const InstrumentState before = state;
        state.rate_tier = RateTier::Tier750;
        ctx->Yield(2);

        openRateBetaPopup();
        ctx->Yield(3);
        IM_CHECK(QaActiveWindow(ctx, "//###RateBetaPopup") != nullptr);
        ctx->ItemClick("//###RateBetaPopup/Stay on 750 kSa\\/s");
        ctx->Yield(3);
        IM_CHECK(QaActiveWindow(ctx, "//###RateBetaPopup") == nullptr);
        IM_CHECK(state.rate_tier == RateTier::Tier750);

        openRateBetaPopup();
        ctx->Yield(3);
        IM_CHECK(QaActiveWindow(ctx, "//###RateBetaPopup") != nullptr);
        ctx->ItemClick("//###RateBetaPopup/Try 1 MSa\\/s (beta)");
        ctx->Yield(3);
        IM_CHECK(QaActiveWindow(ctx, "//###RateBetaPopup") == nullptr);
        IM_CHECK(state.rate_tier == RateTier::Tier1000);
        IM_CHECK_EQ(librador_get_rate_tier(), (int)RateTier::Tier1000);

        state = before;
        ctx->Yield(3);
    };

    // Help > Report a problem: nothing can be sent without a description, a
    // description enables sending, and Cancel closes the dialog. The report
    // is never sent from here.
    t = IM_REGISTER_TEST(e, "gui", "report_problem_dialog");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        IM_CHECK(App::running() != nullptr);
        IM_CHECK(App::running()->issueReporter().state() == IssueReporter::State::Idle);
        ctx->MenuClick("Help/Report a problem");
        ctx->Yield(3);
        IM_CHECK(QaActiveWindow(ctx, "//###ReportProblemDialog") != nullptr);
        ctx->SetRef("//###ReportProblemDialog");

        const auto send_disabled = [ctx]() {
            const ImGuiTestItemInfo send = ctx->ItemInfo("Send report");
            IM_CHECK_RETV(send.ID != 0, true);
            return (send.ItemFlags & ImGuiItemFlags_Disabled) != 0;
        };
        IM_CHECK(send_disabled());
        ctx->ItemClick("##report_description");
        ctx->KeyChars("GUI test of the dialog; this report is not sent");
        ctx->Yield(2);
        IM_CHECK(!send_disabled());
        // Empty again, so the next time the dialog opens it starts clean.
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_A);
        ctx->KeyPress(ImGuiKey_Delete);
        ctx->Yield(2);
        IM_CHECK(send_disabled());

        ctx->ItemClick("Cancel");
        ctx->Yield(3);
        IM_CHECK(QaActiveWindow(ctx, "//###ReportProblemDialog") == nullptr);
        IM_CHECK(App::running()->issueReporter().state() == IssueReporter::State::Idle);
        SetMainRef(ctx);
    };

    // A report being sent can be hidden, stays hidden while it is on its way,
    // and comes back with its result.
    t = IM_REGISTER_TEST(e, "gui", "report_problem_hide");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        IM_CHECK(App::running() != nullptr);
        IssueReporter& reporter = App::running()->issueReporter();
        const auto is_open = [ctx] { return QaActiveWindow(ctx, "//###ReportProblemDialog") != nullptr; };
        for (const IssueReporter::State sending : { IssueReporter::State::Collecting, IssueReporter::State::Sending })
        {
            reporter.pretend(sending);
            ctx->MenuClick("Help/Report a problem");
            ctx->Yield(3);
            IM_CHECK(is_open());
            ctx->ItemClick("//###ReportProblemDialog/Hide");
            ctx->Yield(10);
            IM_CHECK(!is_open());
            reporter.pretend(IssueReporter::State::Failed);
            ctx->Yield(3);
            IM_CHECK(is_open());
            ctx->ItemClick("//###ReportProblemDialog/Close");
            ctx->Yield(10);
            IM_CHECK(!is_open());
            IM_CHECK(reporter.state() == IssueReporter::State::Idle);
        }
        SetMainRef(ctx);
    };

    // The repair dialog for a misconfigured board: Cancel closes it for good
    // while it waits for the board, and the rest of the app works again. USB is
    // off meanwhile, since a working board on the bus closes the dialog itself.
    t = IM_REGISTER_TEST(e, "gui", "misconfigured_board_dialog");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        App* app = App::running();
        IM_CHECK(app != nullptr);
        const auto is_open = [ctx] { return QaActiveWindow(ctx, "//Sorry to Interrupt!") != nullptr; };
        const bool usb = SDL_getenv("LABRADOR_NO_USB") == nullptr;
        app->disableUsb();
        app->openGobindarDialog();
        ctx->Yield(60);
        IM_CHECK(is_open());
        IM_CHECK(!app->isFlashing());
        ctx->ItemClick("//Sorry to Interrupt!/ Cancel ");
        ctx->Yield(60);
        IM_CHECK(!is_open());
        ctx->MenuClick("Help/Report a problem");
        ctx->Yield(3);
        ctx->ItemClick("//###ReportProblemDialog/Cancel");
        ctx->Yield(3);
        if (usb)
            app->enableUsb();
        SetMainRef(ctx);
    };

    // The update dialog, with a pretended state (QA runs have no updater): it
    // opens by itself once for each new build, "Later" closes it, and a failure
    // offers another try.
    t = IM_REGISTER_TEST(e, "gui", "update_dialog");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        IM_CHECK(App::running() != nullptr);
        Updater& updater = App::running()->updater();
        IM_CHECK(updater.status().phase == update::Phase::Disabled);
        const auto is_open = [ctx] { return QaActiveWindow(ctx, "//###UpdateDialog") != nullptr; };

        update::Status st;
        st.phase = update::Phase::Available;
        st.version = "2.0.999";
        st.commit = "a";
        updater.pretend(st);
        ctx->Yield(3);
        IM_CHECK(is_open());
        ctx->ItemClick("//###UpdateDialog/Later");
        ctx->Yield(5);
        IM_CHECK(!is_open());

        st.commit = "b";
        updater.pretend(st);
        ctx->Yield(3);
        IM_CHECK(is_open());
        for (const update::Phase phase : { update::Phase::Downloading, update::Phase::Installing })
        {
            st.phase = phase;
            updater.pretend(st);
            ctx->Yield(3);
            IM_CHECK(is_open());
        }
        st.phase = update::Phase::Failed;
        st.install_failed = true;
        st.error = "this is only a test";
        updater.pretend(st);
        ctx->Yield(3);
        IM_CHECK(ctx->ItemExists("//###UpdateDialog/Try again"));
        ctx->ItemClick("//###UpdateDialog/Close");
        ctx->Yield(3);
        IM_CHECK(!is_open());

        updater.pretend(update::Status{});
        ctx->Yield(3);
        SetMainRef(ctx);
    };
}

// ---- Interaction fuzz suite ---------------------------------------------------
// Crash-hunting tests: walk/mash every reachable interaction surface and rely
// on the crash handler to catch anything that dies. Two categories:
//   "fuzz"  (--qa=fuzz)  safe to run unattended with a board attached
//   "manual" (--qa=<name>) run individually and deliberately: they quit the
//           app, wedge the headless harness, or rewrite board calibration.
// Neither runs under plain --qa (see QaSetup: "all" maps to gui+hw).
// Blacklist: quit/reflash (hardware safety), native file dialogs (cannot be
// driven headlessly), external URLs, and sending a problem report (an upload).

#include "SDL3/SDL.h"

static bool FuzzBlacklisted(const char* label)
{
    static const char* bad[] = { "Quit", "Reflash", "CSV", "recording",
        "Replay", "Reset USB", "espotek", "GitHub", "Export", "Load",
        "Browse", "Start", "Send report" };
    if (label == nullptr)
        return false;
    for (const char* b : bad)
        if (ImStristr(label, nullptr, b, nullptr) != nullptr)
            return true;
    return false;
}

// Click that tolerates a missing item (returns false instead of failing the
// test) — the layout escape below probes for state-dependent buttons.
static bool QaClickOk(ImGuiTestContext* ctx, const char* ref)
{
    ctx->ItemClick(ImGuiTestRef(ref));
    if (!ctx->IsError())
        return true;
    ctx->TestOutput->Status = ImGuiTestStatus_Running;
    return false;
}

// Window lookup that ignores windows from layouts no longer rendering:
// Bring the app back to the desktop layout from whatever layout AND page the
// fuzz walks left it on. Deliberately UI-driven: the escape paths are the
// same ones a user has.
static void QaEscapeToDesktop(ImGuiTestContext* ctx)
{
    ctx->PopupCloseAll();

    // Mobile tile UI (window "MainWindow"): the escape tile sits under the
    // control tiles; if fuzz collapsed the panel, pop it open again via the
    // collapse chevron (label varies by orientation/state).
    if (QaActiveWindow(ctx, "//Main Window") == nullptr
        && QaActiveWindow(ctx, "//MainWindow") != nullptr)
    {
        ctx->SetRef("MainWindow");
        if (!QaClickOk(ctx, "**/Desktop layout"))
        {
            for (const char* chevron : { "**/ > ", "**/ < ", "**/ v ", "**/ ^ " })
                if (QaClickOk(ctx, chevron))
                    break;
            ctx->Yield(2);
            QaClickOk(ctx, "**/Desktop layout");
        }
        ctx->Yield(10);
        return;
    }

    if (QaActiveWindow(ctx, "//Main Window") == nullptr)
        return;
    ctx->SetRef("Main Window");
    ctx->MenuClick("View/Layout/Desktop");
    if (!ctx->IsError())
    {
        ctx->Yield(10);
        return;
    }
    ctx->TestOutput->Status = ImGuiTestStatus_Running;

    // Compact touch UI: no menu bar. Its Menu page has a Desktop button —
    // reachable directly (already on the Menu page), via the rail's MENU
    // button (scope screen), or via Back (widget pages return to the Menu).
    if (!QaClickOk(ctx, "**/Desktop"))
    {
        if (QaClickOk(ctx, "**/MENU") || QaClickOk(ctx, "**/Back"))
        {
            ctx->Yield(2);
            QaClickOk(ctx, "**/Desktop");
        }
    }
    ctx->Yield(10);
}

// Switch layout: escape to the desktop layout first (its View menu can reach
// every mode), then pick the target — so each hop starts from a known state
// no matter what the previous walk did.
static void QaSwitchLayout(ImGuiTestContext* ctx, const char* layout)
{
    QaEscapeToDesktop(ctx);
    if (QaActiveWindow(ctx, "//Main Window") == nullptr)
        return;
    ctx->SetRef("Main Window");
    ctx->MenuClick(ImGuiTestRef((std::string("View/Layout/") + layout).c_str()));
    if (ctx->IsError())
        ctx->TestOutput->Status = ImGuiTestStatus_Running;
    ctx->Yield(10);
}

// Click every gathered item under `parent` (skipping blacklisted labels),
// closing any popup each click opens.
static void FuzzClickAllUnder(ImGuiTestContext* ctx, ImGuiTestRef parent, int depth)
{
    ctx->PopupCloseAll();
    ImGuiTestItemList items;
    ctx->GatherItems(&items, parent, depth);
    ctx->LogInfo("fuzz: gathered %d items", items.GetSize());
    if (items.GetSize() == 0)
        for (ImGuiWindow* w : ctx->UiContext->Windows)
            if (w->WasActive)
                ctx->LogInfo("fuzz: live window: '%s'", w->Name);
    for (int i = 0; i < items.GetSize(); i++)
    {
        const ImGuiTestItemInfo& item = *items[i];
        if (FuzzBlacklisted(item.DebugLabel))
            continue;
        if (ctx->ItemInfo(item.ID, ImGuiTestOpFlags_NoError).ID == 0)
            continue; // item vanished (page changed under us)
        ctx->LogInfo("fuzz: click #%d '%s'", i, item.DebugLabel);
        ctx->MouseSetViewport(item.Window);
        ctx->ItemClick(item.ID);
        ctx->PopupCloseAll();
        ctx->Yield(2);
        if (ctx->IsError())
            ctx->TestOutput->Status = ImGuiTestStatus_Running; // keep walking; only crashes matter here
    }
}

static void RegisterFuzzTests(ImGuiTestEngine* e)
{
    ImGuiTest* t = nullptr;

    // Click every safe menu item (incl. toggles twice).
    t = IM_REGISTER_TEST(e, "fuzz", "menu_walk");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        const char* paths[] = {
            "Device/Calibration...",
            "Scope/Run", "Scope/Run",
            "Scope/Auto-fit both axes",
            "Scope/Hardware Gain/Auto", "Scope/Hardware Gain/Auto",
            "Scope/XY Mode", "Scope/XY Mode",
            "Scope/Eye Diagram", "Scope/Eye Diagram",
            "Scope/Cursor 1", "Scope/Cursor 2",
            "Scope/Signal Properties",
            "Tools/Spectrum Analyser", "Tools/Spectrum Analyser",
            "Tools/Network Analyser", "Tools/Network Analyser",
            "Tools/Multimeter", "Tools/Multimeter",
            "Tools/Logic Analyzer", "Tools/Logic Analyzer",
            "Tools/DAQ Recorder...",
            "View/Side Panel", "View/Side Panel",
            "View/CRT Scanlines", "View/CRT Scanlines",
            "View/Debug/Debug console",
            "Help/User Guide",
            "Help/Keyboard Shortcuts",
            "Help/Pinout Diagram",
            "Help/Troubleshooting",
            "Help/About EspoTek Labrador",
        };
        for (const char* p : paths)
        {
            ctx->LogInfo("fuzz: menu '%s'", p);
            ctx->MenuClick(p);
            ctx->Yield(3);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
            SetMainRef(ctx);
        }
    };

    // Keyboard mash (no Escape: resets USB with a board attached).
    t = IM_REGISTER_TEST(e, "fuzz", "keyboard_mash");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ParkMouse(ctx);
        const ImGuiKeyChord keys[] = {
            ImGuiKey_Space, ImGuiKey_F, ImGuiKey_B, ImGuiKey_1, ImGuiKey_2,
            ImGuiKey_F1, ImGuiKey_LeftArrow, ImGuiKey_RightArrow,
            ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_Tab,
            ImGuiKey_Enter, ImGuiKey_Home, ImGuiKey_End, ImGuiKey_PageUp,
            ImGuiKey_PageDown, ImGuiKey_Delete, ImGuiKey_Backspace,
            ImGuiKey_A, ImGuiKey_C, ImGuiKey_D, ImGuiKey_G, ImGuiKey_M,
            ImGuiKey_P, ImGuiKey_R, ImGuiKey_S, ImGuiKey_T, ImGuiKey_X,
            ImGuiKey_Z, ImGuiKey_0, ImGuiKey_9, ImGuiKey_F2, ImGuiKey_F5,
            ImGuiKey_F12,
            ImGuiMod_Ctrl | ImGuiKey_A, ImGuiMod_Ctrl | ImGuiKey_C,
            ImGuiMod_Ctrl | ImGuiKey_V, ImGuiMod_Ctrl | ImGuiKey_Z,
            ImGuiMod_Shift | ImGuiKey_LeftArrow,
        };
        for (int round = 0; round < 2; round++) // running, then paused
        {
            for (ImGuiKeyChord k : keys)
            {
                ctx->KeyPress(k);
                ctx->Yield(2);
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
            }
            ctx->KeyPress(ImGuiKey_Space); // flip run/pause for round 2
            ctx->Yield(4);
        }
        ctx->KeyPress(ImGuiKey_Space);
        ctx->Yield(2);
    };

    // Plot abuse: zoom extremes, pans (incl. paused scrollback), context
    // menu, box-zoom drags, double-click autofit.
    t = IM_REGISTER_TEST(e, "fuzz", "plot_abuse");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ImGuiWindow* window = ctx->GetWindowByRef("//Main Window");
        IM_CHECK(window != nullptr);
        const ImRect r = window->Rect();
        const ImVec2 c(r.Min.x + r.GetWidth() * 0.4f, r.Min.y + r.GetHeight() * 0.5f);
        for (int round = 0; round < 2; round++) // running, then paused
        {
            ctx->MouseMoveToPos(c);
            for (int i = 0; i < 15; i++) ctx->MouseWheelY(+5.0f);   // zoom way in
            for (int i = 0; i < 30; i++) ctx->MouseWheelY(-5.0f);   // zoom way out
            ctx->MouseDoubleClick(0);
            ctx->Yield(2);
            // pans, including far into the past
            for (int i = 0; i < 6; i++)
            {
                ctx->MouseMoveToPos(ImVec2(c.x - 200, c.y));
                ctx->MouseDown(0);
                ctx->MouseMoveToPos(ImVec2(c.x + 300, c.y + 40));
                ctx->MouseUp(0);
                ctx->Yield(1);
            }
            // right-drag box zoom, tiny and huge
            ctx->MouseMoveToPos(c);
            ctx->MouseDown(1);
            ctx->MouseMoveToPos(ImVec2(c.x + 2, c.y + 2));
            ctx->MouseUp(1);
            ctx->Yield(2);
            ctx->MouseDown(1);
            ctx->MouseMoveToPos(ImVec2(c.x - 400, c.y - 200));
            ctx->MouseUp(1);
            ctx->Yield(2);
            // context menu open/close
            ctx->MouseClick(1);
            ctx->Yield(3);
            ctx->PopupCloseAll();
            ctx->MouseDoubleClick(0);
            ctx->Yield(2);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
            ctx->KeyPress(ImGuiKey_Space); // pause for round 2
            ctx->Yield(4);
        }
        ctx->KeyPress(ImGuiKey_Space);
        ctx->Yield(2);
    };

    // Click every widget on every side-panel page.
    t = IM_REGISTER_TEST(e, "fuzz", "page_widget_walk");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        EnsureSidePanelVisible(ctx);
        const char* pages[] = { "Scope", "Signals", "PSU", "Meter", "Logic",
            "DAQ", "Analysis" };
        for (const char* page : pages)
        {
            SetMainRef(ctx);
            ctx->MenuClick(ImGuiTestRef(
                (std::string("View/Side Panel Page/") + page).c_str()));
            ctx->Yield(3);
            ImGuiTestItemInfo w = ctx->WindowInfo(
                (std::string("//Main Window/##sidepanel/") + page).c_str(),
                ImGuiTestOpFlags_NoError);
            if (w.Window == nullptr)
            {
                ctx->LogInfo("fuzz: page '%s' window not found, skipping", page);
                continue;
            }
            ctx->LogInfo("fuzz: === page '%s' ===", page);
            FuzzClickAllUnder(ctx, w.Window->ID, 4);
        }
        SetMainRef(ctx);
        ctx->MenuClick("View/Side Panel Page/Scope");
    };

    // Drag every draggable thing to extremes on the value-heavy pages.
    t = IM_REGISTER_TEST(e, "fuzz", "drag_extremes");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        EnsureSidePanelVisible(ctx);
        const char* pages[] = { "Scope", "Signals", "PSU", "Logic" };
        for (const char* page : pages)
        {
            SetMainRef(ctx);
            ctx->MenuClick(ImGuiTestRef(
                (std::string("View/Side Panel Page/") + page).c_str()));
            ctx->Yield(3);
            ImGuiTestItemInfo w = ctx->WindowInfo(
                (std::string("//Main Window/##sidepanel/") + page).c_str(),
                ImGuiTestOpFlags_NoError);
            if (w.Window == nullptr)
                continue;
            ImGuiTestItemList items;
            ctx->GatherItems(&items, w.Window->ID, 4);
            ctx->LogInfo("fuzz: === drag page '%s', %d items ===", page,
                items.GetSize());
            for (int i = 0; i < items.GetSize(); i++)
            {
                const ImGuiTestItemInfo& item = *items[i];
                if (FuzzBlacklisted(item.DebugLabel))
                    continue;
                if (ctx->ItemInfo(item.ID, ImGuiTestOpFlags_NoError).ID == 0)
                    continue;
                ctx->LogInfo("fuzz: drag #%d '%s'", i, item.DebugLabel);
                ctx->ItemDragWithDelta(item.ID, ImVec2(+700, 0));
                ctx->Yield(1);
                ctx->ItemDragWithDelta(item.ID, ImVec2(-1400, 0));
                ctx->Yield(1);
                ctx->PopupCloseAll();
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
            }
        }
        SetMainRef(ctx);
        ctx->MenuClick("View/Side Panel Page/Scope");
    };

    // Every device mode from the toolbar combo, twice around.
    t = IM_REGISTER_TEST(e, "fuzz", "mode_cycle");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
        IM_CHECK(toolbar.Window != nullptr);
        for (int round = 0; round < 2; round++)
        {
            for (int i = 0; i < 7; i++) // InputsControl::ModeCount
            {
                ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
                ctx->Yield(2);
                ImGuiTestItemList items;
                ctx->GatherItems(&items, "//##Combo_00", 1);
                if (i < items.GetSize())
                {
                    ctx->LogInfo("fuzz: mode -> '%s'", items[i]->DebugLabel);
                    ctx->ItemClick(items[i]->ID);
                }
                else
                    ctx->PopupCloseAll();
                ctx->Yield(4);
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
            }
        }
        // back to default two-channel scope mode
        ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
        ctx->ItemClick("//##Combo_00/CH1 + CH2 oscilloscope");
        ctx->Yield(4);
    };

    // OS window resize: degenerate and huge sizes.
    t = IM_REGISTER_TEST(e, "fuzz", "window_resize");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        int nwin = 0;
        SDL_Window** wins = SDL_GetWindows(&nwin);
        SDL_Window* win = (nwin > 0) ? wins[0] : nullptr;
        SDL_free(wins);
        IM_CHECK(win != nullptr);
        int w0 = 0, h0 = 0;
        SDL_GetWindowSize(win, &w0, &h0);
        const int sizes[][2] = { { 320, 200 }, { 50, 50 }, { 1, 1 },
            { 8000, 8000 }, { 200, 2000 }, { 2000, 100 }, { w0, h0 } };
        for (auto& s : sizes)
        {
            ctx->LogInfo("fuzz: resize %dx%d", s[0], s[1]);
            // AppKit window ops must happen on the main thread; tests run on
            // the engine's coroutine thread. Async so the main loop (blocked
            // on this coroutine right now) can service it on the next frame.
            struct SizeReq { SDL_Window* w; int x, y; };
            SizeReq* req = new SizeReq{ win, s[0], s[1] };
            SDL_RunOnMainThread(
                [](void* ud) {
                    SizeReq* r = (SizeReq*)ud;
                    SDL_SetWindowSize(r->w, r->x, r->y);
                    delete r;
                },
                req, false);
            ctx->Yield(8);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
        }
    };

    // Seeded monkey: random clicks/keys/wheel over the whole main window.
    t = IM_REGISTER_TEST(e, "fuzz", "monkey");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        unsigned int rng = 0xC0FFEE42u;
        auto next = [&rng]() {
            rng = rng * 1664525u + 1013904223u;
            return rng >> 8;
        };
        const ImGuiKeyChord keys[] = { ImGuiKey_Space, ImGuiKey_F, ImGuiKey_B,
            ImGuiKey_1, ImGuiKey_2, ImGuiKey_LeftArrow, ImGuiKey_RightArrow,
            ImGuiKey_UpArrow, ImGuiKey_DownArrow, ImGuiKey_Tab, ImGuiKey_Enter };
        ImGuiTestItemList items;
        for (int i = 0; i < 400; i++)
        {
            if ((i % 25) == 0)
            {
                ctx->PopupCloseAll();
                ctx->GatherItems(&items, "//Main Window", 5);
                ctx->LogInfo("fuzz: monkey iter %d, %d items", i, items.GetSize());
            }
            const unsigned int action = next() % 6;
            if (action <= 2 && items.GetSize() > 0)
            {
                const ImGuiTestItemInfo& item = *items[next() % items.GetSize()];
                if (FuzzBlacklisted(item.DebugLabel))
                    continue;
                if (ctx->ItemInfo(item.ID, ImGuiTestOpFlags_NoError).ID == 0)
                    continue;
                ctx->LogInfo("fuzz: monkey click '%s'", item.DebugLabel);
                ctx->ItemClick(item.ID);
                ctx->PopupCloseAll();
            }
            else if (action == 3)
            {
                ctx->PopupCloseAll(); // no Enter into an open menu
                ctx->KeyPress(keys[next() % IM_ARRAYSIZE(keys)]);
            }
            else
            {
                ImGuiWindow* window = ctx->GetWindowByRef("//Main Window");
                if (window == nullptr)
                    continue;
                const ImRect r = window->Rect();
                ctx->MouseMoveToPos(ImVec2(
                    r.Min.x + (next() % (int)r.GetWidth()),
                    r.Min.y + (next() % (int)r.GetHeight())));
                if (action == 4)
                    ctx->MouseWheelY((float)(int)(next() % 21) - 10.0f);
                else
                    ctx->MouseClick(next() % 2);
                ctx->PopupCloseAll();
            }
            ctx->Yield(1);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
        }
        SetMainRef(ctx);
    };

    // Calibration wizard end-to-end (scope path). REWRITES the attached
    // board's calibration values in settings.ini — run deliberately.
    t = IM_REGISTER_TEST(e, "manual", "calibration_wizard");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ctx->MenuClick("Device/Calibration...");
        ctx->Yield(3);
        ctx->SetRef("Calibration");
        if (ctx->ItemExists("Calibrate Oscilloscope##cal_start_scope"))
        {
            ctx->ItemClick("Calibrate Oscilloscope##cal_start_scope");
            ctx->Yield(3);
            for (int i = 0; i < 60; i++) // step through, bounded
            {
                if (ctx->GetWindowByRef("//Calibration") == nullptr)
                    break;
                if (ctx->ItemExists("Next##cal_next"))
                    ctx->ItemClick("Next##cal_next");
                else if (ctx->ItemExists("Done##cal_scope_done"))
                {
                    ctx->ItemClick("Done##cal_scope_done");
                    break;
                }
                else if (ctx->ItemExists("OK##cal_failed_ok"))
                {
                    ctx->ItemClick("OK##cal_failed_ok");
                    break;
                }
                ctx->SleepNoSkip(1.0f, 0.5f); // measuring phases take real time
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
            }
        }
        // close the window if it is still up
        SetMainRef(ctx);
    };

    // Minimize / restore / fullscreen. CAVEAT: the main loop stops pumping
    // while minimized, so the queued restore never runs and the headless
    // harness wedges — run manually, be ready to un-minimize by hand.
    t = IM_REGISTER_TEST(e, "manual", "minimize_restore");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        int nwin = 0;
        SDL_Window** wins = SDL_GetWindows(&nwin);
        SDL_Window* win = (nwin > 0) ? wins[0] : nullptr;
        SDL_free(wins);
        IM_CHECK(win != nullptr);
        enum Op { OpMin, OpRestore, OpMax, OpFsOn, OpFsOff };
        const Op ops[] = { OpMin, OpRestore, OpMax, OpRestore, OpFsOn,
            OpFsOff, OpMin, OpRestore };
        for (Op op : ops)
        {
            ctx->LogInfo("fuzz: window op %d", (int)op);
            struct Req { SDL_Window* w; Op op; };
            Req* req = new Req{ win, op };
            SDL_RunOnMainThread(
                [](void* ud) {
                    Req* r = (Req*)ud;
                    switch (r->op)
                    {
                    case OpMin:     SDL_MinimizeWindow(r->w); break;
                    case OpRestore: SDL_RestoreWindow(r->w); break;
                    case OpMax:     SDL_MaximizeWindow(r->w); break;
                    case OpFsOn:    SDL_SetWindowFullscreen(r->w, true); break;
                    case OpFsOff:   SDL_SetWindowFullscreen(r->w, false); break;
                    }
                    delete r;
                },
                req, false);
            ctx->Yield(30); // let it render a while in that state
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
        }
    };

    // Reset the USB connection (the Esc shortcut path) while streaming,
    // repeatedly, and once while paused, waiting out each reconnect.
    t = IM_REGISTER_TEST(e, "fuzz", "reset_usb");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        for (int round = 0; round < 3; round++)
        {
            if (round == 2)
            {
                ctx->KeyPress(ImGuiKey_Space); // paused this time
                ctx->Yield(4);
            }
            ctx->LogInfo("fuzz: reset usb, round %d", round);
            ctx->MenuClick("Device/Reset USB connection");
            ctx->SleepNoSkip(4.0f, 0.5f); // reconnect + auto-restream
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
        }
        ctx->KeyPress(ImGuiKey_Space); // resume if still paused
        ctx->Yield(4);
    };

    // Quit through the app's own File menu while connected and streaming —
    // exercises the real shutdown path (thread joins, USB teardown). The app
    // exits mid-test, killing the run: run this one alone.
    t = IM_REGISTER_TEST(e, "manual", "quit_while_connected");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ctx->SleepNoSkip(3.0f, 0.5f); // make sure streaming is up
        ctx->MenuClick("File/Quit");
        ctx->SleepNoSkip(10.0f, 1.0f); // should be dead before this ends
    };

    // Interactive walk INSIDE the mobile and compact layouts (the
    // desktop-forced QA suite never exercises them): switch live, click
    // every safe item in every window, then switch on.
    t = IM_REGISTER_TEST(e, "fuzz", "layout_walk");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        const char* layouts[] = { "Mobile", "Compact (touchscreen)", "Tablet", "Desktop" };
        for (const char* layout : layouts)
        {
            QaSwitchLayout(ctx, layout);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
            ctx->LogInfo("fuzz: === walking layout %s ===", layout);
            if (strcmp(layout, "Desktop") == 0)
                break; // back home; the desktop walk already ran elsewhere
            // (Tablet shares the desktop arrangement but renders under the
            // touch style — walk it like the others to catch style-driven
            // layout breakage.)
            ImGuiWindow* main = QaActiveWindow(ctx, "//Main Window");
            if (main == nullptr)
                main = QaActiveWindow(ctx, "//MainWindow"); // mobile tile UI
            if (main == nullptr)
                continue;
            ctx->SetRef(main->ID);
            if (strcmp(layout, "Compact (touchscreen)") == 0)
            {
                // Touch UI: walk the scope screen, then every page behind
                // the MENU grid. Navigation runs Back (widget page -> Menu)
                // then MENU (scope screen -> Menu); from the Menu page the
                // instrument cells are directly clickable.
                const char* touch_pages[] = { "<scope>", "Meter", "Logic",
                    "DAQ", "Analysis", "Inputs", "Digital Out", "Calibrate",
                    "Scope Setup" };
                for (const char* page : touch_pages)
                {
                    ctx->PopupCloseAll();
                    QaClickOk(ctx, "**/Back");
                    if (strcmp(page, "<scope>") == 0)
                    {
                        QaClickOk(ctx, "**/Back"); // Menu -> scope screen
                    }
                    else
                    {
                        QaClickOk(ctx, "**/MENU");
                        ctx->Yield(2);
                        if (!QaClickOk(ctx, (std::string("**/") + page).c_str()))
                            continue;
                    }
                    ctx->Yield(4);
                    ctx->LogInfo("fuzz: --- %s page '%s' ---", layout, page);
                    FuzzClickAllUnder(ctx, main->ID, 5);
                    if (ctx->IsError())
                        ctx->TestOutput->Status = ImGuiTestStatus_Running;
                }
                continue;
            }
            // Visit every page via its nav-rail label, then click everything
            // the page shows.
            const char* rail_pages[] = { "Scope", "Signals", "PSU", "Meter",
                "Logic", "DAQ", "Analysis" };
            for (const char* page : rail_pages)
            {
                ctx->PopupCloseAll();
                ctx->MenuClick(ImGuiTestRef(
                    (std::string("View/Side Panel Page/") + page).c_str()));
                ctx->Yield(4);
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
                ctx->LogInfo("fuzz: --- %s page '%s' ---", layout, page);
                FuzzClickAllUnder(ctx, main->ID, 5);
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
            }
        }
    };

    // Live layout switches (desktop -> compact -> mobile -> desktop).
    t = IM_REGISTER_TEST(e, "fuzz", "layout_switch");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        const char* layouts[] = { "Compact (touchscreen)", "Tablet", "Mobile", "Desktop" };
        for (const char* layout : layouts)
        {
            ctx->LogInfo("fuzz: layout -> %s", layout);
            QaSwitchLayout(ctx, layout);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
        }
    };

    // The instruments' settings are the app's, one set for every layout: each layout shows
    // them, and showing them must change none. Every setting is moved off its default, to
    // what a layout without a control for it would be tempted to tidy up.
    t = IM_REGISTER_TEST(e, "gui", "layouts_share_settings");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        IM_CHECK(App::running() != nullptr);
        InstrumentState& state = App::running()->state();
        const InstrumentState before = state;

        // The rate tier first, and given a frame to reach librador: a new
        // tier releases a pause, which is one of the settings set below.
        state.rate_tier = RateTier::Tier500;
        ctx->Yield(2);
        state.supply_v = 9.5f;
        state.input = InputMode::LogicLogic;
        state.gain = 2;
        state.auto_gain = false;
        for (int i = 0; i < 2; i++)
        {
            ChannelState& c = state.ch[i];
            c.shown = i == 0;
            c.attenuation = i == 0 ? 2.5f : 0.1f;
            c.offset_v = i == 0 ? 1.25f : -3.0f;
            c.ac_coupled = i == 1;
            c.paused = i == 0;
            GeneratorState& g = state.gen[i];
            g.on = i == 0;
            g.wave = i == 0 ? waveformIndex(Waveform::Kind::Square) : (int)waveforms().size() - 1;
            g.current() = { 2.5f, i == 0 ? 123456.0f : waveforms().back().default_hz, 0.75f, 90.0f, 20 };
        }
        state.trigger = { true, 2, false, 0.7f, false, true, 0.001 };
        state.uart_tx.on = true;
        state.uart_tx.baud_idx = 11;
        state.digital_out[2] = true;
        state.decode.uart[1].on = true;
        state.decode.uart[1].baudot = true;
        state.decode.uart[1].parity_idx = 2;
        state.logger = { { false, true }, 2.5f, 3 };
        state.scope.cursor[1] = true;
        state.scope.math_expression = "osc1 - osc2";

        const auto text = [&state]() {
            std::ostringstream out;
            out << state.supply_v << ' ' << rateTierSettingValue(state.rate_tier) << ' ' << (int)state.input << ' '
                << state.gain << ' ' << state.auto_gain;
            for (int i = 0; i < 2; i++)
            {
                const ChannelState& c = state.ch[i];
                const GeneratorState& g = state.gen[i];
                const WaveSettings& w = g.current();
                const UartDecodeState& u = state.decode.uart[i];
                out << " | CH" << i + 1 << ' ' << c.shown << ' ' << c.attenuation << ' ' << c.offset_v << ' '
                    << c.ac_coupled << ' ' << c.paused << " SG " << g.on << ' ' << g.wave << ' ' << w.vpp << ' '
                    << w.hz << ' ' << w.base_v << ' ' << w.phase_deg << ' ' << w.duty_percent << " UART " << u.on
                    << ' ' << u.baud_idx << ' ' << u.parity_idx << ' ' << u.baudot << ' ' << state.logger.record[i]
                    << ' ' << state.scope.cursor[i];
            }
            const TriggerState& t = state.trigger;
            out << " | trigger " << t.on << ' ' << t.channel << ' ' << t.rising << ' ' << t.level_v << ' '
                << t.auto_level << ' ' << t.single_shot << ' ' << t.marker_s << " | tx " << state.uart_tx.on << ' '
                << state.uart_tx.baud_idx << " | out";
            for (const bool o : state.digital_out)
                out << ' ' << o;
            out << " | i2c " << state.decode.i2c << " | logger " << state.logger.duration_s << ' '
                << (int)state.logger.keep_every << " | " << state.scope.math_expression;
            return out.str();
        };
        const std::string set = text();
        using L = App::LayoutMode;
        const std::pair<L, const char*> layouts[] = { { L::Compact, "compact" }, { L::Tablet, "tablet" },
            { L::Mobile, "mobile" }, { L::Compact, "compact" }, { L::Desktop, "desktop" } };
        for (const auto& [mode, name] : layouts)
        {
            App::running()->setLayoutMode(mode);
            ctx->Yield(20);
            IM_CHECK_SILENT(App::running()->statusLine().find(std::string(" layout=") + name) != std::string::npos);
            const std::string now = text();
            if (now != set)
                ctx->LogError("%s changed the settings\nset:   %s\nafter: %s", name, set.c_str(), now.c_str());
            IM_CHECK_SILENT(now == set);
        }
        state = before;
        ctx->Yield(2);
    };

    // Esc is the reset-USB shortcut, and users spam it. Rapid resets land
    // while the previous reconnect is still in flight; the reconnect state
    // machine must survive that. (Repro for a field crash: 5-10 quick Escs.)
    t = IM_REGISTER_TEST(e, "fuzz", "esc_spam");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        // The Esc handler is gated on librador_is_connected(), so a fixed
        // cadence mostly no-ops while disconnected. Fire the instant the
        // connection comes (back) up so the reset lands inside connection
        // setup, like a user hammering the key.
        for (int i = 0; i < 12; i++)
        {
            for (int w = 0; w < 100 && !librador_is_connected(); w++)
                ctx->SleepNoSkip(0.1f, 0.1f);
            ctx->LogInfo("fuzz: Esc press %d (connected=%d)", i,
                (int)librador_is_connected());
            ctx->KeyPress(ImGuiKey_Escape);
            ctx->Yield(2);
            ctx->KeyPress(ImGuiKey_Escape); // double-tap for good measure
            ctx->Yield(2);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
        }
        ctx->SleepNoSkip(8.0f, 1.0f); // let the final reconnect settle
        ctx->Yield(4);
    };

    // Text-size x page x gain stress. Cycles every View > Text Size step
    // across every side-panel page (the panel width and all widget sizes are
    // computed from the font — this walks exactly those layout paths), then
    // walks the Scope > Hardware Gain entries (each one is a device-side DMA
    // rebuild when a board is attached; a plain menu walk without one).
    t = IM_REGISTER_TEST(e, "fuzz", "scale_gain_stress");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        const char* sizes[] = { "Small", "Large", "Extra Large", "Normal" };
        const char* pages[] = { "Scope", "Signals", "PSU", "Meter", "Logic",
            "DAQ", "Analysis" };
        for (const char* size : sizes)
        {
            char size_path[64];
            snprintf(size_path, sizeof size_path, "View/Text Size/%s", size);
            ctx->MenuClick(size_path);
            ParkMouse(ctx);
            ctx->Yield(8); // font rebuild + panel width recompute
            for (const char* page : pages)
            {
                char page_path[64];
                snprintf(page_path, sizeof page_path, "View/Side Panel Page/%s", page);
                ctx->MenuClick(page_path);
                ctx->Yield(4);
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
            }
        }
        ctx->MenuClick("View/Side Panel Page/Scope");
        ctx->Yield(2);
        // Gain walk: every manual step, then back to Auto.
        const char* gains[] = { "0.5x", "1x", "2x", "4x", "8x", "16x", "32x",
            "64x", "Auto" };
        for (const char* gain : gains)
        {
            char gain_path[64];
            snprintf(gain_path, sizeof gain_path, "Scope/Hardware Gain/%s", gain);
            ctx->MenuClick(gain_path);
            ctx->Yield(4);
            if (ctx->IsError())
                ctx->TestOutput->Status = ImGuiTestStatus_Running;
        }
    };

    // Text-entry fuzz. Activating ANY text field routes through the SDL3 IME
    // path (ImGui_ImplSDL3_UpdateIme), which crashed on desktop when the OS
    // gave the window keyboard focus (null io.UserData deref). Also feeds
    // garbage into the numeric parsers. Run focused to exercise the IME path
    // (headless has no keyboard focus, so SDL_GetKeyboardFocus() is null and
    // the deref is skipped — see the focused-run note in the QA skill).
    t = IM_REGISTER_TEST(e, "fuzz", "text_edit");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        const char* junk[] = { "abc", "1e9", "-999999", "nan", "inf",
            "!@#$%^&*()", "", "999999999999999999999", "0x10", ".." };

        // 1. Help search box (a plain InputText).
        ctx->MenuClick("Help/User Guide");
        ctx->Yield(4);
        if (ctx->GetWindowByRef("//Labrador User Guide") != nullptr)
        {
            ctx->SetRef("Labrador User Guide");
            if (ctx->ItemExists("##help_search"))
                for (const char* s : junk)
                {
                    ctx->ItemClick("##help_search");
                    ctx->Yield(2);
                    ctx->KeyChars(s);
                    ctx->Yield(2);
                    ctx->KeyPress(ImGuiKey_Enter);
                    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_A);
                    ctx->KeyPress(ImGuiKey_Delete);
                    if (ctx->IsError())
                        ctx->TestOutput->Status = ImGuiTestStatus_Running;
                }
        }
        SetMainRef(ctx);

        // 2. Numeric fields on the Signals page: double-click a DragFloat to
        // type into it, then feed garbage values.
        EnsureSidePanelVisible(ctx);
        ctx->MenuClick("View/Side Panel Page/Signals");
        ctx->Yield(3);
        ImGuiTestItemInfo w = ctx->WindowInfo(
            "//Main Window/##sidepanel/Signals", ImGuiTestOpFlags_NoError);
        if (w.Window != nullptr)
        {
            ImGuiTestItemList items;
            ctx->GatherItems(&items, w.Window->ID, 5);
            int typed = 0;
            for (int i = 0; i < items.GetSize() && typed < 14; i++)
            {
                const ImGuiTestItemInfo& it = *items[i];
                if (FuzzBlacklisted(it.DebugLabel))
                    continue;
                if (ctx->ItemInfo(it.ID, ImGuiTestOpFlags_NoError).ID == 0)
                    continue;
                ctx->MouseSetViewport(it.Window);
                ctx->ItemDoubleClick(it.ID);
                ctx->Yield(2);
                ctx->KeyChars(junk[typed % IM_ARRAYSIZE(junk)]);
                ctx->Yield(2);
                ctx->KeyPress(ImGuiKey_Enter);
                ctx->Yield(2);
                ctx->PopupCloseAll();
                typed++;
                if (ctx->IsError())
                    ctx->TestOutput->Status = ImGuiTestStatus_Running;
            }
        }
        SetMainRef(ctx);
    };
}

// ---- Prediction QA scenarios -------------------------------------------------
// A scenario reaches a state, captures a "before" frame, performs one named
// interaction, and captures an "after" frame. A human/model then predicts what
// the interaction should do from the before frame and checks the after frame
// against that prediction (see tools/qa_predict_report.py). Capture dir comes
// from LABRADOR_QA_CAPTURE_DIR (default /tmp/labqa_predict). Run with
// --qa=predict; the group is opt-in like fuzz.

static void QaCapture(ImGuiTestContext* ctx, const char* name, const char* which)
{
    const char* dir = SDL_getenv("LABRADOR_QA_CAPTURE_DIR");
    if (dir == nullptr)
        dir = "/tmp/labqa_predict";
#ifdef _WIN32
    _mkdir(dir);
#else
    mkdir(dir, 0755);
#endif
    char path[512];
    snprintf(path, sizeof path, "%s/%s_%s.ppm", dir, name, which);
    // A stale frame from an earlier run must not pass for this one, and a
    // failed dump must fail the scenario — a prediction made against the
    // wrong frame is worse than no prediction.
    remove(path);
    ctx->Yield(2); // let the UI settle before grabbing the frame
    QaRequestFrameDump(path);
    ctx->Yield(3); // the render loop dumps on one of these frames
    FILE* dumped = fopen(path, "rb");
    if (dumped == nullptr)
        ctx->LogError("predict: frame dump failed (%s was not written)", path);
    IM_CHECK(dumped != nullptr);
    fclose(dumped);
    ctx->LogInfo("predict: captured %s", path);
}

static void RegisterPredictScenarios(ImGuiTestEngine* e)
{
    ImGuiTest* t = nullptr;

    // 1. Auto Fit then zoom: the manual zoom must persist. Before this fix the
    //    view re-fit every frame with the panel hidden, so the zoom snapped
    //    back — the "after" frame would look identical to "before".
    t = IM_REGISTER_TEST(e, "predict", "autofit_zoom_persists");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ctx->MenuClick("View/Side Panel Page/Scope");
        if (ctx->ItemExists("**/Hide Panel##tb"))
            ctx->ItemClick("**/Hide Panel##tb");
        ctx->Yield(4);
        ctx->ItemClick("**/Auto Fit##toolbar"); // start from a fitted view
        ctx->Yield(4);
        QaCapture(ctx, "autofit_zoom_persists", "before");
        // interaction: zoom the plot in with the wheel, several notches
        ImGuiWindow* w = ctx->GetWindowByRef("//Main Window");
        if (w != nullptr)
        {
            const ImRect r = w->Rect();
            ctx->MouseMoveToPos(ImVec2(r.Min.x + r.GetWidth() * 0.30f,
                r.Min.y + r.GetHeight() * 0.40f));
            for (int i = 0; i < 8; i++)
                ctx->MouseWheelY(2.0f);
        }
        ctx->Yield(8); // a stuck auto-fit would undo the zoom within a frame
        QaCapture(ctx, "autofit_zoom_persists", "after");
    };

    // 2. Theme switch: classic-dark -> amber-retro.
    t = IM_REGISTER_TEST(e, "predict", "theme_switch");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        ctx->MenuClick("View/Theme/Classic Dark");
        ParkMouse(ctx);
        ctx->Yield(8);
        QaCapture(ctx, "theme_switch", "before");
        ctx->MenuClick("View/Theme/Amber Retro");
        ParkMouse(ctx);
        ctx->Yield(8);
        QaCapture(ctx, "theme_switch", "after");
    };

    // 3. Side-panel page navigation: Scope -> Signals.
    t = IM_REGISTER_TEST(e, "predict", "page_nav_signals");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        SetMainRef(ctx);
        EnsureSidePanelVisible(ctx);
        ctx->MenuClick("View/Side Panel Page/Scope");
        ctx->Yield(4);
        QaCapture(ctx, "page_nav_signals", "before");
        ctx->MenuClick("View/Side Panel Page/Signals");
        ctx->Yield(4);
        QaCapture(ctx, "page_nav_signals", "after");
    };
}

// ---- Hardware loopback tests -------------------------------------------------
// Harness: SG1 wired to OSC1, SG2 wired to OSC2, board plugged in. Each test
// drives a 1 kHz sine on the signal generator and checks amplitude and
// frequency of the captured waveform. Skipped (warning) with no board.

// Hardware settle: wait real wall-clock time while keeping the app pumping
// frames. SleepNoSkip advances SIMULATED time, which the headless fast
// runner compresses ~16x — "1.5 s" passes in tens of real milliseconds,
// long before the board has produced that much signal. A capture window
// fetched that soon straddles whatever was just changed (generator turn-on,
// a gain step), which corrupted both the Vpp and the frequency oracles.
static void HwSettle(ImGuiTestContext* ctx, double seconds)
{
    const auto until = std::chrono::steady_clock::now()
        + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(seconds));
    while (std::chrono::steady_clock::now() < until && !ctx->Abort)
        ctx->Yield();
}

// Wall-clock wait for the board (the run starts while it is still
// enumerating). Returns false when no board appears — the caller skips.
static bool HwWaitConnected(ImGuiTestContext* ctx, double timeout_s = 5.0)
{
    const auto until = std::chrono::steady_clock::now()
        + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(timeout_s));
    while (std::chrono::steady_clock::now() < until && !ctx->Abort)
    {
        if (librador_is_connected() && librador_iso_thread_is_active())
            return true;
        ctx->Yield();
    }
    return librador_is_connected() && librador_iso_thread_is_active();
}

static void HwLoopback(ImGuiTestContext* ctx, int channel)
{
    if (!HwWaitConnected(ctx))
    {
        ctx->LogWarning("No Labrador board connected - skipping hardware test");
        return;
    }

    // Board must be in CH1+CH2 oscilloscope mode for both channels to sample
    SetMainRef(ctx);
    ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
    IM_CHECK(toolbar.Window != nullptr);
    ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
    ctx->ItemClick("//##Combo_00/CH1 + CH2 oscilloscope");
    HwSettle(ctx, 0.5);

    // 100-sample sine at 10 us/sample = 1 kHz, 2 V amplitude, 0 V base
    unsigned char wave[100];
    for (int i = 0; i < 100; i++)
        wave[i] = (unsigned char)(127.5 + 127.5 * sin(2.0 * IM_PI * i / 100.0));
    IM_CHECK_GE(librador_update_signal_gen_settings(channel, wave, 100, 10.0, 2.0, 0.0), 0);
    HwSettle(ctx, 1.5); // let the stream settle (real seconds of samples)

    std::vector<double>* data = librador_get_analog_data(channel, 0.05, 5000, 0.0, 0);
    IM_CHECK(data != nullptr);
    IM_CHECK_GT((int)data->size(), 1000);

    double lo = 1e9, hi = -1e9;
    for (double v : *data)
    {
        lo = ImMin(lo, v);
        hi = ImMax(hi, v);
    }
    const double vpp = hi - lo;
    ctx->LogInfo("CH%d loopback: %.0f samples, Vpp = %.2f V", channel,
        (double)data->size(), vpp);
    // 2 V nominal; generous window for uncalibrated boards + probe losses
    IM_CHECK_GT(vpp, 1.2);
    IM_CHECK_LT(vpp, 3.0);

    // Frequency from mean-level crossings: expect ~1 kHz over the 50 ms window
    const double mid = (hi + lo) * 0.5;
    int crossings = 0;
    for (size_t i = 1; i < data->size(); i++)
        if (((*data)[i - 1] < mid) != ((*data)[i] < mid))
            crossings++;
    const double freq = crossings / 2.0 / 0.05;
    ctx->LogInfo("CH%d loopback: ~%.0f Hz", channel, freq);
    // Post-mortem evidence: the captured window, one sample per line. A bad
    // frequency with a good Vpp has meant stale/duplicated stretches in the
    // window — the shape says more than the two numbers above.
    {
        const char* dir = SDL_getenv("LABRADOR_QA_CAPTURE_DIR");
        if (dir == nullptr)
            dir = "/tmp";
        char csv_path[512];
        snprintf(csv_path, sizeof csv_path, "%s/loopback_ch%d_window.csv", dir, channel);
        if (FILE* f = fopen(csv_path, "w"))
        {
            for (double v : *data)
                fprintf(f, "%.6f\n", v);
            fclose(f);
        }
    }
    IM_CHECK_GT(freq, 800.0);
    IM_CHECK_LT(freq, 1200.0);

    // Park the generator at 0 V again
    unsigned char idle[16] = { 0 };
    librador_update_signal_gen_settings(channel, idle, 16, 10.0, 0.0, 0.0);
}

// Run/Stop must freeze the capture record device-side (librador snapshot)
// so the paused view can be inspected in full detail, and reads with a
// delay must reach seconds-old history — the Qt app's pause behaviour.
static void HwPauseInspect(ImGuiTestContext* ctx)
{
    if (!HwWaitConnected(ctx))
    {
        ctx->LogWarning("No Labrador board connected - skipping hardware test");
        return;
    }

    SetMainRef(ctx);
    ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
    IM_CHECK(toolbar.Window != nullptr);
    ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
    ctx->ItemClick("//##Combo_00/CH1 + CH2 oscilloscope");
    HwSettle(ctx, 0.5);
    if (librador_get_paused(1)) // a previous failed run may have left it paused
    {
        ctx->ItemClick("**/###runstop");
        ctx->Yield(3);
    }
    IM_CHECK(!librador_get_paused(1));

    // 1 kHz sine on SG1, then let several seconds of it into the record so
    // the delayed read below lands inside the sine region
    unsigned char wave[100];
    for (int i = 0; i < 100; i++)
        wave[i] = (unsigned char)(127.5 + 127.5 * sin(2.0 * IM_PI * i / 100.0));
    IM_CHECK_GE(librador_update_signal_gen_settings(1, wave, 100, 10.0, 2.0, 0.0), 0);
    HwSettle(ctx, 4.0); // the -3 s scrollback below needs >3 REAL seconds of record

    // Pause through the toolbar; PlotWidget syncs the device-side pause
    ctx->ItemClick("**/###runstop");
    ctx->Yield(3);
    IM_CHECK(librador_get_paused(1));

    std::vector<double>* fetched = librador_get_analog_data(1, 0.05, 5000, 0.0, 0);
    IM_CHECK(fetched != nullptr);
    const std::vector<double> frozen = *fetched;
    IM_CHECK_GT((int)frozen.size(), 1000);

    // Record must not move while paused, even though the input keeps
    // changing: park the generator, wait, and re-read
    unsigned char idle[16] = { 0 };
    librador_update_signal_gen_settings(1, idle, 16, 10.0, 0.0, 0.0);
    HwSettle(ctx, 1.5);
    fetched = librador_get_analog_data(1, 0.05, 5000, 0.0, 0);
    IM_CHECK(fetched != nullptr);
    IM_CHECK(frozen == *fetched);

    // Scrollback: a read 3 s into the frozen record still shows the sine
    fetched = librador_get_analog_data(1, 0.05, 5000, 3.0, 0);
    IM_CHECK(fetched != nullptr);
    double lo = 1e9, hi = -1e9;
    for (double v : *fetched)
    {
        lo = ImMin(lo, v);
        hi = ImMax(hi, v);
    }
    ctx->LogInfo("paused record at -3 s: Vpp = %.2f V", hi - lo);
    IM_CHECK_GT(hi - lo, 1.2);
    IM_CHECK_LT(hi - lo, 3.0);

    // Unpause: capture resumes and now sees the parked (flat) generator
    ctx->ItemClick("**/###runstop");
    ctx->Yield(3);
    IM_CHECK(!librador_get_paused(1));
    HwSettle(ctx, 1.5);
    fetched = librador_get_analog_data(1, 0.05, 5000, 0.0, 0);
    IM_CHECK(fetched != nullptr);
    lo = 1e9; hi = -1e9;
    for (double v : *fetched)
    {
        lo = ImMin(lo, v);
        hi = ImMax(hi, v);
    }
    ctx->LogInfo("resumed capture: Vpp = %.2f V", hi - lo);
    IM_CHECK_LT(hi - lo, 0.8);
}

// Manually setting the hardware gain too high used to trip the "device
// powered up before the OS initialized USB" warning: the railed (perfectly
// flat) CH1 capture was indistinguishable from a wedged device. The detector
// now requires BOTH channels flat (a wedge is device-global; a railed input
// is per-channel) and would auto-heal with a USB reset before ever showing
// the popup. Drive CH1 into hard clipping (DC waveform at 64x) and assert
// the app neither pops the warning nor burns a reset.
static void HwMaxGainNoWedgePopup(ImGuiTestContext* ctx)
{
    if (!HwWaitConnected(ctx))
    {
        ctx->LogWarning("No Labrador board connected - skipping hardware test");
        return;
    }

    // Both channels sampling: CH2's live noise floor is the wedge veto.
    SetMainRef(ctx);
    ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
    IM_CHECK(toolbar.Window != nullptr);
    ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
    ctx->ItemClick("//##Combo_00/CH1 + CH2 oscilloscope");
    HwSettle(ctx, 0.5);

    // SG1 driving DC onto the CH1 loopback wire.
    EnsureSidePanelVisible(ctx);
    ctx->MenuClick("View/Side Panel Page/Signals");
    ctx->Yield(3);
    ImGuiTestItemInfo signals_w = ctx->WindowInfo("//Main Window/##sidepanel/Signals");
    IM_CHECK(signals_w.Window != nullptr);
    const ImGuiID toggle_id
        = ctx->GetID("sg1/Signal Generator 1 (SG1)_toggle", signals_w.Window->ID);
    if (ctx->ItemInfo(toggle_id, ImGuiTestOpFlags_NoError).ID == 0)
    {
        ctx->ItemClick("**/Signal Generator 1");
        ctx->Yield(2);
    }
    const ImGuiID selector_id = ctx->GetID(
        "sg1/##Signal Generator 1 (SG1)wt_selector", signals_w.Window->ID);
    ctx->ItemClick(selector_id);
    ctx->ItemClick("//##Combo_00/DC");
    ctx->Yield(2);
    auto toggle_on = [&]() {
        ImGuiTestItemInfo info = ctx->ItemInfo(toggle_id);
        return (info.ID != 0) && (info.StatusFlags & ImGuiItemStatusFlags_Checked) != 0;
    };
    if (!toggle_on())
    {
        ctx->ItemClick(toggle_id);
        ctx->Yield(2);
    }
    IM_CHECK(toggle_on());

    // Manual max gain via the canonical menu (also flips AutoGain off).
    ctx->MenuClick("Scope/Hardware Gain/64x");
    // Detector timing: 2 s arm delay + 0.17 s enter threshold, plus margin
    // for the gain change and a would-be auto-reset to play out.
    HwSettle(ctx, 6.0);

    // How the rail quantises is bench-dependent (a hard rail can flicker one
    // LSB), so don't demand a perfectly flat CH1 — log what the detector's
    // own sampling saw, then assert the CONTRACT: the wedge detector must not
    // classify a clipped input as a wedged device.
    std::vector<double>* d1 = librador_get_analog_data_by_rate(1, 0.5, 30, 0.0, 0);
    IM_CHECK(d1 != nullptr && !d1->empty());
    bool ch1_flat = true;
    for (double v : *d1)
        ch1_flat = ch1_flat && (v == (*d1)[0]);
    ctx->LogInfo("CH1 at 64x: %s (%.3f V)", ch1_flat ? "railed flat" : "clipped, flickering",
        (*d1)[0]);

    // And the app must not have reacted: no wedge popup, no auto-reset (the
    // connection never dropped).
    IM_CHECK(librador_is_connected() && librador_iso_thread_is_active());
    ImGuiWindow* popup = ctx->GetWindowByRef("//Warning!##UninitialisedModePopup");
    IM_CHECK(popup == nullptr || !popup->Active);

    // Leave the board and app in the default state.
    ctx->MenuClick("Scope/Hardware Gain/Auto");
    ctx->ItemClick(toggle_id); // SG1 off
    ctx->ItemClick(selector_id);
    ctx->ItemClick("//##Combo_00/Sine");
    ctx->Yield(2);
}

// Discussion #471 (mi-hol, Windows 11): with the inputs floating near the
// 1.6 V bias, the (since deleted) stepped auto-gain had climbed to 64x; the
// calibration wizard then measured at whatever gain it found, so its
// grounded step clipped both inputs to one ADC code each, the flat-capture
// wedge check took that for a wedged board, reset the USB link twice and
// showed "The device is not producing data". The wizard must hold 8x for its
// scope stages (0 V and the bias both on scale), give the gain back when it
// ends with the user's auto/manual setting, and the wedge check must leave
// its steady inputs alone. manual_64x: start from 64x set by hand (mi-hol's
// state), otherwise from auto-gain (the default).
// Run with LABRADOR_SG1 and LABRADOR_SG2 = sine:1000:0.15:1.55, which stands in
// for floating inputs (1.55 to 1.70 V: on scale and never flat at 64x).
// Switching the generators off parks the loopback inputs at the DAC floor
// (~0.06 V), standing in for grounded inputs. The wizard is cancelled before it
// measures anything, so the board's calibration is never written.
static void HwCalibrationGroundedNoWedge(ImGuiTestContext* ctx, bool manual_64x)
{
    if (!HwWaitConnected(ctx))
    {
        ctx->LogWarning("No Labrador board connected - skipping hardware test");
        return;
    }

    SetMainRef(ctx);
    ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
    IM_CHECK(toolbar.Window != nullptr);
    ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
    ctx->ItemClick("//##Combo_00/CH1 + CH2 oscilloscope");
    if (manual_64x)
        ctx->MenuClick("Scope/Hardware Gain/64x"); // auto off, 64x
    HwSettle(ctx, 4.0);
    const double start_gain = librador_get_oscilloscope_gain();
    ctx->LogInfo("gain before the wizard: %.0fx (%s)", start_gain, manual_64x ? "manual" : "auto");
    // _NO_RET from here to the popup check, so a failing build still shows
    // how the wedge check reacts.
    if (manual_64x)
        IM_CHECK_EQ_NO_RET(start_gain, 64.0); // mi-hol's state

    // Track the gain every frame while the wizard runs.
    double gain_lo = 1e9, gain_hi = 0;
    auto settle_tracking = [&](double seconds) {
        const auto until = std::chrono::steady_clock::now()
            + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(seconds));
        while (std::chrono::steady_clock::now() < until && !ctx->Abort)
        {
            const double g = librador_get_oscilloscope_gain();
            gain_lo = ImMin(gain_lo, g);
            gain_hi = ImMax(gain_hi, g);
            ctx->Yield();
        }
    };

    ctx->MenuClick("Device/Calibration...");
    ctx->Yield(3);
    ctx->SetRef("Calibration");
    ctx->ItemClick("Calibrate Oscilloscope##cal_start_scope");
    ctx->Yield(3);
    settle_tracking(2.0); // step 1: inputs near the bias

    // Both generators on or off through the Signals page, like a user.
    auto set_generators = [&](bool on) {
        SetMainRef(ctx);
        EnsureSidePanelVisible(ctx);
        ctx->MenuClick("View/Side Panel Page/Signals");
        ctx->Yield(3);
        ImGuiTestItemInfo signals_w = ctx->WindowInfo("//Main Window/##sidepanel/Signals");
        IM_CHECK_NO_RET(signals_w.Window != nullptr);
        if (signals_w.Window == nullptr)
            return;
        for (int sg = 1; sg <= 2; sg++)
        {
            char toggle_path[64], header_path[64];
            snprintf(toggle_path, sizeof toggle_path, "sg%d/Signal Generator %d (SG%d)_toggle", sg, sg, sg);
            snprintf(header_path, sizeof header_path, "**/Signal Generator %d", sg);
            const ImGuiID toggle_id = ctx->GetID(toggle_path, signals_w.Window->ID);
            if (ctx->ItemInfo(toggle_id, ImGuiTestOpFlags_NoError).ID == 0)
            {
                ctx->ItemClick(header_path);
                ctx->Yield(2);
            }
            const bool is_on = (ctx->ItemInfo(toggle_id).StatusFlags & ImGuiItemStatusFlags_Checked) != 0;
            if (is_on != on)
            {
                ctx->ItemClick(toggle_id);
                ctx->Yield(2);
            }
            IM_CHECK_NO_RET(((ctx->ItemInfo(toggle_id).StatusFlags & ImGuiItemStatusFlags_Checked) != 0) == on);
        }
    };

    // Step 2: both generators off, the inputs near 0 V.
    set_generators(false);
    // Long enough for the wedge check to have reset the link twice and given
    // up (0.17 s to enter, 2 s re-arm after each reconnect).
    settle_tracking(8.0);
    ctx->LogInfo("gain while the wizard ran: %.0fx to %.0fx", gain_lo, gain_hi);
    IM_CHECK_EQ_NO_RET(gain_lo, 8.0);
    IM_CHECK_EQ_NO_RET(gain_hi, 8.0);
    for (int ch = 1; ch <= 2; ch++)
    {
        std::vector<double>* d = librador_get_analog_data_by_rate(ch, 0.5, 30, 0.0, 0);
        IM_CHECK_NO_RET(d != nullptr && !d->empty());
        if (d == nullptr || d->empty())
            continue;
        double lo = 1e9, hi = -1e9;
        for (double v : *d)
        {
            lo = ImMin(lo, v);
            hi = ImMax(hi, v);
        }
        ctx->LogInfo("CH%d at %.0fx with the generator off: %.3f to %.3f V", ch,
            librador_get_oscilloscope_gain(), lo, hi);
        IM_CHECK_NO_RET(hi < 0.3 && lo > -0.3); // on scale, inside the wizard's 0 V window
    }
    // No reset dropped the link (a disconnect aborts the wizard), no popup.
    IM_CHECK_NO_RET(librador_is_connected() && librador_iso_thread_is_active());
    ImGuiWindow* popup = ctx->GetWindowByRef("//Warning!##UninitialisedModePopup");
    IM_CHECK_NO_RET(popup == nullptr || !popup->Active);
    ctx->SetRef("Calibration");
    IM_CHECK(ctx->ItemExists("Next##cal_next"));

    // Inputs back near the bias, so the stepped auto-gain keeps the gain the
    // wizard gives back (grounded inputs would clip it straight down again).
    set_generators(true);
    HwSettle(ctx, 1.0);
    ctx->SetRef("Calibration");
    ctx->ItemClick("Cancel##cal_cancel");
    HwSettle(ctx, 1.0);
    IM_CHECK_EQ(librador_get_oscilloscope_gain(), start_gain);
    SetMainRef(ctx);
    if (manual_64x)
        ctx->MenuClick("Scope/Hardware Gain/Auto"); // back to the default
}

// A USB reset must not silence the signal generators: Board::onConnected
// has the generators' settings sent again, so a
// generator that was running keeps running after the link comes back.
// Regression test for reconnect going dark (reset() used to send turnOff).
static void HwReconnectResendsSg2(ImGuiTestContext* ctx)
{
    if (!HwWaitConnected(ctx))
    {
        ctx->LogWarning("No Labrador board connected - skipping hardware test");
        return;
    }

    // Both channels sampling so OSC2 sees the SG2 loopback
    SetMainRef(ctx);
    ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
    IM_CHECK(toolbar.Window != nullptr);
    ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
    ctx->ItemClick("//##Combo_00/CH1 + CH2 oscilloscope");
    HwSettle(ctx, 0.5);

    // Drive SG2 through the UI like a user: Signals page, power toggle ON.
    EnsureSidePanelVisible(ctx);
    ctx->MenuClick("View/Side Panel Page/Signals");
    ctx->Yield(3);
    ImGuiTestItemInfo signals_w = ctx->WindowInfo("//Main Window/##sidepanel/Signals");
    IM_CHECK(signals_w.Window != nullptr);
    const ImGuiID toggle_id
        = ctx->GetID("sg2/Signal Generator 2 (SG2)_toggle", signals_w.Window->ID);
    if (ctx->ItemInfo(toggle_id, ImGuiTestOpFlags_NoError).ID == 0)
    {
        // Collapsible section may be closed from a previous session
        ctx->ItemClick("**/Signal Generator 2");
        ctx->Yield(2);
    }
    auto toggle_on = [&]() {
        ImGuiTestItemInfo info = ctx->ItemInfo(toggle_id);
        return (info.ID != 0) && (info.StatusFlags & ImGuiItemStatusFlags_Checked) != 0;
    };
    if (!toggle_on())
    {
        ctx->ItemClick(toggle_id);
        ctx->Yield(2);
    }
    IM_CHECK(toggle_on());
    HwSettle(ctx, 1.5); // default 1 kHz sine onto the loopback wire (real seconds)

    auto osc2_vpp = [&]() -> double {
        std::vector<double>* d = librador_get_analog_data(2, 0.05, 5000, 0.0, 0);
        if (d == nullptr || d->empty())
            return 0.0;
        double lo = 1e9, hi = -1e9;
        for (double v : *d)
        {
            lo = ImMin(lo, v);
            hi = ImMax(hi, v);
        }
        return hi - lo;
    };

    const double vpp_before = osc2_vpp();
    ctx->LogInfo("SG2/OSC2 before reset: Vpp = %.2f V", vpp_before);
    IM_CHECK_GT(vpp_before, 0.3); // the widget-driven signal must be live

    // Host-side USB reset (the Esc shortcut path). pollDevice reconnects and
    // Board::onConnected must re-push the generator settings by itself — no
    // UI interaction below this line until the post-reconnect capture.
    librador_reset_usb();
    IM_CHECK(HwWaitConnected(ctx, 10.0));
    HwSettle(ctx, 1.5); // fresh samples of the (resent) waveform (real seconds)

    const double vpp_after = osc2_vpp();
    ctx->LogInfo("SG2/OSC2 after reconnect: Vpp = %.2f V", vpp_after);
    IM_CHECK_GT(vpp_after, 0.3); // fails when the reconnect turned SG2 off

    // Leave the board quiet
    ctx->ItemClick(toggle_id);
    ctx->Yield(2);
}

// ---- Documentation screenshots (docshots) ------------------------------------
// Not regression tests: each stages a real, board-connected UI state for the
// user manual and dumps a frame (QaCapture into LABRADOR_QA_CAPTURE_DIR).
// Opt-in (--qa=docshots), like fuzz/predict. Harness: the hw loopback wiring
// (SG1->OSC1, SG2->OSC2).

static bool DocShotsReady(ImGuiTestContext* ctx)
{
    if (!HwWaitConnected(ctx))
    {
        ctx->LogWarning("No Labrador board connected - skipping doc shot");
        return false;
    }
    SetMainRef(ctx);
    ImGuiTestItemInfo toolbar = ctx->WindowInfo("//Main Window/##toolbar");
    IM_CHECK_RETV(toolbar.Window != nullptr, false);
    ctx->ItemClick(ctx->GetID("##toolbar_mode", toolbar.Window->ID));
    ctx->ItemClick("//##Combo_00/CH1 + CH2 oscilloscope");
    App::running()->state().trigger.on = true; // the waves stand still in the manual's pictures
    HwSettle(ctx, 0.5);
    return true;
}

// 1 kHz sine on a generator; phase in wave-table samples (25 = 90 degrees).
static void DocSine(ImGuiTestContext* ctx, int channel, double amp_v, int phase_samples)
{
    unsigned char wave[100];
    for (int i = 0; i < 100; i++)
        wave[i] = (unsigned char)(127.5
            + 127.5 * sin(2.0 * IM_PI * (i + phase_samples) / 100.0));
    IM_CHECK_GE(librador_update_signal_gen_settings(channel, wave, 100, 10.0, amp_v, 0.0), 0);
}

static void DocShot(ImGuiTestContext* ctx, const char* name)
{
    ParkMouse(ctx);
    ctx->Yield(4);
    QaCapture(ctx, name, "shot");
}

static void RegisterDocShotTests(ImGuiTestEngine* e)
{
    ImGuiTest* t = IM_REGISTER_TEST(e, "docshots", "scope_hero");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        DocSine(ctx, 1, 2.0, 0);
        HwSettle(ctx, 1.5);
        EnsureSidePanelVisible(ctx);
        ctx->MenuClick("View/Side Panel Page/Scope");
        ctx->Yield(4);
        ctx->ItemClick("**/Auto Fit##toolbar");
        HwSettle(ctx, 1.0);
        DocShot(ctx, "docs_scope_hero");
    };

    t = IM_REGISTER_TEST(e, "docshots", "scope_cursors");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        DocSine(ctx, 1, 2.0, 0);
        HwSettle(ctx, 1.5);
        ctx->ItemClick("**/Auto Fit##toolbar");
        HwSettle(ctx, 1.0);
        // Cursors spawn stacked at the plot-limits centre; drag them apart so
        // the "Cursor properties" readout shows a real ∆T/∆V measurement.
        // Centre of the plot's inner region: the ##plotarea child inset by the
        // Y-axis labels (left ~70px) and X-axis labels (bottom ~38px).
        ImGuiTestItemInfo plot_w = ctx->WindowInfo("//Main Window/##plotarea");
        IM_CHECK(plot_w.Window != nullptr);
        const ImRect pr = plot_w.Window->Rect();
        const ImVec2 centre(pr.Min.x + (pr.GetWidth() + 58.0f) * 0.5f,
            pr.Min.y + (pr.GetHeight() - 28.0f) * 0.5f);
        const float dx = pr.GetWidth() * 0.22f;
        const float dy = pr.GetHeight() * 0.10f;
        ctx->MenuClick("Scope/Cursor 1");
        ctx->Yield(4);
        ctx->MouseMoveToPos(centre);
        ctx->MouseDown(0);
        ctx->MouseMoveToPos(ImVec2(centre.x - dx, centre.y + dy));
        ctx->MouseUp(0);
        ctx->Yield(2);
        ctx->MenuClick("Scope/Cursor 2");
        ctx->Yield(4);
        ctx->MouseMoveToPos(centre);
        ctx->MouseDown(0);
        ctx->MouseMoveToPos(ImVec2(centre.x + dx, centre.y + dy));
        ctx->MouseUp(0);
        ctx->Yield(4);
        DocShot(ctx, "docs_scope_cursors");
        ctx->MenuClick("Scope/Cursor 1");
        ctx->MenuClick("Scope/Cursor 2");
    };

    t = IM_REGISTER_TEST(e, "docshots", "scope_sigprops");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        DocSine(ctx, 1, 2.0, 0);
        HwSettle(ctx, 1.5);
        ctx->ItemClick("**/Auto Fit##toolbar");
        HwSettle(ctx, 1.0);
        ctx->MenuClick("Scope/Signal Properties");
        ctx->Yield(6);
        DocShot(ctx, "docs_scope_sigprops");
        ctx->MenuClick("Scope/Signal Properties");
    };

    t = IM_REGISTER_TEST(e, "docshots", "xy_mode");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        DocSine(ctx, 1, 2.0, 0);
        DocSine(ctx, 2, 2.0, 25); // 90 degrees out of phase -> circle
        HwSettle(ctx, 1.5);
        ctx->MenuClick("Scope/XY Mode");
        ctx->Yield(4);
        ctx->ItemClick("**/Auto Fit##toolbar");
        HwSettle(ctx, 1.0);
        DocShot(ctx, "docs_xy_mode");
        ctx->MenuClick("Scope/XY Mode");
        unsigned char idle[16] = { 0 };
        librador_update_signal_gen_settings(2, idle, 16, 10.0, 0.0, 0.0);
    };

    t = IM_REGISTER_TEST(e, "docshots", "spectrum");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        DocSine(ctx, 1, 2.0, 0);
        HwSettle(ctx, 1.5);
        ctx->MenuClick("Tools/Spectrum Analyser");
        ctx->Yield(6);
        ImGuiTestItemInfo analysis_w
            = ctx->WindowInfo("//Main Window/##sidepanel/Analysis");
        IM_CHECK(analysis_w.Window != nullptr);
        // Default Gated mode auto-completes after max_time_s (1.0 s) and then
        // displays the FFT. The "Start Acquiring" button is ID-only
        // (##AcquireBtn) behind tab-bar/table override-ID scopes that no test
        // ref reaches, so click it by position: same table row as the
        // labelled "Auto Fit" button, in the column that starts at the
        // panel's left edge.
        ImGuiTestItemInfo autofit = ctx->ItemInfo("**/Auto Fit##SpectrumAnalyser");
        IM_CHECK(autofit.ID != 0);
        const float win_left = analysis_w.Window->Rect().Min.x;
        ctx->MouseMoveToPos(ImVec2(win_left * 0.6f + autofit.RectFull.Min.x * 0.4f,
            autofit.RectFull.GetCenter().y));
        ctx->MouseClick(0);
        HwSettle(ctx, 3.0); // 1 s gated capture of the live sine + FFT + draw
        ctx->ItemClick("**/Auto Fit##SpectrumAnalyser");
        ctx->Yield(4);
        DocShot(ctx, "docs_spectrum");
        ctx->MenuClick("Tools/Spectrum Analyser");
    };

    t = IM_REGISTER_TEST(e, "docshots", "signals_page");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        EnsureSidePanelVisible(ctx);
        ctx->MenuClick("View/Side Panel Page/Signals");
        ctx->Yield(3);
        ImGuiTestItemInfo signals_w
            = ctx->WindowInfo("//Main Window/##sidepanel/Signals");
        IM_CHECK(signals_w.Window != nullptr);
        for (int sg = 1; sg <= 2; sg++)
        {
            char toggle_path[64], header[40];
            snprintf(toggle_path, sizeof toggle_path,
                "sg%d/Signal Generator %d (SG%d)_toggle", sg, sg, sg);
            snprintf(header, sizeof header, "**/Signal Generator %d", sg);
            ImGuiID toggle_id = ctx->GetID(toggle_path, signals_w.Window->ID);
            if (ctx->ItemInfo(toggle_id, ImGuiTestOpFlags_NoError).ID == 0)
            {
                ctx->ItemClick(header);
                ctx->Yield(2);
            }
            ImGuiTestItemInfo info = ctx->ItemInfo(toggle_id);
            if (info.ID != 0 && (info.StatusFlags & ImGuiItemStatusFlags_Checked) == 0)
            {
                ctx->ItemClick(toggle_id);
                ctx->Yield(2);
            }
        }
        HwSettle(ctx, 1.5);
        ctx->ItemClick("**/Auto Fit##toolbar");
        HwSettle(ctx, 1.0);
        DocShot(ctx, "docs_signals_page");
    };

    // Panel tour: one shot per remaining side-panel page (SG1/SG2 still on
    // from signals_page, so the plot behind stays alive).
    t = IM_REGISTER_TEST(e, "docshots", "panel_pages");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        EnsureSidePanelVisible(ctx);
        const char* pages[] = { "PSU", "Meter", "Logic", "DAQ", "Analysis" };
        const char* names[] = { "docs_page_psu", "docs_page_meter",
            "docs_page_logic", "docs_page_daq", "docs_page_analysis" };
        for (int i = 0; i < 5; i++)
        {
            char path[64];
            snprintf(path, sizeof path, "View/Side Panel Page/%s", pages[i]);
            ctx->MenuClick(path);
            ctx->Yield(6);
            DocShot(ctx, names[i]);
        }
        ctx->MenuClick("View/Side Panel Page/Scope");
    };

    t = IM_REGISTER_TEST(e, "docshots", "themes_live");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        DocSine(ctx, 1, 2.0, 0);
        HwSettle(ctx, 1.5);
        ctx->ItemClick("**/Auto Fit##toolbar");
        HwSettle(ctx, 1.0);
        ctx->MenuClick("View/Theme/Phosphor Retro");
        ParkMouse(ctx);
        ctx->Yield(10);
        DocShot(ctx, "docs_theme_phosphor");
        ctx->MenuClick("View/Theme/Classic Light");
        ParkMouse(ctx);
        ctx->Yield(10);
        DocShot(ctx, "docs_theme_classic_light");
        ctx->MenuClick("View/Theme/Classic Dark");
        ParkMouse(ctx);
        ctx->Yield(10);
    };

    // Leave the board quiet and the app in its default state.
    t = IM_REGISTER_TEST(e, "docshots", "zz_cleanup");
    t->TestFunc = [](ImGuiTestContext* ctx) {
        if (!DocShotsReady(ctx))
            return;
        EnsureSidePanelVisible(ctx);
        ctx->MenuClick("View/Side Panel Page/Signals");
        ctx->Yield(3);
        ImGuiTestItemInfo signals_w
            = ctx->WindowInfo("//Main Window/##sidepanel/Signals");
        if (signals_w.Window != nullptr)
        {
            for (int sg = 1; sg <= 2; sg++)
            {
                char toggle_path[64];
                snprintf(toggle_path, sizeof toggle_path,
                    "sg%d/Signal Generator %d (SG%d)_toggle", sg, sg, sg);
                ImGuiID toggle_id = ctx->GetID(toggle_path, signals_w.Window->ID);
                ImGuiTestItemInfo info
                    = ctx->ItemInfo(toggle_id, ImGuiTestOpFlags_NoError);
                if (info.ID != 0
                    && (info.StatusFlags & ImGuiItemStatusFlags_Checked) != 0)
                {
                    ctx->ItemClick(toggle_id);
                    ctx->Yield(2);
                }
            }
        }
        unsigned char idle[16] = { 0 };
        librador_update_signal_gen_settings(1, idle, 16, 10.0, 0.0, 0.0);
        librador_update_signal_gen_settings(2, idle, 16, 10.0, 0.0, 0.0);
        ctx->MenuClick("View/Side Panel Page/Scope");
        ctx->Yield(2);
    };
}

static void RegisterHwTests(ImGuiTestEngine* e)
{
    ImGuiTest* t = IM_REGISTER_TEST(e, "hw", "loopback_sg1_osc1");
    t->TestFunc = [](ImGuiTestContext* ctx) { HwLoopback(ctx, 1); };
    t = IM_REGISTER_TEST(e, "hw", "loopback_sg2_osc2");
    t->TestFunc = [](ImGuiTestContext* ctx) { HwLoopback(ctx, 2); };
    t = IM_REGISTER_TEST(e, "hw", "pause_inspect_buffer");
    t->TestFunc = [](ImGuiTestContext* ctx) { HwPauseInspect(ctx); };
    t = IM_REGISTER_TEST(e, "hw", "reconnect_resends_sg2");
    t->TestFunc = [](ImGuiTestContext* ctx) { HwReconnectResendsSg2(ctx); };
    t = IM_REGISTER_TEST(e, "hw", "max_gain_no_wedge_popup");
    t->TestFunc = [](ImGuiTestContext* ctx) { HwMaxGainNoWedgePopup(ctx); };
    // Needs LABRADOR_SG1/2=sine:1000:0.15:1.55 (see the test).
    t = IM_REGISTER_TEST(e, "hw", "calibration_grounded_no_wedge_auto");
    t->TestFunc = [](ImGuiTestContext* ctx) { HwCalibrationGroundedNoWedge(ctx, false); };
    t = IM_REGISTER_TEST(e, "hw", "calibration_grounded_no_wedge_manual64");
    t->TestFunc = [](ImGuiTestContext* ctx) { HwCalibrationGroundedNoWedge(ctx, true); };
}

// ---- Engine lifecycle ---------------------------------------------------------

void QaSetup(const char* run_filter)
{
    g_headless = (run_filter != nullptr);
    // Bare --qa means the stable regression suite; the fuzz categories are
    // opt-in (--qa=fuzz or individual test names).
    if (run_filter != nullptr && strcmp(run_filter, "all") == 0)
        run_filter = "gui,hw";

    g_engine = ImGuiTestEngine_CreateContext();
    ImGuiTestEngineIO& io = ImGuiTestEngine_GetIO(g_engine);
    io.ConfigVerboseLevel = ImGuiTestVerboseLevel_Info;
    io.ConfigVerboseLevelOnError = ImGuiTestVerboseLevel_Debug;
    io.ConfigRunSpeed = ImGuiTestRunSpeed_Fast;
    io.ConfigNoThrottle = g_headless;
    io.ConfigLogToTTY = g_headless;

    RegisterGuiTests(g_engine);
    RegisterFuzzTests(g_engine);
    RegisterPredictScenarios(g_engine);
    RegisterHwTests(g_engine);
    RegisterDocShotTests(g_engine);

    ImGuiTestEngine_Start(g_engine, ImGui::GetCurrentContext());
    ImGuiTestEngine_InstallDefaultCrashHandler();

    if (g_headless)
        ImGuiTestEngine_QueueTests(g_engine, ImGuiTestGroup_Tests, run_filter,
            ImGuiTestRunFlags_RunFromCommandLine);
}

void QaDrawUI()
{
    if (g_engine != nullptr && !g_headless)
    {
        static bool open = true;
        ImGuiTestEngine_ShowTestEngineWindows(g_engine, &open);
    }
}

void QaPostSwap()
{
    if (g_engine != nullptr)
        ImGuiTestEngine_PostSwap(g_engine);
}

bool QaFinished()
{
    return g_engine != nullptr && ImGuiTestEngine_IsTestQueueEmpty(g_engine);
}

int QaReportAndExitCode()
{
    ImGuiTestEngineResultSummary summary;
    ImGuiTestEngine_GetResultSummary(g_engine, &summary);
    fprintf(stderr, "QA: %d/%d tests passed (%d in queue at exit)\n",
        summary.CountSuccess, summary.CountTested, summary.CountInQueue);
    return (summary.CountSuccess == summary.CountTested) ? 0 : 1;
}

void QaShutdown()
{
    if (g_engine == nullptr)
        return;
    ImGuiTestEngine_Stop(g_engine);
    // The engine context must outlive the ImGui context (destroyed in
    // ~AppBase), so it is deliberately leaked — the process is exiting.
    g_engine = nullptr;
}

#endif // LABRADOR_QA
