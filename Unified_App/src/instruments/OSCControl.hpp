#pragma once
#include "ControlWidget.hpp"
#include "librador.h"
#include "UIComponents.hpp"
#include "util.h"
#include <cstring>
#include <cstddef>
#include "misc/cpp/imgui_stdlib.h"
#include "MiniHLInput.h"
#include <string>
#include <array>
#include <chrono>
#include <algorithm>
#include "implot.h"
#include "OscData.hpp"

/// <summary>Oscilloscope Control Widget (Plot settings + Math Mode)</summary>
class OSCControl : public ControlWidget
{
public:
    // ===== Display toggles =====
    bool DisplayCheckOSC1 = true;
    bool DisplayCheckOSC2 = true;

    ExportRowState OSC1ExportState;
    ExportRowState OSC2ExportState;
    ExportRowState MathExportState;
    const char* ExportFileExtension = "csv"; // or use your existing FileExtension

    // ===== General / Trigger =====
    float OffsetVal = 0.0f;
    bool  ACCoupledCheck = false;
    bool  Paused = false;
    bool  AutofitY = false;
    bool  AutofitX = false;
    int   TriggerTypeComboCurrentItem = 0;
    bool  Trigger = true;

    // Trigger level (SIValue control)
    SIValue TriggerLevel = SIValue("##trigger1_level", "Level",
        3.3 / 2, -20.0, 20.0, "V",
        constants::volt_prefs, constants::volt_formats);
    bool  AutoTriggerLevel = false;
    float TriggerHysteresis = 0.25f;
    // Single shot (Qt's singleShotCheckBox): the first frame whose trigger
    // search finds a crossing stops the scope; Run arms it again.
    bool  SingleShot = false;

    // ===== Hardware gain (scope ADC frontend) =====
    // Same gain table as the Qt app's Oscilloscope Gain menu
    // (Desktop_Interface/mainwindow.cpp on_actionGain0_5 .. on_actionGain64 +
    // on_actionGainAuto). The App owns the hardware writes; auto-gain steps
    // call setSelectedGain() so the combo always shows the gain the device is
    // actually using.
    static constexpr int GainValueCount = 8;
    static constexpr double GainValues[GainValueCount] = { 0.5, 1, 2, 4, 8, 16, 32, 64 };
    int  GainComboCurrentItem = 5; // 16x — the historical connect-time default
    bool AutoGain = false;         // default OFF (auto-gain steps the combo when on)

    double getSelectedGain() const { return GainValues[GainComboCurrentItem]; }
    /// Index of a hardware gain in GainValues, or -1 if it isn't a valid step.
    static int gainIndex(double gain)
    {
        for (int i = 0; i < GainValueCount; i++)
            if (GainValues[i] == gain)
                return i;
        return -1;
    }
    void setSelectedGain(double gain)
    {
        int idx = gainIndex(gain);
        if (idx >= 0)
            GainComboCurrentItem = idx;
    }

    // ===== XY mode =====
    // Qt parity (mainwindow.cpp setXYmode / isodriver.cpp XYmode): when on,
    // the main plot draws OSC1 voltage (x) against OSC2 voltage (y) instead
    // of the two time series. PlotWidget reads this each frame through its
    // osc_control pointer (same pattern as Paused / DisplayCheckOSC1).
    bool XYMode = false;

    // ===== Eye diagram =====
    // Qt parity (mainwindow.cpp on_actionEye_Diagram_triggered / isodriver.cpp
    // eyeDiagram): the main plot becomes overlaid sweeps of OSC1 forming the
    // classic eye. Mutually exclusive with XY mode, matching Qt's view
    // actions unchecking one another. PlotWidget reads these through its
    // osc_control pointer (same pattern as XYMode). Our sweeps are aligned by
    // the existing trigger machinery (OscData::GetEyeDiagram), so the trigger
    // must be enabled; PlotWidget shows a hint when it isn't.
    // Trace count: Qt declares eyeDiagramNumTracesSpinbox but never creates
    // it -- its overlay is hardcoded to at most 96 sweeps (isodriver.cpp
    // plot(), graphs 6..100 from mainwindow.cpp initialisePlot). We expose
    // the count with the same 96 cap.
    bool EyeDiagram = false;
    static constexpr int EyeTracesMin = 2;
    static constexpr int EyeTracesMax = 96; // Qt's hardcoded overlay cap
    int EyeTraces = 32;

