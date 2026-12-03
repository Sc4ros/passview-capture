#include "ui/StatsOverlay.h"

#include <imgui.h>

#include <algorithm>
#include <cfloat>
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

// planned: the delay generated frames add on purpose. Only what comes on top of it is colored as a problem.
void StatRow(const char* label, const StatSummary& s, bool colorize, double planned = 0.0)
{
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextColored(kDim, "%s", label);
    ImGui::TableSetColumnIndex(1);
    if (s.max <= 0.0) {
        ImGui::TextColored(kDim, "—");
        return;
    }
    const ImVec4 c = colorize ? LatencyColor(s.avg - planned) : ImVec4(1, 1, 1, 1);
    ImGui::TextColored(c, "%.2f ms", s.avg);
    ImGui::SameLine();
    ImGui::TextColored(kDim, "p99 %.2f · max %.2f", s.p99, s.max);
}

} // namespace

void StatsOverlay::UpdateRates(const OverlayInputs& in)
{
    const int64_t now = time::Now();
    presentedTotal_ = in.presentedFrames;
    if (rateT0_ == 0 || in.generatedFrames < rateGenerated0_) {
        rateT0_ = now;
        rateCaptured0_ = in.capturedFrames;
        ratePresented0_ = presentedTotal_;
        rateGenerated0_ = in.generatedFrames;
        return;
    }
    const double dt = time::ToMs(now - rateT0_) / 1000.0;
    if (dt >= 1.0) { // a full second: real and computed pictures counted on the same footing
        captureFps_ = static_cast<double>(in.capturedFrames - rateCaptured0_) / dt;
        presentFps_ = static_cast<double>(presentedTotal_ - ratePresented0_) / dt;
        generatedFps_ = static_cast<double>(in.generatedFrames - rateGenerated0_) / dt;
        rateT0_ = now;
        rateCaptured0_ = in.capturedFrames;
        ratePresented0_ = presentedTotal_;
        rateGenerated0_ = in.generatedFrames;
    }
}

void StatsOverlay::Draw(const OverlayInputs& in)
{
    UpdateRates(in);
    const LatencyStats& st = *in.stats;
    const PipelineStatus& ps = *in.status;

    const float dpi = ImGui::GetStyle().FontScaleDpi;
    const float pad = 14.0f * dpi;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    // Never under the control bar (56 px high, 22 px from the bottom): in a short window the graphs
    // go first, and whatever still does not fit scrolls with the mouse wheel.
    const float maxHeight = std::max(120.0f * dpi, vp->WorkSize.y - pad - 86.0f * dpi);
    const float graphW = 360.0f * dpi;
    const float graphH = 54.0f * dpi;
    const float graphsBlock = 2.0f * (ImGui::GetTextLineHeightWithSpacing() + graphH + ImGui::GetStyle().ItemSpacing.y);
    if (showGraphs_ && lastHeight_ > maxHeight) showGraphs_ = false;
    else if (!showGraphs_ && lastHeight_ + graphsBlock + 8.0f * dpi <= maxHeight) showGraphs_ = true;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + pad, vp->WorkPos.y + pad), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, maxHeight));
    ImGui::SetNextWindowBgAlpha(0.94f); // readable over a busy game picture
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 14));
    ImGui::Begin("##stats", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove);

    ImGui::TextColored(kAccent, "PassView");
    ImGui::SameLine();
    ImGui::TextColored(kDim, "mesures  (F3)");
    ImGui::Separator();

    // Generated frames hold each real picture back on purpose: one frame (Rapide) or two (Qualité IA).
    const double period = captureFps_ > 1.0 ? 1000.0 / captureFps_ : 1000.0 / 60.0;
    const double planned = in.frameGen == 2 ? (in.frameGenRife ? 2.0 : 1.0) * period : 0.0;

    const StatSummary added = st.ArrivalToPresent(kWindow);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.5f);
    if (added.max > 0) ImGui::TextColored(LatencyColor(added.avg - planned), "+%.2f ms", added.avg);
    else ImGui::TextColored(kDim, "+— ms");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    if (planned > 0.0)
        ImGui::TextColored(kDim, "ajoutés par PassView, dont %.0f ms voulus\npar les images générées (%s)", planned,
            in.frameGenRife ? "Qualité IA" : "Rapide");
    else
        ImGui::TextColored(kDim, "ajoutés par PassView (arrivée → affichage)");

    if (ImGui::BeginTable("##t", 2, ImGuiTableFlags_SizingFixedFit)) {
        Row("Source", "%s", ps.deviceName.empty() ? "—" : Utf8(ps.deviceName).c_str());
        Row("Mode", "%s", ps.mode.width ? ps.mode.Describe().c_str() : "—");
        Row("Décodeur", "%s", ps.decoder.empty() ? "—" : ps.decoder.c_str());
        Row("État", "%s", ToString(ps.state));
        Row("Capture", "%.2f fps", captureFps_);
        if (in.frameGen == 2 && generatedFps_ > 0.5)
            Row("Affichage", "%.2f fps  (dont %.0f calculées)", presentFps_ + generatedFps_, generatedFps_);
        else
            Row("Affichage", "%.2f fps", presentFps_);
        StatRow("Total PassView", added, true, planned);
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
    if (showGraphs_ && !latency_.empty()) {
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

    lastHeight_ = ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y; // everything, even what is cut off
    ImGui::End();
    ImGui::PopStyleVar(2);
}

} // namespace pv::ui
