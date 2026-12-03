#include "ui/StatusScreen.h"

#include <imgui.h>

#include <algorithm>

#include "util/Strings.h"

namespace pv::ui {

void DrawStatusScreen(const PipelineStatus& status)
{
    const char* title = "PassView";
    switch (status.state) {
    case PipelineState::Searching: title = "Recherche de la carte…"; break;
    case PipelineState::Opening: title = "Connexion à la carte…"; break;
    case PipelineState::NoSignal: title = "Pas de signal"; break;
    case PipelineState::DeviceBusy: title = "Carte indisponible"; break;
    case PipelineState::Error: title = "Problème avec la carte"; break;
    case PipelineState::Streaming: title = "En attente de l'image…"; break;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float width = std::min(vp->WorkSize.x * 0.8f, 560.0f * ImGui::GetStyle().FontScaleDpi);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
        ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.0f);
    ImGui::Begin("##status", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs);

    auto centered = [&](const char* text, ImVec4 color, float scale) {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * scale);
        const float tw = ImGui::CalcTextSize(text, nullptr, false, width).x;
        ImGui::SetCursorPosX((width - tw) * 0.5f);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::PushTextWrapPos(width);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    };

    centered(title, ImVec4(1, 1, 1, 1), 1.6f);
    ImGui::Dummy(ImVec2(0, 8));
    if (!status.deviceName.empty()) {
        centered(Utf8(status.deviceName).c_str(), ImVec4(0.486f, 0.361f, 1.0f, 1.0f), 1.0f); // #7C5CFF
        ImGui::Dummy(ImVec2(0, 4));
    }
    if (!status.message.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.78f, 0.80f, 0.86f, 1.0f));
        ImGui::PushTextWrapPos(width);
        ImGui::TextWrapped("%s", status.message.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

} // namespace pv::ui