    // ===== Per-channel probe attenuation + display offset =====
    // Qt parity: attenuationComboBox_CH1/2 (1x/5x/10x) and offsetSpinBox_CH1/2
    // (range +-20 V). Pure display transforms — applied where OscData hands
    // data to the plot, matching isodriver.cpp frameActionGeneric:
    //     CH[i] /= m_attenuation_CHx;  CH[i] += m_offset_CHx;
    // PlotWidget::UpdateOscData pushes these into OscData every frame.
    static constexpr int AttenuationValueCount = 3;
    static constexpr double AttenuationValues[AttenuationValueCount] = { 1, 5, 10 };
    int   AttenuationComboCH1 = 0; // index into AttenuationValues (0 = 1x)
    int   AttenuationComboCH2 = 0;
    float OffsetCH1 = 0.0f; // additive display offset, volts
    float OffsetCH2 = 0.0f;

    double getAttenuationCH1() const { return AttenuationValues[AttenuationComboCH1]; }
    double getAttenuationCH2() const { return AttenuationValues[AttenuationComboCH2]; }

    // Channel UI (kept for compatibility)
    float osc1_time_scale = 5, osc1_voltage_scale = 1, osc1_offset = 0;
    float osc2_time_scale = 5, osc2_voltage_scale = 1, osc2_offset = 0;
    int   osc1_ts_unit_idx = 1, osc1_vs_unit_idx = 2, osc1_os_unit_idx = 1;
    int   osc2_ts_unit_idx = 1, osc2_vs_unit_idx = 2, osc2_os_unit_idx = 1;
    int   tl_unit_idx = 1, th_unit_idx = 1;
    bool  ts_equalise = false, vs_equalise = false, os_equalise = false;

    // UI toggles
    bool Cursor1toggle = false;
    bool Cursor2toggle = false;
    bool SignalPropertiesToggle = false;
    bool AutoTriggerHysteresisToggle = true;
    bool HysteresisDisplayOptionEnabled = false;

    // ===== Math Mode =====
    struct MathControls
    {
        std::string Text{};
        bool On{ true };
        bool Visible{ true };
        bool Parsable{ false };
    };
    MathControls MathControls1, MathControls2, MathControls3, MathControls4;

    // ===== Colours =====
    // Cached from the theme-written constants:: accent arrays; PlotWidget
    // reads these every frame for the traces. refreshAccentCache() re-syncs
    // them (called per frame from PlotWidget::UpdateOscData and the section
    // renderers, so a theme switch takes effect immediately).
    ImColor OSC1Colour = colourConvert(constants::OSC1_ACCENT);
    ImColor OSC2Colour = colourConvert(constants::OSC2_ACCENT);
    ImColor GenColour = colourConvert(constants::GEN_ACCENT);
    ImColor MathColour = colourConvert(constants::MATH_ACCENT);

    void refreshAccentCache()
    {
        OSC1Colour = colourConvert(constants::OSC1_ACCENT);
        OSC2Colour = colourConvert(constants::OSC2_ACCENT);
        GenColour = colourConvert(constants::GEN_ACCENT);
        MathColour = colourConvert(constants::MATH_ACCENT);
        // The math-expression highlighter caches token colours too
        for (MiniHLRule& r : rules)
        {
            if (r.token == "osc1")
                r.color = ImU32(OSC1Colour);
            else if (r.token == "osc2")
                r.color = ImU32(OSC2Colour);
            else if (r.token == "t")
                r.color = ImU32(MathColour);
        }
    }
    ImColor Green = ImColor(float(20. / 255), float(143. / 255), 0.f, 1.f);
    ImColor Red = ImColor(float(143. / 255), 0.f, 0.f, 1.f);

