#include "App.h"

#include "implot.h"
#include "librador.h"
#include "instruments/util.h"
#include "app/RateBetaPopup.h"
#include "app/StartupSignal.h"
#include "app/textures.h"
#include "platform/paths.h"
#include "ui/ReportProblemDialog.h"
#ifndef __ANDROID__
#include "ui/UpdateDialog.h"
#endif
#include "ui/desktop/DesktopFrontend.h"
#include "ui/lowres/LowResFrontend.h"
#include "ui/android/AndroidFrontend.h"
#include "ui/tablet/TabletFrontend.h"
#ifndef __ANDROID__
#include "autoqa/AutoQa.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

// librador host hooks are plain function pointers (no user_data), so route
// them through the single App instance.
static App* g_app = nullptr;
App* App::running() { return g_app; }

struct AppHooks
{
    static void requestFirmwareFlash() { g_app->m_firmware_mismatch = true; }
};

// Gobindar-recovery wiring diagram (the recovery flow lives in App). The
// instrument pinout textures load in InstrumentFrontend instead.
void App::loadGobindarDiagram()
{
    const std::vector<unsigned char> png = loadAsset("media/gobindar-diagram.png");
    if (!LoadTextureFromMemory(png.data(), png.size(), &m_gobindar_texture, &m_gobindar_img_w, &m_gobindar_img_h))
        m_gobindar_texture = 0; // the dialog does without it
}

void App::graphicsRestarted()
{
    loadGobindarDiagram();
    for (Frontend* f : { m_desktop_frontend.get(), m_lowres_frontend.get(), m_android_frontend.get(),
             m_tablet_frontend.get() })
        if (f)
            f->loadTextures();
}

void App::StartUp()
{
    g_app = this;

    // Console must be installed before librador starts logging from threads
    m_debug_console.install();
    m_issue_reporter.setLogSource([this] { return m_debug_console.tailText(64 * 1024); });

    // LABRADOR_NO_USB=1 keeps the app off the bus so headless runs (screenshot
    // sweeps, docs captures) can run on a machine with a board attached
    // without connecting to it — connecting can auto-flash firmware. librador
    // is initialised all the same: it opens nothing on the bus until a board
    // is looked for (pollDevice), and the app asks it for the rate tier's
    // sample rates whether or not there is a board.
    m_no_usb = m_trial || SDL_getenv("LABRADOR_NO_USB") != nullptr;
    if (librador_init(LABRADOR_TRANSPORT_AUTO) < 0)
        throw std::runtime_error("librador_init failed");

#ifndef __ANDROID__
    // On Android the JNI glue registered its hooks in main(); the firmware
    // dialogs there are native Java, so don't replace them with ours.
    librador_host_hooks hooks;
    hooks.request_firmware_flash = &AppHooks::requestFirmwareFlash;
    librador_set_host_hooks(hooks);
#endif

    loadGobindarDiagram();

#ifndef __ANDROID__
    if (m_auto_qa)
    {
        // --auto-qa never touches the user's settings.ini or imgui.ini: the run
        // keeps its own settings (discarded at the end) and no window layout.
        const std::string path = m_auto_qa->settingsPath();
        const std::string dir = path.substr(0, path.find_last_of("/"));
        if (!SDL_CreateDirectory(dir.c_str()))
            throw std::runtime_error("cannot create " + dir + ": " + SDL_GetError());
        m_settings.useFile(path);
        ImGui::GetIO().IniFilename = nullptr;
    }
#endif
    if (m_trial)
    {
        m_settings.neverSave();
        ImGui::GetIO().IniFilename = nullptr;
    }
    loadSettings();
    const ThemeSpec* theme = FindTheme(m_theme);
    SetGlobalStyle(theme ? *theme : ThemeAt(0));

    // Layout override for testing (e.g. LABRADOR_LAYOUT=compact ./labrador --smoke).
    // It wins for this run but is never written back to settings.ini.
    if (const char* layout_env = SDL_getenv("LABRADOR_LAYOUT"))
    {
        std::string l(layout_env);
        if (l == "desktop") m_layout_mode = LayoutMode::Desktop;
        else if (l == "mobile") m_layout_mode = LayoutMode::Mobile;
        else if (l == "compact") m_layout_mode = LayoutMode::Compact;
        else if (l == "tablet") m_layout_mode = LayoutMode::Tablet;
        else
            l.clear();
        m_layout_env_override = !l.empty();
    }

#ifndef __ANDROID__
    if (!qaRun() && !smokeRun() && m_auto_qa == nullptr)
        m_updater.start();
#endif
}

