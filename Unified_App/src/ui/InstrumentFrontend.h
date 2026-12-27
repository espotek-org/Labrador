#pragma once

#include "ui/Frontend.h"

// The instrument headers use ImGui/ImPlot internal APIs and rely on the
// including TU providing these first (same pattern as the Monash App.hpp).
#include "imgui_internal.h"
#include "implot.h"
#include "implot_internal.h"

#include "instruments/util.h"
#include "instruments/ControlWidget.hpp"
#include "instruments/PSUControl.hpp"
#include "instruments/SGControl.hpp"
#include "instruments/OSCControl.hpp"
#include "instruments/PlotWidget.hpp"
#include "instruments/OscData.hpp"
#include "instruments/AnalysisToolsWidget.hpp"
#include "instruments/NetworkAnalyser.hpp"
#include "instruments/InputsControl.hpp"
#include "instruments/MultimeterControl.hpp"
#include "instruments/LogicDecodeControl.hpp"
#include "instruments/DAQControl.hpp"
#include "instruments/DigitalOutControl.hpp"
#include "instruments/CalibrationControl.hpp"
#include "instruments/DAQReplay.hpp"

class App;
class Settings;

// Shared base for the "instrument" form factors (DesktopFrontend and
// LowResFrontend). Owns the full Monash control-widget set, the data those
// widgets share, the pinout textures, the desktop chrome (menu bar, keyboard
// shortcuts, help window) and the per-frame servicing of the widgets that
// measure. The settings the widgets edit are the app's (InstrumentState).
// A subclass supplies only renderLayout(): the actual widget arrangement.
//
// Everything here is a faithful lift of the machinery that used to live in the
// App god-class; the shared App is now just the session controller (SDL,
// librador, firmware/bootloader/gobindar flows, settings file, debug console).
class InstrumentFrontend : public Frontend
{
  public:
    explicit InstrumentFrontend(App& app);
    void startUp(App& app) override;
    void loadTextures() override;
    void update(App& app) override;
    void leave(App& app) override;
    const PlotWidget& scopePlot() const override { return PlotWidgetObj; }

  protected:
    // The concrete widget arrangement for this form factor. Called inside an
    // ImGui frame by update(); expected to open the main window, draw the menu
    // bar (RenderMenuBar), render the widgets and call UpdateHardwareState.
    virtual void renderLayout(App& app) = 0;

    // Desktop chrome + servicing shared by every instrument layout.
    void RenderMenuBar(App& app);
    void handleShortcuts(App& app);
    void UpdateHardwareState(App& app);
    void loadHelpFile();
    void renderHelpWindow(bool* p_open);

    InstrumentState& state; // the app's
    bool showHelpWindow = false;
    const float min_widget_width = 420.0f;

    // Widget set. Each edits its part of the shared state.
    PSUControl PSUWidget;
    SGControl SG1Widget;
    SGControl SG2Widget;
    OSCControl OSCWidget;
    PlotWidget PlotWidgetObj = PlotWidget("Plot Window", ImVec2(0, 0), constants::PLOT_ACCENT);
    AnalysisToolsWidget analysisToolsWidget;
    InputsControl InputsWidget;
    MultimeterControl MultimeterWidget;
    LogicDecodeControl LogicWidget;
    DAQControl DAQWidget;
    DigitalOutControl DigitalOutWidget;
    CalibrationControl CalibrationWidget;
    DAQReplay DAQReplayWidget
        = DAQReplay("DAQ File Replay", ImVec2(0, 0), constants::NETWORK_ANALYSER_ACCENT);
    HelpWidget TroubleShoot = HelpWidget("Troubleshooting");
    HelpWidget GeneralHelp = HelpWidget("General");
    ControlWidget* widgets[15] = { &GeneralHelp, &TroubleShoot, &PSUWidget, &SG1Widget,
        &SG2Widget, &OSCWidget, &PlotWidgetObj, &analysisToolsWidget, &InputsWidget,
        &MultimeterWidget, &LogicWidget, &DAQWidget, &DigitalOutWidget,
        &CalibrationWidget, &DAQReplayWidget };

    // Data shared across widgets
    OscData OSC1Data = OscData(1);
    OscData OSC2Data = OscData(2);
    OscData MathData = OscData(0);
    SpectrumPlots spectrum_plots;
    NetworkPlots network_plots;
    NetworkAnalyser na;
    NetworkAnalyser::Config na_cfg;
};
