#include "autoqa/AutoQa.h"

#include "app/App.h"
#include "app/settings.h"
#include "autoqa/HwTests.h"
#include "autoqa/Png.h"
#include "autoqa/ReplugTests.h"
#include "instruments/PlotWidget.hpp"
#include "platform/paths.h"
#include "state/InstrumentState.h"
#include "ui/Frontend.h"

#include "JsonWriter.h"
#include "librador.h"
#include "librador_platform.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace autoqa
{
// --- the screenshot matrix -------------------------------------------------
static const char* const THEMES[][2] = {
    {"classic-dark", "Classic Dark"},       {"classic-light", "Classic Light"},
    {"phosphor-retro", "Phosphor Retro"},   {"phosphor-modern", "Phosphor Modern"},
    {"amber-retro", "Amber Retro"},         {"amber-modern", "Amber Modern"},
    {"vector-retro", "Vector Retro"},       {"vector-modern", "Vector Modern"},
};
// desk_panel_page values (DesktopFrontend::Panel)
static const char* const PAGES[] = {"Scope", "Signals", "PSU", "Meter", "Logic", "DAQ", "Analysis"};

// Live signals for the board-connected shots, inside the app's limits at its
// default 4.5 V PSU (env hook read by every frontend, app/StartupSignal.h).
// Neither period is a multiple of the 1 ms USB frame (891 Hz: 1.122 ms, 557 Hz:
// 1.795 ms), so a dropped frame shows up in the screenshot as a kink in the sine
// or a mis-sized square pulse. A 1 kHz or 500 Hz signal repeats exactly every
// frame or two, so it looks perfect even when every other frame is lost.
static const char* const SG1_SIGNAL = "sine:891:2:0.5";
static const char* const SG2_SIGNAL = "square:557:1.5:0.3";

static const char* PAGE_EXPECT[] = {
    "the Scope page: acquisition, display, trigger, probe and math channel controls",
    "the Signals page with both signal generator sections switched on, their waveform pickers, "
    "frequency, Vpeak-peak and Vbase fields and small waveform previews",
    "the PSU page with the power supply voltage slider at 4.5 V",
    "the Meter page, which asks for multimeter mode while the inputs are in oscilloscope mode",
    "the Logic page with the logic analyser, decoder and digital output controls",
    "the DAQ page with the data logger controls",
    "the Analysis page with the spectrum and network analyser controls",
};

struct Shot
{
    App::LayoutMode layout;
    const char* layout_name;
    int width, height;
    int theme; // index into THEMES
    int page;
    float font_scale;
    bool board;
    bool pinout = false; // Help > Pinout Diagram open over the layout
    bool network = false; // the network analyser on, over its whole range

    std::string id() const
    {
        char text[160];
        const bool panel = layout == App::LayoutMode::Desktop || layout == App::LayoutMode::Tablet;
        std::string page_part = panel ? std::string(".") + PAGES[page] : std::string();
        std::transform(page_part.begin(), page_part.end(), page_part.begin(), ::tolower);
        std::snprintf(text, sizeof text, "gui.%s_%dx%d.%s%s%s%s.text%d.%s", layout_name, width, height,
                      THEMES[theme][0], page_part.c_str(), pinout ? ".pinout" : "", network ? ".network" : "",
                      static_cast<int>(std::lround(font_scale * 100)), board ? "board" : "noboard");
        return text;
    }

    std::string caption() const
    {
        char text[240];
        const bool panel = layout == App::LayoutMode::Desktop || layout == App::LayoutMode::Tablet;
        std::snprintf(text, sizeof text, "%s layout at %dx%d, %s theme%s%s%s%s, text size %g, %s", layout_name,
                      width, height, THEMES[theme][1], panel ? ", " : "", panel ? (std::string(PAGES[page]) + " page").c_str() : "",
                      pinout ? ", Pinout Diagram window open" : "", network ? ", network analyser on" : "", font_scale, board ? "board connected, generators looped back" : "USB disabled (no board)");
        return text;
    }

    std::string expect() const
    {
        if (pinout)
            return "The General help window in the middle of the app, with the pinout diagram unfolded in it: the "
                   "whole board as a faded photo on white, each square on its pin, all labels horizontal and "
                   "readable, no two pins with the same short name, and no label cut off by the window's edge or crossed by another pin's line.";
        if (network)
            return "The desktop layout with the side panel's Analysis page on its Network Analyser tab: the Frequency "
                   "Range slider spans its whole track, labelled 1 Hz and 62.5 kHz with neither label cut off or "
                   "overlapping, and the empty magnitude plot under the scope runs from 1 Hz to 62.5 kHz. No label is "
                   "cut off and no widget overlaps another.";
        const std::string theme = THEMES[theme_index()][1];
        const std::string id = THEMES[theme_index()][0];
        const std::string style = id.rfind("classic", 0) == 0 ? "plain bordered panels"
                                                              : "a CRT-style bezel and segment frames";
        std::string plot;
        if (board)
            plot = "The plot shows two live traces, CH1 an 891 Hz sine between about 0.5 and 2.5 V (about "
                   "27 cycles across the 30 ms window) and CH2 a 557 Hz square between about 0.3 and 1.8 V "
                   "(about 17 cycles, high and low halves equal), and the board is reported connected. These "
                   "frequencies don't line up with the 1 ms USB frame, so a lost frame shows as a kink or step "
                   "in the sine or square pulses of uneven width; any of those, or a signal at twice its "
                   "frequency, means the USB link is losing frames, which is a failure.";
        else
            plot = "The plot is empty because USB is disabled, and the status reports no board.";
        const std::string text = font_scale > 1.0f ? " Text is drawn larger than normal and everything still fits."
                                 : font_scale < 1.0f ? " Text is drawn smaller than normal and stays readable."
                                                     : "";
        const std::string common = " No label is cut off, no widget overlaps another or spills out of its "
                                   "frame, and text contrasts clearly with its background.";
        switch (layout)
        {
        case App::LayoutMode::Desktop:
            return "The desktop layout in the " + theme + " theme (" + style +
                   "): menu bar and toolbar along the top, the plot filling the left, and the side panel "
                   "on the right showing " + PAGE_EXPECT[page] + ". " + plot + text + common;
        case App::LayoutMode::Tablet:
            return "The tablet layout (the desktop arrangement with touch-sized controls) in the " + theme +
                   " theme, side panel showing " + PAGE_EXPECT[page] + ". " + plot + text + common;
        case App::LayoutMode::Compact:
            return "The compact touch layout for 800x480 screens in the " + theme +
                   " theme: a large plot with big touch buttons around it, the SG1 and SG2 buttons naming "
                   "the running signals (an 891 Hz sine and a 557 Hz square). " + plot + text + common;
        default:
            if (board)
                plot = "The plot shows CH1's live 891 Hz sine between about 0.5 and 2.5 V and CH2's 557 Hz square, "
                       "both as fast oscillations across the whole window: the settings are those of the layout "
                       "shown before this one, with both channels on.";
            return "The mobile tile layout in the " + theme + " theme: the plot above a row of control tiles "
                   "(Inputs, Logic Dec., DAQ) whose controls all fit inside the window. " + plot + text + common;
        }
    }

    int theme_index() const { return theme; }
};

static std::vector<Shot> shotMatrix()
{
    using L = App::LayoutMode;
    std::vector<Shot> shots;
    for (int t = 0; t < 8; t++) // every theme on the Scope page
        shots.push_back({L::Desktop, "desktop", 1280, 720, t, 0, 1.0f, true});
    for (const int t : {0, 2}) // every page in a classic and a CRT theme
        for (int p = 1; p < 7; p++)
            shots.push_back({L::Desktop, "desktop", 1280, 720, t, p, 1.0f, true});
    for (const float s : {0.85f, 1.2f, 1.45f}) // text sizes on the Scope and Signals pages
        for (const int p : {0, 1})
            shots.push_back({L::Desktop, "desktop", 1280, 720, 0, p, s, true});
    shots.push_back({L::Compact, "compact", 800, 480, 0, 0, 1.0f, true});
    shots.push_back({L::Compact, "compact", 800, 480, 2, 0, 1.0f, true});
    shots.push_back({L::Tablet, "tablet", 1024, 768, 0, 0, 1.0f, true});
    shots.push_back({L::Tablet, "tablet", 1280, 720, 5, 1, 1.0f, true});
    shots.push_back({L::Mobile, "mobile", 480, 720, 0, 0, 1.0f, true});
    // once more after the mobile layout, which is built differently from all the others
    shots.push_back({L::Compact, "compact", 800, 480, 1, 0, 1.0f, true});
    // and the same app with USB switched off
    shots.push_back({L::Desktop, "desktop", 1280, 720, 0, 0, 1.0f, false});
    shots.push_back({L::Desktop, "desktop", 1280, 720, 2, 1, 1.0f, false});
    shots.push_back({L::Compact, "compact", 800, 480, 0, 0, 1.0f, false});
    shots.push_back({L::Tablet, "tablet", 1024, 768, 0, 0, 1.0f, false});
    shots.push_back({L::Mobile, "mobile", 480, 720, 0, 0, 1.0f, false});
    // Help > Pinout Diagram, on a dark and a light theme
    shots.push_back({L::Desktop, "desktop", 1280, 720, 0, 0, 1.0f, false, true});
    shots.push_back({L::Desktop, "desktop", 1280, 720, 1, 0, 1.0f, false, true});
    // the network analyser over its whole range, at normal and at the largest text
    for (const float s : {1.0f, 1.45f})
        shots.push_back({L::Desktop, "desktop", 1280, 720, 0, 6, s, false, false, true});
    return shots;
}

// Seconds a shot waits before its frame is taken: the first board shot gives the
// app time to find, connect to and stream from the board; later ones only let
// the new layout, theme or size settle and the traces refill.
static constexpr double FIRST_BOARD_SETTLE_S = 6.0;
static constexpr double SHOT_SETTLE_S = 1.5;
static constexpr int SHOT_MIN_FRAMES = 10;
static constexpr double WINDOW_RESIZE_TIMEOUT_S = 5.0;

// --- environment facts for the report ---------------------------------------
static std::string isoNow()
{
    const std::time_t now = std::time(nullptr);
    const std::tm tm = *std::gmtime(&now); // main thread only
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return text;
}

static std::string osVersion()
{
#if defined(__APPLE__)
    char version[64];
    size_t size = sizeof version;
    if (sysctlbyname("kern.osproductversion", version, &size, nullptr, 0) != 0)
        throw std::runtime_error("sysctl kern.osproductversion failed");
    return version;
#elif defined(_WIN32)
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto rtl = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (!rtl)
        throw std::runtime_error("RtlGetVersion is missing");
    RTL_OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof info;
    rtl(&info);
    char text[64];
    std::snprintf(text, sizeof text, "%lu.%lu.%lu", info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber);
    return text;
#else
    std::ifstream release("/etc/os-release");
    for (std::string line; std::getline(release, line);)
        if (line.rfind("PRETTY_NAME=", 0) == 0)
        {
            std::string v = line.substr(12);
            if (v.size() >= 2 && v.front() == '"')
                v = v.substr(1, v.size() - 2);
            return v;
        }
    throw std::runtime_error("/etc/os-release has no PRETTY_NAME");
#endif
}

static std::string hostName()
{
#if defined(_WIN32)
    char name[256];
    DWORD size = sizeof name;
    if (!GetComputerNameA(name, &size))
        throw std::runtime_error("GetComputerName failed");
    return name;
#else
    char name[256];
    if (gethostname(name, sizeof name) != 0)
        throw std::runtime_error("gethostname failed");
    name[sizeof name - 1] = '\0';
    return name;
#endif
}

static const char* archName()
{
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#elif defined(__arm__)
    return "arm";
#else
    return "unknown";
#endif
}

// --- AutoQa --------------------------------------------------------------------
static const char* const WINDOW_TEST_ID = "gui.window.on_screen";
static const char* const SETTINGS_TEST_ID = "gui.settings.saved";

// One notch of the ordinary mouse wheel, up, in the desktop layout. Up zooms in, about the
// pointer, as in the Qt app; a notch divides a span by 1.1 (implot.cpp's UpdateInput).
struct WheelCase
{
    const char* id;
    bool on_time_axis; // else over the plot area
    bool ctrl;         // Ctrl held, or Cmd on macOS
    bool zooms_time;   // else voltage
    const char* where; // for the captions
};
static constexpr WheelCase WHEEL_CASES[] = {
    {"gui.plot.wheel", false, false, false, "the plot area"},
    {"gui.plot.wheel_ctrl", false, true, true, "the plot area, with Ctrl (Cmd on macOS) held"},
    {"gui.plot.wheel_on_time_axis", true, false, true, "the time axis"},
};
static const WheelCase* wheelCaseFor(const std::string& id)
{
    for (const WheelCase& wheel : WHEEL_CASES)
        if (id == wheel.id)
            return &wheel;
    return nullptr;
}
static constexpr double WHEEL_NOTCH = 1.1;
static const char* const PER_DIV_TEST_ID = "gui.plot.per_div";
#ifdef __APPLE__
static constexpr ImGuiKey WHEEL_CTRL = ImGuiMod_Super; // as SDL's backend reports Cmd
#else
static constexpr ImGuiKey WHEEL_CTRL = ImGuiMod_Ctrl;
#endif

std::vector<TestSpec> screenshotTestSpecs()
{
    std::vector<TestSpec> specs;
    specs.push_back(TestSpec{WINDOW_TEST_ID, "gui",
                             "The window opens inside the screen's usable area, title bar included", {}, {}});
    specs.push_back(TestSpec{SETTINGS_TEST_ID, "gui",
                             "Calibration and gain saved by the app are read back as a restarted app reads them, "
                             "in the user's settings folder and in a folder with a non-ASCII name",
                             {}, {}});
    for (const Shot& shot : shotMatrix())
        specs.push_back(TestSpec{shot.id(), "gui", "Screenshot: " + shot.caption(),
                                 shot.board ? std::vector<std::string>{"board"} : std::vector<std::string>{}, {}});
    specs.push_back(TestSpec{PER_DIV_TEST_ID, "gui",
                             "In the desktop layout, clicking - beside Time/div and Volts/div makes each one step "
                             "smaller, and the plot shows 10 of the new time divisions by 8 of the new voltage ones",
                             {}, {}});
    for (const WheelCase& wheel : WHEEL_CASES)
        specs.push_back(TestSpec{wheel.id, "gui",
                                 std::string("In the desktop layout, one notch up of the ordinary mouse wheel with the "
                                             "pointer on ") +
                                     wheel.where + " zooms in on " + (wheel.zooms_time ? "time" : "voltage") +
                                     " about the pointer and leaves the other axis as it was",
                                 {}, {}});
    return specs;
}

// While a worker test reports progress, a line of it goes to progress.log at least this
// often (the QA server takes 10 minutes without a new line for a hang). Only progress the
// test itself reports is logged, so a test that hangs still stops the log.
static constexpr double HEARTBEAT_S = 20.0;

static librador_host_hooks g_saved_hooks;
static librador_logger_p g_saved_logger = nullptr;
static void* g_saved_logger_userdata = nullptr;

AutoQa::AutoQa(std::string out_dir, std::string exe_path, Plan plan)
    : m_out(std::move(out_dir)), m_exe(std::move(exe_path)), m_plan(std::move(plan)), m_started_at(isoNow()),
      m_t0(nowSeconds()), m_runner(m_out, [this](const std::string& line) { log(line); })
{
    if (!SDL_CreateDirectory(m_out.c_str()))
        throw std::runtime_error("cannot create " + m_out + ": " + SDL_GetError());
    const std::string progress = m_out + "/progress.log";
    m_progress = std::fopen(progress.c_str(), "w");
    if (!m_progress)
        throw std::runtime_error("cannot create " + progress);
    log(std::string("labrador --auto-qa ") + m_out + " (" + m_exe + ")");
    std::string selection = "every test";
    if (m_plan.options.selection)
    {
        selection.clear();
        for (const std::string& item : *m_plan.options.selection)
            selection += (selection.empty() ? "" : ",") + item;
    }
    log(std::string("level ") + levelName(m_plan.options.level) + ", " + selection + ", repeat " +
        std::to_string(m_plan.options.repeat) + ": " + std::to_string(m_plan.entries.size()) + " planned tests");

    // The run must not depend on the caller's environment: the testing hooks the
    // app reads are cleared, and both generators start on so the board-connected
    // screenshots show live traces.
    SDL_Environment* env = SDL_GetEnvironment();
    for (const char* var : {"LABRADOR_NO_USB", "LABRADOR_LAYOUT", "LABRADOR_WINDOW_SIZE", "LABRADOR_FRAME_DUMP"})
        SDL_UnsetEnvironmentVariable(env, var);
    SDL_SetEnvironmentVariable(env, "LABRADOR_SG1", SG1_SIGNAL, true);
    SDL_SetEnvironmentVariable(env, "LABRADOR_SG2", SG2_SIGNAL, true);

    m_shots = shotMatrix();
    m_hw = std::make_unique<HardwareTests>(m_runner, m_out, m_plan.options.level,
                                           [this](const std::string& s) { setStatus(s); });
    m_replug = std::make_unique<ReplugTests>(
        m_runner, *m_hw, m_out, [this](const std::string& s) { setStatus(s); },
        [this](const std::string& line) { log(line); });
    m_runner.setPlanned(static_cast<int>(m_plan.entries.size()));
    m_runner.setOnRecorded([this]() { writeReport(false); });
    // The whole plan is in report.json before the first test starts.
    writeReport(false);
}

AutoQa::~AutoQa()
{
    if (m_worker.joinable())
        m_worker.join();
    if (m_progress)
        std::fclose(m_progress);
}

std::string AutoQa::settingsPath() const
{
    return m_out + "/isolated-settings/settings.ini";
}

void AutoQa::log(const std::string& line)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const double now = nowSeconds();
    m_last_line_t = now;
    char stamp[32];
    std::snprintf(stamp, sizeof stamp, "[%7.1f s] ", now - m_t0);
    std::fprintf(m_progress, "%s%s\n", stamp, line.c_str());
    std::fflush(m_progress);
    std::printf("auto-qa %s%s\n", stamp, line.c_str());
    std::fflush(stdout);
}

