#ifndef SIGGENUI_H
#define SIGGENUI_H

#include "ui_tile.h"
#include "state/InstrumentState.h"

class sigGenUI : public UI_tile
{
    const static int n_bases = 5;
    const int freq_slider_bases[n_bases] = {1,1,1,1000,1000};
    const float freq_slider_maxima[n_bases] = {10.f,100.f,1000.f,10000.f,64000.f};
    const char* freq_slider_formats[n_bases] = {"%.1f Hz", "%.0f Hz", "%.0f Hz", "%.1f kHz", "%.1f kHz"};
    const char* freq_slider_suffixs[n_bases] = {"Hz", "Hz", "Hz", "kHz", "kHz"};
    // The waves to pick from here. The other layouts have more, with phase and duty cycle: one
    // of those that is playing is named and left alone until another wave is picked.
    static constexpr Waveform::Kind shapes[4]
        = { Waveform::Kind::Sine, Waveform::Kind::Square, Waveform::Kind::Triangle, Waveform::Kind::Sawtooth };

    // `value` up to what `other` leaves of `highest`, the supply's limit; true if changed
    bool amp_or_min_slider_and_button(const char* slider_label, const char* button_label, float *value, float *other, float highest);
    int slider_base[2] = {2, 2}; // each channel's frequency range
    int ch_sel = 1;
public:
    sigGenUI() : UI_tile("Signal Generator", "Signal Generator", UI_tile::Width::duplex, 6) {};
    void draw(float width, inputsUI* inputs_ui = nullptr) override;
    int get_height() override;
};

#endif // SIGGENUI_H
