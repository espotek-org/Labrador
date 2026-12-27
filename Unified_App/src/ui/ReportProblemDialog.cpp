#include "ui/ReportProblemDialog.h"

#include "app/App.h"
#include "app/IssueReport.h"
#include "imgui.h"
#include "instruments/UIComponents.hpp"
#include "instruments/util.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
constexpr const char* kDialogTitle = "Report a problem###ReportProblemDialog";

bool g_open_requested = false;
bool g_hidden = false; // while a report was being sent; it comes back with the result
char g_description[4096] = "";
char g_contact[256] = "";
bool g_include_buffers = true;
double g_copied_until_s = -1.0;

bool HasNonWhitespace(const char* text)
{
    for (const char* p = text; *p != '\0'; ++p)
    {
        if (!std::isspace(static_cast<unsigned char>(*p)))
            return true;
    }
    return false;
}

bool DrawAccentButton(const char* label, const ImVec2& size)
{
    const ThemeSpec& th = CurrentTheme();
    if (th.retro)
    {
        auto L = [&th](float a) { return ImVec4(th.line.x, th.line.y, th.line.z, a); };
        ImGui::PushStyleColor(ImGuiCol_Button, L(0.85f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, L(1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, L(0.70f));
        ImGui::PushStyleColor(ImGuiCol_Text, th.bg);
        const bool clicked = ImGui::Button(label, size);
        ImGui::PopStyleColor(4);
        return clicked;
    }

    const ImVec4 base = th.light ? ImVec4(0.10f, 0.45f, 0.22f, 1.0f)
                                 : ImVec4(0.14f, 0.50f, 0.24f, 1.0f);
    const ImVec4 hovered(std::min(base.x * 1.2f, 1.0f), std::min(base.y * 1.2f, 1.0f),
        std::min(base.z * 1.2f, 1.0f), 1.0f);
    const ImVec4 active(base.x * 0.85f, base.y * 0.85f, base.z * 0.85f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, base);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, active);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    const bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return clicked;
}

ImVec4 ErrorTextColor()
{
    const ThemeSpec& th = CurrentTheme();
    if (th.retro)
        return th.line;
    return th.light ? ImVec4(0.75f, 0.10f, 0.10f, 1.0f) : ImVec4(0.95f, 0.30f, 0.30f, 1.0f);
}

void DrawIndeterminateBar(float height)
{
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + w, p0.y + height);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float rounding = ImGui::GetStyle().FrameRounding;

    dl->AddRectFilled(p0, p1, ImGui::GetColorU32(ImGuiCol_FrameBg), rounding);

    const float phase = static_cast<float>(std::fmod(ImGui::GetTime() * 0.75, 1.0));
    const float bar_w = w * 0.30f;
    const float x_start = p0.x + (w - bar_w) * (0.5f - 0.5f * std::cos(phase * 6.2831853f));
    const ThemeSpec& th = CurrentTheme();
    const ImU32 fill_col = th.retro
        ? ImGui::ColorConvertFloat4ToU32(th.line)
        : ImGui::GetColorU32(ImGuiCol_PlotHistogram);
    dl->AddRectFilled(
        ImVec2(x_start, p0.y), ImVec2(x_start + bar_w, p1.y), fill_col, rounding);
    dl->AddRect(p0, p1, ImGui::GetColorU32(ImGuiCol_Border), rounding);

    ImGui::Dummy(ImVec2(w, height));
}
} // namespace

void openReportProblemDialog()
{
    g_open_requested = true;
}