void AutoQa::setStatus(const std::string& status)
{
    bool heartbeat;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status = status;
        heartbeat = nowSeconds() - m_last_line_t >= HEARTBEAT_S;
    }
    if (heartbeat)
        log("  " + status);
}

std::string AutoQa::statusText() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status;
}

void AutoQa::frame(App& app)
{
    if (!m_opened_window)
        m_opened_window = app.windowPlacement();
    switch (m_phase)
    {
    case Phase::Start: startIteration(app); break;
    case Phase::Hardware:
        if (m_worker_done)
            finishHardware(app);
        break;
    case Phase::Shots: shotFrame(app); break;
    case Phase::Firmware:
        if (m_worker_done)
            finishFirmware(app);
        break;
    case Phase::Replug:
        if (m_replug->frame(app))
            finishReplug(app);
        break;
    case Phase::Done: break;
    }
}

void AutoQa::startIteration(App& app)
{
    m_iteration++;
    const int repeat = m_plan.options.repeat;
    if (repeat > 1)
        log("iteration " + std::to_string(m_iteration) + "/" + std::to_string(repeat));
    // Every iteration starts from the state the first one started from.
    m_runner.startIteration(m_iteration, repeat);
    m_hw->startIteration();
    if (m_usb_disabled)
    {
        app.enableUsb();
        m_usb_disabled = false;
    }
    // After USB was off, the first board shot gives the app the long settle again.
    m_board_seen_streaming = false;
    m_iter_hw.clear();
    m_iter_shots.clear();
    m_iter_firmware.clear();
    m_iter_replug.clear();
    for (const PlannedTest& p : m_plan.entries)
    {
        if (p.iteration != m_iteration)
            continue;
        if (p.test.group == "hw")
            m_iter_hw.push_back(p);
        else if (p.test.group == "gui")
            m_iter_shots.push_back(p);
        else if (p.test.group == "firmware")
            m_iter_firmware.push_back(p);
        else if (p.test.group == "replug")
            m_iter_replug.push_back(p);
        else
            throw std::logic_error("planned test " + p.test.id + " has the unknown group " + p.test.group);
    }
    startHardware(app);
}

