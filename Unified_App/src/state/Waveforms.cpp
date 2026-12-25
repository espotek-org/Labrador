#include "state/Waveforms.h"

#include "instruments/WaveformFile.h"
#include "librador.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace
{
constexpr double kPi = 3.14159265358979323846;

std::vector<Waveform> loadWaveforms()
{
    const float max_hz = static_cast<float>(LIBRADOR_SIGGEN_MAX_HZ);
    std::vector<Waveform> all = {
        { Waveform::Kind::Sine, "Sine", 1.0f, max_hz, 100.0f, {} },
        { Waveform::Kind::Square, "Square", 1.0f, static_cast<float>(LIBRADOR_SIGGEN_SQUARE_MAX_HZ),
            100.0f, {} },
        { Waveform::Kind::Sawtooth, "Sawtooth", 1.0f, max_hz, 100.0f, {} },
        { Waveform::Kind::Triangle, "Triangle", 1.0f, max_hz, 100.0f, {} },
    };
    // Files that duplicate a calculated shape are skipped: the calculated one
    // has phase (and duty cycle), which the raw samples cannot offer.
    for (const std::string& name : WaveformFile::availableWaveforms())
    {
        if (name == "Sin" || name == "Square" || name == "Sawtooth" || name == "Triangle")
            continue;
        WaveformFile file = WaveformFile::load(name);
        const float lo = static_cast<float>(file.minFreq());
        const float hi = static_cast<float>(file.maxFreq());
        // Qt defaults to 1 kHz; clamp into the file's playable range
        all.push_back({ Waveform::Kind::Samples, file.name, lo, hi, std::clamp(1000.0f, lo, hi),
            std::move(file.samples) });
    }
    return all;
}

// librador's own square wave has neither duty cycle nor phase.
int sendSquare(int channel, const WaveSettings& s)
{
    // The board's buffer holds 512 samples, no closer together than 1 us, and
    // a square needs an even number.
    const int n = 2 * (static_cast<int>(std::min(1e6 / s.hz, 512.0)) / 2);
    std::vector<unsigned char> buf(n);
    for (int i = 0; i < n; i++)
    {
        const double x = i * (2 * kPi / n) - s.phase_deg / 180.0 * kPi;
        buf[i] = std::fmod(x + 2 * kPi, 2 * kPi) < 2 * kPi * s.duty_percent / 100.0 ? 255 : 0;
    }
    return librador_update_signal_gen_settings(channel, buf.data(), n, 1e6 / (n * static_cast<double>(s.hz)),
        s.vpp, s.base_v);
}

int sendSamples(int channel, const Waveform& w, const WaveSettings& s)
{
    // Qt genericUsbDriver::sendFunctionGenData T-stretching: halve the sample
    // count, keeping every 2^shift-th, until the playback rate fits under the
    // DAC's 1 MSPS. max_hz keeps shift within the file's divisibility.
    int shift = 0;
    while (static_cast<double>(w.samples.size() >> shift) * s.hz > WaveformFile::DAC_SPS)
        shift++;
    std::vector<unsigned char> buf(w.samples.size() >> shift);
    for (size_t i = 0; i < buf.size(); i++)
        buf[i] = w.samples[i << shift];
    return librador_update_signal_gen_settings(channel, buf.data(), static_cast<int>(buf.size()),
        1e6 / (static_cast<double>(buf.size()) * s.hz), s.vpp, s.base_v);
}
} // namespace

const std::vector<Waveform>& waveforms()
{
    static const std::vector<Waveform> all = loadWaveforms();
    return all;
}

int waveformIndex(Waveform::Kind shape)
{
    const std::vector<Waveform>& all = waveforms();
    for (size_t i = 0; i < all.size(); i++)
        if (all[i].kind == shape)
            return static_cast<int>(i);
    throw std::logic_error("no such waveform");
}

int sendWave(int channel, const Waveform& waveform, const WaveSettings& s)
{
    const double phase = s.phase_deg / 180.0 * kPi;
    switch (waveform.kind)
    {
    case Waveform::Kind::Sine: return librador_send_sin_wave(channel, s.hz, s.vpp, s.base_v, phase);
    case Waveform::Kind::Square: return sendSquare(channel, s);
    case Waveform::Kind::Sawtooth: return librador_send_sawtooth_wave(channel, s.hz, s.vpp, s.base_v, phase);
    case Waveform::Kind::Triangle: return librador_send_triangle_wave(channel, s.hz, s.vpp, s.base_v, phase);
    case Waveform::Kind::Samples: return sendSamples(channel, waveform, s);
    }
    throw std::logic_error("unknown kind of waveform");
}

int sendWaveOff(int channel)
{
    return librador_send_sin_wave(channel, 100, 0.0, 0.0);
}
