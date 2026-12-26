#include "ui/InstrumentFrontend.h"

#include "app/App.h"
#include "app/settings.h"
#include "app/textures.h"
#include "platform/paths.h"
#include "librador.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

// Vestigial global pinout handles (declared extern in util.h). The pinout
// images are actually stored per-widget via setPinoutImg below; these globals
// are unused but kept defined for the extern declarations. They live here with
// the pinout-loading code that used to sit in App::StartUp.
int constants::pinout_width;
int constants::pinout_height;
int constants::glob_pinout_width;
int constants::glob_pinout_height;
intptr_t constants::psu_pinout_texture = 0;
intptr_t constants::sg_pinout_texture;
intptr_t constants::osc_pinout_texture;
intptr_t constants::glob_pinout_texture;

InstrumentFrontend::InstrumentFrontend(App& app)
    : state(app.state())
    , PSUWidget("Power Supply Unit (PSU)", ImVec2(0, 0), constants::PSU_ACCENT, state)
    , SG1Widget("Signal Generator 1 (SG1)", ImVec2(0, 0), constants::SG1_ACCENT, 1, state, app.board())
    , SG2Widget("Signal Generator 2 (SG2)", ImVec2(0, 0), constants::SG2_ACCENT, 2, state, app.board())
    , OSCWidget("Plot Settings", ImVec2(0, 0), constants::OSC_ACCENT, state)
    , analysisToolsWidget("Analysis Tools", ImVec2(0, 0), constants::OSC_ACCENT, state)
    , InputsWidget("Inputs", ImVec2(0, 0), constants::GEN_ACCENT, state)
    , MultimeterWidget("Multimeter", ImVec2(0, 0), constants::MATH_ACCENT, state, app.board())
    , LogicWidget("Logic Analyzer / Decoder", ImVec2(0, 0), constants::SPECTRUM_ANALYSER_ACCENT, state)
    , DAQWidget("Data Logger (DAQ)", ImVec2(0, 0), constants::NETWORK_ANALYSER_ACCENT, state)
    , DigitalOutWidget("Digital Outputs", ImVec2(0, 0), constants::SG1_ACCENT, state)
    , CalibrationWidget("Calibration", ImVec2(0, 0), constants::SG2_ACCENT, state)
{
}

void InstrumentFrontend::reloadTextures()
{
    // Load pinout images (from memory — works from the Android APK too)
    intptr_t psu_tmp_texture = 0, sg_tmp_texture = 0, osc_tmp_texture = 0,
             glob_tmp_texture = 0;
    int w, h, gw, gh;
    std::vector<unsigned char> psu_png = loadAsset("media/psu-pinout.png");
    std::vector<unsigned char> sg_png = loadAsset("media/sg-pinout.png");
    std::vector<unsigned char> osc_png = loadAsset("media/osc-pinout.png");
    std::vector<unsigned char> glob_png = loadAsset("media/global-pinout.png");
    bool psu_ret
        = LoadTextureFromMemory(psu_png.data(), psu_png.size(), &psu_tmp_texture, &w, &h);
    bool sg_ret
        = LoadTextureFromMemory(sg_png.data(), sg_png.size(), &sg_tmp_texture, &w, &h);
    bool osc_ret
        = LoadTextureFromMemory(osc_png.data(), osc_png.size(), &osc_tmp_texture, &w, &h);
    bool glob_ret = LoadTextureFromMemory(
        glob_png.data(), glob_png.size(), &glob_tmp_texture, &gw, &gh);
    if (!psu_ret || !sg_ret || !osc_ret || !glob_ret)
        throw std::runtime_error("Failed to load pinout textures");

    PSUWidget.setPinoutImg(psu_tmp_texture, w, h);
    SG1Widget.setPinoutImg(sg_tmp_texture, w, h);
    SG2Widget.setPinoutImg(sg_tmp_texture, w, h);
    OSCWidget.setPinoutImg(osc_tmp_texture, w, h);
    GeneralHelp.setPinoutImg(glob_tmp_texture, gw, gh);
}