void AutoQa::startWorker(std::function<void()> work)
{
    // The worker opens its own librador sessions; the app's own one (and its
    // log sink and flash-request hook, which would queue a flash dialog when the
    // round trip leaves old firmware on the board) is set aside until it is done.
    g_saved_hooks = librador_get_host_hooks();
    g_saved_logger = librador_logger_get();
    g_saved_logger_userdata = librador_logger_get_userdata();
    librador_set_host_hooks(librador_host_hooks());
    librador_exit();
    m_worker_done = false;
    m_worker_error.clear();
    m_worker = std::thread([this, work]() {
        try
        {
            work();
        }
        catch (const std::exception& e)
        {
            m_worker_error = e.what(); // reported as its own failed test by the caller
        }
        m_worker_done = true;
    });
}

void AutoQa::restoreAppSession()
{
    m_worker.join();
    if (librador_init(LABRADOR_TRANSPORT_AUTO) < 0)
        throw std::runtime_error("librador_init failed after the auto-QA worker");
    librador_logger_set(g_saved_logger_userdata, g_saved_logger);
    librador_set_host_hooks(g_saved_hooks);
}

void AutoQa::startHardware(App& app)
{
    if (m_iter_hw.empty())
    {
        log("phase 1/4: hardware tests: none planned, skipped");
        startShots(app);
        return;
    }
    log("phase 1/4: hardware tests");
    m_phase = Phase::Hardware;
    startWorker([this]() { m_hw->run(m_iter_hw); });
}

