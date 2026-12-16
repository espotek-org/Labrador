#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "librador.h"
#include "custom_imgui.h"
#include "imgui_internal.h"
#include "logic_decode_ui.h"
#include "inputs_ui.h"

#include <cstring>

float logicDecodeUI::draw_grabber(float grabber_height, const char * label, float* backlog, int ch, bool parity_check, bool for_uart)
{
    ImGui::PushID(ch);
    char chAB[2] = {'1', '2'}; // canonical CH1/CH2 naming
    ImGuiStyle& style = ImGui::GetStyle();
    ImVec2 init_pos = ImGui::GetCursorScreenPos();
    ImVec2 end_pos = init_pos + ImVec2(ImGui::GetContentRegionAvail().x,0.f);
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton(label, ImVec2(-1, grabber_height - 2 * style.ItemSpacing.y));
    if (ImGui::IsItemActivated()) {
        *backlog = 0.f;
    }
    ImVec2 p0 = ImGui::GetItemRectMin();
    ImVec2 p1 = ImGui::GetItemRectMax();
    float hcenter = (p0.x + p1.x)/2.;
    float ycenter = (p0.y + p1.y)/2.;
    float yspan = (p1.y - p0.y)/2.;
    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    draw_list->AddLine(ImVec2(hcenter - ImGui::GetFontSize(), ycenter - yspan/2),ImVec2(hcenter + ImGui::GetFontSize(), ycenter - yspan/2), IM_COL32(120, 120, 160, 255));
    draw_list->AddLine(ImVec2(hcenter - ImGui::GetFontSize(), ycenter),ImVec2(hcenter + ImGui::GetFontSize(), ycenter ), IM_COL32(120, 120, 160, 255));
    draw_list->AddLine(ImVec2(hcenter - ImGui::GetFontSize(), ycenter + yspan/2),ImVec2(hcenter + ImGui::GetFontSize(), ycenter + yspan/2), IM_COL32(120, 120, 160, 255));
    float return_val = 0.f;
    if (ImGui::IsItemActive()) {
        float mouse_delta = ImGui::GetIO().MouseDelta.y;
        if( (*backlog==0) || ((mouse_delta > 0) == (*backlog > 0)) ) {
            return_val = mouse_delta;
        } else {
            *backlog += mouse_delta;
        }
    }

    // uart settings
    if(for_uart) {
        UartDecodeState& uart = state->decode.uart[ch-1];
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGui::GetColorU32(ImGuiCol_ChildBg,0));
        ImGui::SetCursorScreenPos(init_pos);
        ImVec2 positions[2] = {init_pos, end_pos + ImVec2(-ImGui::CalcTextSize("Even").x - 2 * style.FramePadding.x, 0.f)};
        const char ** uart_options_sublabels[2] = {baud_rate_labels, parity_labels};
        int sublabels_counts[2] = {IM_COUNTOF(baud_rate_labels), IM_COUNTOF(parity_labels)};
        int * curr_options_sel[2] = {&uart.baud_idx, &uart.parity_idx};
        ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha,1.0);
        for(int k: {0,1})
        {
            ImGui::PushID(k);
            ImGui::SetCursorScreenPos(positions[k]);
            if(k==0) {
                ImGui::PushItemWidth(ImGui::CalcTextSize(" A ").x + 2*style.FramePadding.x);
                ImGui::LabelText("##console_ch_label"," %c ",chAB[ch-1]);
                p0 = ImGui::GetItemRectMin() + style.FramePadding;
                p1 = ImGui::GetItemRectMax() - style.FramePadding;
                draw_list = ImGui::GetWindowDrawList();
                draw_list->AddRect(p0, p1, IM_COL32(255, 255, 255, 255));
                ImGui::SameLine();
            }

            ImGui::PushItemWidth(ImGui::CalcTextSize(uart_options_sublabels[k][*curr_options_sel[k]]).x + 2 * style.FramePadding.x);
#define POP_COLOR if(need_pop) {ImGui::PopStyleColor(); need_pop = false;}
            
            ImU32 label_col = IM_COL32(255,255,255,255);

            bool need_pop = false;
            if(k==1 && !parity_check) {
                label_col = IM_COL32(255,0,0,255);
                ImGui::PushStyleColor(ImGuiCol_Text, label_col);
                need_pop = true;
            }
            if(ImGui::BeginCombo("##uart_option_combo", uart_options_sublabels[k][*curr_options_sel[k]], ImGuiComboFlags_NoArrowButton)) {
                POP_COLOR
                ImGui::Selectable(uart_options_headers[k], false, ImGuiSelectableFlags_Disabled);
                for(int n=0; n < sublabels_counts[k]; n++) {
                    if(ImGui::Selectable(uart_options_sublabels[k][n], *curr_options_sel[k]==n)) {
                        *curr_options_sel[k]=n;
                    }
                }
                ImGui::EndCombo();
            }
            POP_COLOR
            p0 = ImGui::GetItemRectMin() + style.FramePadding;
            p1 = ImGui::GetItemRectMax() - style.FramePadding;
            draw_list = ImGui::GetWindowDrawList();
            draw_list->AddLine(ImVec2(p0.x,p1.y), p1, label_col);
            ImGui::PopID();
            ImGui::SameLine();
        }
        ImGui::PopStyleVar();
        ImGui::NewLine();
        ImGui::PopStyleColor();
    }

    ImGui::PopID(); //ch
    return return_val;
}

