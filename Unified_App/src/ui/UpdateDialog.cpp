#include "ui/UpdateDialog.h"

#include "app/App.h"
#include "imgui.h"
#include "instruments/UIComponents.hpp"
#include "instruments/util.h"
#include "librador.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cfloat>
#include <string>

using update::Phase;

namespace
{

constexpr const char* kDialogTitle = "Labrador update###UpdateDialog";
constexpr const char* kDownloadPage = "https://github.com/espotek-org/Labrador/releases/latest";

bool g_open_requested = false;
// What the dialog has shown, so that it doesn't open for it again once closed.
std::string g_shown_build;
bool g_shown_failure = false;

// Whether the dialog should open without being asked: a newer build was found,
// or an install failed while it was closed (or, on Windows, after the last
// session ended).
bool hasNews(const update::Status& st)
{
    return (st.phase == Phase::Available && st.commit != g_shown_build)
        || (st.phase == Phase::Failed && st.install_failed && !g_shown_failure);
}

} // namespace

void openUpdateDialog(App& app)
{
    app.updater().check();
    g_open_requested = true;
}

void drawUpdateDialog(App& app)
{
    const update::Status st = app.updater().status();
    // Another dialog keeps the screen; this one opens when that has closed.
    if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) && (g_open_requested || hasNews(st)))
    {
        g_open_requested = false;
        ImGui::OpenPopup(kDialogTitle);
    }

    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float margin = ScaledPx(16.0f);
    const float width = std::min(ScaledPx(460.0f), std::max(240.0f, disp.x - 2.0f * margin));
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, std::max(200.0f, disp.y - 2.0f * margin)));
    if (!ImGui::BeginPopupModal(kDialogTitle, nullptr,
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse))
        return;

    if (st.phase == Phase::Available)
        g_shown_build = st.commit;
    g_shown_failure = st.phase == Phase::Failed;

    const ImGuiStyle& style = ImGui::GetStyle();
    const float btn_h = std::max(ImGui::GetFrameHeight(), ScaledPx(34.0f));
    // Buttons share the width equally, so that long labels fit at every text size.
    const auto button = [&](const char* label, int of) {
        const float w = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x * (of - 1)) / of;
        return ImGui::Button(label, ImVec2(w, btn_h));
    };
    bool close = false;

    switch (st.phase)
    {
    case Phase::Disabled: // the menu doesn't offer it then
        close = true;
        break;

    case Phase::Checking:
        ImGui::TextWrapped("Looking for a newer version...");
        ImGui::Spacing();
        close = button("Close", 1);
        break;

    case Phase::UpToDate:
        ImGui::TextWrapped("You have the newest version of Labrador (%s).", LABRADOR_VERSION);
        ImGui::Spacing();
        close = button("Close", 1);
        break;

    case Phase::Available:
    {
        ImGui::TextWrapped("Labrador %s is ready to install. You have %s.", st.version.c_str(), LABRADOR_VERSION);
        ImGui::Spacing();
        ImGui::TextWrapped("Labrador will close, update itself and open again. Anything being recorded stops.");
#if defined(_WIN32)
        ImGui::TextWrapped("Windows will ask you to allow it.");
#elif defined(__linux__)
        if (!librador_on_chromebook()) // its Linux has no password
            ImGui::TextWrapped("You may be asked for your password.");
#endif
        ImGui::Spacing();
        const bool busy = app.isFlashing() || app.isRecovering();
        ImGui::BeginDisabled(busy);
        const bool install = button("Update now", 2);
        ImGui::EndDisabled();
        if (busy)
            ImGui::SetItemTooltip("Available once the board's firmware update has finished.");
        ImGui::SameLine();
        close = button("Later", 1);
        if (install)
            app.updater().install();
        break;
    }

    case Phase::Downloading:
        ImGui::TextWrapped("Downloading Labrador %s... %.1f MB", st.version.c_str(), st.bytes / 1e6);
        ImGui::Spacing();
        close = button("Hide", 1);
        break;

    case Phase::Installing:
        ImGui::TextWrapped("Installing Labrador %s...", st.version.c_str());
        break;

    case Phase::Restarting:
        ImGui::TextWrapped("Restarting Labrador...");
        break;

    case Phase::Failed:
        ImGui::TextWrapped(st.install_failed ? "The update was not installed." : "Could not look for updates.");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, constants::GRAY_TEXT);
        // Errors are written to follow "The update was not installed: ".
        ImGui::TextWrapped("%c%s.", st.error.empty() ? ' ' : (char)SDL_toupper(st.error[0]),
            st.error.empty() ? "" : st.error.c_str() + 1);
        ImGui::PopStyleColor();
        ImGui::Spacing();
        if (button("Try again", 2))
            app.updater().check();
        ImGui::SameLine();
        if (button("Download page", 1))
            SDL_OpenURL(kDownloadPage);
        close = button("Close", 1);
        break;
    }

    if (close || (ImGui::IsKeyPressed(ImGuiKey_Escape) && st.phase != Phase::Installing && st.phase != Phase::Restarting))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