void AutoQa::finishHardware(App& app)
{
    restoreAppSession();
    if (!m_worker_error.empty())
        m_runner.recordFailure("hw.suite", "hw", "The hardware test sequence ran to the end",
                               "the hardware tests stopped early: " + m_worker_error);
    startShots(app);
}

void AutoQa::startShots(App& app)
{
    if (m_iter_shots.empty())
    {
        log("phase 2/4: screenshot tour: none planned, skipped");
        startFirmware(app);
        return;
    }
    log("phase 2/4: screenshot tour (" + std::to_string(m_iter_shots.size()) + " shots)");
    m_phase = Phase::Shots;
    m_shot = 0;
    m_step = ShotStep::Setup;
}

void AutoQa::startFirmware(App& app)
{
    if (m_iter_firmware.empty())
    {
        log("phase 3/4: firmware round trip: none planned, skipped");
        startReplug(app);
        return;
    }
    log("phase 3/4: firmware round trip");
    m_phase = Phase::Firmware;
    startWorker([this]() { m_hw->run(m_iter_firmware); });
}

void AutoQa::finishFirmware(App& app)
{
    restoreAppSession();
    if (!m_worker_error.empty())
        m_runner.recordFailure("firmware.suite", "firmware", "The firmware round trip ran to the end",
                               "the firmware round trip stopped early: " + m_worker_error);
    startReplug(app);
}

void AutoQa::startReplug(App& app)
{
    if (m_iter_replug.empty())
    {
        log("phase 4/4: replug tests: none planned, skipped");
        finishIteration(app);
        return;
    }
    log("phase 4/4: replug tests");
    if (m_usb_disabled)
    {
        app.enableUsb();
        m_usb_disabled = false;
    }
    m_phase = Phase::Replug;
    m_replug->start(m_iter_replug);
}

void AutoQa::finishReplug(App& app)
{
    if (!m_replug->error().empty())
        m_runner.recordFailure("replug.suite", "replug", "The replug tests ran to the end",
                               "the replug tests stopped early: " + m_replug->error());
    finishIteration(app);
}

void AutoQa::finishIteration(App& app)
{
    if (m_iteration < m_plan.options.repeat)
    {
        m_phase = Phase::Start; // the next frame starts the next iteration
        return;
    }
    finish(app);
}

const Shot& AutoQa::shotFor(const std::string& id) const
{
    for (const Shot& shot : m_shots)
        if (shot.id() == id)
            return shot;
    throw std::logic_error("the plan holds " + id + ", which is not a screenshot of the tour");
}

void AutoQa::shotFrame(App& app)
{
    if (m_shot >= m_iter_shots.size())
    {
        startFirmware(app);
        return;
    }
    const PlannedTest& planned = m_iter_shots[m_shot];
    if (planned.test.id == WINDOW_TEST_ID)
    {
        m_runner.run(planned.test, [this](TestContext& ctx) { evaluateWindowPlacement(ctx); });
        m_shot++;
        return;
    }
    if (planned.test.id == SETTINGS_TEST_ID)
    {
        m_runner.run(planned.test, [this](TestContext& ctx) { evaluateSettingsSaved(ctx); });
        m_shot++;
        return;
    }
    if (const WheelCase* wheel = wheelCaseFor(planned.test.id))
    {
        plotTestFrame(app, planned, [&](TestContext& ctx) { return wheelStep(app, ctx, *wheel); });
        return;
    }
    if (planned.test.id == PER_DIV_TEST_ID)
    {
        plotTestFrame(app, planned, [&](TestContext& ctx) { return perDivStep(app, ctx); });
        return;
    }
    const Shot& shot = shotFor(planned.test.id);
    switch (m_step)
    {
    case ShotStep::Setup:
    {
        if (!shot.board && !m_usb_disabled)
        {
            app.disableUsb();
            m_usb_disabled = true;
        }
        if (!m_runner.begin(planned.test))
        {
            m_shot++; // precondition unmet: recorded already
            return;
        }
        app.setLayoutMode(shot.layout);
        app.setThemeId(THEMES[shot.theme][0]);
        app.setFontScale(shot.font_scale);
        app.setWindowSize(shot.width, shot.height);
        app.showSidePanelPage(shot.page);
        app.showPinoutDiagram(shot.pinout);
        app.showNetworkAnalyser(shot.network);
        m_step = ShotStep::Settle;
        m_step_start = nowSeconds();
        m_step_frames = 0;
        m_stable_frames = 0;
        return;
    }
    case ShotStep::Settle:
    {
        // The side panel page needs the frontend for this layout, which exists
        // from the first frame after the layout switch.
        app.showSidePanelPage(shot.page);
        app.showPinoutDiagram(shot.pinout);
        app.showNetworkAnalyser(shot.network);
        m_step_frames++;
        int w, h;
        app.windowPixelSize(&w, &h);
        m_stable_frames = (w == m_last_w && h == m_last_h) ? m_stable_frames + 1 : 0;
        m_last_w = w;
        m_last_h = h;
        const double settle = (shot.board && !m_board_seen_streaming) ? FIRST_BOARD_SETTLE_S : SHOT_SETTLE_S;
        const double elapsed = nowSeconds() - m_step_start;
        if (m_step_frames >= SHOT_MIN_FRAMES && elapsed >= settle &&
            (m_stable_frames >= 3 || elapsed >= settle + WINDOW_RESIZE_TIMEOUT_S))
        {
            app.requestFrameCapture();
            m_step = ShotStep::Capture;
        }
        return;
    }
    case ShotStep::Capture:
    {
        int w = 0, h = 0;
        std::vector<unsigned char> rgb;
        if (!app.takeFrameCapture(&w, &h, &rgb))
            return; // the capture happens after this frame renders
        std::string failure, skip, error;
        try
        {
            // The Runner's open context for this shot.
            TestContext* ctx = m_runner.openContext();
            evaluateShot(app, *ctx, shot, w, h, rgb);
        }
        catch (const TestFailed& e)
        {
            failure = e.message;
        }
        catch (const TestSkipped& e)
        {
            skip = e.message;
        }
        catch (const std::exception& e)
        {
            error = e.what();
        }
        m_runner.finish(failure, skip, error);
        // What follows the tour uses the same window: leave it nothing extra.
        app.showPinoutDiagram(false);
        app.showNetworkAnalyser(false);
        m_shot++;
        m_step = ShotStep::Setup;
        return;
    }
    }
}