void logicDecodeUI::print_stream(int id, const char * text, bool *at_bottom, float window_content_width, float ch_console_height)
{
    ImGui::PushID(id);
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, style.FramePadding);
    if (ImGui::BeginChild("console",ImVec2(window_content_width, ch_console_height ), ImGuiChildFlags_AlwaysUseWindowPadding)) {
        ImGui::TextWrapped("%s", text);
        ImGuiContext& g = *ImGui::GetCurrentContext();
        ImGuiWindow* window = g.CurrentWindow;

        ImVec2 mouse_delta = ImGui::GetIO().MouseDelta;
        bool scrolling = ImGui::ScrollWhenDraggingAnywhere(ImVec2(0.0f, -mouse_delta.y), ImGuiMouseButton_Left);
        if(!scrolling && *at_bottom){
            ImGui::SetScrollY(window, ImGui::GetScrollMaxY());
        }
        if (ImGui::GetScrollMaxY() == window->Scroll.y)
            *at_bottom=true;
        else
            *at_bottom=false;

    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopID();
}

float logicDecodeUI::get_grabber_height()
{
    ImGuiStyle& style = ImGui::GetStyle();
    return 2 * style.ItemSpacing.y + 2 * style.FramePadding.y + ImGui::GetFontSize();
}

void logicDecodeUI::draw_console(float window_content_width)
{
    ImGuiStyle& style = ImGui::GetStyle();
    bool parity_check;
    float grabber_height = get_grabber_height();
    float y_avail = ImGui::GetContentRegionAvail().y;
    if(!state->decode.i2c) {
        for(int i: {0,1}) {
            if(!state->decode.uart[i].on)
                ch_console_height[i] = 0.f;
            else if(ch_console_height[i] == 0.f) // switched on here or in another layout
                ch_console_height[i] = init_console_height_per_ch - grabber_height;
        }
        for(int i:{1,0}) {
            if(state->decode.uart[i].on) {
                float clamped_console_height = fmin(ch_console_height[i], y_avail - ch_console_height[(i+1)%2] - grabber_height * (1 + state->decode.uart[(i+1)%2].on) - style.ItemSpacing.y);
                clamped_console_height = fmax(clamped_console_height, 2 * grabber_height);
                grabber2_backlog += ch_console_height[i] - clamped_console_height; // note: the grabber is only ever changing one of the console heights, so grabber2_backlog will only ever be incremented for one of the consoles
                ch_console_height[i] = clamped_console_height;
            } 
        }
        if(state->decode.uart[0].on)
        {
            print_stream(1,librador_get_uart_string(1, &parity_check), &uart_ch_console_at_bottom[0], window_content_width, ch_console_height[0]);
        }
        float next_ch1_height = ch_console_height[1];
        if(state->decode.uart[0].on && state->decode.uart[1].on)
        {
            float console_sep_delta = draw_grabber(grabber_height, "chA_chB_splitter", &grabber1_backlog, 1, parity_check, true);
            float clamped_console_sep_delta = fmin(console_sep_delta, (ch_console_height[1] - 2 * grabber_height));
            clamped_console_sep_delta = fmax(clamped_console_sep_delta, -(ch_console_height[0] - 2 * grabber_height));
            next_ch1_height -= clamped_console_sep_delta;
            ch_console_height[0] += clamped_console_sep_delta;
            grabber1_backlog += console_sep_delta - clamped_console_sep_delta;
        }
        if(state->decode.uart[1].on)
        {
            print_stream(2, librador_get_uart_string(2, &parity_check), &uart_ch_console_at_bottom[1], window_content_width, ch_console_height[1]);
            ch_console_height[1] = next_ch1_height;
        }
    } else {
        ch_console_height[1] = 0.f;
        if(ch_console_height[0] == 0.f)
            ch_console_height[0] = init_console_height_per_ch - grabber_height;
        float clamped_console_height = fmin(ch_console_height[0], y_avail - grabber_height - style.ItemSpacing.y);
        clamped_console_height = fmax(clamped_console_height, 2 * grabber_height);
        grabber2_backlog += ch_console_height[0] - clamped_console_height;
        ch_console_height[0] = clamped_console_height;
        print_stream(3, librador_get_i2c_string(), &i2c_console_at_bottom, window_content_width, ch_console_height[0]);
    }
    float console_height_delta = draw_grabber(grabber_height, "plot_console_splitter", &grabber2_backlog, state->decode.uart[1].on ? 2 : 1, parity_check, !state->decode.i2c);
    if(state->decode.uart[1].on) {
        ch_console_height[1] += console_height_delta;
    } else if (state->decode.uart[0].on || state->decode.i2c) {
        ch_console_height[0] += console_height_delta;
    }
}

