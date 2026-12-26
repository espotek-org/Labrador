#include "ControlWidget.hpp"
#include "librador.h"
#include "UIComponents.hpp"
#include "implot.h"
#include "util.h"
#include "SignalType.hpp"
#include "state/Board.h"

#include <string>
#include <utility>
#include <vector>

/// <summary>Signal Generator Widget
/// </summary>
class SGControl : public ControlWidget
{
public:

	// Constructor
	SGControl(std::string label, ImVec2 size, const float* accentColour, int channel,
	    InstrumentState& state, Board& board)
	    : ControlWidget(label, size, accentColour)
	    , label(label)
	    , channel(channel)
	    , state(state)
	    , gen(state.gen[channel - 1])
	    , board(board)
	{
		// One page for each wave, editing that wave's settings
		for (size_t i = 0; i < waveforms().size(); i++)
		{
			const Waveform& w = waveforms()[i];
			WaveSettings& settings = gen.waves[i];
			switch (w.kind)
			{
			case Waveform::Kind::Sine: signals.push_back(new SineSignal(w, settings)); break;
			case Waveform::Kind::Square: signals.push_back(new SquareSignal(w, settings)); break;
			case Waveform::Kind::Sawtooth: signals.push_back(new SawtoothSignal(w, settings)); break;
			case Waveform::Kind::Triangle: signals.push_back(new TriangleSignal(w, settings)); break;
			case Waveform::Kind::Samples: signals.push_back(new ArbitrarySignal(w, settings)); break;
			}
		}
	}

	// Destructor
	~SGControl()
	{
		for (GenericSignal* signal : signals)
		{
			delete signal;
		}
	}
	/// <summary>
	/// Render UI elements for Signal Generator
	/// </summary>
	void renderControl() override
	{
		ImGui::Dummy(ImVec2(0.0f, 5.0f)); // add space
		ImGui::Text("Power");
		ImGui::SameLine();
		ImGui::Text("   OFF");
		ImGui::SameLine();
		ToggleSwitch((label + "_toggle").c_str(), &gen.on, colourConvert(accentColour));
		ImGui::SameLine();
		ImGui::Text("ON");

		ObjectDropDown(("##" + label + "wt_selector").c_str(), signals.data(),
		    &gen.wave, static_cast<int>(signals.size()));

		ImGui::SeparatorText(
		    ((signals[gen.wave]->getLabel()) + " Wave Properties").c_str());

		// Make preview colour a little brighter
		// ImPlot fork: SetNextLineStyle removed; colour is passed to the preview's
		// PlotLine via ImPlotSpec inside GenericSignal (see setPreviewLineColor).
		signals[gen.wave]->setPreviewLineColor(ImVec4(accentColour[0]*1.4, accentColour[1]*1.4, accentColour[2]*1.4, 1.0f));
		signals[gen.wave]->renderControl();

		// Board holds the output's peak to what the supply allows; the
		// warning explains why the controls stopped moving.
		if (gen.current().vpp + gen.current().base_v
		    >= state.supply_v - kSupplyHeadroomV - 0.01f)
		{
			ImGui::SetTooltip("Signal generator output is limited by the Power Supply\n"
			                  "voltage. Increase the PSU voltage for more range.");
		}

		// UART TX is a CH1-only feature, as in the Qt app. The desktop layout
		// relocates it to the Logic page (ShowUartInline = false) and calls
		// renderUartControl there itself.
		if (channel == 1 && ShowUartInline)
		{
			renderUartControl();
		}
	}

	// ---- Touch-UI access (the compact layout renders its own controls) ----
	bool isActive() const { return gen.on; }
	void setActive(bool on) { gen.on = on; }
	int signalCount() const { return (int)signals.size(); }
	int signalIndex() const { return gen.wave; }
	std::string signalLabel(int i) const { return signals[i]->getLabel(); }
	void selectSignal(int i)
	{
		if (i >= 0 && i < (int)signals.size())
			gen.wave = i;
	}
	GenericSignal& currentSignal() { return *signals[gen.wave]; }

	// Where the UART TX section renders: inline under the waveform controls
	// (classic/lowres) or hosted by another page (desktop Logic panel).
	bool ShowUartInline = true;

	/// <summary>
	/// Collapsible UART TX section (CH1 only). Port of the Qt app's serial
	/// encoding path: text is framed as 8N1 logic-level UART (idle high) and
	/// sent as the CH1 waveform at one sample per bit. Public so the desktop
	/// Logic page can host it.
	/// </summary>
	void renderUartControl()
	{
		ImGui::Dummy(ImVec2(0.0f, 5.0f));
		if (!ImGui::CollapsingHeader(("UART TX (8N1)##" + label).c_str()))
		{
			return;
		}

		UartTxState& tx = state.uart_tx;
		// CH1 holds the line's idle level until something is sent, and goes
		// back to its wave when this is turned off.
		ImGui::Checkbox(("Drive SG1 as UART line##" + label).c_str(), &tx.on);
		if (tx.on)
		{
			ImGui::SameLine();
			ImGui::TextDisabled("(wave settings above are suspended)");
		}

		ImGui::SetNextItemWidth(ScaledPx(100.0f));
		ImGui::Combo(("Baud##" + label).c_str(), &tx.baud_idx, uart_baud_labels,
		    IM_ARRAYSIZE(uart_baud_labels));
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ScaledPx(100.0f));
		ImGui::DragFloat(("TX level##" + label).c_str(), &tx.high_v, 0.05f, 0.5f,
		    9.0f, "%.2f V", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Checkbox(("Append \\r\\n##" + label).c_str(), &tx.append_crlf);

		ImGui::BeginDisabled(!tx.on);
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 60.0f);
		bool send = ImGui::InputText(("##uart_tx_input" + label).c_str(), uart_text,
		    IM_ARRAYSIZE(uart_text), ImGuiInputTextFlags_EnterReturnsTrue);
		ImGui::SameLine();
		send |= ImGui::Button(("Send##" + label).c_str());
		ImGui::EndDisabled();

		if (send)
		{
			const std::string payload = std::string(uart_text) + (tx.append_crlf ? "\r\n" : "");
			tx.to_send += payload;
			uart_text[0] = '\0';
		}

		if (board.uartSending() || board.uartBurstsWaiting() > 0)
		{
			ImGui::Text("Transmitting... %d burst(s) queued", board.uartBurstsWaiting());
		}
		else if (tx.on)
		{
			ImGui::TextDisabled("Line idle high at %.2f V", tx.high_v);
		}
	}

private:
	const std::string label;
	const int channel;
	InstrumentState& state;
	GeneratorState& gen;
	const Board& board;
	std::vector<GenericSignal*> signals;

	// Qt preset baud list (same as the UART decoder's)
	static constexpr const char* uart_baud_labels[UartTxState::kBaudCount] = { "300", "600",
		"1200", "2400", "4800", "9600", "14400", "19200", "28800", "38400", "57600", "115200" };
	char uart_text[256] = ""; // being typed
};