void AutoQa::plotTestFrame(App& app, const PlannedTest& planned, const std::function<bool(TestContext&)>& step)
{
    if (!m_plot_test_open)
    {
        if (!m_runner.begin(planned.test))
        {
            m_shot++; // precondition unmet: recorded already
            return;
        }
        app.setLayoutMode(App::LayoutMode::Desktop);
        app.setThemeId(THEMES[0][0]);
        app.setFontScale(1.0f);
        app.setWindowSize(1280, 720);
        app.showSidePanelPage(0);
        m_plot_test_open = true;
        m_wheel_step = WheelStep::Settle;
        m_per_div_step = PerDivStep::Settle;
        m_step_start = nowSeconds();
        m_step_frames = 0;
        m_stable_frames = 0;
        return;
    }
    std::string failure, skip, error;
    try
    {
        if (!step(*m_runner.openContext()))
            return; // goes on next frame
    }
    catch (const TestFailed& e)
    {
        failure = e.message;
    }
    catch (const TestSkipped& e)
    {
        skip = e.message;
    }
    catch (const std::exception& e)
    {
        error = e.what();
    }
    // ImGui no longer sees Ctrl held, nor a pointer until the system's next moves, so no
    // later screenshot shows what was under it highlighted.
    ImGui::GetIO().AddKeyEvent(WHEEL_CTRL, false);
    ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    m_runner.finish(failure, skip, error);
    m_shot++;
    m_plot_test_open = false;
}

bool AutoQa::plotSettled(App& app)
{
    app.showSidePanelPage(0);
    int w, h;
    app.windowPixelSize(&w, &h);
    m_stable_frames = (w == m_last_w && h == m_last_h) ? m_stable_frames + 1 : 0;
    m_last_w = w;
    m_last_h = h;
    const double elapsed = nowSeconds() - m_step_start;
    if (m_step_frames < SHOT_MIN_FRAMES || elapsed < SHOT_SETTLE_S ||
        (m_stable_frames < 3 && elapsed < SHOT_SETTLE_S + WINDOW_RESIZE_TIMEOUT_S))
        return false;
    if (!app.scopePlot().VisibleXValid)
        throw std::runtime_error("the desktop layout's scope plot has not drawn its time view");
    return true;
}

bool AutoQa::clicked(const ImRect& button)
{
    if (button.GetWidth() < 1.0f || button.GetHeight() < 1.0f)
        throw std::runtime_error("the button to click has no area on screen");
    ImGui::TeleportMousePos(ImVec2(std::floor(button.GetCenter().x), std::floor(button.GetCenter().y)));
    if (m_step_frames == 3)
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    if (m_step_frames == 5)
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    return m_step_frames >= 10; // released, and the plot redrawn at the new scale
}

bool AutoQa::perDivStep(App& app, TestContext& ctx)
{
    const PlotWidget& plot = app.scopePlot();
    m_step_frames++;
    switch (m_per_div_step)
    {
    case PerDivStep::Settle:
        if (!plotSettled(app))
            return false;
        app.requestFrameCapture();
        m_per_div_step = PerDivStep::ShotBefore;
        return false;
    case PerDivStep::ShotBefore:
    {
        int w = 0, h = 0;
        std::vector<unsigned char> rgb;
        if (!app.takeFrameCapture(&w, &h, &rgb))
            return false; // the capture happens after this frame renders
        plotShot(ctx, std::string(PER_DIV_TEST_ID) + ".before", "Desktop scope before Time/div and Volts/div are stepped down",
                 "The desktop scope in Classic Dark at 1280x720 with nothing cut off. The side panel's Scale section "
                 "shows Time/div and Volts/div, and the plot's gridlines are that far apart",
                 w, h, rgb);
        m_time_step = divisions::stepFor(plot.VisibleXMax - plot.VisibleXMin, divisions::kAcross);
        m_volt_step = divisions::stepFor(plot.VisibleYMax - plot.VisibleYMin, divisions::kUp);
        m_per_div_step = PerDivStep::ClickTime;
        m_step_frames = 0;
        return false;
    }
    case PerDivStep::ClickTime:
        if (!clicked(plot.TimeStepDownRect))
            return false;
        m_per_div_step = PerDivStep::ClickVolts;
        m_step_frames = 0;
        return false;
    case PerDivStep::ClickVolts:
        if (!clicked(plot.VoltStepDownRect))
            return false;
        app.requestFrameCapture();
        m_per_div_step = PerDivStep::ShotAfter;
        return false;
    case PerDivStep::ShotAfter:
    {
        int w = 0, h = 0;
        std::vector<unsigned char> rgb;
        if (!app.takeFrameCapture(&w, &h, &rgb))
            return false;
        plotShot(ctx, std::string(PER_DIV_TEST_ID) + ".after", "Desktop scope after one click on - for each of Time/div and Volts/div",
                 "As the shot before it, except that Time/div and Volts/div each show the next smaller step, and the "
                 "plot is exactly 10 time divisions wide and 8 voltage divisions high",
                 w, h, rgb);
        const double time_div = divisions::size(std::max(m_time_step - 1, PlotWidget::kMinTimeStep));
        const double volt_div = divisions::size(std::max(m_volt_step - 1, PlotWidget::kMinVoltStep));
        ctx.measure("time/div before", "s", divisions::size(m_time_step));
        ctx.measure("V/div before", "V", divisions::size(m_volt_step));
        ctx.measure("time/div after one click on -", "s", time_div);
        ctx.measure("V/div after one click on -", "V", volt_div);
        ctx.measure("width of the plot in the new time divisions", "", (plot.VisibleXMax - plot.VisibleXMin) / time_div,
                    divisions::kAcross, divisions::kAcross - 0.001, divisions::kAcross + 0.001);
        ctx.measure("height of the plot in the new voltage divisions", "",
                    (plot.VisibleYMax - plot.VisibleYMin) / volt_div, divisions::kUp, divisions::kUp - 0.001,
                    divisions::kUp + 0.001);
        return true;
    }
    }
    throw std::logic_error("unknown PerDivStep");
}

static PlotView plotView(const PlotWidget& plot, float x, float y)
{
    const ImRect& area = plot.PlotAreaRect;
    PlotView view;
    view.span_s = plot.VisibleXMax - plot.VisibleXMin;
    view.span_v = plot.VisibleYMax - plot.VisibleYMin;
    view.pointer_s = plot.VisibleXMin + view.span_s * (x - area.Min.x) / area.GetWidth();
    view.pointer_v = plot.VisibleYMax - view.span_v * (y - area.Min.y) / area.GetHeight();
    return view;
}