bool logicDecodeUI::decoding_on()
{
    return state->decode.uart[0].on || state->decode.uart[1].on || state->decode.i2c;
}

void logicDecodeUI::draw(float width_pixels, inputsUI* inputs_ui)
{
    ImGuiStyle& style = ImGui::GetStyle();
    float grabber_height = get_grabber_height();
    ImGui::BeginGroup();
    standard_header(width_pixels);
    if(!is_expanded)
    {
        ImGui::EndGroup();
        return;
    }

    bool logic_enable[2];
    if(inputs_ui->scopelogic_mode()) {
        logic_enable[0] = false;
        logic_enable[1] = true;
    } else {
        memcpy(logic_enable, inputs_ui->logic_enable, 2 * sizeof(bool));
    }
    bool uart_allowed = logic_enable[0] || logic_enable[1];
    bool i2c_allowed = logic_enable[0] && logic_enable[1] && !state->decode.uart[0].on && !state->decode.uart[1].on;


    ImGui::BeginDisabled(!(logic_enable[0] || logic_enable[1])); //covers nearly entire fn.

    const char * labels[2] = {"UART", "I2C"};

    bool open_ch_serial_settings = false;
    char chAB[2] = {'1', '2'}; // canonical CH1/CH2 naming

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0.f,0.f});
    ImGui::Dummy(ImVec2(width_pixels,0.f));
    ImGui::PopStyleVar();
    if(ImGui::BeginTable("logic_decode_table", 2, ImGuiTableFlags_SizingStretchProp|ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_RowBg, ImVec2(width_pixels,0.f)))
    {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.75f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 0.25f);
        ImGui::TableNextRow();
        for(const char * protocol_label : {"UART","I2C"})
        {
            ImGui::TableNextColumn();
            ImGui::SetCursorScreenPos(center_text(ImGui::GetColumnWidth() + 2*style.CellPadding.x, ImGui::CalcTextSize(protocol_label).x,style));
            ImGui::Text("%s", protocol_label);
        }
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::SetCursorScreenPos(center_text(ImGui::GetColumnWidth() + 2*style.CellPadding.x, ImGui::CalcTextSize("CH 1CH 2").x + style.ItemSpacing.x + 4 * style.FramePadding.x, style));
        for (int ch: {1,2})
        {
            ImGui::BeginDisabled(!logic_enable[ch-1] || state->decode.i2c);
            char buf[20];
            sprintf(buf,"CH %c##serial_decode",chAB[ch-1]);
            bool need_pop = false;
            if(state->decode.uart[ch-1].on) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetColorU32(ImGuiCol_ButtonHovered));
                need_pop = true;
            }
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetColorU32(ImGuiCol_Button));
            if(ImGui::Button(buf)) {
                state->decode.uart[ch-1].on = !state->decode.uart[ch-1].on;
            }
            ImGui::PopStyleColor();
            if(need_pop) {
                ImGui::PopStyleColor();
            }
            ImGui::EndDisabled(); 
            ImGui::SameLine();
        }
        ImGui::TableNextColumn();
        
        ImGui::SetCursorScreenPos(center_text(ImGui::GetColumnWidth() + 2*style.CellPadding.x, CHECKBOX_SIZE, style));

        ImGui::BeginDisabled(!i2c_allowed);
        ImGui::custom_Checkbox("##I2C", &state->decode.i2c);
        ImGui::EndDisabled();
        ImGui::EndTable();
    }

    ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + ImVec2(0.f,style.FramePadding.y - style.ItemSpacing.y));
    ImGui::Dummy({0.f,0.f}); // prevents issue with this draw() command affecting the vertical alignment of whatever ui element comes after it
    ImGui::EndGroup();

    ImGui::EndDisabled(); //!logic_enable[0] && !logic_enable[1]);
}

int logicDecodeUI::get_height()
{
    ImGuiStyle& style = ImGui::GetStyle();
    int calc_height = 2 * style.ItemSpacing.y + ImGui::GetFontSize() + \
                      style.FramePadding.y + ImGui::GetFontSize() + style.ItemSpacing.y + \
                      2 * style.FramePadding.y + ImGui::GetFontSize() + 2 * style.ItemSpacing.y;
    return calc_height;
//                       3 * style.FramePadding.y + ImGui::GetFontSize() + // for i2c checkbox
}