void InstrumentFrontend::startUp(App& app)
{
    (void)app;
    reloadTextures();

    // Set pointers in widgets to objects owned by this frontend
    PlotWidgetObj.SetNetworkAnalyser(&na, &na_cfg);
    analysisToolsWidget.SetNetworkAnalyser(&na, &na_cfg);
    PlotWidgetObj.SetControllers(&OSCWidget, &analysisToolsWidget);

    PlotWidgetObj.SetOscs(&OSC1Data, &OSC2Data, &MathData);
    OSCWidget.SetOscs(&OSC1Data, &OSC2Data, &MathData);

    PlotWidgetObj.SetPlots(&spectrum_plots, &network_plots);
    analysisToolsWidget.SetPlots(&spectrum_plots, &network_plots);

    MultimeterWidget.SetInputs(&InputsWidget);
    LogicWidget.SetInputs(&InputsWidget);
    DAQWidget.SetInputs(&InputsWidget);

    init_constants();
    loadHelpFile();

    // Measurement only: LABRADOR_PERF_SCENE picks what is on, e.g. "m4,uart".
    if (const char* scene = std::getenv("LABRADOR_PERF_SCENE"))
    {
        std::stringstream items(scene);
        std::string it;
        while (std::getline(items, it, ','))
        {
            if (it.size() == 2 && it[0] == 'm') state.input = static_cast<InputMode>(it[1] - '0');
            else if (it == "uart") for (auto& u : state.decode.uart) { u.on = true; u.baud_idx = 5; }
            else if (it == "i2c") state.decode.i2c = true;
            else if (it == "math") OSCWidget.MathControls1.Text = "osc1+osc2";
            else if (it == "sim") { OSC1Data.SetSimMode(true); OSC2Data.SetSimMode(true); }
            else if (it == "measure") state.scope.signal_properties = true;
            else if (it == "xy") state.scope.xy = true;
            else if (it == "eye") state.scope.eye = true;
            else if (it == "auto") state.trigger.auto_level = true;
            else if (it == "paused") state.setPaused(true);
            else if (it == "spectrum") analysisToolsWidget.ToolsOn = true;
            else if (it.rfind("span=", 0) == 0) PlotWidgetObj.PendingXSpan = atof(it.c_str() + 5);
            else throw std::runtime_error("LABRADOR_PERF_SCENE: " + it);
        }
    }
}

void InstrumentFrontend::update(App& app)
{
    handleShortcuts(app);
    renderLayout(app);

    if (showHelpWindow)
        renderHelpWindow(&showHelpWindow);
    for (ControlWidget* w : widgets)
    {
        if (w->show_help)
            w->renderHelp();
    }
}

void InstrumentFrontend::leave(App& app)
{
    // A calibration half done would keep the board to itself with nobody
    // looking after it.
    if (CalibrationWidget.wizardActive())
    {
        CalibrationWidget.cancelIfRunning();
        app.board().resendInput();
    }
    app.borrowBoard(false);
}

void InstrumentFrontend::UpdateHardwareState(App& app)
{
    if (app.isFlashing())
        return; // the flash/recovery worker owns the USB state right now
    if (app.isConnected())
    {
        // The calibration wizard drives PSU voltage, device mode and gain
        // itself while active; Board keeps off those.
        const bool was_calibrating = CalibrationWidget.wizardActive();
        CalibrationWidget.controlLab();
        const bool calibrating = CalibrationWidget.wizardActive();
        app.borrowBoard(calibrating);
        if (was_calibrating && !calibrating)
            app.board().resendInput(); // the wizard switched it directly

        MultimeterWidget.controlLab();
        LogicWidget.controlLab();

        // Auto gain follows the plot while its axis is volts (not XY, the
        // spectrum or the network view).
        if (!calibrating && PlotWidgetObj.VisibleYValid)
            followAxis(state, PlotWidgetObj.VisibleYMin, PlotWidgetObj.VisibleYMax);

        if (analysisToolsWidget.NA.Acquire)
        {
            na.StartSweep(na_cfg);
        }
        if (na.running())
        {
            na.Tick();
        }
    }
}

