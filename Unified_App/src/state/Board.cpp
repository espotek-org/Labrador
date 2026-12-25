#include "state/Board.h"

#include "instruments/WaveformFile.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace
{
// The supply is sent again this often, changed or not.
constexpr double kSupplyPeriodS = 1.0;
// ... and while its slider moves, no more often than this.
constexpr double kSupplyMinPeriodS = 0.1;

double now()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// The generators must never drive the supply up (per Chris, 2026-07-04): a
// wave's peak is held to what the supply's voltage allows its output stage, by
// its height first and then its base.
void holdToSupply(WaveSettings& s, float supply_v)
{
    const float highest = std::max(0.0f, supply_v - kSupplyHeadroomV);
    float excess = s.vpp + s.base_v - highest;
    if (excess <= 0)
        return;
    const float cut = std::min(excess, s.vpp);
    s.vpp -= cut;
    s.base_v = std::max(0.0f, s.base_v - (excess - cut));
}

// 8N1 framing, one sample a bit, from the Qt app's uartEncode. The board only
// has 512 samples and repeats them for ever, so long text goes in bursts, each
// led in and filled up with the idle (high) line: most of a burst is idle, and
// the next one, or the idle line, replaces it after one pass.
std::vector<std::vector<unsigned char>> uartBursts(const std::string& text)
{
    constexpr int kIdle = 300; // Qt's leading run
    constexpr int kFrameBits = 10;
    constexpr int kSamples = WaveformFile::FGEN_BUFFER_SAMPLES;
    constexpr size_t kChars = (kSamples - kIdle) / kFrameBits;

    std::vector<std::vector<unsigned char>> bursts;
    for (size_t start = 0; start < text.size(); start += kChars)
    {
        std::vector<unsigned char> burst(kIdle, 255);
        const size_t stop = std::min(text.size(), start + kChars);
        for (size_t i = start; i < stop; i++)
        {
            const unsigned char byte = static_cast<unsigned char>(text[i]);
            burst.push_back(0); // start bit
            for (int bit = 0; bit < 8; bit++)
                burst.push_back(((byte >> bit) & 1) ? 255 : 0);
            burst.push_back(255); // stop bit
        }
        burst.resize(kSamples, 255);
        bursts.push_back(std::move(burst));
    }
    return bursts;
}
} // namespace

void Board::onConnected()
{
    m_wave[0].valid = m_wave[1].valid = false;
    m_input_sent = false;
    m_gain = 0;
    m_supply_sent_at = -1;
    for (int& out : m_digital_out)
        out = -1;
    m_decode_sent = false;
    m_uart_bursts.clear();
    m_uart_sending = false;
    m_uart_idle_sent = false;
}

void Board::update(InstrumentState& state, bool borrowed)
{
    m_input_changed = false;
    if (!borrowed)
    {
        if (!m_input_sent || m_input != state.input)
        {
            if (librador_set_device_mode(static_cast<int>(state.input)) == 0)
            {
                // Qt parity (mainwindow.cpp): the record a pause froze belongs
                // to the channels of the mode before.
                if (m_input_sent && m_input != state.input)
                    state.setPaused(false);
                m_input = state.input;
                m_input_sent = m_input_changed = true;
            }
        }
        // Setting the gain too often upsets the USB samples, so only a gain
        // that differs goes out.
        if (m_gain != state.gain && librador_set_oscilloscope_gain(state.gain) >= 0)
            m_gain = state.gain;

        const double t = now();
        const double since = m_supply_sent_at < 0 ? kSupplyPeriodS : t - m_supply_sent_at;
        if (since >= (m_supply_v != state.supply_v ? kSupplyMinPeriodS : kSupplyPeriodS)
            && librador_set_power_supply_voltage(state.supply_v) == 0)
        {
            m_supply_v = state.supply_v;
            m_supply_sent_at = t;
        }
    }
    else
    {
        m_gain = 0; // the wizard sets its own
        m_supply_sent_at = -1;
    }

    sendGenerators(state);
    for (int i = 0; i < 4; i++)
    {
        const int wanted = state.digital_out[i] ? 1 : 0;
        if (m_digital_out[i] != wanted && librador_set_digital_out(i + 1, state.digital_out[i]) == 0)
            m_digital_out[i] = wanted;
    }
    sendDecode(state);
    sendView(state);
}

