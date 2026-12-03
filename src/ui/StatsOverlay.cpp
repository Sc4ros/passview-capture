#include "ui/StatsOverlay.h"

#include <imgui.h>

#include <algorithm>
#include <cstdarg>
#include <utility>

#include "util/Strings.h"
#include "util/Time.h"

namespace pv::ui {
namespace {

constexpr size_t kWindow = 120; // ~2 s at 60 fps
const ImVec4 kAccent(0.486f, 0.361f, 1.0f, 1.0f); // #7C5CFF
const ImVec4 kGood(0.36f, 0.85f, 0.55f, 1.0f);
const ImVec4 kWarn(1.0f, 0.75f, 0.30f, 1.0f);
const ImVec4 kBad(1.0f, 0.40f, 0.40f, 1.0f);
const ImVec4 kDim(0.62f, 0.65f, 0.72f, 1.0f);

ImVec4 LatencyColor(double ms) { return ms <= 4.0 ? kGood : ms <= 16.7 ? kWarn : kBad; }

void Row(const char* label, const char* fmt, ...)
{
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextColored(kDim, "%s", label);
    ImGui::TableSetColumnIndex(1);
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
}

void StatRow(const char* label, const StatSummary& s, bool colorize)
{
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextColored(kDim, "%s", label);
    ImGui::TableSetColumnIndex(1);
    if (s.max <= 0.0) {
        ImGui::TextColored(kDim, "—");
        return;
    }
    const ImVec4 c = colorize ? LatencyColor(s.avg) : ImVec4(1, 1, 1, 1);
    ImGui::TextColored(c, "%.2f ms", s.avg);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "p99 %.2f · max %.2f", s.p99, s.max);
}

} // namespace

void StatsOverlay::UpdateRates(const OverlayInputs& in)
{
    const int64_t now = time::Now();
    presentedTotal_ = in.presentedFrames;
    if (rateT0_ == 0) {
        rateT0_ = now;
        rateCaptured0_ = in.capturedFrames;
        ratePresented0_ = presentedTotal_;
        return;
    }
    const double dt = time::ToMs(now - rateT0_) / 1000.0;
    if (dt >= 0.5) {
        captureFps_ = static_cast<double>(in.capturedFrames - rateCaptured0_) / dt;
        presentFps_ = static_cast<double>(presentedTotal_ - ratePresented0_) / dt;
        rateT0_ = now;
        rateCaptured0_ = in.capturedFrames;
        ratePresented0_ = presentedTotal_;
    }
}

void StatsOverlay::Draw(const OverlayInputs& in)
{
    UpdateRates(in);
    const LatencyStats& st = *in.stats;
    const PipelineStatus& ps = *in.status;

    const float pad = 14.0f * ImGui::GetStyle().FontScaleDpi;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + pad), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.82f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
    ImGui::Begin("##stats", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove);

    ImGui::TextColored(kAccent, "PassView");
    ImGui::SameLine();
    ImGui::TextColored(kDim, "mesures  (F3)");
    ImGui::Separator();

    const StatSummary added = st.ArrivalToPresent(kWindow);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.5f);
    if (added.max > 0) ImGui::TextColored(LatencyColor(added.avg), "+%.2f ms", added.avg);
    else ImGui::TextColored(kDim, "+— ms");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kDim, "ajoutés par PassView (arrivée → affichage)");

    if (ImGui::BeginTable("##t", 2, ImGuiTableFlags_SizingFixedFit)) {
        Row("Source", "%s", ps.deviceName.empty() ? "—" : Utf8(ps.deviceName).c_str());
        Row("Mode", "%s", ps.mode.width ? ps.mode.Describe().c_str() : "—");
        Row("Décodeur", "%s", ps.decoder.empty() ? "—" : ps.decoder.c_str());
        Row("État", "%s", ToString(ps.state));
        Row("Capture", "%.2f fps", captureFps_);
        Row("Affichage", "%.2f fps", presentFps_);
        StatRow("Total PassView", added, true);
        StatRow("  dont décodage", st.ArrivalToDecoded(kWindow), false);
        StatRow("  dont upload + rendu", st.DecodedToPresent(kWindow), false);
        StatRow("Temps GPU", st.Gpu(kWindow), false);
        StatRow("Carte → PassView", st.DeviceToArrival(kWindow), false); // includes the USB transfer of the frame
        StatRow("Intervalle", st.PresentInterval(kWindow), false);
        Row("Images perdues", "%llu  (illisibles : %llu)", static_cast<unsigned long long>(in.droppedFrames),
            static_cast<unsigned long long>(in.corruptFrames));
        if (in.frameGen == 2 && in.frameGenRife)
            Row("Images générées", "Qualité IA (RIFE) : %llu (+2 images de latence)", static_cast<unsigned long long>(in.generatedFrames));
        else if (in.frameGen == 2)
            Row("Images générées", "Rapide : %llu (+1 image de latence)", static_cast<unsigned long long>(in.generatedFrames));
        else
            Row("Images générées", "%s", in.frameGen == 1 ? "en veille (jeu à plus de 30 i/s ou image fixe)" : "désactivées");
        if (in.frameGen && in.frameGenQuality) {
            if (in.rifeState == 2)
                Row("RIFE", "%.1f ms par image · %llu calculées · %llu en retard", in.rifeMs,
                    static_cast<unsigned long long>(in.rifeFrames), static_cast<unsigned long long>(in.rifeLate));
            else
                Row("RIFE", "%s", in.rifeState == 1 ? "chargement…" : "indisponible (méthode Rapide utilisée)");
        }
        Row("VSync", "%s", in.vsync ? "ON (touche V)" : (in.tearingSupported ? "OFF, tearing autorisé" : "OFF (tearing non supporté)"));
        Row("Fenêtre", "%s", in.fullscreen ? "plein écran sans bordure" : "fenêtrée");
        Row("GPU", "%s", in.gpuName.c_str());
        ImGui::EndTable();
    }

    st.History(240, latency_, interval_);
    const float graphW = 360.0f * ImGui::GetStyle().FontScaleDpi;
    const float graphH = 54.0f * ImGui::GetStyle().FontScaleDpi;
    if (!latency_.empty()) {
        const float maxLat = std::max(8.0f, *std::max_element(latency_.begin(), latency_.end()) * 1.15f);
        ImGui::TextColored(kDim, "Latence ajoutée par image (0 – %.0f ms)", maxLat);
        ImGui::PushStyleColor(ImGuiCol_PlotLines, kAccent);
        ImGui::PlotLines("##lat", latency_.data(), static_cast<int>(latency_.size()), 0, nullptr, 0.0f, maxLat,
            ImVec2(graphW, graphH));
        ImGui::PopStyleColor();
        const float maxInt = std::max(40.0f, *std::max_element(interval_.begin(), interval_.end()) * 1.15f);
        ImGui::TextColored(kDim, "Temps entre deux images (0 – %.0f ms)", maxInt);
        ImGui::PlotLines("##int", interval_.data(), static_cast<int>(interval_.size()), 0, nullptr, 0.0f, maxInt,
            ImVec2(graphW, graphH));
    }

    if (ImGui::Button("Exporter CSV")) exportRequested_ = true;
    ImGui::SameLine();
    if (ImGui::Button("Réinitialiser")) resetRequested_ = true;
    if (!exportResult_.empty()) ImGui::TextColored(kDim, "%s", exportResult_.c_str());

    ImGui::End();
    ImGui::PopStyleVar(2);
}

} // namespace pv::ui