void App::loadSettings()
{
    m_settings.load();

    // QA runs ignore the machine's saved layout so the suite always starts on
    // the desktop layout (see resolvedLayout) — but tests can still switch
    // layouts live via setLayoutMode (layout_walk / layout_switch).
    const std::string layout
        = qaRun() ? "auto" : m_settings.getString("layout", "auto");
    if (layout == "desktop") m_layout_mode = LayoutMode::Desktop;
    else if (layout == "mobile") m_layout_mode = LayoutMode::Mobile;
    else if (layout == "compact") m_layout_mode = LayoutMode::Compact;
    else if (layout == "tablet") m_layout_mode = LayoutMode::Tablet;
    else m_layout_mode = LayoutMode::Auto;

    const char* theme_default = "classic-dark";
    m_theme = m_settings.getString("theme", theme_default);
    // Legacy ids: the dark/light-only era, then the pre-split CRT ids.
    if (m_theme == "dark")
        m_theme = theme_default;
    else if (m_theme == "light")
        m_theme = "classic-light";
    else if (m_theme == "phosphor")
        m_theme = "phosphor-retro";
    else if (m_theme == "amber")
        m_theme = "amber-retro";
    else if (m_theme == "vector")
        m_theme = "vector-retro";
    if (!FindTheme(m_theme))
        m_theme = theme_default; // includes retired ids (ice/arcade/dos)

    // Text-size factor; clamp so a hand-edited value can't wreck the layout
    double font_scale = m_settings.getDouble("font_scale", 1.0);
    setFontScale((float)std::clamp(font_scale, 0.7, 2.0));

    m_rate_beta_popup_shown = m_settings.getBool("rate_beta_popup_shown", false);

    // The instruments' keys (rate_tier, hw_gain, hw_auto_gain, cal_*) are
    // loaded with the first layout (startInstruments), a layout's own keys
    // when it is created.
}

// Copy the live shared UI state into the settings store. Setters only mark the
// store dirty when a value actually changes, so this runs every frame; the
// throttled saveIfDirty in Update does the disk writes. A layout's own keys
// are written by its saveSettings.
void App::pushSettings()
{
    if (!m_layout_env_override)
    {
        const char* layout = "auto";
        switch (m_layout_mode)
        {
        case LayoutMode::Desktop: layout = "desktop"; break;
        case LayoutMode::Mobile: layout = "mobile"; break;
        case LayoutMode::Compact: layout = "compact"; break;
        case LayoutMode::Tablet: layout = "tablet"; break;
        default: break;
        }
        m_settings.set("layout", layout);
    }
    m_settings.set("theme", m_theme);
    m_settings.set("font_scale", (double)fontScale());
    m_settings.set("rate_beta_popup_shown", m_rate_beta_popup_shown);
    if (m_state)
        m_state->save(m_settings);
}

bool App::rateBetaPopupPending() const
{
    return !m_rate_beta_popup_shown && !qaRun() && !smokeRun() && m_auto_qa == nullptr;
}

bool App::animating() const
{
    if (qaRun() || smokeRun() || m_auto_qa != nullptr || m_flashing || m_recovering)
        return true;
    return connected && m_state && !m_state->paused();
}

void App::markRateBetaPopupShown()
{
    m_rate_beta_popup_shown = true;
}

App::LayoutMode App::resolvedLayout() const
{
    // QA runs resolve Auto to the desktop layout for determinism (whatever
    // the display size), but an explicit mode — a test driving the View menu
    // or the compact Menu page — is honoured, so the layout fuzz walks
    // exercise the real mobile/compact/tablet frontends. (This used to
    // force Desktop unconditionally, which silently turned every "walk the
    // other layouts" test into a re-walk of the desktop UI.)
    if (qaRun() && m_layout_mode == LayoutMode::Auto)
        return LayoutMode::Desktop;
    if (m_layout_mode != LayoutMode::Auto)
        return m_layout_mode;
#ifdef __ANDROID__
    // Tablets get the desktop-derived touch layout, phones the tile UI.
    // Android's classic tablet threshold: smaller dimension >= 600 dp.
    // The 1024x768 / 1280x720 class (density ~1.0-1.25) clears it; a 1080p
    // phone at density 2.5+ does not.
    {
        const ImVec2 disp = ImGui::GetIO().DisplaySize;
        const float density = mainScale() > 0.0f ? mainScale() : 1.0f;
        if (std::min(disp.x, disp.y) / density >= 600.0f)
            return LayoutMode::Tablet;
    }
    return LayoutMode::Mobile;
#else
    // Small touchscreen LCDs (Raspberry Pi 5-7" panels: 800x480, 1024x600)
    // get the compact layout
    if (ImGui::GetIO().DisplaySize.y <= 620.0f)
        return LayoutMode::Compact;
    return LayoutMode::Desktop;
#endif
}

