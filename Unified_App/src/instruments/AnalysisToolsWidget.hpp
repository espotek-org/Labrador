#pragma once
#include "ControlWidget.hpp"
#include <algorithm>
#include <chrono>
#include <array>
#include "UIComponents.hpp"
#include "AcquireState.hpp"
#include "state/InstrumentState.h"


using Clock = std::chrono::steady_clock;

class AnalysisToolsWidget : public ControlWidget
{
public:
	

	struct {
		bool AcquisitionExists = false;
		int  SignalComboCurrentItem = 0;
		bool Acquire = false;
		const char* SignalComboList[2] = { "OSC1", "OSC2" };

		// The divisors of the rate tier's per-channel rate, highest first
		// (rebuilt when the tier changes: buildSampleRatesCombo).
		std::vector<const char*> SampleRatesComboList;
		std::vector<std::string> SampleRatesLabels;
		std::vector<int> SampleRatesValues;
		int SampleRatesBase = 0;

		const char* WindowComboList[2] = { "Hann", "Rectangular" };
		float ItemWidth = 100.0f;
		const char* UnitsComboList[3] = { "dBm", "dBV", "V RMS" };
		bool Autofit = false;
		const char* AcquisitionModeComboList[2] = { "Gated (Start-Stop)", "Lookback" };
		int LastAcquiredMode = 0;
		SpectrumAcquireState AcquireState;
		double OSC1_last_captured = -1;
		double OSC2_last_captured = -1;
	} SA;

	

	struct {
		bool Acquire = false;
		const char* SignalGenComboList[2] = { "SG1", "SG2" };
		const char* OscComboList[2] = { "OSC1", "OSC2" };
		float ComboBoxWidth = 100.0f;
		float ItemWidth = 100.0f;
		const char* UnitsComboList[2] = { "dB", "Linear" };
		bool Autofit = false;
		bool AcquisitionExists = false;
		const char* PointSpacingComboList[2] = { "Logarithmic", "Linear" };
	} NA;

	// The forms' settings, in the shared state
	SpectrumState& spectrum;
	NetworkState& network;

	bool ToolsOn = false;
	int CurrentTab = 0;
	// Programmatic tab switch (desktop Tools menu): set to 0 (spectrum) or
	// 1 (network); consumed on the next render.
	int RequestedTab = -1;
	ImColor OSC1Colour = colourConvert(constants::OSC1_ACCENT);
	ImColor OSC2Colour = colourConvert(constants::OSC2_ACCENT);
	const float* GenColour = constants::GEN_ACCENT;
	
	// Export states
	ExportRowState SpecOSC1ExportState;
	ExportRowState SpecOSC2ExportState;
	ExportRowState NAMagExportState;
	ExportRowState NAPhaseExportState;
	const char* ExportFileExtension = "csv"; // or use your existing FileExtension