void InstrumentFrontend::RenderMenuBar(App& app)
{
    ImDrawList* draw_list = ImGui::GetWindowDrawList();

    if (ImGui::BeginMenuBar())
    {
        if (ImGui::BeginMenu("Device"))
        {
            if (app.isConnected() && !app.isFlashing()) // no control transfers while a flash worker owns USB
            {
                ImGui::TextColored(constants::GRAY_TEXT, "Firmware: %s",
                    DeviceFirmwareText().c_str());
                static const char* transport_names[] = {"auto", "iso x6", "iso x1", "bulk"};
                int transport = librador_get_active_transport();
                uint64_t f_ok = 0, f_bad = 0, f_drop = 0, f_unval = 0;
                librador_get_frame_stats(&f_ok, &f_bad, &f_drop, &f_unval);
                ImGui::TextColored(constants::GRAY_TEXT, "Transport: %s",
                    (transport >= 0 && transport <= 3) ? transport_names[transport] : "?");
                ImGui::TextColored(constants::GRAY_TEXT,
                    "Frames ok/bad/lost: %llu / %llu / %llu",
                    (unsigned long long)f_ok, (unsigned long long)f_bad,
                    (unsigned long long)f_drop);
            }
            else if (app.isFlashing())
            {
                ImGui::TextColored(constants::GRAY_TEXT, "Firmware update in progress");
            }
            else if (app.boardNeedsFirmware())
            {
                ImGui::TextColored(constants::GRAY_TEXT, "Firmware: %s, needs updating",
                    DeviceFirmwareText().c_str());
            }
            else
            {
                ImGui::TextColored(constants::GRAY_TEXT, "No Labrador board detected");
            }
#ifndef __ANDROID__
            ImGui::Separator();
            // Reuses the mismatch modal flow (App::drawFirmwarePopup opens it)
            if (ImGui::MenuItem("Reflash firmware", NULL, false, app.canReflashFirmware()))
                app.requestFirmwareReflash();
#endif
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Help"))
        {
            ImGui::MenuItem("User Guide", NULL, &showHelpWindow);
            ImGui::MenuItem("Keyboard Shortcuts", "F1", &app.showShortcuts());
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("View"))
        {
            auto layoutItem = [&app](const char* label, App::LayoutMode mode) {
                if (ImGui::MenuItem(label, NULL, app.layoutMode() == mode))
                    app.setLayoutMode(mode);
            };
            layoutItem("Auto", App::LayoutMode::Auto);
            layoutItem("Desktop", App::LayoutMode::Desktop);
            layoutItem("Tablet", App::LayoutMode::Tablet);
            layoutItem("Mobile", App::LayoutMode::Mobile);
            layoutItem("Compact (touchscreen)", App::LayoutMode::Compact);
            ImGui::Separator();
            if (ImGui::BeginMenu("Theme"))
            {
                for (int i = 0; i < ThemeCount(); i++)
                {
                    const ThemeSpec& t = ThemeAt(i);
                    if (ImGui::MenuItem(t.label, NULL, app.themeId() == t.id))
                        app.setThemeId(t.id);
                }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Text Size"))
            {
                auto sizeItem = [&app](const char* label, float s) {
                    if (ImGui::MenuItem(
                            label, NULL, std::fabs(app.fontScale() - s) < 0.01f))
                        app.setFontScale(s);
                };
                sizeItem("Small", 0.85f);
                sizeItem("Normal", 1.0f);
                sizeItem("Large", 1.2f);
                sizeItem("Extra Large", 1.45f);
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Debug"))
        {
            ImGui::MenuItem("Debug console", NULL, &app.showDebugConsole());
            ImGui::EndMenu();
        }

        if (app.isFlashing())
            TextRight(app.isRecovering()
                    ? "Recovering board from bootloader mode, do not unplug     "
                    : "Flashing firmware, do not unplug     ");
        else if (app.isConnected())
        {
            if (app.safetyMode())
                TextRight("Labrador In Safety Mode, Disconnect and Reconnect Device     ");
            else if (app.uninitialisedMode())
                TextRight("Labrador In Uninitialised State, Disconnect and Reconnect Device");
            else
                TextRight("Labrador Connected     ");
        }
        else if (app.boardNeedsFirmware())
            TextRight("Labrador Needs A Firmware Update, See The Device Menu     ");
        else if (app.bootloaderSeen())
            TextRight("Labrador In Bootloader Mode     ");
        else
            TextRight("No Labrador Found     ");

        const ImU32 status_colour = ImGui::GetColorU32(
            app.isConnected() && !app.safetyMode() && !app.uninitialisedMode()
                ? ImVec4(0, 1, 0, 1)
                : ImVec4(1, 0, 0, 1));
        const float radius = ImGui::GetTextLineHeight() * 0.4;
        const ImVec2 p1 = ImGui::GetCursorScreenPos();
        draw_list->AddCircleFilled(
            ImVec2(p1.x - 10, p1.y + ImGui::GetTextLineHeight() - radius), radius,
            status_colour);

        ImGui::EndMenuBar();
    }
}

void InstrumentFrontend::handleShortcuts(App& app)
{
    ImGuiIO& io = ImGui::GetIO();
    // Don't steal keys while the user is typing in a field, or while a
    // modal/popup owns input.
    if (io.WantTextInput || ImGui::IsAnyItemActive())
        return;

    // Space, Up and Down are this app's shortcuts, so ImGui's keyboard navigation must not
    // act on them too: Up/Down would move the nav cursor while they step the gain, and a
    // Space after them would press the nav-focused item as well as toggling Run/Stop (on
    // the Run/Stop button itself, toggling it straight back). Owning the keys hides them
    // from navigation from the next frame on; the IsKeyPressed calls below still see them.
    // Open popups and menus keep the keys for their own navigation.
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
    {
        const ImGuiID owner = ImGui::GetID("##app_shortcuts");
        for (ImGuiKey key : { ImGuiKey_Space, ImGuiKey_UpArrow, ImGuiKey_DownArrow })
            ImGui::SetKeyOwner(key, owner);
    }

    const bool ctrl = io.KeyCtrl || io.KeySuper; // Cmd on macOS

    // Run/Stop — space (Qt had no direct key; this is the ImGui-native choice)
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false))
        state.setPaused(!state.paused());

    // Vertical range ~ hardware gain (Qt up/down/w/s adjusted voltage range).
    // Up/w = more gain (smaller range), Down/s = less gain.
    auto stepGain = [this](int dir) {
        OSCWidget.setGainIndex(OSCWidget.gainIndex() + dir);
        OSCWidget.AutoGain = false; // manual key overrides auto, like the combo
    };
    if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) || ImGui::IsKeyPressed(ImGuiKey_W, true))
        stepGain(+1);
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true) || ImGui::IsKeyPressed(ImGuiKey_S, true))
        stepGain(-1);

    // Auto-fit — f (both axes), Qt used the menu; f is the ImGui-native pick
    if (ImGui::IsKeyPressed(ImGuiKey_F, false))
    {
        OSCWidget.AutofitX = true;
        OSCWidget.AutofitY = true;
    }

    // Cursors — 1 and 2 toggle the two cursors (Qt toggled via checkboxes)
    if (ImGui::IsKeyPressed(ImGuiKey_1, false))
        OSCWidget.Cursor1toggle = !OSCWidget.Cursor1toggle;
    if (ImGui::IsKeyPressed(ImGuiKey_2, false))
        OSCWidget.Cursor2toggle = !OSCWidget.Cursor2toggle;

    // Channel show/hide — c / v (Qt used c/v for snapshots; we have no
    // per-channel snapshot, so repurpose to the more useful show/hide)
    if (!ctrl && ImGui::IsKeyPressed(ImGuiKey_C, false))
        OSCWidget.DisplayCheckOSC1 = !OSCWidget.DisplayCheckOSC1;
    if (!ctrl && ImGui::IsKeyPressed(ImGuiKey_V, false))
        OSCWidget.DisplayCheckOSC2 = !OSCWidget.DisplayCheckOSC2;

    // Reconnect — Esc (Qt's Esc = reinitUsb)
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && librador_is_connected())
        librador_reset_usb();

    // Help — F1 or '?'
    if (ImGui::IsKeyPressed(ImGuiKey_F1, false))
        app.showShortcuts() = !app.showShortcuts();
}