void drawReportProblemDialog(App& app)
{
    // Testing hook (mirrors LABRADOR_TOUCH_VIEW / LABRADOR_LAYOUT): opens the
    // dialog on launch for headless screenshot checks.
    static bool s_env_checked = false;
    if (!s_env_checked)
    {
        s_env_checked = true;
        if (SDL_getenv("LABRADOR_OPEN_REPORT_DIALOG") != nullptr)
            g_open_requested = true;
    }

    IssueReporter& reporter = app.issueReporter();
    const IssueReporter::State state = reporter.state();
    const bool in_flight
        = (state == IssueReporter::State::Collecting || state == IssueReporter::State::Sending);

    // Another dialog keeps the screen; this one opens when that has closed.
    if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)
        && (g_open_requested || (g_hidden && !in_flight)))
    {
        g_open_requested = false;
        g_hidden = false;
        ImGui::OpenPopup(kDialogTitle);
    }

    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const bool compact_h = disp.y < 560.0f;
    const float margin = compact_h ? ScaledPx(10.0f) : ScaledPx(16.0f);
    const float width = std::min(ScaledPx(540.0f), std::max(260.0f, disp.x - 2.0f * margin));
    const float max_h = std::max(220.0f, disp.y - 2.0f * margin);
    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();

    ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, max_h));

    bool open = true;
    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize
        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse;

    if (!ImGui::BeginPopupModal(kDialogTitle, in_flight ? nullptr : &open, flags))
        return;

    const ImGuiStyle& style = ImGui::GetStyle();
    const float btn_h
        = std::max(ImGui::GetFrameHeight(), ScaledPx(compact_h ? 30.0f : 34.0f));
    const float pad_x = std::max(style.FramePadding.x * 2.0f, ScaledPx(20.0f));
    const float avail_w = ImGui::GetContentRegionAvail().x;
    bool close_now = false;

    switch (state)
    {
    case IssueReporter::State::Idle:
    {
        ImGui::TextWrapped(
            "Describe what went wrong and what you were doing when it happened:");
        const float desc_h = compact_h ? ScaledPx(56.0f) : ScaledPx(110.0f);
        ImGui::InputTextMultiline("##report_description", g_description, sizeof(g_description),
            ImVec2(-FLT_MIN, desc_h), ImGuiInputTextFlags_WordWrap);

        if (!compact_h)
            ImGui::Spacing();
        if (compact_h && avail_w >= ScaledPx(400.0f))
        {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Contact email (optional)");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##report_contact", "Only if you would like a reply",
                g_contact, sizeof(g_contact));
        }
        else
        {
            ImGui::TextUnformatted("Contact email (optional)");
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##report_contact", "Only if you would like a reply",
                g_contact, sizeof(g_contact));
        }

        if (!compact_h)
            ImGui::Spacing();
        ImGui::Checkbox("Include the last half second of scope samples", &g_include_buffers);

        if (!compact_h)
            ImGui::Spacing();
        ImGui::Separator();
        if (!compact_h)
            ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
        ImGui::TextUnformatted("What will be sent:");
        const std::vector<std::string> items
            = IssueReporter::contentsSummary(g_include_buffers);
        for (const std::string& item : items)
        {
            ImGui::Bullet();
            ImGui::TextWrapped("%s", item.c_str());
        }
        ImGui::PopStyleColor();

        const bool can_send = HasNonWhitespace(g_description);
        if (!can_send && !compact_h)
        {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
            ImGui::TextWrapped("Enter a brief description above to enable sending.");
            ImGui::PopStyleColor();
        }

        if (!compact_h)
            ImGui::Spacing();
        ImGui::Separator();
        if (!compact_h)
            ImGui::Spacing();

        const char* send_label = "Send report";
        const char* cancel_label = "Cancel";
        const float send_w = ImGui::CalcTextSize(send_label).x + pad_x;
        const float cancel_w = ImGui::CalcTextSize(cancel_label).x + pad_x;

        if (send_w + cancel_w + style.ItemSpacing.x <= avail_w)
        {
            ImGui::BeginDisabled(!can_send);
            if (DrawAccentButton(send_label, ImVec2(send_w, btn_h)))
                reporter.submit(g_description, g_contact, g_include_buffers);
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button(cancel_label, ImVec2(cancel_w, btn_h)))
                close_now = true;
            if (!can_send && compact_h)
            {
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
                ImGui::TextUnformatted("Enter a description to send.");
                ImGui::PopStyleColor();
            }
        }
        else
        {
            ImGui::BeginDisabled(!can_send);
            if (DrawAccentButton(send_label, ImVec2(-FLT_MIN, btn_h)))
                reporter.submit(g_description, g_contact, g_include_buffers);
            ImGui::EndDisabled();
            if (ImGui::Button(cancel_label, ImVec2(-FLT_MIN, btn_h)))
                close_now = true;
        }
        break;
    }

    case IssueReporter::State::Collecting:
        ImGui::TextWrapped("Collecting diagnostics...");
        ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
        ImGui::TextWrapped("Gathering app, USB, and stream details before uploading.");
        ImGui::PopStyleColor();
        ImGui::Spacing();
        DrawIndeterminateBar(ScaledPx(10.0f));
        ImGui::Spacing();
        // A slow connection can take two minutes to give up.
        g_hidden = close_now = ImGui::Button("Hide", ImVec2(ImGui::CalcTextSize("Hide").x + pad_x, btn_h));
        break;

    case IssueReporter::State::Sending:
        ImGui::TextWrapped("Sending report...");
        ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
        ImGui::TextWrapped("Uploading your report and diagnostics to EspoTek.");
        ImGui::PopStyleColor();
        ImGui::Spacing();
        DrawIndeterminateBar(ScaledPx(10.0f));
        ImGui::Spacing();
        // A slow connection can take two minutes to give up.
        g_hidden = close_now = ImGui::Button("Hide", ImVec2(ImGui::CalcTextSize("Hide").x + pad_x, btn_h));
        break;

    case IssueReporter::State::Sent:
    {
        ImGui::TextWrapped(
            "Your report has been sent, thank you for helping improve Labrador.");
        ImGui::Spacing();

        const std::string id = reporter.reportId();
        if (!id.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
            ImGui::TextWrapped("Reference ID (quote this if you contact support):");
            ImGui::PopStyleColor();

            char id_buf[128];
            snprintf(id_buf, sizeof(id_buf), "%s", id.c_str());

            const char* copy_label
                = (ImGui::GetTime() < g_copied_until_s) ? "Copied" : "Copy ID";
            const float copy_w = ImGui::CalcTextSize("Copy ID").x + pad_x;
            const float input_w = avail_w - copy_w - style.ItemSpacing.x;

            if (input_w >= ScaledPx(120.0f))
            {
                ImGui::SetNextItemWidth(input_w);
                ImGui::InputText("##report_id", id_buf, sizeof(id_buf),
                    ImGuiInputTextFlags_ReadOnly);
                ImGui::SameLine();
                if (ImGui::Button(copy_label, ImVec2(copy_w, 0.0f)))
                {
                    ImGui::SetClipboardText(id.c_str());
                    g_copied_until_s = ImGui::GetTime() + 2.0;
                }
            }
            else
            {
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImGui::InputText("##report_id", id_buf, sizeof(id_buf),
                    ImGuiInputTextFlags_ReadOnly);
                if (ImGui::Button(copy_label, ImVec2(-FLT_MIN, btn_h)))
                {
                    ImGui::SetClipboardText(id.c_str());
                    g_copied_until_s = ImGui::GetTime() + 2.0;
                }
            }
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const float close_w = ImGui::CalcTextSize("Close").x + pad_x;
        if (ImGui::Button("Close", ImVec2(std::min(close_w, avail_w), btn_h)))
        {
            g_description[0] = '\0';
            g_copied_until_s = -1.0;
            reporter.reset();
            close_now = true;
        }
        break;
    }

    case IssueReporter::State::Failed:
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ErrorTextColor());
        ImGui::TextWrapped("The problem report could not be sent.");
        ImGui::PopStyleColor();

        const std::string err = reporter.error();
        if (!err.empty())
        {
            ImGui::Spacing();
            ImGui::TextWrapped("%s", err.c_str());
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const char* retry_label = "Try again";
        const char* close_label = "Close";
        const float retry_w = ImGui::CalcTextSize(retry_label).x + pad_x;
        const float close_w = ImGui::CalcTextSize(close_label).x + pad_x;

        if (retry_w + close_w + style.ItemSpacing.x <= avail_w)
        {
            if (DrawAccentButton(retry_label, ImVec2(retry_w, btn_h)))
                reporter.reset();
            ImGui::SameLine();
            if (ImGui::Button(close_label, ImVec2(close_w, btn_h)))
            {
                reporter.reset();
                close_now = true;
            }
        }
        else
        {
            if (DrawAccentButton(retry_label, ImVec2(-FLT_MIN, btn_h)))
                reporter.reset();
            if (ImGui::Button(close_label, ImVec2(-FLT_MIN, btn_h)))
            {
                reporter.reset();
                close_now = true;
            }
        }
        break;
    }
    }

    if (!in_flight && (!open || ImGui::IsKeyPressed(ImGuiKey_Escape)))
    {
        if (state == IssueReporter::State::Sent)
        {
            g_description[0] = '\0';
            g_copied_until_s = -1.0;
            reporter.reset();
        }
        else if (state == IssueReporter::State::Failed)
        {
            reporter.reset();
        }
        close_now = true;
    }

    if (close_now)
        ImGui::CloseCurrentPopup();

    ImGui::EndPopup();
}