	AnalysisToolsWidget(std::string label, ImVec2 size, const float* borderColor, InstrumentState& state)
	    : ControlWidget(label, size, borderColor)
	    , spectrum(state.spectrum)
	    , network(state.network)
	{
		buildSampleRatesCombo();
	}
	/// <summary>
	/// Render UI elements for analysis tools
	/// </summary>
	void renderControl() override
	{
		ImGui::Text(" OFF");
		ImGui::SameLine();
		ToggleSwitch("##AnalysisToolsDisplay", &ToolsOn, ImU32(colourConvert(GenColour)));
		ImGui::SameLine();
		ImGui::Text("ON");

		if (ToolsOn) {
			ImGui::SameLine();
			ImGui::TextColored(constants::GRAY_TEXT, "  Active tab will be displayed:");
		}

		if (ImGui::BeginTabBar("MyTabBar"))
		{
			if (ImGui::BeginTabItem("Spectrum Analyser", nullptr,
			        RequestedTab == 0 ? ImGuiTabItemFlags_SetSelected : 0))
			{
				CurrentTab = 0;
				// --- Top buttons ---
				if (ImGui::BeginTable("SpectrumButtons", 2))
				{
					ImGui::TableNextColumn();
					switch (spectrum.AcquisitionModeComboCurrentItem) {
					case 0: // gated
						if (DrawAcquireButton(SA.AcquireState)) {
							SA.Acquire = true;
							spectrum.TimeWindow = std::clamp(SA.AcquireState.elapsed_last_s, 0.01, (double)SA.AcquireState.max_time_s);
						}
						else SA.Acquire = false;
						break;
					case 1: // lookback
						SA.Acquire = WhiteOutlineButton("Acquire", ImVec2(ScaledPx(100), ScaledPx(30)));
						if (SA.Acquire) spectrum.TimeWindow = spectrum.LookbackTimeWindow;
						break;
					}
					ImGui::TableNextColumn();
					SA.Autofit = WhiteOutlineButton("Auto Fit##SpectrumAnalyser", ImVec2(ScaledPx(100), ScaledPx(30)));
					ImGui::TableNextColumn();
					if (SA.AcquisitionExists) {
						ImGui::TextDisabled("OSC1 Last captured: %.2f s", SA.OSC1_last_captured);
						ImGui::TextDisabled("OSC2 Last captured: %.2f s", SA.OSC2_last_captured);
					}
					ImGui::EndTable();
				}
				// --- Top buttons ---
				
				// --- Display toggles ---
				ImGui::SeparatorText("Display");
				if (ImGui::BeginTable("SpectrumChannelsTable", 4))
				{
					const float width = ImGui::GetContentRegionAvail().x * 0.95f;
					float labWidth = ImGui::CalcTextSize("Channel 1 (OSC1)").x + 12.0f;
					float controlWidth = (width - 2 * labWidth) / 2;
					ImGui::TableSetupColumn("One", ImGuiTableColumnFlags_WidthFixed, labWidth);
					ImGui::TableSetupColumn("Two", ImGuiTableColumnFlags_WidthFixed, controlWidth);
					ImGui::TableSetupColumn("Three", ImGuiTableColumnFlags_WidthFixed, labWidth);
					ImGui::TableSetupColumn("Four", ImGuiTableColumnFlags_WidthFixed, controlWidth);

					ImGui::TableNextColumn(); ImGui::Text("Channel 1 (OSC1)");
					ImGui::TableNextColumn(); ToggleSwitch((label + "Display1_toggle").c_str(), &spectrum.DisplayOSC1, ImU32(OSC1Colour));

					ImGui::TableNextColumn(); ImGui::Text("Channel 2 (OSC2)");
					ImGui::TableNextColumn(); ToggleSwitch((label + "Display2_toggle").c_str(), &spectrum.DisplayOSC2, ImU32(OSC2Colour));

					

					ImGui::EndTable();
				}
				ImGui::SeparatorText("General");
				// Export
				std::string magLabel =
					std::string("Magnitude (") +
					SA.UnitsComboList[spectrum.UnitsComboCurrentItem] +
					")";
				// Get OSC1 data (upstream Monash bug read osc2 here)
				std::vector<double> f1 = spectrum_plots->osc1.x;
				std::vector<double> m1 = spectrum_plots->osc1.y;

				DrawExportRow2Col("OSC1 Spectrum",
					SpecOSC1ExportState,
					f1, m1,
					"Frequency (Hz)", magLabel.c_str(),
					ExportFileExtension);

				// Get OSC2 data
				std::vector<double> f2 = spectrum_plots->osc2.x;
				std::vector<double> m2 = spectrum_plots->osc2.y;

				DrawExportRow2Col("OSC2 Spectrum",
					SpecOSC2ExportState,
					f2, m2,
					"Frequency (Hz)", magLabel.c_str(),
					ExportFileExtension);
				// Advanced Options
				ImGui::SetNextItemOpen(false, ImGuiCond_Once);
				if (ImGui::CollapsingHeader("Advanced Options##SpectrumOptions", ImGuiTreeNodeFlags_SpanAvailWidth)) {
					if (ImGui::BeginTable("SpectrumAdvTbl", 2, ImGuiTableFlags_SizingStretchProp)) {
						ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthFixed, 170.0f);
						ImGui::TableSetupColumn("Control", ImGuiTableColumnFlags_WidthStretch);

						auto row = [&](const char* label, auto widget) {
							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(label);
							ImGui::TableSetColumnIndex(1);
							ImGui::SetNextItemWidth(SA.ItemWidth > 0 ? SA.ItemWidth : -FLT_MIN);
							widget();
						};

						buildSampleRatesCombo();
						row("Sample Rate", [&] {
							int item = (int)(std::find(SA.SampleRatesValues.begin(), SA.SampleRatesValues.end(),
								spectrum.SampleRate) - SA.SampleRatesValues.begin());
							if (ImGui::Combo("##SampleRate",
								&item,
								SA.SampleRatesComboList.data(),
								(int)SA.SampleRatesComboList.size()))
								spectrum.SampleRate = SA.SampleRatesValues[item];
						});

						if (spectrum.AcquisitionModeComboCurrentItem == 0) {
							row("Max Time Window", [&] {
								ImGui::SliderFloat("##MaxTimeWindow", &SA.AcquireState.max_time_s, 0.1f, 20.0f, "%.1f s");
							});
						}
						else {
							row("Time Window", [&] {
								ImGui::SliderFloat("##TimeWindow", &spectrum.LookbackTimeWindow, 0.1f, 20.0f, "%.1f s");
							});
						}

						row("Windowing Function", [&] {
							ImGui::Combo("##Windowing", &spectrum.WindowComboCurrentItem, SA.WindowComboList, IM_ARRAYSIZE(SA.WindowComboList));
						});

						row("Vertical Units", [&] {
							ImGui::Combo("##Vertical Units", &spectrum.UnitsComboCurrentItem, SA.UnitsComboList, IM_ARRAYSIZE(SA.UnitsComboList));
						});

						row("Acquisition Mode", [&] {
							ImGui::Combo("##AcquisitionType", &spectrum.AcquisitionModeComboCurrentItem,
								SA.AcquisitionModeComboList, IM_ARRAYSIZE(SA.AcquisitionModeComboList));
						});

						ImGui::EndTable();
					}
				}
				ImGui::EndTabItem();
			}
			if (ImGui::BeginTabItem("Network Analyser", nullptr,
			        RequestedTab == 1 ? ImGuiTabItemFlags_SetSelected : 0))
			{
				CurrentTab = 1;
				if (ImGui::BeginTable("NetworkButtons", 2))
				{
					ImGui::TableNextColumn();
					// acquire button with overlay/progress
					static NetworkAcquireState st;
					if (DrawNetworkAcquireButton(st, na_, cfg_, ImVec2(ScaledPx(200), ScaledPx(30)))) {
#ifndef NDEBUG
						printf("Network Analyser acquisition started\n");
#endif
					}
					ImGui::TableNextColumn();
					NA.Autofit = WhiteOutlineButton("Auto Fit##NetworkAnalyser", ImVec2(ScaledPx(100), ScaledPx(30)));
					ImGui::EndTable();
				}
				
				ImGui::SeparatorText("Display");

				ImGui::Text("Phase"); ImGui::SameLine();
				ToggleSwitch("##NetworkAnalyserPhaseOn", &network.PhaseOn, ImU32(colourConvert(GenColour)));

				ImGui::SeparatorText("Options");
				
				ImGui::Text("Stimulus Generator"); ImGui::SameLine();
				ImGui::SetNextItemWidth(NA.ComboBoxWidth);
				ImGui::Combo("##NetworkAnalyserGenCombo", &network.StimulusComboCurrentItem,
					NA.SignalGenComboList, IM_ARRAYSIZE(NA.SignalGenComboList));

				ImGui::Text("Reference (Input) Channel"); ImGui::SameLine();
				int& in = network.InputComboCurrentItem;
				int& out = network.ResponseComboCurrentItem;
				in = (in != 0); out = (out != 0);
				if (in == out) out = 1 - in;
				ImGui::SetNextItemWidth(NA.ComboBoxWidth);
				bool changed_in = ImGui::Combo("##NetworkAnalyserInputCombo", &in, NA.OscComboList, IM_ARRAYSIZE(NA.OscComboList));
				if (changed_in) out = 1 - in;

				ImGui::Text("Response (Output) Channel"); ImGui::SameLine();
				ImGui::SetNextItemWidth(NA.ComboBoxWidth);
				bool changed_out = ImGui::Combo("##NetworkAnalyserResponseCombo", &out, NA.OscComboList, IM_ARRAYSIZE(NA.OscComboList));
				if (changed_out) in = 1 - out;

				// push into cfg if present
				if (cfg_) {
					cfg_->gen_channel = network.StimulusComboCurrentItem + 1; // SG1=1, SG2=2
					cfg_->ch_input = (in == 0 ? 1 : 2);
					cfg_->ch_output = (out == 0 ? 1 : 2);
				}

				RangeSliderDoubleLog("Frequency Range", &network.f_start, &network.f_stop,
					1, NetworkAnalyser::MAX_HZ, 0.1, true, true, 0.0f, 5.0f, 8.0f);
				if (cfg_) { cfg_->points = network.points; cfg_->f_start = network.f_start; cfg_->f_stop = network.f_stop; cfg_->use_ifbw_limits = false; }

				ImGui::SeparatorText("General");
				// Export
				std::string magLabel =
					std::string("Magnitude (") +
					NA.UnitsComboList[network.UnitsComboCurrentItem] +
					")";
				// Get magnitude data
				std::vector<double> f = network_plots->freq;
				std::vector<double> m = network_plots->mag;

				DrawExportRow2Col("Magnitude##FR",
					NAMagExportState,
					f, m,
					"Frequency (Hz)", magLabel.c_str(),
					ExportFileExtension);

				// Get phase data
				std::vector<double> p = network_plots->phase;

				DrawExportRow2Col("Phase##FR",
					NAPhaseExportState,
					f, p,
					"Frequency (Hz)", "Phase (rads)",
					ExportFileExtension);

				ImGui::SetNextItemOpen(false, ImGuiCond_Once);
				if (ImGui::CollapsingHeader("Advanced Options##NetworkOptions", ImGuiTreeNodeFlags_SpanAvailWidth)) {
					if (ImGui::BeginTable("NetworkAdvTbl", 2, ImGuiTableFlags_SizingStretchProp)) {
						ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthFixed, 170.0f);
						ImGui::TableSetupColumn("Control", ImGuiTableColumnFlags_WidthStretch);

						auto row = [&](const char* label, auto widget) {
							ImGui::TableNextRow();
							ImGui::TableSetColumnIndex(0); ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(label);
							ImGui::TableSetColumnIndex(1);
							ImGui::SetNextItemWidth(NA.ItemWidth > 0 ? NA.ItemWidth : -FLT_MIN);
							widget();
						};

						row("Vertical Units", [&] {
							ImGui::Combo("##Vertical Units", &network.UnitsComboCurrentItem, NA.UnitsComboList, IM_ARRAYSIZE(NA.UnitsComboList));
						});

						row("Number of Data Points", [&] {
							if (cfg_) ImGui::SliderInt("##Points", &network.points, 2, 501, "%d",
								ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
							else { int dummy = 201; ImGui::SliderInt("##Points", &dummy, 2, 501); }
						});

						row("Point Spacing", [&] {
							ImGui::Combo("##PointSpacing", &network.PointSpacingComboCurrentItem, NA.PointSpacingComboList, IM_ARRAYSIZE(NA.PointSpacingComboList));
						});
						if (cfg_) cfg_->log_spacing = (network.PointSpacingComboCurrentItem == 0);

						ImGui::EndTable();
					}
				}
				ImGui::EndTabItem();
			}
		}
		ImGui::EndTabBar();
		RequestedTab = -1;
	}

	bool controlLab() override
	{
		return false;
	}
	void SetNetworkAnalyser(NetworkAnalyser* na, NetworkAnalyser::Config* cfg) {
		na_ = na; cfg_ = cfg;
	}
	// The spectrum's sample rate, one the current rate tier has (the plot
	// asks whether or not this widget is being drawn).
	int spectrumSampleRate() {
		buildSampleRatesCombo();
		return spectrum.SampleRate;
	}
