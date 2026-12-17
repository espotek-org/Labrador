#include "state/InstrumentState.h"

#include "app/settings.h"

bool inputIsScope(InputMode mode, int ch)
{
    switch (mode)
    {
    case InputMode::Ch1Scope:
    case InputMode::ScopeLogic:
    case InputMode::Scope750: return ch == 1;
    case InputMode::ScopeScope: return true;
    default: return false;
    }
}

bool inputIsLogic(InputMode mode, int ch)
{
    switch (mode)
    {
    case InputMode::ScopeLogic: return ch == 2;
    case InputMode::Ch1Logic: return ch == 1;
    case InputMode::LogicLogic: return true;
    default: return false;
    }
}

GeneratorState::GeneratorState()
{
    for (const Waveform& w : waveforms())
    {
        WaveSettings s;
        s.hz = w.default_hz;
        waves.push_back(s);
    }
}

void InstrumentState::startInMobile()
{
    input = InputMode::Ch1Scope;
    gain = m_gain_kept = 4;
    auto_gain = m_auto_gain_kept = false;
    trigger.on = false;
    trigger.level_v = 0.0f;
    for (GeneratorState& g : gen)
        for (WaveSettings& w : g.waves)
            w.hz = 500.0f;
}

void InstrumentState::load(const Settings& s)
{
    // A hand-edited value that is no gain of the board's is ignored.
    const double saved = s.getDouble("hw_gain", gain);
    for (const double g : kGains)
        if (g == saved)
            gain = g;
    auto_gain = s.getBool("hw_gain_auto", auto_gain);
    m_gain_kept = gain;
    m_auto_gain_kept = auto_gain;
    if (s.getBool("cal_scope_valid", false))
    {
        calibration.scope_valid = true;
        calibration.vref[0] = s.getDouble("cal_vref1", 1.65);
        calibration.gain_scale[0] = s.getDouble("cal_gain1", 1.0);
        calibration.vref[1] = s.getDouble("cal_vref2", 1.65);
        calibration.gain_scale[1] = s.getDouble("cal_gain2", 1.0);
    }
    if (s.getBool("cal_psu_valid", false))
    {
        calibration.psu_valid = true;
        calibration.psu_offset_v = s.getDouble("cal_psu_offset", 0.0);
    }
}

void InstrumentState::save(Settings& s)
{
    if (gain != m_gain_kept || auto_gain != m_auto_gain_kept)
    {
        m_gain_kept = gain;
        m_auto_gain_kept = auto_gain;
        s.set("hw_gain", gain);
        s.set("hw_gain_auto", auto_gain);
    }
    if (calibration.scope_valid)
    {
        s.set("cal_scope_valid", true);
        s.set("cal_vref1", calibration.vref[0]);
        s.set("cal_gain1", calibration.gain_scale[0]);
        s.set("cal_vref2", calibration.vref[1]);
        s.set("cal_gain2", calibration.gain_scale[1]);
    }
    if (calibration.psu_valid)
    {
        s.set("cal_psu_valid", true);
        s.set("cal_psu_offset", calibration.psu_offset_v);
    }
}
