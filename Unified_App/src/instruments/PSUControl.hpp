#include "ControlWidget.hpp"
#include "state/InstrumentState.h"
#include "util.h"

/// <summary>Power Suppy Unit Widget
/// </summary>
class PSUControl : public ControlWidget
{
public:
	PSUControl(std::string label, ImVec2 size, const float* borderColor, InstrumentState& state)
	    : ControlWidget(label, size, borderColor)
	    , state(state)
	{}

	/// <summary>
	/// Render UI elements for power supply unit
	/// </summary>
	void renderControl() override
	{
		ImGui::Dummy(ImVec2(0.0f, 5.0f));
		ImGui::Text("Voltage");
		ImGui::SameLine();
		ImGui::SliderFloat("##voltage", &state.supply_v, static_cast<float>(LIBRADOR_PSU_MIN_V),
		    static_cast<float>(LIBRADOR_PSU_MAX_V), "%.1f V");
	}

private:
	InstrumentState& state;
};