private:
	NetworkAnalyser* na_ = nullptr;
	NetworkAnalyser::Config* cfg_ = nullptr;
	void buildSampleRatesCombo() {
		auto fmt_hz_khz = [](int hz)->std::string {
			if (hz >= 1000) {
				if (hz % 1000 == 0) return std::to_string(hz / 1000) + " kHz";
				char buf[32]; std::snprintf(buf, sizeof(buf), "%.1f kHz", hz / 1000.0); return std::string(buf);
			}
			else return std::to_string(hz) + " Hz";
		};
		const std::vector<int>& divisors = constants::SampleRateDivisors();
		if (divisors.back() != SA.SampleRatesBase) {
			const size_t n = divisors.size();
			SA.SampleRatesLabels.resize(n);
			SA.SampleRatesComboList.resize(n);
			SA.SampleRatesValues.resize(n);
			for (size_t i = 0; i < n; ++i) {
				SA.SampleRatesValues[i] = divisors[n - 1 - i];
				SA.SampleRatesLabels[i] = fmt_hz_khz(SA.SampleRatesValues[i]);
			}
			for (size_t i = 0; i < n; ++i)
				SA.SampleRatesComboList[i] = SA.SampleRatesLabels[i].c_str();
			SA.SampleRatesBase = divisors.back();
		}
		// A new tier keeps the chosen rate if it has it, and takes its top
		// otherwise. The rate is the shared state's, so this holds whichever
		// layout's widget meets the new tier first.
		if (std::find(SA.SampleRatesValues.begin(), SA.SampleRatesValues.end(), spectrum.SampleRate)
			== SA.SampleRatesValues.end())
			spectrum.SampleRate = SA.SampleRatesValues.front();
	}
};