    OSCControl(const char* label, ImVec2 size, const float* borderColor)
        : ControlWidget(label, size, borderColor),
        label(label)
    {
    }
    

    /// Render UI elements for oscilloscope control (plot/display/trigger/export + math mode).
    /// Composes the section renderers below \u2014 the desktop frontend uses those
    /// same sections individually to build its Scope panel.
    void renderControl() override
    {
        renderRunButtons();

        ImGui::SeparatorText("Display");
        renderDisplaySection(true);

        ImGui::Dummy(ImVec2(0, 10.0f));
        ImGui::SeparatorText("General");
        renderTriggerSection(true);

        ImGui::Dummy(ImVec2(0, 10.0f));
        ImGui::SeparatorText("Channels");
        renderProbeSection();

        renderExportSection();

        ImGui::SeparatorText("Math");
        renderMathSection();
    }

    // ===== Panel sections =====
    // Each draws one self-contained block (no SeparatorText heading of its
    // own, so layouts can supply their own headings/grouping).

    /// Run/Stop + auto-fit buttons (the classic top row)
    void renderRunButtons()
    {
        if (ImGui::BeginTable("Buttons", 3))
        {
            const ImVec2 button_size(ScaledPx(100.0f), ScaledPx(30.0f));
            ImGui::TableNextColumn();
            ToggleButton("Run/Stop", button_size, &Paused, Red, Green);
            ImGui::TableNextColumn();
            AutofitY = WhiteOutlineButton(u8"Auto Fit  \u2195##Vertical", button_size);
            ImGui::TableNextColumn();
            AutofitX = WhiteOutlineButton(u8"Auto Fit  \u2194##Horizontal", button_size);
            ImGui::EndTable();
        }
    }

    /// Channel show/hide, cursors and signal-properties toggles. When
    /// include_views is set, also the XY / eye-diagram view toggles (the
    /// desktop layout keeps those in its Scope menu instead).
    void renderDisplaySection(bool include_views)
    {
        refreshAccentCache(); // accents are theme-written

        const float width = ImGui::GetContentRegionAvail().x * 0.95f;
        // Label columns sized from the font (the CRT themes use a wider
        // terminal font, so fixed pixel widths truncate).
        float labWidth = ImGui::CalcTextSize("Signal Properties").x + 12.0f;
        float controlWidth = (width - 2 * labWidth) / 2;

        if (ImGui::BeginTable("ChannelsTable", 4))
        {
            ImGui::TableSetupColumn("One", ImGuiTableColumnFlags_WidthFixed, labWidth);
            ImGui::TableSetupColumn("Two", ImGuiTableColumnFlags_WidthFixed, controlWidth);
            ImGui::TableSetupColumn("Three", ImGuiTableColumnFlags_WidthFixed, labWidth);
            ImGui::TableSetupColumn("Four", ImGuiTableColumnFlags_WidthFixed, controlWidth);

            ImGui::TableNextColumn(); ImGui::Text("Channel 1 (OSC1)");
            ImGui::TableNextColumn(); ToggleSwitch((label + "Display1_toggle").c_str(), &DisplayCheckOSC1, ImU32(OSC1Colour));

            ImGui::TableNextColumn(); ImGui::Text("Channel 2 (OSC2)");
            ImGui::TableNextColumn(); ToggleSwitch((label + "Display2_toggle").c_str(), &DisplayCheckOSC2, ImU32(OSC2Colour));

            ImGui::TableNextColumn(); ImGui::Text("Cursor 1");
            ImGui::TableNextColumn(); ToggleSwitch((label + "Cursor1_toggle").c_str(), &Cursor1toggle, GenColour);

            ImGui::TableNextColumn(); ImGui::Text("Cursor 2");
            ImGui::TableNextColumn(); ToggleSwitch((label + "Cursor2_toggle").c_str(), &Cursor2toggle, GenColour);

            ImGui::TableNextColumn(); ImGui::Text("Signal Properties");
            ImGui::TableNextColumn(); ToggleSwitch((label + "sig_prop_toggle").c_str(), &SignalPropertiesToggle, GenColour);

            if (include_views)
            {
                // XY mode: plot OSC1 (x) vs OSC2 (y) instead of the time series.
                // XY and Eye Diagram are mutually exclusive main-plot views;
                // enabling one switches the other off (Qt's view actions uncheck
                // one another in on_actionEye_Diagram_triggered / setXYmode).
                ImGui::TableNextColumn(); ImGui::Text("XY Mode");
                ImGui::TableNextColumn();
                if (ToggleSwitch((label + "XY_toggle").c_str(), &XYMode, GenColour) && XYMode)
                    EyeDiagram = false;

                // Eye diagram: overlaid trigger-aligned sweeps of OSC1
                ImGui::TableNextColumn(); ImGui::Text("Eye Diagram");
                ImGui::TableNextColumn();
                if (ToggleSwitch((label + "Eye_toggle").c_str(), &EyeDiagram, GenColour) && EyeDiagram)
                    XYMode = false;

                if (EyeDiagram)
                {
                    ImGui::TableNextColumn(); ImGui::Text("Eye Traces");
                    ImGui::TableNextColumn(); ImGui::SetNextItemWidth(controlWidth);
                    if (ImGui::InputInt("##EyeTraces", &EyeTraces, 1, 8))
                        EyeTraces = std::clamp(EyeTraces, EyeTracesMin, EyeTracesMax);
                }
            }

            ImGui::EndTable();
        }
    }