// #526, #527: the wheel over the plot zooms voltage, with Ctrl (Cmd on macOS) time, and on
// the time axis time, as in the Qt app. The pointer is moved the way ImGui moves it for
// keyboard navigation (TeleportMousePos: the backend warps the system pointer there, and
// ImGui holds the position while it does), and Ctrl and the wheel go into ImGui's input queue
// as the platform backend feeds them, frames apart.
bool AutoQa::wheelStep(App& app, TestContext& ctx, const WheelCase& wheel)
{
    const std::string where = wheel.where;
    const char* const zoomed = wheel.zooms_time ? "time" : "voltage";
    const char* const kept = wheel.zooms_time ? "voltage" : "time";
    m_step_frames++;
    switch (m_wheel_step)
    {
    case WheelStep::Settle:
    {
        if (!plotSettled(app))
            return false;
        const PlotWidget& plot = app.scopePlot();
        const ImRect target = wheel.on_time_axis ? plot.TimeAxisRect : plot.PlotAreaRect;
        if (target.GetWidth() < 1.0f || target.GetHeight() < 1.0f)
            throw std::runtime_error(where + " has no area on screen to put the pointer on");
        // Off the middle both ways, so that a zoom about anything but the pointer shows.
        m_wheel_x = std::floor(ImLerp(target.Min.x, target.Max.x, 0.25f));
        m_wheel_y = std::floor(ImLerp(target.Min.y, target.Max.y, wheel.on_time_axis ? 0.5f : 0.25f));
        char text[200];
        std::snprintf(text, sizeof text, "%s from (%.0f, %.0f) to (%.0f, %.0f); pointer put at (%.0f, %.0f)",
                      wheel.on_time_axis ? "time axis" : "plot area", target.Min.x, target.Min.y, target.Max.x,
                      target.Max.y, m_wheel_x, m_wheel_y);
        ctx.note(text);
        ImGui::TeleportMousePos(ImVec2(m_wheel_x, m_wheel_y));
        if (wheel.ctrl)
            ImGui::GetIO().AddKeyEvent(WHEEL_CTRL, true);
        m_wheel_step = WheelStep::Point;
        m_step_frames = 0;
        return false;
    }
    case WheelStep::Point:
    {
        ImGui::TeleportMousePos(ImVec2(m_wheel_x, m_wheel_y));
        if (m_step_frames < 3)
            return false; // ImGui sees the pointer there first
        app.requestFrameCapture();
        m_wheel_step = WheelStep::ShotBefore;
        return false;
    }
    case WheelStep::ShotBefore:
    {
        ImGui::TeleportMousePos(ImVec2(m_wheel_x, m_wheel_y));
        int w = 0, h = 0;
        std::vector<unsigned char> rgb;
        if (!app.takeFrameCapture(&w, &h, &rgb))
            return false; // the capture happens after this frame renders
        plotShot(ctx, std::string(wheel.id) + ".before", "Desktop scope, pointer on " + where + ", before one notch of the wheel",
                  "The desktop scope in Classic Dark at 1280x720 with nothing cut off; the pointer (not drawn) is "
                  "on " + where + ", a quarter of the way along",
                  w, h, rgb);
        // The view the captured frame shows.
        m_view_before = plotView(app.scopePlot(), m_wheel_x, m_wheel_y);
        ImGui::GetIO().AddMouseWheelEvent(0.0f, 1.0f); // one notch up, as SDL reports it
        m_wheel_step = WheelStep::Wheel;
        m_step_frames = 0;
        return false;
    }
    case WheelStep::Wheel:
    {
        if (m_step_frames < 3)
        {
            ImGui::TeleportMousePos(ImVec2(m_wheel_x, m_wheel_y));
            return false;
        }
        // Not moved again from here: a pending move would swallow the pointer's leaving.
        app.requestFrameCapture();
        m_wheel_step = WheelStep::ShotAfter;
        return false;
    }
    case WheelStep::ShotAfter:
    {
        int w = 0, h = 0;
        std::vector<unsigned char> rgb;
        if (!app.takeFrameCapture(&w, &h, &rgb))
            return false;
        plotShot(ctx, std::string(wheel.id) + ".after", "Desktop scope after one notch up of the wheel, pointer on " + where,
                  std::string("As the shot before it, except that the ") + zoomed +
                      " axis shows about a tenth less, zoomed in about the pointer; the " + kept +
                      " axis is unchanged",
                  w, h, rgb);
        const PlotView before = m_view_before;
        const PlotView after = plotView(app.scopePlot(), m_wheel_x, m_wheel_y);
        ctx.measure("time axis span before the notch", "s", before.span_s);
        ctx.measure("voltage axis span before the notch", "V", before.span_v);
        const double time_factor = wheel.zooms_time ? 1.0 / WHEEL_NOTCH : 1.0;
        const double volt_factor = wheel.zooms_time ? 1.0 : 1.0 / WHEEL_NOTCH;
        ctx.measure("time axis span after one notch, over the span before", "", after.span_s / before.span_s,
                    time_factor, time_factor - 0.001, time_factor + 0.001);
        ctx.measure("voltage axis span after one notch, over the span before", "", after.span_v / before.span_v,
                    volt_factor, volt_factor - 0.001, volt_factor + 0.001);
        // How far what was under the pointer moved, as a fraction of the axis.
        ctx.measure("time under the pointer moved by, over the span", "",
                    (after.pointer_s - before.pointer_s) / before.span_s, 0.0, -0.002, 0.002);
        ctx.measure("voltage at the pointer's height moved by, over the span", "",
                    (after.pointer_v - before.pointer_v) / before.span_v, 0.0, -0.002, 0.002);
        return true;
    }
    }
    throw std::logic_error("unknown WheelStep");
}

// One of a gui.plot test's frames, for whoever reviews the run.
void AutoQa::plotShot(TestContext& ctx, const std::string& id, const std::string& caption, const std::string& expect,
                      int w, int h, const std::vector<unsigned char>& rgb)
{
    const std::string png = ctx.file("screenshots", id + ".png");
    writePngRgb(ctx.absolute(png), w, h, rgb);
    ctx.artifact(png, "png", caption);
    m_screenshots.push_back({id, png, caption, expect});
}

// mi-hol (discussion #471): on Windows 11 at 125% the window opened taller than
// the screen, its title bar above the top edge, out of reach. Screenshots are
// the app's own frames and cannot show that; this checks the window system's
// placement of the window as it opened (the tour resizes it afterwards).
void AutoQa::evaluateWindowPlacement(TestContext& ctx) const
{
    const AppBase::WindowPlacement& p = *m_opened_window;
    ctx.note("usable area x " + std::to_string(p.usable.x) + " to " + std::to_string(p.usable.x + p.usable.w) +
             ", y " + std::to_string(p.usable.y) + " to " + std::to_string(p.usable.y + p.usable.h) +
             "; client area " + std::to_string(p.client.w) + "x" + std::to_string(p.client.h) + " at (" +
             std::to_string(p.client.x) + ", " + std::to_string(p.client.y) + ")");
    ctx.measureText("window frame reported by the window system",
                    p.frame_known ? "yes" : "no (it draws the frame itself; only the client area is checked)");
    ctx.measure("frame top edge, title bar included", "", p.client.y - p.top, std::nullopt, p.usable.y);
    ctx.measure("frame left edge", "", p.client.x - p.left, std::nullopt, p.usable.x);
    ctx.measure("frame right edge", "", p.client.x + p.client.w + p.right, std::nullopt, std::nullopt,
                p.usable.x + p.usable.w);
    ctx.measure("frame bottom edge", "", p.client.y + p.client.h + p.bottom, std::nullopt, std::nullopt,
                p.usable.y + p.usable.h);
}

