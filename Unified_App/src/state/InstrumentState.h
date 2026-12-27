#pragma once

#include "app/RateTier.h"
#include "librador.h"
#include "state/Waveforms.h"

#include <string>
#include <vector>

class Settings;

// What the instruments are set to. The App owns the only copy. Layouts read it
// to draw their controls and write to it when the user changes one; nothing in
// here knows about either, and no layout keeps a setting of its own. Board
// (state/Board.h) sends it to the board. So a layout that takes over finds
// everything as the last one left it, and the board notices nothing.
//
// What stays with a layout is how it is being looked at: which page is open,
// the plot's zoom and pan, an open menu.

// The board's device modes (librador_set_device_mode).
enum class InputMode : int
{
    Ch1Scope = 0,
    ScopeLogic = 1,
    ScopeScope = 2,
    Ch1Logic = 3,
    LogicLogic = 4,
    None = 5, // nothing measured; only the mobile layout offers it
    ScopeFast = 6, // CH1 alone at twice a channel's rate (750 kS/s at the default rate tier)
    Multimeter = 7,
};
bool inputIsScope(InputMode mode, int ch);
bool inputIsLogic(InputMode mode, int ch);

struct ChannelState
{
    bool shown = true;
    // The trace is the voltage at the input (less its mean, AC coupled),
    // divided by attenuation, plus offset_v.
    float attenuation = 1.0f;
    static constexpr float kMinAttenuation = 0.001f;
    static constexpr float kMaxAttenuation = 1000.0f;
    float offset_v = 0.0f;
    bool ac_coupled = false;
    bool paused = false;
};

struct TriggerState
{
    bool on = false;
    int channel = 1;
    bool rising = true;
    float level_v = static_cast<float>(3.3 / 2); // on the trace
    bool auto_level = false;                     // the level follows the trace's average
    bool single_shot = false;
    double marker_s = 0.0; // where the edge goes on a time axis that has room either side of it
};

struct GeneratorState
{
    bool on = false;
    int wave = 0;                    // index in waveforms()
    std::vector<WaveSettings> waves; // each wave keeps its own settings

    GeneratorState();
    WaveSettings& current() { return waves[wave]; }
    const WaveSettings& current() const { return waves[wave]; }
    const Waveform& waveform() const { return waveforms()[wave]; }
};

// UART transmission on CH1's generator, in place of its wave.
struct UartTxState
{
    static constexpr int kBaudCount = 12;
    static constexpr int kBaud[kBaudCount]
        = { 300, 600, 1200, 2400, 4800, 9600, 14400, 19200, 28800, 38400, 57600, 115200 };

    bool on = false;
    int baud_idx = 5;
    float high_v = 3.3f;
    bool append_crlf = true;
    std::string to_send; // Board takes it from here
};

struct UartDecodeState
{
    bool on = false;
    int baud_idx = 0;   // in UartTxState::kBaud
    int parity_idx = 0; // none, even, odd
    bool baudot = false;
    bool hex = false;
};

struct DecodeState
{
    bool i2c = false; // both logic inputs at once, instead of UART on each
    bool paused = false;
    UartDecodeState uart[2];
};

struct MeterState
{
    enum class Mode : int
    {
        V = 0,
        I = 1,
        R = 2,
        C = 3,
    };
    Mode mode = Mode::V;
    int range[4] = { 0, 0, 0, 0 }; // of each mode
    double series_ohms = 100.0;
    int source = 0; // for resistance: 0 SG2, 1 the power supply
};

// The scope page's extras; the mobile layout has none of them.
struct ScopeExtrasState
{
    bool xy = false; // CH1 against CH2 instead of time
    bool eye = false;
    int eye_traces = 32;
    bool cursor[2] = { false, false };
    bool signal_properties = false;
    bool math_on = true;
    std::string math_expression;
};

// The data logger's form.
struct LoggerState
{
    bool record[2] = { true, false };
    float duration_s = 1.0f;
    unsigned char keep_every = 1;
};

// The analysis page's forms; the numbers are positions in their lists, except
// the spectrum's sample rate: its list is the rate tier's, so the rate itself
// is kept.
struct SpectrumState
{
    int SampleRate = 0; // Hz, one of constants::SampleRateDivisors(); 0: not chosen yet (the tier's highest)
    int WindowComboCurrentItem = 0;
    int UnitsComboCurrentItem = 0;
    int AcquisitionModeComboCurrentItem = 0;
    float TimeWindow = 1.f;
    float LookbackTimeWindow = 1.f;
    bool DisplayOSC1 = true;
    bool DisplayOSC2 = true;
};
struct NetworkState
{
    int StimulusComboCurrentItem = 0;
    int InputComboCurrentItem = 0;
    int ResponseComboCurrentItem = 1;
    int UnitsComboCurrentItem = 0;
    int PointSpacingComboCurrentItem = 0;
    bool PhaseOn = false;
    double f_start = 10;
    double f_stop = 1000;
    int points = 100;
};

struct CalibrationState
{
    bool scope_valid = false;
    double vref[2] = { 1.65, 1.65 };
    double gain_scale[2] = { 1.0, 1.0 };
    bool psu_valid = false;
    double psu_offset_v = 0.0;
};

struct InstrumentState
{
    float supply_v = static_cast<float>(LIBRADOR_PSU_MIN_V);
    // The scope's rate tier (Device menu, the 1 MSa/s beta popup): the stream
    // restarts on a new one.
    RateTier rate_tier = kDefaultRateTier;
    InputMode input = InputMode::ScopeScope;
    double gain = 16; // of the scope inputs: one of kGains
    bool auto_gain = true;
    ChannelState ch[2];
    TriggerState trigger;
    GeneratorState gen[2];
    UartTxState uart_tx;
    bool digital_out[4] = { false, false, false, false };
    DecodeState decode;
    MeterState meter;
    ScopeExtrasState scope;
    LoggerState logger;
    SpectrumState spectrum;
    NetworkState network;
    CalibrationState calibration;

    static constexpr int kGainCount = 8;
    static constexpr double kGains[kGainCount] = { 0.5, 1, 2, 4, 8, 16, 32, 64 };

    bool paused() const { return ch[0].paused || ch[1].paused; }
    void setPaused(bool p) { ch[0].paused = ch[1].paused = p; }

    // What the app starts with when the first layout it shows is the mobile one.
    void startInMobile();

    // settings.ini: the rate tier, the gain and the calibration. The supply's
    // voltage is deliberately not kept: it is sent as soon as a board connects,
    // so a saved high voltage would energise whatever is wired to the output
    // at launch, without any user action.
    // The gain is kept once it has been changed: what a first layout merely
    // starts with (startInMobile) is not for the others to start with.
    void load(const Settings& s);
    void save(Settings& s);

  private:
    double m_gain_kept = 16;
    bool m_auto_gain_kept = true;
};