    /// Trigger enable/type/level/auto-level rows. When include_gain is set,
    /// also the hardware gain combo + auto-gain toggle (the desktop layout
    /// keeps gain in its toolbar and Scope menu instead).
    void renderTriggerSection(bool include_gain)
    {
        refreshAccentCache(); // accents are theme-written

        const float width = ImGui::GetContentRegionAvail().x * 0.95f;
        // "Single Shot" can land in either label column (which one depends
        // on include_gain and on the narrow layout below)
        const float singleShotWidth = ImGui::CalcTextSize("Single Shot").x;
        float labWidth = std::max(ImGui::CalcTextSize("HW Gain").x, singleShotWidth) + 14.0f;
        float labWidth2 = std::max(ImGui::CalcTextSize("Auto Level").x, singleShotWidth) + 14.0f;

        // The Type combo must fit its longest entry — in a narrow panel
        // (compact 800x480, or large text) the two-pairs-per-row grid can't,
        // so the label/control pairs wrap into a one-pair-per-row table
        // instead of clipping "CH2 Falling" to "CH2 Falli".
        float comboMin = 0.0f;
        for (const char* t : TriggerTypeComboList)
            comboMin = std::max(comboMin, ImGui::CalcTextSize(t).x);
        comboMin += 2.0f * ImGui::GetStyle().FramePadding.x + ImGui::GetFrameHeight();
        const bool narrow = width < labWidth + labWidth2 + 2.0f * comboMin;
        const float controlWidth = narrow
            ? std::max(width - labWidth2, comboMin)
            : (width - labWidth - labWidth2) / 2;

        if (ImGui::BeginTable("GeneralTable", narrow ? 2 : 4))
        {
            ImGui::TableSetupColumn("One", ImGuiTableColumnFlags_WidthFixed,
                narrow ? labWidth2 : labWidth);
            ImGui::TableSetupColumn("Two", ImGuiTableColumnFlags_WidthFixed, controlWidth);
            if (!narrow)
            {
                ImGui::TableSetupColumn("Three", ImGuiTableColumnFlags_WidthFixed, labWidth2);
                ImGui::TableSetupColumn("Four", ImGuiTableColumnFlags_WidthFixed, controlWidth);
            }

            // Trigger enable
            ImGui::TableNextColumn(); ImGui::Text("Trigger");
            ImGui::TableNextColumn(); ToggleSwitch((label + "Trigger1_toggle").c_str(), &Trigger, GenColour);

            // Trigger type
            ImGui::TableNextColumn(); ImGui::Text("Type");
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(controlWidth);
            ImGui::Combo("##Trigger Type OSC1", &TriggerTypeComboCurrentItem,
                TriggerTypeComboList, IM_ARRAYSIZE(TriggerTypeComboList));

            // Trigger level
            if (!AutoTriggerLevel)
            {
                TriggerLevel.renderInTable(100.0f);
            }
            else
            {
                ImGui::TableNextColumn(); ImGui::Text("Level");
                ImGui::TableNextColumn(); ImGui::Text("%.2f V", TriggerLevel.getValue());
            }

            // Auto level toggle
            ImGui::TableNextColumn(); ImGui::Text("Auto Level");
            ImGui::TableNextColumn(); ToggleSwitch("##Auto1", &AutoTriggerLevel, GenColour);

            // Single shot: stop on the next trigger
            ImGui::TableNextColumn(); ImGui::Text("Single Shot");
            ImGui::TableNextColumn(); ToggleSwitch((label + "SingleShot_toggle").c_str(), &SingleShot, GenColour);

            if (include_gain)
            {
                // Hardware gain (ADC frontend). Picking a value manually turns
                // Auto off, mirroring the Qt gain-menu behaviour.
                ImGui::TableNextColumn(); ImGui::Text("HW Gain");
                ImGui::TableNextColumn(); ImGui::SetNextItemWidth(controlWidth);
                if (ImGui::Combo("##HWGain OSC", &GainComboCurrentItem,
                        GainComboList, IM_ARRAYSIZE(GainComboList)))
                    AutoGain = false;

                ImGui::TableNextColumn(); ImGui::Text("Auto Gain");
                ImGui::TableNextColumn();
                ToggleSwitch((label + "Auto_gain_toggle").c_str(), &AutoGain, GenColour);
            }

            // Optional hysteresis UI
            if (HysteresisDisplayOptionEnabled)
            {
                ImGui::Text("Hysteresis Level");
                ImGui::TableNextColumn();
                ImGui::Text("Auto"); ImGui::SameLine(); ImGui::Text("ON"); ImGui::SameLine();
                ToggleSwitch((label + "Auto_trigger1_hysteresis_toggle").c_str(),
                    &AutoTriggerHysteresisToggle, GenColour);
                ImGui::SameLine(); ImGui::Text("OFF");
            }

            ImGui::EndTable();
        }
    }