// Select (creating lazily) the Frontend for the currently resolved layout and
// point m_active_frontend at it. Each form factor's frontend is created once
// and cached, so toggling the View menu between layouts preserves how each one
// was being looked at; the instruments' settings are the app's, the same for
// all of them, so the board hears nothing of a switch.
void App::ensureFrontend()
{
    LayoutMode want = resolvedLayout();

    std::unique_ptr<Frontend>* slot = nullptr;
    switch (want)
    {
    case LayoutMode::Mobile: slot = &m_android_frontend; break;
    case LayoutMode::Compact: slot = &m_lowres_frontend; break;
    case LayoutMode::Tablet: slot = &m_tablet_frontend; break;
    default:
        want = LayoutMode::Desktop;
        slot = &m_desktop_frontend;
        break;
    }

    if (!m_state)
        startInstruments(want);

    if (!*slot)
    {
        switch (want)
        {
        case LayoutMode::Mobile: *slot = std::make_unique<AndroidFrontend>(); break;
        case LayoutMode::Compact: *slot = std::make_unique<LowResFrontend>(*this); break;
        case LayoutMode::Tablet: *slot = std::make_unique<TabletFrontend>(*this); break;
        default: *slot = std::make_unique<DesktopFrontend>(*this); break;
        }
        (*slot)->startUp(*this);
        (*slot)->loadSettings(m_settings);
    }

    if (m_active_frontend && m_active_frontend != slot->get())
        m_active_frontend->leave(*this);
    m_active_frontend = slot->get();
}

void App::startInstruments(LayoutMode first_layout)
{
    m_state = std::make_unique<InstrumentState>();
    // The former stepped gain control ignored the saved Auto switch.
    // Start the view-driven control with its own default on upgrade.
    m_settings.remove("hw_gain_auto");
    m_state->load(m_settings);
    if (first_layout == LayoutMode::Mobile)
        m_state->startInMobile();

    // LABRADOR_SG1/LABRADOR_SG2 testing hook: start with a generator on.
    for (int ch = 1; ch <= 2; ch++)
    {
        const std::optional<StartupSignal> signal = startupSignalOrNone(ch);
        if (!signal)
            continue;
        Waveform::Kind shape = Waveform::Kind::Sine;
        switch (signal->wave)
        {
        case StartupSignal::Wave::Sine: shape = Waveform::Kind::Sine; break;
        case StartupSignal::Wave::Square: shape = Waveform::Kind::Square; break;
        case StartupSignal::Wave::Triangle: shape = Waveform::Kind::Triangle; break;
        case StartupSignal::Wave::Sawtooth: shape = Waveform::Kind::Sawtooth; break;
        }
        GeneratorState& g = m_state->gen[ch - 1];
        g.wave = waveformIndex(shape);
        g.current().hz = signal->frequency_hz;
        g.current().vpp = signal->vpp;
        g.current().base_v = signal->base_v;
        g.on = true;
    }
}

void App::onBoardConnected()
{
    m_board.onConnected();
    // Calibration stored on the board wins over this computer's: it travels
    // with the hardware.
    CalibrationState& c = m_state->calibration;
    double vref[2], gain_scale[2], psu_offset;
    if (librador_load_calibration_from_device(&vref[0], &gain_scale[0], &vref[1], &gain_scale[1], &psu_offset) == 0)
    {
        for (int i = 0; i < 2; i++)
        {
            c.vref[i] = vref[i];
            c.gain_scale[i] = gain_scale[i];
        }
        c.psu_offset_v = psu_offset;
        c.scope_valid = c.psu_valid = true;
    }
}

