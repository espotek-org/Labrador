#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_internal.h"
#include "librador.h"
#include "custom_imgui.h"
#include <algorithm>
#include "imgui_internal.h"
#include "sig_gen_ui.h"
#include "inputs_ui.h"


bool sigGenUI::amp_or_min_slider_and_button(const char* slider_label, const char* button_label, float *value, float *other, float highest) {
    ImGuiStyle& style = ImGui::GetStyle();
    bool changed = false;
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::PushItemWidth(-1); 
    if(ImGui::custom_SliderFloat(slider_label, "V", value, 0.f, std::max(0.f, highest - *other), "%.2f V") || ImGui::IsItemDeactivatedAfterEdit()) {
        changed = true;
        if(ImGui::IsItemDeactivatedAfterEdit()) {
            *value = std::clamp(*value, 0.f, highest);
            *other = std::min(*other, highest - *value);//only can have an effect on manual input
        }
    }
    SKOIA;
    ImGui::TableNextColumn();
    ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() - ImVec2(style.CellPadding.x,0.f));
    ButtonForSlider(button_label, slider_label, ImVec2(ImGui::GetContentRegionAvail().x + style.CellPadding.x,0.f));
    return changed;
}

void sigGenUI::draw(float width_pixels, inputsUI* inputs_ui)
{
    bool ch2_disabled = inputs_ui->logic_on();
    ImGuiStyle& style = ImGui::GetStyle();

    ImGui::BeginGroup();
    standard_header(width_pixels);
    if(!is_expanded)
    {
        ImGui::EndGroup();
        return;
    }

    ImDrawList* draw_list;
    ImVec2 p0;
    ImVec2 p1;

    if (ImGui::BeginTable("sg_table", 2, ImGuiTableFlags_SizingStretchProp|ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_RowBg , ImVec2(width_pixels,0.f)))
    {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.75f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.25f);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::RadioButton("CH1", &ch_sel, 1); ImGui::SameLine();
        ImGui::RadioButton("CH2", &ch_sel, 2); 
        ImGui::BeginDisabled(ch2_disabled && ch_sel == 2);
        GeneratorState& gen = state->gen[ch_sel-1];
        int& base = slider_base[ch_sel-1];
        bool edited = false;
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushItemWidth(-1); 
        if(ImGui::BeginCombo("##combo3", gen.waveform().name.c_str())) {
            for(Waveform::Kind shape : shapes) {
                const int i = waveformIndex(shape);
                if(ImGui::Selectable(waveforms()[i].name.c_str(), gen.wave == i)) {
                    // the new wave takes over the settings there are sliders for
                    WaveSettings s;
                    s.vpp = gen.current().vpp;
                    s.base_v = gen.current().base_v;
                    s.hz = std::clamp(gen.current().hz, waveforms()[i].min_hz, freq_slider_maxima[n_bases-1]);
                    gen.wave = i;
                    gen.current() = s;
                    edited = true;
                }
            }
            ImGui::EndCombo();
        }

        ImGui::TableNextColumn();
        ImGui::Text("Type");

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushItemWidth(-1); 
        WaveSettings& wave = gen.current();
        while(base < n_bases-1 && wave.hz > freq_slider_maxima[base]) // set in another layout
            base++;
        const float min_hz = gen.waveform().min_hz;
        const float max_hz = std::min(gen.waveform().max_hz, freq_slider_maxima[n_bases-1]);
        float freq_conv = wave.hz / freq_slider_bases[base];
        if(ImGui::custom_SliderFloat("##sg_freq_slider", freq_slider_suffixs[base],  &freq_conv, 0.0f, freq_slider_maxima[base] / freq_slider_bases[base], freq_slider_formats[base]) 
                || ImGui::IsItemDeactivatedAfterEdit())
        {
            edited = true;
            wave.hz = std::clamp(freq_conv * freq_slider_bases[base], min_hz, max_hz);
            if(ImGui::IsItemDeactivatedAfterEdit()) { // the range that suits a frequency typed in
                base = 0;
                while(base < n_bases-1 && wave.hz > freq_slider_maxima[base])
                    base++;
            }
        }
        SKOIA;

        ImGui::TableNextColumn();

        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() - ImVec2(style.CellPadding.x,0.f));
        if(ButtonForSlider("Freq.", "##sg_freq_slider", ImVec2(ImGui::GetContentRegionAvail().x + style.CellPadding.x,0.f))) { // short press on button
            base = (base + 1) % n_bases; // toggle frequency base
            wave.hz = std::clamp(wave.hz, min_hz, std::min(max_hz, freq_slider_maxima[base]));
            edited = true;
        }

        // There is no on/off switch here: a generator that is off shows 0 V and 0 V, and moving
        // either slider off 0 switches it on. The supply's voltage limits both (Board.cpp).
        const float highest = state->supply_v - kSupplyHeadroomV;
        float amp = gen.on ? wave.vpp : 0.f;
        float min_val = gen.on ? wave.base_v : 0.f;
        bool level_edited = amp_or_min_slider_and_button("##sg_amp_slider", "Amp.", &amp, &min_val, highest);
        level_edited |= amp_or_min_slider_and_button("##sg_min_slider", "Min.", &min_val, &amp, highest);
        if(level_edited) {
            edited = true;
            gen.on = amp > 0.f || min_val > 0.f;
            if(gen.on) {
                wave.vpp = amp;
                wave.base_v = min_val;
            }
        }
        if(edited && ch_sel == 1)
            state->uart_tx.on = false; // CH1 goes back to the wave that is being set

        ImGui::EndDisabled(); // ch_sel==2 && ch2_disabled

        ImGui::EndTable();
    }
    ImGui::EndGroup();
}

int sigGenUI::get_height()
{
    ImGuiStyle& style = ImGui::GetStyle();
    int calc_height = 2 * style.ItemSpacing.y + ImGui::GetFontSize() + \
                      CHECKBOX_SIZE + 2 * style.CellPadding.y + \
                      4 * (ImGui::GetFontSize() + 2 * style.FramePadding.y + 2 * style.CellPadding.y);
    return calc_height;
}
