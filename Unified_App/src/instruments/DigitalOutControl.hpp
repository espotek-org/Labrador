#pragma once
#include "ControlWidget.hpp"
#include "state/InstrumentState.h"
#include "util.h"

/// <summary>Digital output widget — four on/off toggles driving the
/// Labrador's DO1..DO4 pins (device command a6).
/// </summary>
class DigitalOutControl : public ControlWidget
{
public:
	DigitalOutControl(std::string label, ImVec2 size, const float* accentColour, InstrumentState& state)
	    : ControlWidget(label, size, accentColour)
	    , state(state)
	{}

	/// <summary>
	/// Render UI elements for the digital outputs
	/// </summary>
	void renderControl() override
	{
		ImGui::Dummy(ImVec2(0.0f, 5.0f));
		for (int i = 0; i < 4; i++)
		{
			if (i > 0)
				ImGui::SameLine();
			ImGui::Checkbox(do_labels[i], &state.digital_out[i]);
		}
	}

private:
	static constexpr const char* do_labels[4] = { "DO1", "DO2", "DO3", "DO4" };
	InstrumentState& state;
};