// The settings gui.settings.saved writes: first some, then these over them, as a
// later save of the app replaces the file an earlier one made. The calibration is
// mi-hol's (discussion #471).
static constexpr double FIRST_VREF[2] = {1.60, 1.61}, FIRST_GAIN_SCALE[2] = {0.99, 0.98};
static constexpr double SAVED_VREF[2] = {1.5391, 1.4785}, SAVED_GAIN_SCALE[2] = {1.0257, 1.0102};
static constexpr double SAVED_PSU_OFFSET_V = 0.058;
static constexpr double SAVED_GAIN = 8;
// Settings keeps numbers with 6 significant digits.
static constexpr double SAVED_TOLERANCE = 1e-6;

struct SavedBack
{
    bool file_exists = false;
    InstrumentState state; // as a restarted app loads it
};

static void removeIfPresent(const std::string& path)
{
    if (SDL_GetPathInfo(path.c_str(), nullptr) && !SDL_RemovePath(path.c_str()))
        throw std::runtime_error("cannot remove " + path + ": " + SDL_GetError());
}

// Saves a calibration and gain into `path` with the app's own Settings and
// InstrumentState, twice, then reads them back with new ones, as the app does
// when it starts.
static SavedBack saveAndReadBack(const std::string& path)
{
    InstrumentState written;
    written.auto_gain = false;
    written.gain = 32;
    written.calibration.scope_valid = true;
    written.calibration.psu_valid = true;
    for (int i = 0; i < 2; i++)
    {
        written.calibration.vref[i] = FIRST_VREF[i];
        written.calibration.gain_scale[i] = FIRST_GAIN_SCALE[i];
    }
    Settings settings;
    settings.useFile(path);
    settings.load();
    written.save(settings);
    settings.save();

    written.gain = SAVED_GAIN;
    for (int i = 0; i < 2; i++)
    {
        written.calibration.vref[i] = SAVED_VREF[i];
        written.calibration.gain_scale[i] = SAVED_GAIN_SCALE[i];
    }
    written.calibration.psu_offset_v = SAVED_PSU_OFFSET_V;
    written.save(settings);
    settings.save();

    SavedBack back;
    back.file_exists = SDL_GetPathInfo(path.c_str(), nullptr);
    Settings restarted;
    restarted.useFile(path);
    restarted.load();
    back.state.load(restarted);
    return back;
}

static void judgeSavedBack(TestContext& ctx, const std::string& where, const SavedBack& back)
{
    const CalibrationState& c = back.state.calibration;
    ctx.measureText(where + ": settings file exists after saving", back.file_exists ? "yes" : "no", "yes");
    ctx.measureText(where + ": oscilloscope calibration read back", c.scope_valid ? "yes" : "no", "yes");
    for (int i = 0; i < 2; i++)
    {
        const std::string ch = " CH" + std::to_string(i + 1);
        ctx.measure(where + ":" + ch + " vref", "V", c.vref[i], SAVED_VREF[i], SAVED_VREF[i] - SAVED_TOLERANCE,
                    SAVED_VREF[i] + SAVED_TOLERANCE);
        ctx.measure(where + ":" + ch + " gain correction", "x", c.gain_scale[i], SAVED_GAIN_SCALE[i],
                    SAVED_GAIN_SCALE[i] - SAVED_TOLERANCE, SAVED_GAIN_SCALE[i] + SAVED_TOLERANCE);
    }
    ctx.measureText(where + ": power supply calibration read back", c.psu_valid ? "yes" : "no", "yes");
    ctx.measure(where + ": power supply offset", "V", c.psu_offset_v, SAVED_PSU_OFFSET_V,
                SAVED_PSU_OFFSET_V - SAVED_TOLERANCE, SAVED_PSU_OFFSET_V + SAVED_TOLERANCE);
    ctx.measure(where + ": scope gain", "x", back.state.gain, SAVED_GAIN, SAVED_GAIN, SAVED_GAIN);
    ctx.measureText(where + ": automatic gain", back.state.auto_gain ? "on" : "off", "off");
}

// mi-hol (discussion #471, December 2026): on Windows his calibration seemed not
// to survive a restart of the app. The app keeps it, with the gain, in
// settings.ini in the user's settings folder, and on starting reads that file
// back with a new Settings and InstrumentState. This does the same with the
// app's own code in two folders. One is named "settings-Jürgen", because a
// Windows profile with a name like that puts a non-ASCII character in every
// path under it. The other is the user's own settings folder, under a probe
// name, so the user's settings.ini is never opened; the probe is removed before
// anything is judged.
void AutoQa::evaluateSettingsSaved(TestContext& ctx) const
{
    const std::string unicode_dir = m_out + "/settings-J\xC3\xBCrgen";
    if (!SDL_CreateDirectory(unicode_dir.c_str()))
        throw std::runtime_error("cannot create " + unicode_dir + ": " + SDL_GetError());
    const std::string unicode_path = unicode_dir + "/settings.ini";
    const std::string user_path = getPrefPath() + "auto-qa-probe.ini";
    // What an earlier run stopped in this test left behind.
    for (const std::string& p : {unicode_path, user_path})
        removeIfPresent(p);

    const SavedBack unicode = saveAndReadBack(unicode_path);
    const SavedBack user = saveAndReadBack(user_path);
    for (const std::string& p : {unicode_path, unicode_path + ".tmp", user_path, user_path + ".tmp"})
        removeIfPresent(p);
    removeIfPresent(unicode_dir);

    judgeSavedBack(ctx, "non-ASCII folder", unicode);
    judgeSavedBack(ctx, "user's settings folder", user);
}

