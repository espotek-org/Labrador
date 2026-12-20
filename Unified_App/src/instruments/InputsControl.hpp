#pragma once
#include "ControlWidget.hpp"
#include "state/InstrumentState.h"
#include "util.h"

/// <summary>Inputs widget — owns the Labrador device mode (which channel is
/// an oscilloscope or a logic-analyzer input, the fast single-channel
/// mode, and the multimeter mode). Design base: Brent's inputs_ui. Other
/// widgets (multimeter, logic decode, plot) read the active mode from here,
/// and it lives in the shared state.
/// </summary>
class InputsControl : public ControlWidget
{
public:
	using Mode = InputMode;

	InputsControl(std::string label, ImVec2 size, const float* accentColour, InstrumentState& state)
	    : ControlWidget(label, size, accentColour)
	    , state(state)
	{}

	Mode mode() const { return state.input; }

	// Mode list + programmatic selection, for layouts that render their own
	// mode selector (desktop toolbar / Device menu) instead of this widget.
	static constexpr int ModeCount = 7;
	// The fast mode is named with its rate, which is the rate tier's
	// ("CH1 oscilloscope, 750 kSps" at the default tier).
	static std::string modeLabel(int idx)
	{
		if (mode_values[idx] == Mode::ScopeFast)
			return std::string(mode_labels[idx]) + ", " + RateText(librador_get_fast_sample_rate(), "Sps");
		return mode_labels[idx];
	}
	// The mode now set. Every input can be switched off in the mobile layout,
	// which is none of the modes to pick from here.
	std::string currentLabel() const
	{
		const int idx = selectedIndex();
		return idx < 0 ? "Inputs off" : modeLabel(idx);
	}
	int selectedIndex() const
	{
		for (int i = 0; i < ModeCount; i++)
			if (mode_values[i] == state.input)
				return i;
		return -1;
	}
	void selectIndex(int idx) { state.input = mode_values[idx]; }
	void setMode(Mode m) { state.input = m; }

	bool channelIsScope(int ch) const { return inputIsScope(state.input, ch); }
	bool channelIsLogic(int ch) const { return inputIsLogic(state.input, ch); }

	void renderControl() override
	{
		ImGui::Dummy(ImVec2(0.0f, 5.0f));
		ImGui::Text("Mode");
		ImGui::SameLine();
		ImGui::SetNextItemWidth(-FLT_MIN);
		if (ImGui::BeginCombo("##inputs_mode", currentLabel().c_str()))
		{
			for (int i = 0; i < (int)IM_ARRAYSIZE(mode_values); i++)
			{
				bool is_selected = (i == selectedIndex());
				if (ImGui::Selectable(modeLabel(i).c_str(), is_selected))
					selectIndex(i);
				if (is_selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
	}

private:
	static constexpr Mode mode_values[7] = { Mode::ScopeScope, Mode::Ch1Scope,
		Mode::ScopeFast, Mode::ScopeLogic, Mode::Ch1Logic, Mode::LogicLogic,
		Mode::Multimeter };
	static constexpr const char* mode_labels[7] = {
		"CH1 + CH2 oscilloscope",
		"CH1 oscilloscope",
		"CH1 oscilloscope", // the fast mode: modeLabel() adds its rate
		"CH1 oscilloscope + CH2 logic",
		"CH1 logic",
		"CH1 + CH2 logic",
		"Multimeter (CH1)",
	};

	InstrumentState& state;
};