void App::pollDevice()
{
    if (m_no_usb)
        return; // LABRADOR_NO_USB: never touch the bus, stay "disconnected"
#ifdef __ANDROID__
    // Connection is driven by MainActivity (USB attach intents + fd injection);
    // just track transitions so post-connect init runs, as in Brent's app.
    bool now_connected = librador_is_connected() && librador_iso_thread_is_active();
    if (now_connected && !connected)
        onBoardConnected();
    connected = now_connected;
    m_device_present = connected;
    return;
#else
    if (m_flashing)
    {
        // The flash worker owns the USB state right now, and the board it
        // hands back has rebooted: the app's connection ends here.
        connected = false;
        m_board_needs_firmware = false;
        return;
    }

    double now = ImGui::GetTime();
    if (now - m_last_poll_time < 0.5)
        return;
    m_last_poll_time = now;

    bool bootloader = false;
    bool gobindar = false;
    bool any_present = librador_device_present_ex(&bootloader, &gobindar);
    // A misconfigured board does not count as present, and does not keep the app
    // from a working one plugged in beside it.
    m_device_present = gobindar ? librador_device_present(&bootloader) : any_present;
    m_bootloader_seen = bootloader;

    // Gobindar-state board (PID 0xa000, misconfigured firmware): after a
    // steady sighting, show the recovery dialog, once for each time the board
    // is plugged in. The user shorts DO1 to GND and replugs, which brings the
    // board up in its bootloader, and it is flashed from there. Nothing is
    // held up in the meantime: the dialog can be cancelled, and the app quit.
    m_gobindar_streak = gobindar ? m_gobindar_streak + 1 : 0;
    if (m_gobindar_streak >= 3 && !m_gobindar_offered)
    {
        m_gobindar_offered = true;
        openGobindarDialog();
    }
    if (!gobindar)
        m_gobindar_offered = false;
    if (m_gobindar_open && bootloader)
    {
        // Once a repair has failed the dialog says so until it is closed, and
        // the recovery below then has its try.
        if (!m_flash_finished)
            startFirmwareFlash();
        return;
    }
    if (m_gobindar_open && !m_flash_finished && !gobindar && m_device_present)
        m_gobindar_open = false; // a working board is plugged in instead

    // Auto-recover boards stuck in bootloader mode (e.g. an interrupted
    // flash): after a steady sighting, try launch-then-reflash — once per
    // bootloader episode so a genuinely broken board can't cause a flash loop.
    // Caveat: this will also eject a board a user deliberately put in DFU mode
    // for external tools; close this app first in that workflow.
    m_bootloader_streak = (bootloader && !librador_is_connected()) ? m_bootloader_streak + 1 : 0;
    if (m_bootloader_streak >= 3 && !m_recovery_attempted)
    {
        m_recovery_attempted = true;
        startBootloaderRecovery();
        return;
    }
    if (!m_device_present)
        m_recovery_attempted = false; // board left: next appearance is a new episode

    // The app's connection lasts only while librador's does (Esc and a stalled
    // request end librador's without the app being told).
    const bool was_connected = connected && librador_is_connected();
    if (m_device_present && !bootloader && !librador_is_connected())
    {
        if (librador_connect() == 0)
            m_recovery_attempted = false;
    }
    else if (!m_device_present && librador_is_connected())
        librador_disconnect();
    // A board that restarts by itself is off the bus for about 0.37 s, less
    // than this poll's period, so it may never be seen missing. But librador's
    // stream ended with it: every transfer failed. The next poll connects to
    // the board again, which has forgotten its settings.
    else if (connected && librador_is_connected() && !librador_iso_thread_is_active())
        librador_disconnect();
    // The instruments are connected only to a board on the bundled firmware.
    // On other firmware librador stays connected (librador_connect() is 1) so
    // that the flash dialog can send the board to its bootloader, but nothing
    // else may talk to it: the instruments' requests are for the bundled
    // firmware, old firmware stalls them, and a stalled request dropped
    // librador's connection without releasing the board, so the flash could
    // no longer reach it (#507). The version is librador's cached answer from
    // the connect, so this sends nothing to the board.
    uint16_t version;
    uint8_t variant;
    const bool held = librador_get_device_firmware(&version, &variant) == 0;
    connected = held && version == constants::DESIRED_FW_VERSION
        && variant == constants::DESIRED_FW_VARIANT;
    // Such a board is still there for the user to update: the layouts say so
    // and keep Reflash firmware available (boardNeedsFirmware()).
    m_board_needs_firmware = held && !connected;
    // Every new connection gets onBoardConnected, which has everything sent
    // again that the board forgot when it rebooted, whoever connected librador to it: this poll's
    // librador_connect(), or a flash or recovery worker, which leaves librador
    // connected to the board it has just flashed (the update dialog's flash
    // left both generators off, #507).
    if (connected && !was_connected)
        onBoardConnected();
#endif
}

void App::startFirmwareFlash()
{
#ifdef __ANDROID__
    // Bootloader jump; MainActivity's USB attach events drive the actual flash.
    librador_initiate_firmware_flash();
#else
    char hex_name[64];
    snprintf(hex_name, sizeof hex_name, "firmware/labrafirm_%04hX_%02hhu.hex",
        constants::DESIRED_FW_VERSION, constants::DESIRED_FW_VARIANT);
    std::string hex_path = getResourcePath(hex_name);
    m_flashing = true;
    m_flash_finished = false;
    if (m_flash_thread.joinable())
        m_flash_thread.join();
    m_flash_thread = std::thread([this, hex_path]() {
        m_flash_result = librador_flash_firmware(hex_path.c_str());
        // Finished first: with neither set, the misconfigured board's dialog
        // would be waiting for a board again.
        m_flash_finished = true;
        m_flashing = false;
    });
#endif
}

void App::startBootloaderRecovery()
{
#ifndef __ANDROID__
    char hex_name[64];
    snprintf(hex_name, sizeof hex_name, "firmware/labrafirm_%04hX_%02hhu.hex",
        constants::DESIRED_FW_VERSION, constants::DESIRED_FW_VARIANT);
    std::string hex_path = getResourcePath(hex_name);
    m_flashing = true;
    m_recovering = true;
    m_flash_finished = false;
    if (m_flash_thread.joinable())
        m_flash_thread.join();
    m_flash_thread = std::thread([this, hex_path]() {
        int result = librador_bootloader_recover(hex_path.c_str());
        // 1 = connected but firmware mismatch: the hook has queued the flash
        // popup, so that path is not a recovery failure.
        m_flash_result = (result == 1) ? 0 : result;
        m_flashing = false;
        m_recovering = false;
        // Only surface the result dialog on failure — a silently rescued
        // board just comes back as connected.
        if (m_flash_result != 0)
            m_flash_finished = true;
    });
#endif
}