void Board::sendGenerators(InstrumentState& state)
{
    for (int i = 0; i < 2; i++)
    {
        GeneratorState& g = state.gen[i];
        if (g.on)
            holdToSupply(g.current(), state.supply_v);
        if (i == 0)
        {
            serviceUart(state);
            if (state.uart_tx.on)
                continue; // it has the output; the wave waits
        }
        SentWave& sent = m_wave[i];
        if (sent.valid && sent.on == g.on && (!g.on || (sent.wave == g.wave && sent.settings == g.current())))
            continue;
        const int error = g.on ? sendWave(i + 1, g.waveform(), g.current()) : sendWaveOff(i + 1);
        // A request that fails (the link can still be settling just after a
        // connect) goes again next frame.
        if (error == 0)
            sent = { true, g.on, g.wave, g.current() };
    }
}

int Board::sendUart(std::vector<unsigned char> samples, const UartTxState& tx)
{
    return librador_update_signal_gen_settings(1, samples.data(), static_cast<int>(samples.size()),
        1e6 / UartTxState::kBaud[tx.baud_idx], tx.high_v, 0.0);
}

void Board::serviceUart(InstrumentState& state)
{
    UartTxState& tx = state.uart_tx;
    if (!tx.on)
    {
        if (m_uart_on)
            m_wave[0].valid = false; // the wave gets its output back
        m_uart_on = m_uart_sending = m_uart_idle_sent = false;
        m_uart_bursts.clear();
        tx.to_send.clear();
        return;
    }
    m_uart_on = true;
    if (!tx.to_send.empty())
    {
        for (std::vector<unsigned char>& burst : uartBursts(tx.to_send))
            m_uart_bursts.push_back(std::move(burst));
        tx.to_send.clear();
    }

    const double t = now();
    if (m_uart_sending && t < m_uart_burst_ends)
        return;
    if (!m_uart_bursts.empty())
    {
        const double seconds
            = static_cast<double>(m_uart_bursts.front().size()) / UartTxState::kBaud[tx.baud_idx];
        if (sendUart(m_uart_bursts.front(), tx) != 0)
            return;
        m_uart_bursts.erase(m_uart_bursts.begin());
        m_uart_burst_ends = t + seconds;
        m_uart_sending = true;
        m_uart_idle_sent = false;
        return;
    }
    m_uart_sending = false;
    if (!m_uart_idle_sent || m_uart_idle_v != tx.high_v)
    {
        m_uart_idle_sent = sendUart(std::vector<unsigned char>(32, 255), tx) == 0;
        m_uart_idle_v = tx.high_v;
    }
}

void Board::sendDecode(InstrumentState& state)
{
    DecodeState& d = state.decode;
    // Only a logic input can be decoded, and I2C needs both.
    const bool logic[2] = { inputIsLogic(state.input, 1), inputIsLogic(state.input, 2) };
    if (!(logic[0] && logic[1]))
        d.i2c = false;
    for (int i = 0; i < 2; i++)
    {
        UartDecodeState& u = d.uart[i];
        if (!logic[i] || d.i2c)
            u.on = false;
        const UartDecodeState& sent = m_decode[i];
        if (m_decode_sent && u.on == sent.on && u.baud_idx == sent.baud_idx && u.parity_idx == sent.parity_idx
            && u.baudot == sent.baudot)
            continue;
        static constexpr UartParity kParity[3] = { UartParity::None, UartParity::Even, UartParity::Odd };
        UartSettings s;
        s.decode_on = u.on;
        s.baudRate = UartTxState::kBaud[u.baud_idx];
        s.parity = kParity[u.parity_idx];
        s.mode = u.baudot ? UartMode::Baudot : UartMode::Standard8Bit;
        librador_set_uart_decode_settings(i + 1, s);
        m_decode[i] = u;
    }
    if (!m_decode_sent || m_i2c != d.i2c)
    {
        librador_set_i2c_is_decoding(d.i2c);
        m_i2c = d.i2c;
    }
    m_decode_sent = true;
}