void AutoQa::evaluateShot(App& app, TestContext& ctx, const Shot& shot, int w, int h,
                          const std::vector<unsigned char>& rgb)
{
    const std::string png = ctx.file("screenshots", shot.id() + ".png");
    writePngRgb(ctx.absolute(png), w, h, rgb);
    ctx.artifact(png, "png", shot.caption());
    m_screenshots.push_back({shot.id(), png, shot.caption(), shot.expect()});

    const std::string status = app.statusLine();
    ctx.note(status);
    std::map<std::string, std::string> fields;
    std::istringstream in(status);
    for (std::string item; in >> item;)
    {
        const size_t eq = item.find('=');
        if (eq != std::string::npos)
            fields[item.substr(0, eq)] = item.substr(eq + 1);
    }
    ctx.measureText("layout", fields.at("layout"), shot.layout_name);
    ctx.measureText("theme", fields.at("theme"), THEMES[shot.theme][0]);
    ctx.measure("text size", "", std::stod(fields.at("font_scale")), shot.font_scale, shot.font_scale - 0.005,
                shot.font_scale + 0.005);
    const std::string board = fields.at("board");
    ctx.measureText("board", board, shot.board ? "streaming" : "usb-disabled");
    if (shot.board && board == "streaming")
        m_board_seen_streaming = true;
    // A layout shows the settings the app has and sends none, so the board hears nothing of a
    // switch: the samples taken since its input mode was last set go on counting up.
    uint64_t samples = 0;
    if (board == "streaming" && librador_get_analog_samples_since_reset(1, &samples) == 0)
    {
        if (m_shot_samples > 0)
            ctx.measure("samples since the input mode was last set", "", static_cast<double>(samples), std::nullopt,
                        static_cast<double>(m_shot_samples) + 1);
        m_shot_samples = samples;
    }
    else
        m_shot_samples = 0;
    for (const char* flag : {"safety_mode", "uninitialised_mode", "flashing"})
        ctx.measure(std::string(flag) + " warning", "", std::stod(fields.at(flag)), 0, 0, 0);
    if (fields.count("frames_dropped"))
        ctx.measure("USB frames dropped since connecting", "", std::stod(fields.at("frames_dropped")));

    int ww, wh;
    app.windowSize(&ww, &wh);
    const double scale = static_cast<double>(w) / shot.width;
    ctx.measure("window width", "pt", ww, shot.width, shot.width, shot.width);
    ctx.measure("window height", "pt", wh, shot.height, shot.height, shot.height);
    ctx.measure("pixel scale (frame width / window width)", "x", scale, std::nullopt, 1.0, 3.0);
    ctx.measure("frame height", "px", h, std::round(shot.height * scale), std::round(shot.height * scale) - 1,
                std::round(shot.height * scale) + 1);

    // Not blank: plenty of colours, no single colour filling the frame, and
    // some luminance spread (sampled on every fourth pixel both ways).
    std::map<uint32_t, int> counts;
    double sum = 0, sum2 = 0;
    int n = 0;
    for (int y = 0; y < h; y += 4)
        for (int x = 0; x < w; x += 4)
        {
            const unsigned char* p = &rgb[(static_cast<size_t>(y) * w + x) * 3];
            counts[(p[0] << 16) | (p[1] << 8) | p[2]]++;
            const double l = 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
            sum += l;
            sum2 += l * l;
            n++;
        }
    int top = 0;
    for (const auto& kv : counts)
        top = std::max(top, kv.second);
    const double mean = sum / n;
    ctx.measure("distinct colours (every 4th pixel)", "", static_cast<double>(counts.size()), std::nullopt, 64);
    ctx.measure("most common colour's share of the frame", "fraction", static_cast<double>(top) / n,
                std::nullopt, std::nullopt, 0.95);
    ctx.measure("luminance standard deviation", "", std::sqrt(std::max(0.0, sum2 / n - mean * mean)),
                std::nullopt, 8.0);
}

void AutoQa::finish(App& app)
{
    writeReport(true);
    // The isolated settings are discarded: nothing of this run stays behind.
    const std::string settings = settingsPath();
    if (SDL_GetPathInfo(settings.c_str(), nullptr) && !SDL_RemovePath(settings.c_str()))
        throw std::runtime_error("cannot remove " + settings + ": " + SDL_GetError());
    const std::string dir = m_out + "/isolated-settings";
    if (SDL_GetPathInfo(dir.c_str(), nullptr) && !SDL_RemovePath(dir.c_str()))
        throw std::runtime_error("cannot remove " + dir + ": " + SDL_GetError());

    int pass = 0, fail = 0, skip = 0, error = 0;
    for (const TestResult& t : m_runner.results())
        (t.status == "pass" ? pass : t.status == "fail" ? fail : t.status == "skip" ? skip : error)++;
    char line[200];
    std::snprintf(line, sizeof line, "done: %d passed, %d failed, %d errors, %d skipped in %.0f s; report %s/report.json",
                  pass, fail, error, skip, nowSeconds() - m_t0, m_out.c_str());
    log(line);
    for (const TestResult& t : m_runner.results())
        if (t.status == "fail" || t.status == "error")
            log("  " + t.status + " " + t.id +
                (m_plan.options.repeat > 1 ? " (iteration " + std::to_string(t.iteration) + ")" : std::string()) + ": " +
                t.message.substr(0, 300));
    m_phase = Phase::Done;
    app.finishAutoQa(fail == 0 && error == 0 ? 0 : 1);
}

void AutoQa::writeReport(bool complete)
{
    int pass = 0, fail = 0, skip = 0, error = 0;
    for (const TestResult& t : m_runner.results())
        (t.status == "pass" ? pass : t.status == "fail" ? fail : t.status == "skip" ? skip : error)++;
    const std::string path = m_out + "/report.json";
    const std::string tmp = path + ".tmp";
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        JsonWriter json(file);
        json.beginObject();
        // 2: rewritten after every test, with "complete"; 3: the plan (level, selection,
        // repeat, planned) and each result's iteration.
        json.field("schema_version", 3);
        writePlanJson(json, m_plan);
        json.key("suite").beginObject();
        json.field("name", "labrador --auto-qa");
        json.key("commit");
        if (std::string(LABRADOR_GIT_SHA).empty())
            json.null();
        else
            json.value(LABRADOR_GIT_SHA);
        json.endObject();
        json.key("app").beginObject();
        json.field("version", LABRADOR_VERSION);
        json.field("labrador", m_exe);
        json.key("labrador_cli").null();
        char firmware[40];
        std::snprintf(firmware, sizeof firmware, "labrafirm_%04X_%02u.hex",
                      static_cast<unsigned>(EXPECTED_FIRMWARE_VERSION),
                      static_cast<unsigned>(DEFINED_EXPECTED_VARIANT));
        json.field("firmware", firmware);
        json.endObject();
        json.key("platform").beginObject();
        json.field("os", SDL_GetPlatform());
        json.field("os_version", osVersion());
        json.field("arch", archName());
        json.field("hostname", hostName());
        // Whether a hypervisor runs this machine: the stream soaks allow a virtual machine
        // interruptions that real hardware may not have (HwTests.cpp, transportSoak).
        json.field("virtual_machine", m_machine.virtual_machine);
        json.key("hypervisor");
        if (m_machine.hypervisor.empty())
            json.null();
        else
            json.value(m_machine.hypervisor);
        json.endObject();
        json.field("started_at", m_started_at);
        json.field("finished_at", isoNow());
        json.field("complete", complete);
        json.field("result", fail == 0 && error == 0 ? "pass" : "fail");
        json.key("counts").beginObject();
        json.field("pass", pass);
        json.field("fail", fail);
        json.field("skip", skip);
        json.field("error", error);
        json.endObject();
        json.key("tests").beginArray();
        for (const TestResult& t : m_runner.results())
            writeTestJson(json, t);
        json.endArray();
        json.key("screenshots").beginArray();
        for (const Screenshot& s : m_screenshots)
        {
            json.beginObject();
            json.field("id", s.id);
            json.field("path", s.path);
            json.field("caption", s.caption);
            json.field("expect", s.expect);
            json.endObject();
        }
        json.endArray();
        json.endObject();
        json.finish();
        if (!file)
            throw std::runtime_error("writing " + tmp + " failed");
    }
    // Windows can't replace a file while another process has it open (the QA tester's guest
    // copies report.json with robocopy every 30 s, and Defender scans new files), and says
    // "Access is denied" or "being used by another process"; it ended the hardware tests of
    // three Windows runs in December 2026. Those holds last milliseconds, so a refused rename is
    // tried again for up to 2 s, and its error is thrown after that.
    const double give_up = nowSeconds() + 2.0;
    while (!SDL_RenamePath(tmp.c_str(), path.c_str())) {
        const std::string error = SDL_GetError();
        if (nowSeconds() >= give_up)
            throw std::runtime_error("cannot rename " + tmp + ": " + error);
        log("renaming " + tmp + " failed, trying again: " + error);
        SDL_Delay(50);
    }
}
} // namespace autoqa