void InstrumentFrontend::loadHelpFile()
{
    // In-app documentation parsed from the bundled help.md (the Monash README)
    std::vector<unsigned char> help_data = loadAsset("help.md");
    std::istringstream file(std::string(help_data.begin(), help_data.end()));

    std::stringstream buffer;
    std::string line;
    std::string curr_header = "";

    // Read until User Documentation section
    while (std::getline(file, line))
    {
        if (line == "# User Documentation")
            break;
    }

    while (std::getline(file, line))
    {
        if (line.compare(0, 4, "### ") == 0)
        {
            line.erase(0, 4);
            // Write the current buffer to the correct widget
            // Widget Label must be contained within the help header
            for (ControlWidget* w : widgets)
            {
                if ((w->getLabel()).find(curr_header) != std::string::npos)
                {
                    w->setHelpText(buffer.str());
                }
            }
            buffer.str("");
            buffer.clear();
            curr_header = line;
        }
        else if (line != "" && curr_header != "")
        {
            replace_all(line, "**", "");
            buffer << line << '\n';
        }
    }
}

void InstrumentFrontend::renderHelpWindow(bool* p_open)
{
    if (!ImGui::Begin("Labrador User Guide", p_open))
    {
        ImGui::End();
        return;
    }
    if (!ImGui::IsWindowFocused())
    {
        *p_open = false;
        ImGui::End();
        return;
    }

    static char search[50] = "";
    ImGui::InputTextWithHint("##help_search", "Search...", search, 50);
    ImGui::SameLine();
    bool expand = ImGui::Button("Expand all");
    ImGui::SameLine();
    bool collapse = ImGui::Button("Collapse all");
    std::string search_str = std::string(search);

    for (ControlWidget* w : widgets)
    {
        ImGui::SeparatorText(w->getLabel().c_str());
        w->renderHelpText(expand, collapse, search_str.length() > 2 ? search_str : "");
    }
    ImGui::End();
}
