#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The waves a signal generator can play, the same list for every layout: the
// four calculated shapes, then the bundled .tlw files (DC, PRBS5, ...).
struct Waveform
{
    enum class Kind
    {
        Sine,
        Square,
        Sawtooth,
        Triangle,
        Samples // a .tlw file
    };
    Kind kind;
    std::string name;
    float min_hz;
    float max_hz;
    float default_hz;
    std::vector<uint8_t> samples; // Kind::Samples only

    bool hasPhase() const { return kind != Kind::Samples; }
    bool hasDutyCycle() const { return kind == Kind::Square; }
};

const std::vector<Waveform>& waveforms();
// The index in waveforms() of a calculated shape.
int waveformIndex(Waveform::Kind shape);

// One wave's settings, as the generators' pages show them.
struct WaveSettings
{
    float vpp = 1.0f;
    float hz = 100.0f;
    float base_v = 0.0f; // the lowest voltage
    float phase_deg = 0.0f;
    int duty_percent = 50;

    bool operator==(const WaveSettings& o) const
    {
        return vpp == o.vpp && hz == o.hz && base_v == o.base_v && phase_deg == o.phase_deg
            && duty_percent == o.duty_percent;
    }
};

constexpr float kWaveMinVpp = 0.15f;
constexpr float kWaveMaxVpp = 9.0f;
constexpr float kWaveMaxBaseV = 9.0f;
// The supply also feeds the generators' output stage, which needs this much
// more than a wave's highest voltage (measure/Signal.h has the same number).
constexpr float kSupplyHeadroomV = 1.18f;

// Plays a wave on generator `channel` (1 or 2). 0, or librador's error.
int sendWave(int channel, const Waveform& waveform, const WaveSettings& settings);
int sendWaveOff(int channel);