    /// Per-channel probe attenuation + display offset
    /// (Qt: attenuationComboBox_CH1/2 + offsetSpinBox_CH1/2)
    void renderProbeSection()
    {
        refreshAccentCache(); // accents are theme-written

        const float width = ImGui::GetContentRegionAvail().x * 0.95f;
        float labWidth = ImGui::CalcTextSize("CH1 Probe").x + 14.0f;
        float labWidth2 = ImGui::CalcTextSize("Offset").x + 14.0f;
        float controlWidth = (width - labWidth - labWidth2) / 2;

        if (ImGui::BeginTable("ChannelSettingsTable", 4))
        {
            ImGui::TableSetupColumn("One", ImGuiTableColumnFlags_WidthFixed, labWidth);
            ImGui::TableSetupColumn("Two", ImGuiTableColumnFlags_WidthFixed, controlWidth);
            ImGui::TableSetupColumn("Three", ImGuiTableColumnFlags_WidthFixed, labWidth2);
            ImGui::TableSetupColumn("Four", ImGuiTableColumnFlags_WidthFixed, controlWidth);

            ImGui::TableNextColumn(); ImGui::TextColored(OSC1Colour.Value, "CH1 Probe");
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(controlWidth);
            ImGui::Combo("##Attenuation CH1", &AttenuationComboCH1,
                AttenuationComboList, IM_ARRAYSIZE(AttenuationComboList));
            ImGui::TableNextColumn(); ImGui::Text("Offset");
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(controlWidth);
            ImGui::DragFloat("##Offset CH1", &OffsetCH1, 0.01f, -20.0f, 20.0f,
                "%.2f V", ImGuiSliderFlags_AlwaysClamp);

            ImGui::TableNextColumn(); ImGui::TextColored(OSC2Colour.Value, "CH2 Probe");
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(controlWidth);
            ImGui::Combo("##Attenuation CH2", &AttenuationComboCH2,
                AttenuationComboList, IM_ARRAYSIZE(AttenuationComboList));
            ImGui::TableNextColumn(); ImGui::Text("Offset");
            ImGui::TableNextColumn(); ImGui::SetNextItemWidth(controlWidth);
            ImGui::DragFloat("##Offset CH2", &OffsetCH2, 0.01f, -20.0f, 20.0f,
                "%.2f V", ImGuiSliderFlags_AlwaysClamp);

            ImGui::EndTable();
        }
    }

