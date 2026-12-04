#pragma once

// A Frontend is a complete, self-contained UI for one form factor: it owns its
// own widgets and layout and draws the entire client area each frame. Form
// factors do NOT share widgets — the desktop uses the Monash control widgets,
// mobile uses Brent's compact touch widgets, Pi uses a compact 480p set.
//
// What they do share is what the widgets show and change: the settings of the
// instruments are in the App's InstrumentState, and Board sends them to the
// board, so a frontend never sends a setting itself and holds none.
//
// The shared App (session controller) owns everything form-factor-independent:
// SDL/GL lifecycle, the librador connection + polling, firmware/bootloader/
// gobindar recovery flows and their popups, settings persistence, and the
// debug console. It selects one Frontend at startup by platform + resolution
// and drives it each frame.
class App;
class Settings;

class Frontend
{
  public:
    virtual ~Frontend() = default;

    // One-time setup after librador is initialised and shared assets loaded.
    virtual void startUp(App& app) {}

    // Draw the whole UI and service this form factor's widgets for one frame.
    // Called inside an ImGui frame, after the App has polled the device.
    virtual void update(App& app) = 0;

    // Another layout takes over from the next frame.
    virtual void leave(App& app) {}

    // Persist / restore this frontend's own settings keys. The shared App owns
    // the Settings store and the form-factor-independent keys (layout, theme);
    // each frontend contributes its widget-specific keys here.
    virtual void loadSettings(Settings& s) {}
    virtual void saveSettings(Settings& s) {}

    // Show side-panel page `page` (0 Scope ... 6 Analysis), for layouts that have
    // a side panel; --auto-qa's screenshot tour drives this.
    virtual void showSidePanelPage(int page) {}

    // True while this frontend is running a flow that holds the scope inputs
    // at a steady level on purpose (the calibration wizard: inputs unplugged,
    // then grounded, then on the PSU). A quiet input reads a single ADC code,
    // so the App's flat-capture wedge check must not judge those captures.
    virtual bool scopeInputsHeldSteady() const { return false; }
};
