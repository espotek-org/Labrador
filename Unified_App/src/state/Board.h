#pragma once

#include "state/InstrumentState.h"

#include <vector>

// Sends InstrumentState to the board, and is the only code that does (apart
// from the calibration wizard, the multimeter's test signal and the network
// analyser's sweep, which borrow the board while they run). update() compares
// the state with what the board was last told and sends what differs, so it
// makes no difference who changed a setting, or which layout is showing.
class Board
{
  public:
    // The board has just connected and knows nothing: send everything.
    void onConnected();
    // Something else has set the input mode: send ours again.
    void resendInput() { m_input_sent = false; }

    // Once per frame while a board is connected. `borrowed`: the calibration
    // wizard is driving the supply, the mode and the gain.
    void update(InstrumentState& state, bool borrowed);
    // The input mode was set in this frame's update().
    bool inputChanged() const { return m_input_changed; }

    // The stored calibration, to librador: it converts with it whether or not
    // a board is connected.
    void applyCalibration(const CalibrationState& calibration);

    // The rate tier, to librador, whether or not a board is connected: the
    // next stream starts on it, and one that is running restarts on it. A new
    // tier releases a pause, as a new input mode does.
    void applyRateTier(InstrumentState& state);

    // Generators off, at exit.
    void shutDown();

    // --- UART transmission, for the page that shows it ---
    bool uartSending() const { return m_uart_sending; }
    int uartBurstsWaiting() const { return static_cast<int>(m_uart_bursts.size()); }

  private:
    void sendGenerators(InstrumentState& state);
    void serviceUart(InstrumentState& state);
    int sendUart(std::vector<unsigned char> samples, const UartTxState& tx);
    void sendDecode(InstrumentState& state);
    void sendView(InstrumentState& state);

    struct SentWave
    {
        bool valid = false;
        bool on = false;
        int wave = 0;
        WaveSettings settings;
    };
    SentWave m_wave[2];

    bool m_calibration_sent = false;
    CalibrationState m_calibration;
    bool m_input_sent = false;
    InputMode m_input = InputMode::ScopeScope;
    bool m_input_changed = false;
    double m_gain = 0; // 0: not sent
    float m_supply_v = 0;
    double m_supply_sent_at = -1; // seconds; negative: not sent
    int m_digital_out[4] = { -1, -1, -1, -1 };

    bool m_decode_sent = false;
    UartDecodeState m_decode[2];
    bool m_i2c = false;

    bool m_uart_on = false;
    bool m_uart_sending = false;
    double m_uart_burst_ends = 0;
    bool m_uart_idle_sent = false;
    float m_uart_idle_v = 0;
    std::vector<std::vector<unsigned char>> m_uart_bursts;
};

// Auto gain: sets state.gain to the highest that still covers the voltage axis
// a layout shows, when auto gain is on. Once per frame while the axis is volts.
void followAxis(InstrumentState& state, double y_min, double y_max);