    /// CSV/clipboard export rows for OSC1 / OSC2 / Math
    void renderExportSection()
    {
        // Get OSC1 data
        std::vector<double> t1 = OSC1Data->GetTime();
        std::vector<double> v1 = OSC1Data->GetData();

        DrawExportRow2Col("OSC1",
            OSC1ExportState,
            t1, v1,
            "Time", "Voltage",
            ExportFileExtension);

        // Get OSC2 data
        std::vector<double> t2 = OSC2Data->GetTime();
        std::vector<double> v2 = OSC2Data->GetData();

        DrawExportRow2Col("OSC2",
            OSC2ExportState,
            t2, v2,
            "Time", "Voltage",
            ExportFileExtension);

        // Get MATH data
        std::vector<double> tMath = MathData->GetTime();
        std::vector<double> vMath = MathData->GetData();

        DrawExportRow2Col("Math",
            MathExportState,
            tMath, vMath,
            "Time", "Voltage",
            ExportFileExtension);
    }

    /// Math-channel toggle + highlighted expression input
    void renderMathSection()
    {
        refreshAccentCache(); // accents are theme-written

		ImGui::Text(" OFF");
		ImGui::SameLine();
        ToggleSwitch((label + "Math1_toggle").c_str(), &MathControls1.On, ImU32(MathColour));
        ImGui::SameLine();
		ImGui::Text("ON");

        ImGui::Text("Expression");
        ImGui::SameLine();
        MiniHLInput("Expression",
            MathControls1.Text,
            rules,
            /*text*/ ImGui::GetColorU32(ImGuiCol_Text),
            /*bg  */ ImGui::GetColorU32(ImGuiCol_FrameBg),
            "eg. osc1 + osc2,  sin(2*pi*100*t)"
        );

        if (!MathControls1.Parsable && MathControls1.Text.length() > 0)
        {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1, 0, 0, 1), u8"\u2717");
            ImVec2 mn = ImGui::GetItemRectMin();
            ImVec2 mx = ImGui::GetItemRectMax();
            float pad = 6.0f;
            mn.x -= pad; mn.y -= pad; mx.x += pad; mx.y += pad;
            std::string error_tooltip = "Text not parsable!";
            if (ImGui::IsMouseHoveringRect(mn, mx))
            {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
                ImGui::TextUnformatted(error_tooltip.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
        }
        else if (MathControls1.Text.length())
        {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0, 1, 0, 1), u8"\u2714");
        }
    }

    bool controlLab() override { return false; }


