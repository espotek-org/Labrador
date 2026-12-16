#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "librador.h"
#include "custom_imgui.h"
#include <chrono>
#include "imgui_internal.h"
#include "trigger_ui.h"
#include "inputs_ui.h"


void triggerUI::draw(float width_pixels, inputsUI* inputs_ui)
{
    bool enable_helper[2] = {inputs_ui->scope_enable[0] || inputs_ui->mm, inputs_ui->scope_enable[1]};
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::BeginGroup(); 
    standard_header(width_pixels);
    if(!is_expanded)
    {
        ImGui::EndGroup();
        return;
    }
    ImGui::BeginGroup(); // for bounding rect
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.f, 0.f));
    if(ImGui::BeginTable("trigger_helper1",1, ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_NoHostExtendX, ImVec2(width_pixels, 0.))) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + ImVec2(0.f, style.FramePadding.y - style.ItemSpacing.y));
#define ALIGN_Y ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() - ImVec2(0.f, style.FramePadding.y - style.ItemSpacing.y));
        ImGui::Text("CH: ");
        ImGui::SameLine();
        ALIGN_Y
        ImGui::RadioButton("1  ", &ch_sel, 1);
        ImGui::SameLine();
        ALIGN_Y
        ImGui::RadioButton("2", &ch_sel, 2); 
        ImGui::EndTable();
    }
    TriggerState& trigger = state->trigger;
    // There is one trigger: the input it is not on shows neither edge
    int edge = !trigger.on || trigger.channel != ch_sel ? 0 : trigger.rising ? 1 : 2;
    const int edge_before = edge;
    ImGui::BeginDisabled(!enable_helper[ch_sel-1]);
    if(ImGui::BeginTable("trigger_helper2",2, ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_SizingFixedSame | ImGuiTableFlags_NoHostExtendX, ImVec2(width_pixels, 0.))) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.5f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.5f);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + ImVec2((ImGui::GetContentRegionAvail().x - CHECKBOX_SIZE - style.ItemInnerSpacing.x - ImGui::CalcTextSize("Rising").x)/2.,0.f));
        ImGui::custom_RadioButton("Rising", &edge, 1);
        ImGui::TableNextColumn();
        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + ImVec2((ImGui::GetContentRegionAvail().x - CHECKBOX_SIZE - style.ItemInnerSpacing.x - ImGui::CalcTextSize("Falling").x)/2.,0.f));
        ImGui::custom_RadioButton("Falling", &edge, 2);
        ImGui::EndTable();
    }
    if(ImGui::BeginTable("trigger_helper3",2, ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_SizingFixedSame | ImGuiTableFlags_NoHostExtendX, ImVec2(width_pixels, 0.))) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.75f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.25f);

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushItemWidth(-1); 
        if(ImGui::custom_SliderFloat("##trigger level", "V", &trigger.level_v, -20.f, 20.f, "%.1f V", ImGuiSliderFlags_ClampOnInput))
            trigger.auto_level = false;
        SKOIA;
        ImGui::TableNextColumn();
        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() - ImVec2(style.CellPadding.x,0.f));
        ButtonForSlider("Level", "##trigger level", ImVec2(ImGui::GetContentRegionAvail().x + style.CellPadding.x,0.f));
        ImGui::EndTable();
    }
    if(ImGui::BeginTable("trigger_helper4",1, ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_NoHostExtendX, ImVec2(width_pixels, 0.))) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + ImVec2((ImGui::GetContentRegionAvail().x - CHECKBOX_SIZE - style.ItemInnerSpacing.x - ImGui::CalcTextSize("Single shot").x)/2.,0.f));
        ImGui::Checkbox("Single shot", &trigger.single_shot);
        ImGui::EndTable();
    }
    ImGui::EndDisabled();

    ImGui::PopStyleVar(); //itemspacing
    ImGui::EndGroup();
    ImVec2 p0 = ImGui::GetItemRectMin();
    ImVec2 p1 = ImGui::GetItemRectMax();
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddRect(p0, p1, IM_COL32(90, 90, 120, 255));
    ImGui::EndGroup();

    if(edge != edge_before) {
        trigger.on = edge != 0;
        if(trigger.on) {
            trigger.channel = ch_sel;
            trigger.rising = edge == 1;
        }
    }
}

int triggerUI::get_height() 
{
    ImGuiStyle& style = ImGui::GetStyle();
    int calc_height = 2 * style.ItemSpacing.y + ImGui::GetFontSize() + \
                         3 * (CHECKBOX_SIZE + 2 * style.CellPadding.y) + \
                        (ImGui::GetFontSize() + 2 * style.FramePadding.y + 2 * style.CellPadding.y);
    return calc_height;
}