// librador's side of the scope view. None of this goes over USB.
void Board::sendView(InstrumentState& state)
{
    for (int i = 0; i < 2; i++)
    {
        const ChannelState& c = state.ch[i];
        librador_view_transform t;
        t.scale = 1.0 / c.attenuation;
        t.offset_v = c.offset_v;
        t.ac_coupled = c.ac_coupled;
        librador_set_view_transform(i + 1, &t);
        if (librador_get_paused(i + 1) != c.paused)
            librador_set_paused(i + 1, c.paused);
    }
    const TriggerState& trigger = state.trigger;
    librador_view_trigger t;
    t.channel = trigger.on ? trigger.channel : 0;
    t.rising = trigger.rising;
    t.level_v = trigger.level_v;
    t.single_shot = trigger.single_shot;
    librador_set_view_trigger(&t);
}

void Board::applyCalibration(const CalibrationState& c)
{
    if (m_calibration_sent && m_calibration.vref[0] == c.vref[0] && m_calibration.vref[1] == c.vref[1]
        && m_calibration.gain_scale[0] == c.gain_scale[0] && m_calibration.gain_scale[1] == c.gain_scale[1]
        && m_calibration.psu_offset_v == c.psu_offset_v)
        return;
    if (librador_set_channel_calibration(1, c.vref[0], c.gain_scale[0]) == 0
        && librador_set_channel_calibration(2, c.vref[1], c.gain_scale[1]) == 0
        && librador_set_psu_calibration_offset(c.psu_offset_v) == 0)
    {
        m_calibration = c;
        m_calibration_sent = true;
        m_supply_sent_at = -1; // the offset counts from the next time the voltage is set
    }
}

// librador is asked which tier it is on, so nothing here has to remember what
// was sent, and a librador that has been started again gets the tier again.
// Its tiers are numbered as RateTier is (LABRADOR_RATE_TIER_500 = 0). While
// streaming, librador restarts the stream on the new tier's alternate setting;
// a failure there is reported, and the wedge check deals with a stream that
// does not come back.
void Board::applyRateTier(InstrumentState& state)
{
    const RateTier tier = state.rate_tier;
    if (librador_get_rate_tier() == static_cast<int>(tier))
        return;
    const int error = librador_set_rate_tier(static_cast<int>(tier));
    if (error)
        fprintf(stderr, "librador_set_rate_tier(%s) failed: %d\n", rateTierLabel(tier), error);
    // As for a new input mode (update): the record a pause froze was taken at
    // the rates before, and librador has let it go with its buffers.
    state.setPaused(false);
}

// Full scale at gain g spans 1.65 V +- 23.65 V / g at the input (the Qt app's
// xmega.h: 3.3 V supply, 1 MOhm / 75 kOhm divider), and librador converts with
// the same constants. The headroom is Qt's (isodriver.cpp autoGain), and so is
// the rule: the largest gain whose range still covers the axis.
void followAxis(InstrumentState& state, double y_min, double y_max)
{
    if (!state.auto_gain || state.paused() || !librador_is_connected() || !librador_iso_thread_is_active())
        return;
    double wanted = 0; // volts either side of 1.65 V, at the input
    for (int ch = 1; ch <= 2; ch++)
    {
        if (!inputIsScope(state.input, ch))
            continue;
        const ChannelState& c = state.ch[ch - 1];
        for (const double y : { y_min, y_max })
            wanted = std::max(wanted,
                std::fabs((y - c.offset_v) * c.attenuation + librador_get_view_mean(ch) - 1.65));
    }
    if (wanted <= 0)
        return;
    double gain = InstrumentState::kGains[0];
    for (const double g : InstrumentState::kGains)
        if (0.98 * 23.65 / g >= wanted)
            gain = g;
    state.gain = gain;
}

void Board::shutDown()
{
    sendWaveOff(1);
    sendWaveOff(2);
}