private:
    const std::string label;
	

    // Trigger type list (short labels so the combo fits a ~400px panel;
    // CH1/CH2 matches the probe and inputs-mode naming)
    const char* TriggerTypeComboList[4] = {
        "CH1 Rising", "CH1 Falling",
        "CH2 Rising", "CH2 Falling"
    };

    // Hardware gain list (labels match GainValues, index for index)
    const char* GainComboList[GainValueCount] = {
        "0.5x", "1x", "2x", "4x", "8x", "16x", "32x", "64x"
    };

    // Probe attenuation list (labels match AttenuationValues, index for index)
    const char* AttenuationComboList[AttenuationValueCount] = {
        "1x", "5x", "10x"
    };


    // MiniHLInput rules (unchanged)
    std::vector<MiniHLRule> rules = {
        // Logicals
        {"and", constants::KeywordColour,  "logical AND",  true, true, false},
        {"or",  constants::KeywordColour,  "logical OR",   true, true, false},
        {"xor", constants::KeywordColour,  "exclusive OR", true, true, false},
        {"not", constants::KeywordColour,  "logical NOT",  true, true, false},

        // Functions
        {"sin", constants::FunctionColour, "sin(x) (sine, in radians)", true, true, true},
        {"cos", constants::FunctionColour, "cos(x) (cosine, in radians)", true, true, true},
        {"tan", constants::FunctionColour, "tan(x) (tangent, in radians)", true, true, true},
        {"exp", constants::FunctionColour, "exp(x) (exponential, e^x)", true, true, true},
        {"log", constants::FunctionColour, "log(x) (natural log, ln(x))", true, true, true},
        {"abs", constants::FunctionColour, "abs(x) (absolute value, |x|)", true, true, true},
        {"sqrt",constants::FunctionColour, "sqrt(x) (square root, x^(1/2))",true, true, true},
        {"sgn", constants::FunctionColour, "sgn(x) (sign)", true, true, true},
        {"floor",constants::FunctionColour,"floor(x)",true, true, true},
        {"ceil",constants::FunctionColour, "ceil(x)", true, true, true},
        {"round",constants::FunctionColour,"round(x)",true, true, true},
        {"trunc",constants::FunctionColour,"trunc(x)",true, true, true},
        {"frac",constants::FunctionColour, "frac(x)", true, true, true},
        {"log10",constants::FunctionColour,"log10(x)",true, true, true},
        {"asin", constants::FunctionColour, "asin(x)", true, true, true},
        {"acos", constants::FunctionColour, "acos(x)", true, true, true},
        {"atan", constants::FunctionColour, "atan(x)", true, true, true},
        {"sinh", constants::FunctionColour, "sinh(x)", true, true, true},
        {"cosh", constants::FunctionColour, "cosh(x)", true, true, true},
        {"tanh", constants::FunctionColour, "tanh(x)", true, true, true},
        {"pow", constants::FunctionColour,  "pow(x,y) (x^y)", true, true, true},

        // Signals
        {"osc1", ImU32(OSC1Colour), "oscilloscope signal 1", true, true, true},
        {"osc2", ImU32(OSC2Colour), "oscilloscope signal 2", true, true, true},
		{"t",   ImU32(MathColour),  "time variable",            true, true, true},

        // Constants
        {"pi", constants::NumberColour, "3.14159...", true, true, true},
        {"e",  constants::NumberColour, "2.71828...", true, true, false},

        // Symbols (not whole words)
        {"==", constants::SymbolColour, "equality",   false, true, false},
        {"!=", constants::SymbolColour, "inequality", false, true, false},
        {"+",  constants::SymbolColour, "plus",       false, true, false},
        {"-",  constants::SymbolColour, "minus",      false, true, false},
        {"*",  constants::SymbolColour, "multiply",   false, true, false},
        {"/",  constants::SymbolColour, "divide",     false, true, false},
        {"%",  constants::SymbolColour, "modulus",    false, true, false},
        {"^",  constants::SymbolColour, "power",      false, true, false},
        {"(",  constants::SymbolColour, "", false, false, false},
        {")",  constants::SymbolColour, "",false, false, false},
        {">",  constants::SymbolColour, "greater than", false, true, false},
        {"<",  constants::SymbolColour, "less than",    false, true, false},
        {">=", constants::SymbolColour, "greater than or equal", false, true, false},
        {"<=", constants::SymbolColour, "less than or equal",    false, true, false},
        {"!",  constants::SymbolColour, "logical NOT",           false, true, false}
    };
};
