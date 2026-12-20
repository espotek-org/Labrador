#include "app/RateBetaPopup.h"

#include "app/App.h"
#include "app/RateTier.h"
#include "imgui.h"
#include "instruments/UIComponents.hpp"
#include "instruments/util.h"

#include <algorithm>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if !TARGET_OS_IPHONE
#define LABRADOR_RATE_BETA_MACOS_NOTE 1
#endif
#endif

namespace
{
constexpr const char* kPopupTitle = "1 MSa/s Beta Sample Rate###RateBetaPopup";

bool g_open_requested = false;

bool DrawPrimaryButton(const char* label, const ImVec2& size)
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
} // namespace

void openRateBetaPopup()
{
    g_open_requested = true;
}

void drawRateBetaPopup(App& app)
{
    static bool s_opened = false;

    const bool should_show
        = app.rateBetaPopupPending() && app.state().rate_tier != RateTier::Tier1000;
    if ((should_show || g_open_requested) && !s_opened
        && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
    {
        ImGui::OpenPopup(kPopupTitle);
        s_opened = true;
        g_open_requested = false;
    }

    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float margin = ScaledPx(16.0f);
    const float width = std::min(ScaledPx(500.0f), std::max(240.0f, disp.x - 2.0f * margin));
    const float max_h = std::max(200.0f, disp.y - 2.0f * margin);
    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();

    ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, max_h));

    bool open = true;
    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize
        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse;

    if (ImGui::BeginPopupModal(kPopupTitle, &open, flags))
    {
        ImGui::TextWrapped(
            "This version adds a new 1 MSa/s beta sample rate that runs CH1 alone at "
            "1 MSa/s and two channels at 500 kSa/s each, up from 750 kSa/s and 375 kSa/s.");

        ImGui::Spacing();
        ImGui::TextWrapped(
            "Please give it a try, and feel free to switch back anytime from the Sample "
            "rate menu if you prefer the standard 750 kSa/s mode. If anything misbehaves, "
            "you can send a report straight from Help > Report a problem with the "
            "diagnostics attached automatically.");

#ifdef LABRADOR_RATE_BETA_MACOS_NOTE
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
        ImGui::TextWrapped(
            "macOS note: Plug your Labrador straight into your computer rather than "
            "through a USB hub or dock when using the 1 MSa/s beta mode, since a hub "
            "can drop data at that rate.");
        ImGui::PopStyleColor();
#endif

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        const char* try_label = "Try 1 MSa/s (beta)";
        const char* stay_label = (app.state().rate_tier == RateTier::Tier500)
            ? "Stay on 500 kSa/s"
            : "Stay on 750 kSa/s";

        const ImGuiStyle& style = ImGui::GetStyle();
        const float btn_h = std::max(ImGui::GetFrameHeight(), ScaledPx(34.0f));
        const float pad_x = std::max(style.FramePadding.x * 2.0f, ScaledPx(20.0f));
        const float try_w = ImGui::CalcTextSize(try_label).x + pad_x;
        const float stay_w = ImGui::CalcTextSize(stay_label).x + pad_x;
        const float avail_w = ImGui::GetContentRegionAvail().x;

        bool close_now = false;
        if (try_w + stay_w + style.ItemSpacing.x <= avail_w)
        {
            if (DrawPrimaryButton(try_label, ImVec2(try_w, btn_h)))
            {
                app.state().rate_tier = RateTier::Tier1000;
                close_now = true;
            }
            ImGui::SameLine();
            if (ImGui::Button(stay_label, ImVec2(stay_w, btn_h)))
            {
                close_now = true;
            }
        }
        else
        {
            if (DrawPrimaryButton(try_label, ImVec2(-FLT_MIN, btn_h)))
            {
                app.state().rate_tier = RateTier::Tier1000;
                close_now = true;
            }
            if (ImGui::Button(stay_label, ImVec2(-FLT_MIN, btn_h)))
            {
                close_now = true;
            }
        }

        if (!open || ImGui::IsKeyPressed(ImGuiKey_Escape))
            close_now = true;

        if (close_now)
        {
            app.markRateBetaPopupShown();
            s_opened = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
    else if (s_opened)
    {
        // Closed externally (e.g. PopupCloseAll); still mark as shown once only.
        app.markRateBetaPopupShown();
        s_opened = false;
    }
}