void App::openGobindarDialog()
{
    m_flash_finished = false; // a result left by an earlier flash is not this board's
    m_gobindar_open = true;
}

void App::drawGobindarPopup()
{
    // Another dialog keeps the screen; this one opens when that has closed.
    if (m_gobindar_open && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
        ImGui::OpenPopup("Sorry to Interrupt!");

    // The text sits above a wiring diagram, whose size follows the display so
    // that the button below it is on the screen in every layout.
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float margin = ScaledPx(16.0f);
    const float width = std::min(ScaledPx(440.0f), disp.x - 2.0f * margin);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, disp.y - 2.0f * margin));
    if (ImGui::BeginPopupModal("Sorry to Interrupt!", nullptr,
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse))
    {
        if (m_flashing)
        {
            ImGui::TextWrapped("Repairing your board\xe2\x80\xa6 this takes a few seconds.");
            ImGui::TextWrapped("Do not unplug the board.");
        }
        else if (m_flash_finished)
        {
            const int result = m_flash_result.load();
            if (result == 0)
                ImGui::TextWrapped("Board repaired and reconnected successfully.");
            else
                ImGui::TextWrapped("Recovery failed (code %d).\n"
                                   "Unplug the board and try again.", result);
            if (ImGui::Button(" OK "))
            {
                m_gobindar_open = false;
                m_flash_finished = false;
            }
        }
        else
        {
            // Qt's wording (genericusbdriver.cpp GobindarDialog)
            ImGui::TextWrapped("Your board is misconfigured!\n"
                               "Please enable Bootloader mode to repair the issue.");
            ImGui::Spacing();
            ImGui::TextWrapped("To do this, connect DO1 (Digital Out 1) to GND (as shown below), "
                               "then reconnect the board to your computer.");
            if (m_gobindar_texture != 0)
            {
                const float aspect = (float)m_gobindar_img_w / (float)m_gobindar_img_h;
                const float img_w = std::min(ImGui::GetContentRegionAvail().x, disp.y * 0.4f * aspect);
                ImGui::Image((ImTextureID)m_gobindar_texture, ImVec2(img_w, img_w / aspect));
            }
            ImGui::Spacing();
            ImGui::TextColored(constants::GRAY_TEXT,
                "Waiting for the board to appear in bootloader mode\xe2\x80\xa6");
            if (ImGui::Button(" Cancel "))
                m_gobindar_open = false;
        }
        if (!m_gobindar_open)
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void App::drawFirmwarePopup()
{
    if (m_firmware_mismatch.exchange(false))
        ImGui::OpenPopup("Install Firmware");

    // Fixed width so the TextWrapped prompts lay out (as the Calibration window).
    ImGui::SetNextWindowSizeConstraints(ImVec2(460, 0), ImVec2(460, FLT_MAX));
    if (ImGui::BeginPopupModal("Install Firmware", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    {
        if (m_flashing)
        {
            ImGui::TextColored(ImVec4(1, 0, 0, 1),
                "Flashing firmware %hu.%hhu\xe2\x80\xa6 this takes a few seconds.",
                constants::DESIRED_FW_VERSION, constants::DESIRED_FW_VARIANT);
            ImGui::TextColored(ImVec4(1, 0, 0, 1), "Do not unplug the board.");
            if (librador_on_chromebook())
                ImGui::TextWrapped("When ChromeOS asks about a new USB device, choose "
                                   "\"Connect to Linux\". The update waits for it.");
        }
        else if (m_flash_finished)
        {
            if (m_flash_result == 0)
                ImGui::TextWrapped("Firmware updated successfully.");
            else
                ImGui::TextWrapped("Firmware flash failed (code %d).\n"
                                   "Unplug and replug the board, then try again.",
                    m_flash_result.load());
            if (ImGui::Button(" OK "))
            {
                m_flash_finished = false;
                ImGui::CloseCurrentPopup();
            }
        }
        else
        {
            // Raised for a board on other firmware, or by Device > Reflash
            // firmware on one that already has this build's.
            char needed[16], board[16];
            snprintf(needed, sizeof needed, "%hu.%hhu", constants::DESIRED_FW_VERSION,
                constants::DESIRED_FW_VARIANT);
            uint16_t version = 0;
            uint8_t variant = 0;
            const int error = librador_get_device_firmware(&version, &variant);
            snprintf(board, sizeof board, "%hu.%hhu", version, variant);
            if (error)
                ImGui::TextWrapped("The app could not read your Labrador's firmware version. "
                                   "Check that the board is securely connected before trying to "
                                   "install firmware %s, as the install may fail if the board is "
                                   "not responding. Would you like to try installing it now?",
                    needed);
            else if (version == constants::DESIRED_FW_VERSION
                && variant == constants::DESIRED_FW_VARIANT)
                ImGui::TextWrapped("Your Labrador is already running firmware %s, which is the "
                                   "version this app needs. Reinstalling it takes a "
                                   "few seconds, and can help if the board is misbehaving. Would "
                                   "you like to reinstall it now?",
                    board);
            else if (version < constants::DESIRED_FW_VERSION)
                ImGui::TextWrapped("Your Labrador is running older firmware (%s), while this "
                                   "version of the app needs %s. Installing the matching firmware "
                                   "takes a few seconds and is normal after an app update. Would "
                                   "you like to install it now?",
                    board, needed);
            else if (version > constants::DESIRED_FW_VERSION)
                ImGui::TextWrapped("Your Labrador is running newer firmware (%s) than this version "
                                   "of the app needs (%s). You can update the app instead, or "
                                   "replace the board's firmware with the older version in a few "
                                   "seconds. Would you like to install the older firmware now?",
                    board, needed);
            else
                ImGui::TextWrapped("Your Labrador is running firmware %s, while this version of "
                                   "the app needs %s. Installing the matching firmware is routine "
                                   "and takes a few seconds. Would you like to install it now?",
                    board, needed);
            if (ImGui::Button(" Install "))
                startFirmwareFlash();
            ImGui::SameLine();
            if (ImGui::Button(" Cancel "))
                ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void App::Update()
{
#ifndef __ANDROID__
    // --auto-qa's hardware phase owns the board: draw its status and nothing
    // that would talk to the board.
    if (m_auto_qa && m_auto_qa->hardwarePhase())
    {
        drawAutoQaStatus();
        m_auto_qa->frame(*this);
        return;
    }
#endif

    // Ensure the frontend for the resolved layout exists before polling, so
    // pollDevice finds the instruments' state (onBoardConnected).
    ensureFrontend();

    // The rate tier goes to librador before a board is looked for, so that the
    // stream of one that connects now starts on it (librador selects the tier
    // when a stream starts, and restarts a running stream for a new one). Not
    // while a flash or recovery worker owns USB.
    if (!m_flashing && !m_recovering)
        m_board.applyRateTier(*m_state);

    pollDevice();

    // Check safety mode
    if (!safety_mode && CheckIfInSafetyMode())
    {
        safety_mode = true;
        ImGui::OpenPopup("Warning!##SafetyModePopup");
    }
    if (ImGui::BeginPopupModal("Warning!##SafetyModePopup", NULL, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::Text("Labrador has entered Safety Mode.\nThis can happen if the PSU voltage "
                    "is set too high. \nPlease disconnect and reconnect the device.\n");
        if (ImGui::Button("OK") || !connected)
        {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // Use real elapsed time even when the test engine accelerates ImGui.
    const double now_s = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch())
                             .count();

    if (connected && m_connected_since < 0.0)
        m_connected_since = now_s;
    else if (!connected)
        m_connected_since = -1.0;
    const bool uninit_check_armed
        = connected && (now_s - m_connected_since) > 2.0;

    // Losses count once the stream has had time to line up: a new one starts
    // with frames that look corrupt (librador_get_stream_starts), also when it
    // is the user who changed the inputs or the sample rate.
    uint64_t stream_starts = 0;
    librador_get_stream_starts(&stream_starts);
    if (stream_starts != m_stream_starts)
    {
        m_stream_starts = stream_starts;
        m_stream_started_s = now_s;
    }

    // Count every kind of arrival here, including frames without validation.
    if (!connected)
    {
        m_stream_check_t = -1.0;
        m_stream_stall_s = 0.0;
    }
    else if (now_s - m_stream_check_t >= 1.0)
    {
        uint64_t ok = 0, bad = 0, dropped = 0, unvalidated = 0;
        librador_get_frame_stats(&ok, &bad, &dropped, &unvalidated);
        const uint64_t total = ok + bad + dropped + unvalidated;
        if (m_stream_check_t >= 0.0 && total == m_stream_total_last)
            m_stream_stall_s += now_s - m_stream_check_t;
        else
            m_stream_stall_s = 0.0;
        m_stream_total_last = total;
        const uint64_t lost = bad + dropped;
        if (now_s - m_stream_started_s > 2.0 && lost > m_lost_total_last)
        {
            m_lost_ms += static_cast<int>(lost - m_lost_total_last);
            m_lost_at = now_s;
        }
        else if (now_s - m_lost_at > 10.0)
            m_lost_ms = 0;
        m_lost_total_last = lost;
        m_stream_check_t = now_s;
    }
    const bool stream_stalled = m_stream_stall_s >= 2.0;

    // A paused record is frozen — it can't be judged, and the user is
    // inspecting it; never trigger a wedge response (USB reset!) from it.
    const bool inspecting_paused
        = connected && (librador_get_paused(1) || librador_get_paused(2));

    // Grounded or clipped inputs can legitimately read a single ADC code.
    const bool acquisition_stalled = connected && librador_acquisition_stalled();
    const bool uninit_now = uninit_check_armed && !inspecting_paused
        && (stream_stalled || acquisition_stalled);
    // Wall-clock frame delta for the debounce accumulators (same reasoning
    // as above; ImGui's DeltaTime is simulated under the QA runner).
    const double dt = (m_uninit_last_wall_s >= 0.0)
        ? std::min(now_s - m_uninit_last_wall_s, 0.25)
        : 0.0;
    m_uninit_last_wall_s = now_s;
    if (uninit_now)
    {
        uninit_enter_s += dt;
        uninit_exit_s = 0.0;
    }
    else
    {
        uninit_exit_s += dt;
        uninit_enter_s = 0.0;
    }
    if (!uninitialised_mode && uninit_enter_s >= UNINIT_ENTER_THRESHOLD_S)
    {
        if (m_uninit_auto_resets < 2)
        {
            // Auto-heal before bothering the user: the reset the Esc shortcut
            // uses clears a wedged device too. (An earlier attempt at this
            // "crashed" — that was PSUControl's std::exit on the reset's -421,
            // fixed in 6478c9e; esc_spam now proves mid-stream resets safe.)
            m_uninit_auto_resets++;
            fprintf(stderr,
                "uninitialised-state suspicion (%s): automatic USB reset %d/2\n",
                stream_stalled ? "stream stalled" : "acquisition DMA stalled",
                m_uninit_auto_resets);
            librador_reset_usb();
            uninit_enter_s = 0.0; // re-judge after the reconnect settles
        }
        else
        {
            uninitialised_mode = true;
            ImGui::OpenPopup("Warning!##UninitialisedModePopup");
        }
    }
    // Wedge-free long enough: forgive the spent auto-resets so a wedge next
    // week (same plug session) heals silently again.
    if (connected && !uninit_now && uninit_check_armed)
    {
        m_uninit_healthy_s += dt;
        if (m_uninit_healthy_s >= 300.0)
            m_uninit_auto_resets = 0;
    }
    else
    {
        m_uninit_healthy_s = 0.0;
    }
    if (uninitialised_mode && uninit_exit_s >= UNINIT_EXIT_THRESHOLD_S)
    {
        uninitialised_mode = false;
    }
    if (ImGui::BeginPopupModal("Warning!##UninitialisedModePopup", NULL, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::Text("The device is not producing data — it may have powered up before the\n"
                    "OS initialized USB and be stuck in an incomplete startup state.\n"
                    "Automatic USB resets did not recover it.\n"
                    "Please disconnect and reconnect the device.\n");
        if (ImGui::Button("OK") || !uninitialised_mode)
        {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (!connected)
    {
        safety_mode = false;
        uninitialised_mode = false;
    }

    // Draw the whole UI for this form factor and service its widgets.
    // (The mobile tile UI embeds its own "Return to desktop layout" button
    // under the control tiles on desktop builds — it has no View menu.)
    m_active_frontend->update(*this);

    // What the user changed this frame goes to the board here, whichever
    // layout it was changed in. Not while a flash or recovery worker owns USB,
    // nor to a board on other firmware (connected is false for that one).
    m_board.applyCalibration(m_state->calibration);
    if (connected && !m_flashing)
        m_board.update(*m_state, m_board_borrowed);

    // Re-apply the theme every frame (wins over any mid-frame style mutation,
    // e.g. PreviewStyle).
    {
        const ThemeSpec* theme = FindTheme(m_theme);
        SetGlobalStyle(theme ? *theme : ThemeAt(0));
    }

    if (m_show_debug_console)
        m_debug_console.render(&m_show_debug_console, m_flashing || m_recovering);
    if (m_show_shortcuts && ImGui::Begin("Keyboard Shortcuts", &m_show_shortcuts,
            ImGuiWindowFlags_AlwaysAutoResize))
    {
        struct Row { const char* key; const char* action; };
        const Row rows[] = {
            { "Space", "Run / Stop" },
            { "Up / W", "Increase gain (smaller range)" },
            { "Down / S", "Decrease gain (larger range)" },
            { "F", "Auto-fit both axes" },
            { "1 / 2", "Toggle cursor 1 / 2" },
            { "C / V", "Show / hide channel 1 / 2" },
            { "B", "Show / hide the side panel (desktop)" },
            { "Wheel", "Zoom voltage (on the time axis: time)" },
#ifdef __APPLE__
            { "Cmd + wheel", "Zoom time" },
#else
            { "Ctrl + wheel", "Zoom time" },
#endif
            { "Esc", "Reconnect device (reset USB)" },
            { "F1", "This help" },
        };
        if (ImGui::BeginTable("##shortcuts", 2, ImGuiTableFlags_SizingFixedFit))
        {
            for (const Row& r : rows)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextColored(constants::GRAY_TEXT, "%s", r.key);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r.action);
            }
            ImGui::EndTable();
        }
        ImGui::End();
    }
    else if (m_show_shortcuts)
    {
        ImGui::End();
    }

    drawFirmwarePopup();
    drawGobindarPopup();
    drawReportProblemDialog(*this);
    drawRateBetaPopup(*this);
#ifndef __ANDROID__
    drawUpdateDialog(*this);
    // The new version waits for this one to go, which must not happen while the
    // board is being flashed.
    if (m_updater.status().phase == update::Phase::Restarting && !m_flashing && !m_recovering)
        requestQuit();
#endif

    // Persist changed settings promptly (throttled) rather than waiting for
    // ShutDown — Android may kill the process without a clean shutdown.
    pushSettings();
    m_active_frontend->saveSettings(m_settings);
    m_settings.saveIfDirty(ImGui::GetTime());

    m_frames++;
#ifndef __ANDROID__
    if (m_auto_qa)
        m_auto_qa->frame(*this);
#endif
}

std::string App::statusLine()
{
    const char* layout = "desktop";
    switch (resolvedLayout())
    {
    case LayoutMode::Mobile: layout = "mobile"; break;
    case LayoutMode::Compact: layout = "compact"; break;
    case LayoutMode::Tablet: layout = "tablet"; break;
    default: break;
    }
    const char* board = m_no_usb ? "usb-disabled"
        : !m_device_present      ? "absent"
        : !connected             ? "present"
        : librador_iso_thread_is_active() ? "streaming"
                                          : "connected";
    char text[384];
    int n = snprintf(text, sizeof text, "status: frames=%d layout=%s theme=%s font_scale=%.2f board=%s",
        m_frames, layout, m_theme.c_str(), fontScale(), board);
    if (connected)
    {
        uint64_t ok = 0, bad = 0, dropped = 0, unvalidated = 0;
        librador_get_frame_stats(&ok, &bad, &dropped, &unvalidated);
        n += snprintf(text + n, sizeof text - n,
            " firmware=%s transport=%d frames_ok=%llu frames_bad=%llu frames_dropped=%llu",
            DeviceFirmwareText().c_str(),
            librador_get_active_transport(), (unsigned long long)ok, (unsigned long long)bad,
            (unsigned long long)dropped);
    }
    snprintf(text + n, sizeof text - n, " safety_mode=%d uninitialised_mode=%d flashing=%d",
        safety_mode ? 1 : 0, uninitialised_mode ? 1 : 0, m_flashing ? 1 : 0);
    return text;
}

void App::ShutDown()
{
    // Final settings flush (routine saves already happened in Update)
    pushSettings();
    if (m_active_frontend)
        m_active_frontend->saveSettings(m_settings);
    m_settings.save();

#ifndef __ANDROID__
    m_updater.shutdown();
#endif
    m_board.shutDown(); // the generators off

    if (m_flash_thread.joinable())
        m_flash_thread.join();
    librador_exit();
    g_app = nullptr;
}

// ---- --auto-qa -------------------------------------------------------------
#ifndef __ANDROID__
void App::attachAutoQa(autoqa::AutoQa* qa)
{
    m_auto_qa = qa;
}

void App::disableUsb()
{
    if (librador_is_connected())
        librador_disconnect();
    m_no_usb = true;
    connected = false;
    m_board_needs_firmware = false;
    m_device_present = false;
}

void App::enableUsb()
{
    // librador stays initialised while USB is off (the QA's workers restore its session),
    // so pollDevice finds and connects the board again from the next frame.
    m_no_usb = false;
}

void App::showSidePanelPage(int page)
{
    if (m_active_frontend)
        m_active_frontend->showSidePanelPage(page);
}

void App::showPinoutDiagram(bool show)
{
    if (m_active_frontend)
        m_active_frontend->showPinoutDiagram(show);
}

void App::showNetworkAnalyser(bool show)
{
    if (m_active_frontend)
        m_active_frontend->showNetworkAnalyser(show);
}

const PlotWidget& App::scopePlot() const
{
    if (m_active_frontend == nullptr)
        throw std::logic_error("no layout is being drawn yet");
    return m_active_frontend->scopePlot();
}

void App::finishAutoQa(int exit_code)
{
    m_exit_code = exit_code;
    RequestQuit();
}

void App::drawAutoQaStatus()
{
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(display);
    ImGui::Begin("##autoqa", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("Labrador automatic QA");
    ImGui::Spacing();
    ImGui::TextWrapped("Testing the board through its signal generator to scope loopback. "
                       "The screenshot tour follows; progress is in progress.log.");
    ImGui::Spacing();
    const std::string status = m_auto_qa->statusText();
    ImGui::TextWrapped("%s", status.c_str());
    ImGui::End();
}
#endif
