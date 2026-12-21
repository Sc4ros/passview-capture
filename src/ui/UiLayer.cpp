#include "ui/UiLayer.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <format>

#include "ui/Icons.h"
#include "util/Strings.h"
#include "util/Time.h"

namespace pv::ui {
namespace {

constexpr double kHideAfterMs = 2000.0;

std::string ShortMode(const VideoMode& m)
{
    if (!m.width) return "—";
    const long fps = std::lround(m.Fps());
    const std::string res = (m.width == 1920 && m.height == 1080) || (m.width == 1280 && m.height == 720) ||
                                    (m.width == 3840 && m.height == 2160) || (m.width == 2560 && m.height == 1440)
                                ? std::format("{}p{}", m.height, fps)
                                : std::format("{}×{} {}", m.width, m.height, fps);
    return std::format("{} · {}", res, ToString(m.format));
}

std::string LongMode(const VideoMode& m)
{
    const bool raw = m.format == PixelFormat::NV12 || m.format == PixelFormat::YUY2;
    return std::format("{} × {} · {:.4g} fps · {}{}", m.width, m.height, m.Fps(), ToString(m.format),
        raw ? "  (non compressé)" : "");
}

std::string Truncate(const std::string& s, size_t max)
{
    if (s.size() <= max) return s;
    size_t cut = max;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut; // keep UTF-8 valid
    return s.substr(0, cut) + "…";
}

void CenteredText(const char* text, float width, ImVec4 col)
{
    const float tw = ImGui::CalcTextSize(text).x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (width - tw) * 0.5f));
    ImGui::TextColored(col, "%s", text);
}

void CenteredWrapped(const char* text, float width, ImVec4 col)
{
    // ImGui has no centered wrapping: wrap manually, line by line.
    const char* p = text;
    const char* end = text + strlen(text);
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize();
    while (p < end) {
        const char* lineEnd = font->CalcWordWrapPosition(size, p, end, width);
        if (lineEnd == p) lineEnd = p + 1;
        std::string line(p, lineEnd);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\n')) line.pop_back();
        CenteredText(line.c_str(), width, col); // the text item returns the cursor to the line start
        p = lineEnd;
        while (p < end && (*p == ' ' || *p == '\n')) ++p;
    }
}

} // namespace

void UiLayer::ReleaseGpu()
{
    symbol_.Release();
    wordmark_.Release();
}

void UiLayer::NotifyActivity()
{
    lastActivity_ = time::Now();
    mouseInside_ = true;
}

void UiLayer::NotifyMouseLeave() { mouseInside_ = false; }

bool UiLayer::CloseTopmost()
{
    if (settingsOpen_) {
        settingsOpen_ = false;
        return true;
    }
    return false;
}

void UiLayer::ShowToast(std::string text, const char* icon, float seconds)
{
    toast_ = std::move(text);
    toastIcon_ = icon;
    toastTime_ = seconds;
}

void UiLayer::Draw(const UiFrameInput& in, UiActions& out)
{
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.1f);
    const bool welcome = WelcomeVisible();

    // Controls are visible when there is no picture, when a panel is open, while the
    // mouse moves, or while hovering them. Otherwise they fade out after 2 s.
    const bool recentActivity = mouseInside_ && time::ToMs(time::Now() - lastActivity_) < kHideAfterMs;
    const bool showBar = !welcome && (!in.videoVisible || settingsOpen_ || recentActivity || barHovered_);
    barAnim_.Update(showBar ? 1.0f : 0.0f, dt, showBar ? 16.0f : 7.0f);
    panelAnim_.Update(settingsOpen_ ? 1.0f : 0.0f, dt, 16.0f);
    welcomeAnim_.Update(welcome ? 1.0f : 0.0f, dt, 10.0f);
    cursorHidden_ = in.videoVisible && !showBar && !welcome && mouseInside_;

    if (!in.videoVisible && !welcome) DrawStatusScreen(in);
    if (barAnim_.value > 0.001f) DrawControlBar(in, out, barAnim_.value);
    else barHovered_ = false;
    if (panelAnim_.value > 0.001f) DrawSettingsPanel(in, out);
    if (welcomeAnim_.value > 0.001f) DrawWelcome(in, out);

    if (settings_->showStats) {
        overlay_.Draw(in.overlay);
        if (overlay_.ConsumeExportRequest()) out.exportCsv = true;
        if (overlay_.ConsumeResetRequest()) out.resetStats = true;
    }
    DrawToast(dt);
}

// ---------------------------------------------------------------------------------------------
// Status screen (no picture)

void UiLayer::DrawStatusScreen(const UiFrameInput& in)
{
    const PipelineStatus& st = *in.status;
    const char* title = "PassView";
    const char* icon = nullptr;
    ImVec4 iconColor = color::TextDim;
    std::string message = st.message;
    bool busy = false;

    switch (st.state) {
    case PipelineState::Searching:
        title = "Recherche de la carte…";
        message = "Branche ta carte de capture en USB : PassView la détecte toute seule.";
        busy = true;
        break;
    case PipelineState::Opening:
    case PipelineState::Streaming:
        title = "Connexion à la carte…";
        message.clear();
        busy = true;
        break;
    case PipelineState::NoSignal:
        title = "Pas de signal";
        icon = ICON_POWER_OFF;
        message = "Allume ta console : l'image apparaîtra toute seule.";
        break;
    case PipelineState::DeviceBusy:
        title = "Carte indisponible";
        icon = ICON_TRIANGLE_EXCLAMATION;
        iconColor = color::Warn;
        break;
    case PipelineState::Error:
        title = "Problème avec la carte";
        icon = ICON_TRIANGLE_EXCLAMATION;
        iconColor = color::Bad;
        break;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float width = std::min(vp->WorkSize.x - S(40), S(520));
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.46f),
        ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(width, 0));
    ImGui::SetNextWindowBgAlpha(0.0f);
    ImGui::Begin("##status", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_AlwaysAutoResize);
    const float inner = width - ImGui::GetStyle().WindowPadding.x * 2;

    // Logo with a soft pulse while searching.
    const float logoH = S(84);
    const float logoW = symbol_.WidthFor(logoH);
    const ImVec2 cur = ImGui::GetCursorScreenPos();
    const ImVec2 logoPos(cur.x + (inner - logoW) * 0.5f, cur.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (busy) {
        const float t = static_cast<float>(std::fmod(ImGui::GetTime(), 1.8) / 1.8);
        const ImVec2 c(logoPos.x + logoW * 0.5f, logoPos.y + logoH * 0.5f);
        dl->AddCircle(c, logoH * (0.55f + 0.35f * t), U32(color::Accent, 0.35f * (1.0f - t)), 64, S(2));
    }
    symbol_.DrawAt(in.device, dl, logoPos, logoH, st.state == PipelineState::NoSignal ? 0.55f : 1.0f);
    ImGui::Dummy(ImVec2(inner, logoH + S(18)));

    ImGui::PushFont(fonts_.semibold, size::Title);
    const std::string head = icon ? std::string(icon) + "  " + title : std::string(title);
    const float tw = ImGui::CalcTextSize(head.c_str()).x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (inner - tw) * 0.5f);
    if (icon) {
        ImGui::TextColored(iconColor, "%s", icon);
        ImGui::SameLine(0, ImGui::CalcTextSize("  ").x);
        ImGui::TextUnformatted(title);
    } else {
        ImGui::TextUnformatted(title);
    }
    ImGui::PopFont();

    if (!st.deviceName.empty() && st.state != PipelineState::Searching) {
        ImGui::Dummy(ImVec2(0, S(2)));
        CenteredText(Utf8(st.deviceName).c_str(), inner, color::AccentHover);
    }
    if (!message.empty()) {
        ImGui::Dummy(ImVec2(0, S(6)));
        CenteredWrapped(message.c_str(), inner, color::TextDim);
    }
    if (st.state == PipelineState::NoSignal) {
        ImGui::Dummy(ImVec2(0, S(10)));
        ImGui::PushFont(nullptr, size::Small);
        CenteredWrapped(ICON_LOCK "  Toujours noir ? Vérifie le câble HDMI. Si l'image est protégée (HDCP), "
                                  "désactive HDCP dans les paramètres vidéo de ta console.",
            inner, color::TextFaint);
        ImGui::PopFont();
    }
    ImGui::End();
}

// ---------------------------------------------------------------------------------------------
// Floating control bar

void UiLayer::DrawControlBar(const UiFrameInput& in, UiActions& out, float alpha)
{
    const PipelineStatus& st = *in.status;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float h = S(56);
    const float btn = S(40);
    const float slide = (1.0f - EaseOutCubic(alpha)) * S(16);

    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, h * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10), S(8)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(6), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.067f, 0.075f, 0.102f, 0.90f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.07f));
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y - S(22) + slide),
        ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::Begin("##controlbar", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
            ImGuiWindowFlags_NoScrollbar);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float y0 = ImGui::GetCursorPosY();
    auto vcenter = [&](float itemH) { ImGui::SetCursorPosY(y0 + (btn - itemH) * 0.5f); };

    // Source: status LED + device + mode. Click = settings.
    {
        const bool live = st.state == PipelineState::Streaming && in.videoVisible;
        const ImVec4 led = live ? color::Good : (st.state == PipelineState::NoSignal || st.state == PipelineState::Searching || st.state == PipelineState::Opening) ? color::Warn : color::Bad;
        const std::string name = st.deviceName.empty() ? "Aucune carte" : Truncate(Utf8(st.deviceName), 26);
        const std::string mode = st.mode.width ? ShortMode(st.mode) : ToString(st.state);
        ImGui::PushFont(fonts_.semibold, size::Body);
        const ImVec2 nameSize = ImGui::CalcTextSize(name.c_str());
        ImGui::PopFont();
        ImGui::PushFont(nullptr, size::Small);
        const ImVec2 modeSize = ImGui::CalcTextSize(mode.c_str());
        ImGui::PopFont();
        const float w = S(34) + std::max(nameSize.x, modeSize.x) + S(14);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##source", ImVec2(w, btn))) settingsOpen_ = !settingsOpen_;
        const bool hov = ImGui::IsItemHovered();
        Tooltip("Choisir la source et le mode (Ctrl+,)");
        if (hov) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + btn), IM_COL32(255, 255, 255, 18), btn * 0.5f);
        Led(dl, ImVec2(p.x + S(18), p.y + btn * 0.5f), S(4), U32(led), live);
        const float tx = p.x + S(34);
        const float blockH = nameSize.y + modeSize.y - S(1);
        ImGui::PushFont(fonts_.semibold, size::Body);
        dl->AddText(ImVec2(tx, p.y + (btn - blockH) * 0.5f), U32(color::Text), name.c_str());
        ImGui::PopFont();
        ImGui::PushFont(nullptr, size::Small);
        dl->AddText(ImVec2(tx, p.y + (btn - blockH) * 0.5f + nameSize.y - S(1)), U32(color::TextDim), mode.c_str());
        ImGui::PopFont();
    }

    auto separator = [&]() {
        ImGui::SameLine(0, S(8));
        const ImVec2 p = ImGui::GetCursorScreenPos();
        dl->AddLine(ImVec2(p.x, p.y + S(10)), ImVec2(p.x, p.y + btn - S(10)), IM_COL32(255, 255, 255, 22), 1.0f);
        ImGui::Dummy(ImVec2(1, btn));
        ImGui::SameLine(0, S(8));
    };

    // The delay PassView adds, measured (arrival -> screen). Click = the detailed measures (F3).
    if (in.delayMs > 0.0 && st.state == PipelineState::Streaming) {
        separator();
        const std::string value = std::format("{:.0f} ms", in.delayMs);
        ImGui::PushFont(fonts_.semibold, size::Small);
        const ImVec2 vs = ImGui::CalcTextSize(value.c_str());
        ImGui::PopFont();
        const ImVec2 is = ImGui::CalcTextSize(ICON_STOPWATCH);
        const float w = S(10) + is.x + S(7) + vs.x + S(10);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##delay", ImVec2(w, btn))) {
            settings_->showStats = !settings_->showStats;
            out.settingsChanged = true;
        }
        const bool hov = ImGui::IsItemHovered();
        Tooltip("Délai ajouté par PassView, de l'arrivée de l'image à l'écran (mesuré). Clic : le détail (F3).");
        if (hov) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + btn), IM_COL32(255, 255, 255, 18), btn * 0.5f);
        const ImVec4 tint = in.delayMs <= 20.0 ? color::Good : in.delayMs <= 55.0 ? color::TextDim : color::Warn;
        dl->AddText(ImVec2(p.x + S(10), p.y + (btn - is.y) * 0.5f), U32(tint), ICON_STOPWATCH);
        ImGui::PushFont(fonts_.semibold, size::Small);
        dl->AddText(ImVec2(p.x + S(10) + is.x + S(7), p.y + (btn - vs.y) * 0.5f), U32(hov ? color::Text : color::TextDim),
            value.c_str());
        ImGui::PopFont();
    }

    // Generated frames (only when the option is on): lit while pictures are being computed,
    // dim in standby. Click = settings, like the source.
    if (settings_->frameGen) {
        separator();
        const bool active = in.frameGenActive;
        const bool ia = in.rifeState != 3; // 3 = RIFE unavailable
        const char* label = ia ? "30 → 60 · IA" : "30 → 60";
        ImGui::PushFont(fonts_.semibold, size::Small);
        const ImVec2 ts = ImGui::CalcTextSize(label);
        ImGui::PopFont();
        const float chipH = S(28);
        const float w = S(26) + ts.x + S(12);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("##framegen", ImVec2(w, btn))) settingsOpen_ = !settingsOpen_;
        const bool hov = ImGui::IsItemHovered();
        std::string tip;
        if (active)
            tip = settings_->frameGenPredict ? "Images générées actives : l'IA prédit une image sur deux, sans délai ajouté."
                  : settings_->frameGenSmooth   ? "Images générées actives : RIFE calcule une image sur deux (+50 ms, fluidité Max)."
                                                : "Images générées actives : RIFE calcule une image sur deux (+33 ms).";
        else if (in.rifeState == 3)
            tip = "Images générées impossibles : RIFE ne peut pas tourner sur cette carte graphique. Rien n'est ajouté.";
        else if (in.rifeState != 2)
            tip = "Chargement de RIFE : les images passent directement en attendant.";
        else
            tip = "Images générées en veille : rien n'est ajouté (le jeu envoie plus de 30 images/s, ou image fixe).";
        tip += " Touche G pour les désactiver.";
        Tooltip(tip.c_str());
        const ImVec2 c0(p.x, p.y + (btn - chipH) * 0.5f), c1(p.x + w, c0.y + chipH);
        dl->AddRectFilled(c0, c1, active ? U32(color::Accent, hov ? 0.34f : 0.24f) : IM_COL32(255, 255, 255, hov ? 22 : 12),
            chipH * 0.5f);
        dl->AddRect(c0, c1, active ? U32(color::Accent, 0.65f) : IM_COL32(255, 255, 255, 26), chipH * 0.5f, 0, 1.0f);
        Led(dl, ImVec2(p.x + S(14), p.y + btn * 0.5f), S(3.5f), U32(active ? color::AccentHover : color::TextFaint), active);
        ImGui::PushFont(fonts_.semibold, size::Small);
        dl->AddText(ImVec2(p.x + S(26), p.y + (btn - ts.y) * 0.5f), U32(active ? color::Text : color::TextDim), label);
        ImGui::PopFont();
    }

    // Volume of the card's sound.
    separator();
    {
        const AudioStatus* au = in.audio;
        const bool audioOn = settings_->audioEnabled;
        const char* volIcon = !audioOn || settings_->muted || settings_->volume <= 0.0f ? ICON_VOLUME_XMARK
                            : settings_->volume < 0.5f                                  ? ICON_VOLUME_LOW
                                                                                        : ICON_VOLUME_HIGH;
        std::string tip = settings_->muted ? "Rétablir le son (M)" : "Couper le son (M)";
        if (!audioOn) tip = "Son désactivé dans les réglages";
        else if (au && au->state != AudioState::Running && !au->message.empty()) tip = au->message;
        if (IconButton("##mute", volIcon, btn, false, tip.c_str()) && audioOn) {
            settings_->muted = !settings_->muted;
            out.volumeChanged = out.settingsChanged = true;
        }
        ImGui::SameLine(0, S(2));
        vcenter(btn);
        ImGui::BeginDisabled(!audioOn);
        float v = settings_->muted ? 0.0f : settings_->volume;
        if (SlimSlider("##vol", &v, S(88), btn)) {
            settings_->volume = v;
            settings_->muted = v <= 0.0f;
            out.volumeChanged = out.settingsChanged = true;
        }
        Tooltip(std::format("Volume : {} %", static_cast<int>(std::lround(settings_->volume * 100))).c_str());
        ImGui::EndDisabled();
    }

    // Virtual camera: LED + name. Green = an app (OBS...) is reading it.
    separator();
    {
        const CameraStatus* cam = in.camera;
        const bool installed = in.cameraInstall && in.cameraInstall->Installed();
        const bool on = settings_->virtualCamEnabled;
        const bool reading = cam && cam->connected;
        const char* label = "Caméra virtuelle";
        const float w = S(30) + ImGui::CalcTextSize(ICON_VIDEO).x + S(8) + ImGui::CalcTextSize(label).x + S(14);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::BeginDisabled(in.cameraBusy);
        if (ImGui::InvisibleButton("##vcam", ImVec2(w, btn))) {
            if (!installed) out.cameraInstall = true;
            else {
                settings_->virtualCamEnabled = !on;
                out.cameraToggled = out.settingsChanged = true;
            }
        }
        const bool hov = ImGui::IsItemHovered();
        std::string tip;
        if (in.cameraBusy) tip = "Installation de la caméra virtuelle…";
        else if (!installed) tip = "Installer la caméra virtuelle pour OBS (un clic, sans droits administrateur)";
        else if (!on) tip = "Caméra virtuelle en pause : clic pour renvoyer l'image";
        else if (reading) tip = "Une application (OBS…) lit la caméra · clic pour mettre en pause";
        else tip = "Prête : ajoute « " + Utf8(in.cameraInstall->Name()) + " » dans OBS · clic pour mettre en pause";
        if (cam && !cam->problem.empty()) tip = cam->problem;
        Tooltip(tip.c_str());
        ImGui::EndDisabled();
        if (hov) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + btn), IM_COL32(255, 255, 255, 18), btn * 0.5f);
        const ImVec4 led = !installed || !on ? color::TextFaint : reading ? color::Good : color::Accent;
        Led(dl, ImVec2(p.x + S(16), p.y + btn * 0.5f), S(4), U32(led), installed && on && reading);
        const float ty = p.y + (btn - ImGui::GetFontSize()) * 0.5f;
        const ImU32 tc = U32(installed && on ? color::Text : color::TextDim);
        dl->AddText(ImVec2(p.x + S(30), ty), tc, ICON_VIDEO);
        dl->AddText(ImVec2(p.x + S(30) + ImGui::CalcTextSize(ICON_VIDEO).x + S(8), ty), tc, label);
    }

    separator();
    ImGui::SetCursorPosY(y0);
    if (IconButton("##stats", ICON_CHART_LINE, btn, settings_->showStats, "Mesures de latence (F3)")) {
        settings_->showStats = !settings_->showStats;
        out.settingsChanged = true;
    }
    ImGui::SameLine();
    if (IconButton("##fs", in.fullscreen ? ICON_COMPRESS : ICON_EXPAND, btn, false,
            in.fullscreen ? "Quitter le plein écran (Échap)" : "Plein écran (F11 ou double-clic)")) {
        out.toggleFullscreen = true;
    }
    ImGui::SameLine();
    const char* gearTip = in.newVersion.empty() ? "Réglages (Ctrl+,)" : "Réglages (Ctrl+,) · nouvelle version disponible";
    if (IconButton("##settings", ICON_GEAR, btn, settingsOpen_, gearTip)) settingsOpen_ = !settingsOpen_;
    if (!in.newVersion.empty()) { // a dot on the gear while a newer version waits in the settings
        const ImVec2 r0 = ImGui::GetItemRectMin(), r1 = ImGui::GetItemRectMax();
        dl->AddCircleFilled(ImVec2(r1.x - S(9), r0.y + S(9)), S(4.5f), U32(color::Accent));
        dl->AddCircle(ImVec2(r1.x - S(9), r0.y + S(9)), S(4.5f), IM_COL32(17, 19, 26, 255), 0, S(1.5f));
    }

    // (AllowWhenDisabled is only valid for IsItemHovered: ImGui rejects the whole call with it.)
    barHovered_ = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(5);
}

// ---------------------------------------------------------------------------------------------
// Settings side panel
//
// From top to bottom: three ready-made modes (one click sets everything), five tabs, and the chosen
// tab's settings in rounded cards. A setting that changes the delay says by how much in a small pill
// on the right (amber: adds delay, green: none or less).

namespace {

const char* const kTabIds[] = {"##tabImage", "##tabSmooth", "##tabAudio", "##tabObs", "##tabAdvanced"};

// What a setting does to the delay, for its pill.
enum class Cost { Info, Free, Gain, Add };

struct Badge {
    std::string text;
    Cost cost = Cost::Info;
};

ImVec4 CostColor(Cost c) { return c == Cost::Add ? color::Warn : c == Cost::Info ? color::TextDim : color::Good; }

const char* CostTip(Cost c)
{
    switch (c) {
    case Cost::Add: return "Délai ajouté à l'image quand cette option est active.";
    case Cost::Free: return "N'ajoute pas de délai.";
    case Cost::Gain: return "Fait gagner un peu de délai.";
    default: return nullptr;
    }
}

ImVec2 SwitchSize() // as drawn by ToggleSwitch
{
    const float h = ImGui::GetFrameHeight() * 0.82f;
    return ImVec2(h * 1.75f, h);
}

// Width of a pill, 0 without one.
float BadgeWidth(const Badge& b)
{
    if (b.text.empty()) return 0.0f;
    ImGui::PushFont(nullptr, size::Small);
    const float w = std::floor(ImGui::CalcTextSize(b.text.c_str()).x + S(14));
    ImGui::PopFont();
    return w;
}

// The pill, right edge at `right`, centred on a line of height `lineH` starting at `top`.
void DrawBadge(const Badge& b, float right, float top, float lineH)
{
    if (b.text.empty()) return;
    ImGui::PushFont(nullptr, size::Small);
    const ImVec2 ts = ImGui::CalcTextSize(b.text.c_str());
    const ImVec2 sz(std::floor(ts.x + S(14)), std::floor(ts.y + S(4)));
    const ImVec2 b0(right - sz.x, std::floor(top + (lineH - sz.y) * 0.5f)), b1(right, b0.y + sz.y);
    const ImVec4 tint = CostColor(b.cost);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(b0, b1, U32(tint, b.cost == Cost::Info ? 0.10f : 0.14f), sz.y * 0.5f);
    dl->AddText(ImVec2(b0.x + S(7), b0.y + S(2)), U32(tint), b.text.c_str());
    ImGui::PopFont();
    if (const char* tip = CostTip(b.cost); tip && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(b0, b1)) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10), S(7)));
        ImGui::SetTooltip("%s", tip);
        ImGui::PopStyleVar();
    }
}

// A setting's title over `width`, with its pill right-aligned at the end of the first line.
void RowTitle(const char* title, const Badge& badge, float width)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float bw = BadgeWidth(badge);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - (bw > 0.0f ? bw + S(10) : 0.0f));
    ImGui::TextUnformatted(title);
    ImGui::PopTextWrapPos();
    DrawBadge(badge, p.x + width, p.y, ImGui::GetTextLineHeight());
}

void RowHelp(const char* text, float width)
{
    if (!text || !*text) return;
    ImGui::PushFont(nullptr, size::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

// A live state: a small light and a short sentence.
void StateLine(const std::string& text, ImVec4 led, bool glow, float width)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushFont(nullptr, size::Small);
    Led(ImGui::GetWindowDrawList(), ImVec2(p.x + S(5), p.y + ImGui::GetTextLineHeight() * 0.5f), S(3.5f), U32(led), glow);
    ImGui::SetCursorScreenPos(ImVec2(p.x + S(16), p.y));
    ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - S(16));
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

// A setting with a switch on the right, level with its title. Returns true when toggled.
bool SwitchRow(const char* id, const char* title, const Badge& badge, const char* help, bool* value, float width)
{
    const ImVec2 sw = SwitchSize();
    const ImVec2 top = ImGui::GetCursorScreenPos();
    const float textW = width - sw.x - S(12);
    ImGui::BeginGroup();
    RowTitle(title, badge, textW);
    RowHelp(help, textW);
    ImGui::EndGroup();
    const float textH = ImGui::GetItemRectSize().y;
    const float lineH = ImGui::GetTextLineHeight();
    const float switchY = std::floor(top.y + (lineH - sw.y) * 0.5f);
    ImGui::SetCursorScreenPos(ImVec2(top.x + width - sw.x, switchY));
    const bool changed = ToggleSwitch(id, value);
    ImGui::SetCursorScreenPos(ImVec2(top.x, std::max(top.y + textH, switchY + sw.y)));
    ImGui::Dummy(ImVec2(0, 0));
    return changed;
}

// Thin line between two settings of a card.
void RowSeparator(float width)
{
    ImGui::Dummy(ImVec2(0, S(4)));
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y), ImVec2(p.x + width, p.y), IM_COL32(255, 255, 255, 15), 1.0f);
    ImGui::Dummy(ImVec2(0, S(4)));
}

void FaintNote(const char* text, float width)
{
    ImGui::PushFont(nullptr, size::Small);
    ImGui::PushStyleColor(ImGuiCol_Text, color::TextFaint);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

// The ready-made modes. Réactif: no generated frames. Fluide: generated frames on a synchronised
// screen. Stream: the same, and OBS gets the generated frames too. -1: the settings match none.
int CurrentMode(const Settings& s)
{
    if (!s.frameGen) return 0;
    if (!s.vsync) return -1;
    return s.virtualCamEnabled && s.virtualCamFrameGen ? 2 : 1;
}

// Combo listing audio endpoints, with an automatic first entry. Returns true on change.
bool AudioCombo(const char* id, const char* autoLabel, const std::vector<AudioDeviceInfo>* list, std::wstring& selId,
    std::wstring& selName, float width)
{
    std::string preview = selId.empty() ? std::string(autoLabel) : Utf8(selName.empty() ? selId : selName);
    bool changed = false;
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo(id, preview.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::Selectable(autoLabel, selId.empty())) {
            selId.clear();
            selName.clear();
            changed = true;
        }
        if (list) {
            for (const auto& d : *list) {
                ImGui::PushID(Utf8(d.id).c_str());
                const std::string label = Utf8(d.name) + (d.isDefault ? "  (par défaut)" : "");
                if (ImGui::Selectable(label.c_str(), d.id == selId)) {
                    selId = d.id;
                    selName = d.name;
                    changed = true;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

} // namespace

void UiLayer::OpenSettings(int tab)
{
    settingsOpen_ = true;
    settingsTab_ = std::clamp(tab, 0, kTabCount - 1);
    NotifyActivity();
}

void UiLayer::BeginCard(const char* title)
{
    if (title) {
        ImGui::Dummy(ImVec2(0, S(6)));
        ImGui::PushFont(fonts_.semibold, size::Small);
        ImGui::TextColored(color::TextFaint, "%s", title);
        ImGui::PopFont();
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    cardSplit_.Split(dl, 2);
    cardSplit_.SetCurrentChannel(dl, 1); // the content; the card's background goes under it in EndCard
    cardTop_ = ImGui::GetCursorScreenPos();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(S(8), S(5)));
    ImGui::Dummy(ImVec2(0, S(9)));
    ImGui::Indent(S(14));
}

void UiLayer::EndCard(float width)
{
    ImGui::Unindent(S(14));
    ImGui::Dummy(ImVec2(0, S(9)));
    const float bottom = ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y;
    ImGui::PopStyleVar();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    cardSplit_.SetCurrentChannel(dl, 0);
    const ImVec2 b1(cardTop_.x + width, bottom);
    dl->AddRectFilled(cardTop_, b1, IM_COL32(255, 255, 255, 9), S(14));
    dl->AddRect(cardTop_, b1, IM_COL32(255, 255, 255, 14), S(14), 0, 1.0f);
    cardSplit_.Merge(dl);
}

void UiLayer::ApplyMode(int mode, const UiFrameInput& in, UiActions& out)
{
    Settings& s = *settings_;
    const bool gen = mode != 0;
    if (s.frameGen != gen) {
        s.frameGen = gen;
        out.frameGenToggled = true;
    }
    if (gen) {
        s.vsync = true;
        const bool stream = mode == 2;
        if (stream && !s.virtualCamEnabled) {
            s.virtualCamEnabled = true;
            out.cameraToggled = true;
        }
        s.virtualCamFrameGen = stream;
        // Stream without the virtual camera: its tab shows the install button.
        if (stream && !(in.cameraInstall && in.cameraInstall->Installed())) settingsTab_ = kTabObs;
    }
    out.settingsChanged = true;
}

void UiLayer::DrawModes(const UiFrameInput& in, UiActions& out, float width)
{
    const Settings& s = *settings_;
    const int current = CurrentMode(s);
    const std::string genDelay = s.frameGenPredict ? "Sans délai" : s.frameGenSmooth ? "+50 ms" : "+33 ms";
    const Cost genCost = s.frameGenPredict ? Cost::Free : Cost::Add;
    struct Mode {
        const char* icon;
        const char* title;
        std::string sub;
        Cost cost;
        const char* text;
    };
    const Mode modes[3] = {
        {ICON_BOLT, "Réactif", "Délai minimum", Cost::Free,
            "Réactif : chaque image s'affiche dès qu'elle arrive, le moins de délai possible. Pour les jeux rapides en ligne."},
        {ICON_WIND, "Fluide", genDelay, genCost,
            s.frameGenPredict ? "Fluide, en prédiction : sans délai, l'IA devine l'image suivante. Un peu moins fluide que "
                                "la fluidité Normale."
                              : "Fluide : les jeux à 30 images/s passent à 60 grâce aux images générées par l'IA. Plus doux, "
                                "avec un peu de délai ; le son suit."},
        {ICON_TOWER_BROADCAST, "Stream", genDelay + " · OBS", genCost,
            "Stream : comme Fluide, et OBS reçoit aussi les images générées par la caméra virtuelle, pour un stream à "
            "60 images/s."},
    };

    const float gap = S(8);
    const float cw = std::floor((width - gap * 2.0f) / 3.0f);
    const float ch = S(86);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const float k = 1.0f - std::exp(-ImGui::GetIO().DeltaTime * 16.0f);
    for (int i = 0; i < 3; ++i) {
        const Mode& m = modes[i];
        const ImVec2 c0(p.x + i * (cw + gap), p.y), c1(c0.x + cw, c0.y + ch);
        ImGui::SetCursorScreenPos(c0);
        ImGui::PushID(i);
        const bool clicked = ImGui::InvisibleButton("##mode", ImVec2(cw, ch));
        const bool hov = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
        // The highlight fades between modes.
        const ImGuiID animId = ImGui::GetID("##sel");
        const bool sel = i == current;
        float t = storage->GetFloat(animId, sel ? 1.0f : 0.0f);
        t += ((sel ? 1.0f : 0.0f) - t) * k;
        if (std::fabs(t - (sel ? 1.0f : 0.0f)) < 0.01f) t = sel ? 1.0f : 0.0f;
        storage->SetFloat(animId, t);
        ImGui::PopID();

        const float idle = held ? 0.085f : hov ? 0.065f : 0.04f;
        dl->AddRectFilled(c0, c1, IM_COL32(255, 255, 255, static_cast<int>(255 * idle * (1.0f - t))), S(14));
        if (t > 0.0f) {
            dl->AddRectFilled(c0, c1, U32(color::Accent, 0.17f * t), S(14));
            dl->AddRect(c0, c1, U32(color::AccentHover, 0.85f * t), S(14), 0, S(1.5f));
        }
        if (t < 1.0f) dl->AddRect(c0, c1, IM_COL32(255, 255, 255, static_cast<int>((hov ? 28 : 16) * (1.0f - t))), S(14), 0, 1.0f);

        const ImVec4 iconCol = sel ? color::AccentHover : hov ? color::Text : color::TextDim;
        ImGui::PushFont(nullptr, 21.0f);
        const ImVec2 is = ImGui::CalcTextSize(m.icon);
        dl->AddText(ImVec2(std::floor(c0.x + (cw - is.x) * 0.5f), c0.y + S(14)), U32(iconCol), m.icon);
        ImGui::PopFont();
        ImGui::PushFont(fonts_.semibold, size::Body);
        const ImVec2 ts = ImGui::CalcTextSize(m.title);
        dl->AddText(ImVec2(std::floor(c0.x + (cw - ts.x) * 0.5f), c0.y + S(42)), U32(sel || hov ? color::Text : color::TextDim),
            m.title);
        ImGui::PopFont();
        ImGui::PushFont(nullptr, size::Small);
        const ImVec2 ss = ImGui::CalcTextSize(m.sub.c_str());
        dl->AddText(ImVec2(std::floor(c0.x + (cw - ss.x) * 0.5f), c0.y + S(62)), U32(CostColor(m.cost), sel ? 1.0f : 0.75f),
            m.sub.c_str());
        ImGui::PopFont();
        if (clicked && !sel) ApplyMode(i, in, out);
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + ch));
    ImGui::Dummy(ImVec2(width, 0));
    // (Two lines at most, each of them: the tabs below then stay in place when the mode changes.)
    RowHelp(current >= 0 ? modes[current].text
                         : "Personnalisé : tu as réglé PassView toi-même. Choisis un mode pour revenir à un réglage simple.",
        width);
}

void UiLayer::DrawTabs(float width)
{
    struct TabInfo {
        const char* icon;
        const char* label;
    };
    static const TabInfo tabs[kTabCount] = {
        {ICON_IMAGE, "Image"}, {ICON_FILM, "Fluidité"}, {ICON_VOLUME_HIGH, "Son"}, {ICON_VIDEO, "OBS"}, {ICON_SLIDERS, "Avancé"}};
    const float tw = width / static_cast<float>(kTabCount);
    const float h = S(52);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID animId = ImGui::GetID("##tabpill");
    float pos = storage->GetFloat(animId, static_cast<float>(settingsTab_));
    pos += (static_cast<float>(settingsTab_) - pos) * (1.0f - std::exp(-ImGui::GetIO().DeltaTime * 18.0f));
    if (std::fabs(pos - settingsTab_) < 0.01f) pos = static_cast<float>(settingsTab_);
    storage->SetFloat(animId, pos);

    for (int i = 0; i < kTabCount; ++i) {
        const ImVec2 t0(p.x + i * tw, p.y);
        ImGui::SetCursorScreenPos(t0);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##tab", ImVec2(tw, h))) settingsTab_ = i;
        const bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        const bool sel = i == settingsTab_;
        if (hov && !sel) dl->AddRectFilled(ImVec2(t0.x + S(3), t0.y + S(2)), ImVec2(t0.x + tw - S(3), t0.y + h - S(6)),
                             IM_COL32(255, 255, 255, 10), S(10));
        ImGui::PushFont(nullptr, 17.0f);
        const ImVec2 is = ImGui::CalcTextSize(tabs[i].icon);
        dl->AddText(ImVec2(std::floor(t0.x + (tw - is.x) * 0.5f), t0.y + S(7)),
            U32(sel ? color::AccentHover : hov ? color::TextDim : color::TextFaint), tabs[i].icon);
        ImGui::PopFont();
        ImGui::PushFont(sel ? fonts_.semibold : nullptr, size::Small);
        const ImVec2 ls = ImGui::CalcTextSize(tabs[i].label);
        dl->AddText(ImVec2(std::floor(t0.x + (tw - ls.x) * 0.5f), t0.y + S(29)),
            U32(sel ? color::Text : hov ? color::TextDim : color::TextFaint), tabs[i].label);
        ImGui::PopFont();
    }
    dl->AddLine(ImVec2(p.x, p.y + h - 0.5f), ImVec2(p.x + width, p.y + h - 0.5f), IM_COL32(255, 255, 255, 18), 1.0f);
    const float cx = p.x + (pos + 0.5f) * tw;
    dl->AddRectFilled(ImVec2(cx - S(14), p.y + h - S(3)), ImVec2(cx + S(14), p.y + h), U32(color::Accent), S(2));
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
    ImGui::Dummy(ImVec2(width, S(2)));
}

void UiLayer::DrawSettingsPanel(const UiFrameInput& in, UiActions& out)
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float width = std::min(S(412), vp->WorkSize.x * 0.92f);
    const float t = EaseOutCubic(panelAnim_.value);
    const float margin = S(12);
    const float x = vp->WorkPos.x + vp->WorkSize.x - (width + margin) * t;

    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::min(1.0f, panelAnim_.value * 1.4f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(20), S(18)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.067f, 0.073f, 0.100f, 0.975f));
    ImGui::SetNextWindowPos(ImVec2(x, vp->WorkPos.y + margin), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(width, vp->WorkSize.y - margin * 2 - S(84)), ImGuiCond_Always);
    ImGui::Begin("##settings", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoFocusOnAppearing);

    // Header
    ImGui::PushFont(fonts_.semibold, size::Title);
    ImGui::TextUnformatted("Réglages");
    ImGui::PopFont();
    ImGui::SameLine(ImGui::GetContentRegionMax().x - S(32));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - S(4));
    if (IconButton("##close", ICON_XMARK, S(32), false, "Fermer (Échap)")) settingsOpen_ = false;
    const float w = ImGui::GetContentRegionAvail().x;

    // A newer version on GitHub (only when the startup check found one).
    if (!in.newVersion.empty()) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = S(46);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), U32(color::Accent, 0.14f), S(12));
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), U32(color::Accent, 0.45f), S(12), 0, 1.0f);
        ImGui::SetCursorScreenPos(ImVec2(p.x + S(12), p.y + (h - ImGui::GetTextLineHeight()) * 0.5f));
        ImGui::TextColored(color::AccentHover, ICON_DOWNLOAD "  PassView %s est disponible", in.newVersion.c_str());
        const float bw = S(118);
        ImGui::SetCursorScreenPos(ImVec2(p.x + w - bw - S(8), p.y + S(8)));
        if (PrimaryButton("Télécharger", ImVec2(bw, h - S(16)))) out.openUpdatePage = true;
        Tooltip(std::format("Tu as la version {}. La page de téléchargement s'ouvre dans ton navigateur.", PASSVIEW_VERSION).c_str());
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
        ImGui::Dummy(ImVec2(w, S(2)));
    }

    ImGui::Dummy(ImVec2(0, S(2)));
    DrawModes(in, out, w);
    ImGui::Dummy(ImVec2(0, S(2)));
    DrawTabs(w);

    ImGui::BeginChild(kTabIds[settingsTab_], ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    // Air between the cards and the scrollbar, when there is one.
    const float full = ImGui::GetContentRegionAvail().x - (ImGui::GetScrollMaxY() > 0.0f ? S(6) : 0.0f);
    switch (settingsTab_) {
    case kTabImage: DrawImageTab(in, out, full); break;
    case kTabSmooth: DrawSmoothTab(in, out, full); break;
    case kTabAudio: DrawAudioTab(in, out, full); break;
    case kTabObs: DrawObsTab(in, out, full); break;
    default: DrawAdvancedTab(in, out, full); break;
    }
    ImGui::Dummy(ImVec2(0, S(12)));
    ImGui::EndChild();

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

// ---- Image: the card, the picture

void UiLayer::DrawImageTab(const UiFrameInput& in, UiActions& out, float w)
{
    Settings& s = *settings_;
    const PipelineStatus& st = *in.status;
    const float inner = w - S(28);

    BeginCard("CARTE DE CAPTURE");
    const DeviceEntry* current = nullptr;
    if (in.devices) {
        for (const auto& d : *in.devices)
            if (d.info.symbolicLink == st.deviceLink) current = &d;
    }
    RowTitle("Carte", {}, inner);
    {
        const std::string preview = s.deviceLink.empty()
                                        ? (st.deviceName.empty() ? std::string("Automatique") : "Automatique · " + Utf8(st.deviceName))
                                        : Utf8(s.deviceName);
        ImGui::SetNextItemWidth(inner - S(44));
        if (ImGui::BeginCombo("##device", preview.c_str(), ImGuiComboFlags_HeightLarge)) {
            if (ImGui::Selectable("Automatique (recommandé)", s.deviceLink.empty())) {
                s.deviceLink.clear();
                s.deviceName.clear();
                s.autoMode = true;
                out.videoSourceChanged = out.settingsChanged = true;
            }
            if (in.devices) {
                for (const auto& d : *in.devices) {
                    const std::string label = Utf8(d.info.name) + (d.isVirtual ? "  (caméra virtuelle)" : "");
                    ImGui::PushID(Utf8(d.info.symbolicLink).c_str());
                    if (ImGui::Selectable(label.c_str(), !s.deviceLink.empty() && d.info.symbolicLink == s.deviceLink)) {
                        s.deviceLink = d.info.symbolicLink;
                        s.deviceName = d.info.name;
                        s.autoMode = true;
                        out.videoSourceChanged = out.settingsChanged = true;
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0, S(8));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - S(2.5f));
        if (IconButton("##refresh", ICON_ROTATE, S(36), false, "Rechercher à nouveau les cartes")) out.refreshDevices = true;
    }
    ImGui::Dummy(ImVec2(0, S(2)));
    RowTitle("Résolution et fréquence", {}, inner);
    {
        std::string preview = s.autoMode ? "Automatique" : std::format("{} × {} · {:.4g} fps · {}", s.modeWidth, s.modeHeight, s.modeFps, s.modeFormat);
        if (s.autoMode && st.bestMode) preview += " · " + ShortMode(*st.bestMode);
        ImGui::SetNextItemWidth(inner);
        if (ImGui::BeginCombo("##mode", preview.c_str(), ImGuiComboFlags_HeightLarge)) {
            if (ImGui::Selectable("Automatique (recommandé : 1080p60, format le plus direct)", s.autoMode)) {
                s.autoMode = true;
                out.videoSourceChanged = out.settingsChanged = true;
            }
            if (current) {
                std::vector<VideoMode> modes;
                for (const auto& m : current->modes)
                    if (m.Supported()) modes.push_back(m);
                std::sort(modes.begin(), modes.end(), [](const VideoMode& a, const VideoMode& b) {
                    if (a.width * a.height != b.width * b.height) return a.width * a.height > b.width * b.height;
                    if (a.Fps() != b.Fps()) return a.Fps() > b.Fps();
                    return FormatPreference(a.format) < FormatPreference(b.format);
                });
                for (const auto& m : modes) {
                    const bool sel = !s.autoMode && m.width == s.modeWidth && m.height == s.modeHeight &&
                                     std::abs(m.Fps() - s.modeFps) < 0.05 && s.modeFormat == ToString(m.format);
                    if (ImGui::Selectable(LongMode(m).c_str(), sel)) {
                        s.autoMode = false;
                        s.modeWidth = m.width;
                        s.modeHeight = m.height;
                        s.modeFps = m.Fps();
                        s.modeFormat = ToString(m.format);
                        out.videoSourceChanged = out.settingsChanged = true;
                    }
                }
            } else {
                ImGui::TextDisabled("Les modes apparaîtront quand la carte sera connectée.");
            }
            ImGui::EndCombo();
        }
    }
    ImGui::Dummy(ImVec2(0, S(1)));
    {
        const bool live = st.state == PipelineState::Streaming;
        std::string line;
        if (live && st.mode.width) {
            line = "En direct : " + LongMode(st.mode);
            if (!st.decoder.empty() && st.decoder != "aucun") line += " · décodage " + st.decoder;
        } else {
            line = ToString(st.state);
        }
        StateLine(line, live ? color::Good : color::Warn, live, inner);
    }
    EndCard(w);

    BeginCard("IMAGE");
    RowTitle("Format", {}, inner);
    int scale = s.stretch ? 1 : 0;
    if (Segmented("##scale", &scale, {"Conserver le ratio", "Étirer"}, inner)) {
        s.stretch = scale == 1;
        out.settingsChanged = true;
    }

    RowSeparator(inner);
    RowTitle("Netteté", {"0 ms", Cost::Free}, inner);
    RowHelp("Fait ressortir les bords et les petits détails, sans halo, images générées comprises. 50 % est un bon "
            "départ. La caméra virtuelle reçoit l'image d'origine.",
        inner);
    {
        const int pct = static_cast<int>(std::lround(s.sharpness * 100.0f));
        const std::string value = pct <= 0 ? "Aucune" : std::format("{} %", pct);
        const float valueW = S(54);
        float v = s.sharpness;
        if (SlimSlider("##sharpness", &v, inner - valueW, ImGui::GetFrameHeight())) {
            s.sharpness = std::round(v * 20.0f) / 20.0f; // steps of 5 %
            out.settingsChanged = true;
        }
        ImGui::SameLine(0, 0);
        const ImVec2 vs = ImGui::CalcTextSize(value.c_str());
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(p.x + valueW - vs.x, p.y + (ImGui::GetFrameHeight() - vs.y) * 0.5f));
        ImGui::TextColored(pct <= 0 ? color::TextFaint : color::TextDim, "%s", value.c_str());
    }

    // Only for cards that send JPEG (USB 2.0): nothing to clean otherwise.
    const bool jpegCard = CompressesOverUsb(st.usb) || st.mode.format == PixelFormat::MJPEG;
    if (jpegCard) {
        RowSeparator(inner);
        if (SwitchRow("##jpegclean", "Nettoyer la compression", {"≈ 0 ms", Cost::Free},
                "Ta carte compresse l'image en JPEG, comme une photo : petits carrés, contours qui bavent. PassView "
                "les efface sur la carte graphique, sans jamais s'éloigner de l'image envoyée.",
                &s.jpegCleanup, inner)) {
            out.settingsChanged = true;
            // On USB 2.0 the card's mode changes (its JPEG, or Windows' decode of it): reopen it.
            if (CompressesOverUsb(st.usb)) out.videoSourceChanged = true;
        }
        if (s.jpegCleanup && st.state == PipelineState::Streaming) {
            const VideoMode& m = st.mode;
            const bool raw = m.format == PixelFormat::NV12 || m.format == PixelFormat::YUY2;
            const double bytes = double(m.width) * m.height * (m.format == PixelFormat::YUY2 ? 2.0 : 1.5) * m.Fps();
            const bool windowsDecodes = CompressesOverUsb(st.usb) && raw && bytes > kUsb2BytesPerSecond;
            const char* state =
                in.jpegCleaned ? "Actif : les défauts du JPEG sont effacés."
                : m.format == PixelFormat::MJPEG && st.decoder == "Media Foundation"
                    ? "Inactif : le décodeur « Media Foundation » est choisi (onglet Avancé)."
                : windowsDecodes ? "Inactif : ce mode est décompressé par Windows. Mets la résolution sur « Automatique »."
                                 : "Rien à nettoyer : l'image arrive sans compression.";
            ImGui::Dummy(ImVec2(0, S(1)));
            StateLine(state, in.jpegCleaned ? color::Good : color::TextFaint, in.jpegCleaned, inner);
        }
    }

    RowSeparator(inner);
    RowTitle("Plage de couleurs", {}, inner);
    RowHelp("Si les noirs paraissent gris, ou les couleurs trop fortes, essaie Limitée ou Complète.", inner);
    int range = static_cast<int>(s.colorRange);
    if (Segmented("##range", &range, {"Auto", "Limitée", "Complète"}, inner)) {
        s.colorRange = static_cast<ColorRangeOverride>(range);
        out.settingsChanged = true;
    }
    EndCard(w);
}

// ---- Fluidité: the screen's refresh, generated frames

void UiLayer::DrawSmoothTab(const UiFrameInput& in, UiActions& out, float w)
{
    Settings& s = *settings_;
    const float inner = w - S(28);
    const Badge genBadge = s.frameGenPredict ? Badge{"≈ 0 ms", Cost::Free}
                                             : Badge{s.frameGenSmooth ? "+50 ms" : "+33 ms", Cost::Add};

    BeginCard("ÉCRAN");
    if (SwitchRow("##vsync", "Synchroniser avec l'écran (VSync)", {"≈ +8 ms", Cost::Add},
            "Évite les lignes coupées (déchirures) quand l'image bouge. Chaque image attend le rafraîchissement "
            "de l'écran : 8 ms en moyenne (touche V).",
            &s.vsync, inner))
        out.settingsChanged = true;
    EndCard(w);

    BeginCard("IMAGES GÉNÉRÉES");
    if (SwitchRow("##framegen", "Images générées (30 → 60 i/s)", genBadge,
            "Pour les jeux à 30 images/s : une IA (RIFE) ajoute l'image qui manque entre deux images du jeu, pour "
            "passer à 60. Le délai dépend de la fluidité choisie plus bas ; le son suit (touche G).",
            &s.frameGen, inner))
        out.frameGenToggled = out.settingsChanged = true;
    if (s.frameGen) {
        std::string state;
        if (in.rifeState == 3)
            state = "Impossible ici (" + in.rifeInfo + ") : les images passent sans images générées.";
        else if (in.rifeState != 2)
            state = "Chargement de l'IA… Les images passent directement en attendant.";
        else if (in.frameGenActive)
            state = s.frameGenPredict ? "Actif : une image sur deux est prédite sur " + in.rifeInfo + ", sans délai."
                                      : "Actif : une image sur deux est calculée sur " + in.rifeInfo + ".";
        else if (in.cardAt30 && !s.frameGenDouble)
            state = "En veille : ta carte n'envoie que 30 images/s. Active « Carte à 30 images/s » plus bas.";
        else
            state = "En veille : rien n'est ajouté (jeu à plus de 30 images/s, ou image fixe).";
        ImGui::Dummy(ImVec2(0, S(1)));
        StateLine(state, in.frameGenActive ? color::Good : color::TextFaint, in.frameGenActive, inner);

        RowSeparator(inner);
        RowTitle("Fluidité", {}, inner);
        ImGui::Dummy(ImVec2(0, S(1)));
        int smooth = s.frameGenPredict ? 0 : s.frameGenSmooth ? 2 : 1;
        if (Segmented("##smooth", &smooth, {"Prédiction", "Normale", "Max"}, inner)) {
            s.frameGenPredict = smooth == 0;
            s.frameGenSmooth = smooth == 2;
            out.smoothChanged = out.settingsChanged = true;
        }
        // Under the choice, so that it stays under the mouse whatever the length of the text.
        RowHelp(s.frameGenPredict
                    ? "Prédiction (expérimental) : sans délai. L'IA devine l'image suivante d'après le mouvement. Un peu plus "
                      "fluide que sans images générées, moins que Normale ; elle peut se tromper un instant quand la "
                      "caméra s'arrête d'un coup."
                : s.frameGenSmooth ? "Max : +50 ms. Le plus fluide, même quand le jeu a un raté."
                                   : "Normale : +33 ms. Fluide, l'image ajoutée est calculée entre deux vraies images.",
            inner);

        if (!s.frameGenPredict) { // the prediction always works at its own size
            RowSeparator(inner);
            RowTitle("Précision du mouvement", {"0 ms", Cost::Free}, inner);
            RowHelp("Haute : les mouvements fins sont plus justes, mais la carte graphique travaille environ 30 % de plus.",
                inner);
            int precision = s.frameGenHighPrecision ? 1 : 0;
            if (Segmented("##precision", &precision, {"Normale", "Haute"}, inner)) {
                s.frameGenHighPrecision = precision == 1;
                out.precisionChanged = out.settingsChanged = true;
            }
            if (in.precisionFallback)
                StateLine("Carte graphique très occupée : précision allégée en attendant, elle reviendra toute seule.", color::Warn,
                    false, inner);
        }

        if (in.cardAt30) { // only for a card that sends 30 images/s
            RowSeparator(inner);
            if (SwitchRow("##double30", "Carte à 30 images/s : 60 à l'écran", {},
                    "Ta carte n'envoie que 30 images/s : PassView ajoute une image calculée entre chacune.", &s.frameGenDouble,
                    inner))
                out.doubleChanged = out.settingsChanged = true;
        }
    }
    EndCard(w);
}

// ---- Son

void UiLayer::DrawAudioTab(const UiFrameInput& in, UiActions& out, float w)
{
    Settings& s = *settings_;
    const float inner = w - S(28);

    BeginCard("SON DE LA CARTE");
    if (SwitchRow("##audioOn", "Jouer le son de la carte", {},
            "Le son de la console sort sur tes haut-parleurs ou ton casque. Avec les images générées, il est retardé "
            "d'autant : il reste synchronisé.",
            &s.audioEnabled, inner))
        out.audioChanged = out.settingsChanged = true;

    ImGui::BeginDisabled(!s.audioEnabled);
    RowSeparator(inner);
    RowTitle("Entrée (son de la carte)", {}, inner);
    if (AudioCombo("##audioIn", "Automatique : entrée audio de la carte", in.audioInputs, s.audioInputId, s.audioInputName, inner))
        out.audioChanged = out.settingsChanged = true;
    ImGui::Dummy(ImVec2(0, S(2)));
    RowTitle("Sortie", {}, inner);
    if (AudioCombo("##audioOut", "Sortie par défaut de Windows", in.audioOutputs, s.audioOutputId, s.audioOutputName, inner))
        out.audioChanged = out.settingsChanged = true;

    // Live state: light + text + level meter.
    if (const AudioStatus* au = in.audio) {
        const bool running = au->state == AudioState::Running;
        std::string line;
        if (!s.audioEnabled) line = "Son désactivé";
        else if (running) line = std::format("{} → {} · {:.0f} ms en file", Utf8(au->inputName), Utf8(au->outputName), au->bufferedMs);
        else line = au->message.empty() ? "Démarrage…" : au->message;
        ImGui::Dummy(ImVec2(0, S(1)));
        StateLine(line, running ? color::Good : au->state == AudioState::Error ? color::Bad : color::Warn, running, inner);
        if (running && au->level >= 0.0f) {
            const ImVec2 m = ImGui::GetCursorScreenPos();
            const float h = S(4);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(ImVec2(m.x + S(16), m.y), ImVec2(m.x + inner, m.y + h), IM_COL32(255, 255, 255, 20), h);
            // Perceptual scale: -60 dB .. 0 dB.
            const float db = au->level > 0.0f ? 20.0f * std::log10(au->level) : -60.0f;
            const float t = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
            if (t > 0.0f)
                dl->AddRectFilled(ImVec2(m.x + S(16), m.y), ImVec2(m.x + S(16) + (inner - S(16)) * t, m.y + h),
                    U32(t > 0.95f ? color::Warn : color::Good), h);
            ImGui::Dummy(ImVec2(inner, h));
        }
    }
    ImGui::EndDisabled();
    EndCard(w);

    ImGui::Dummy(ImVec2(0, S(2)));
    FaintNote("Pour OBS : ajoute une source « Capture audio entrant » sur l'entrée audio de la carte (voir le guide OBS).", w);
}

// ---- OBS: the virtual camera

void UiLayer::DrawObsTab(const UiFrameInput& in, UiActions& out, float w)
{
    Settings& s = *settings_;
    const float inner = w - S(28);
    const CameraInstallInfo info = in.cameraInstall ? *in.cameraInstall : CameraInstallInfo{};
    const bool installed = info.Installed();

    BeginCard("CAMÉRA VIRTUELLE");
    {
        const CameraStatus* cam = in.camera;
        std::string line;
        ImVec4 led = color::TextFaint;
        bool glow = false;
        if (in.cameraBusy) {
            line = "Opération en cours…";
            led = color::Warn;
        } else if (!installed) {
            line = (info.user || info.machine) ? "Installation abîmée : réinstalle-la." : "Pas encore installée.";
            led = color::Warn;
        } else if (cam && !cam->problem.empty()) {
            line = cam->problem;
            led = color::Bad;
        } else if (!s.virtualCamEnabled) {
            line = "En pause : OBS affiche « Pas de signal ».";
        } else if (cam && cam->connected) {
            line = "Une application lit la caméra (OBS, Discord…).";
            led = color::Good;
            glow = true;
        } else {
            line = "Prête. Aucune application ne la lit pour l'instant.";
            led = color::Accent;
        }
        StateLine(line, led, glow, inner);
    }

    ImGui::BeginDisabled(in.cameraBusy);
    if (installed) {
        RowSeparator(inner);
        if (SwitchRow("##camOn", "Envoyer l'image", {}, "Coupe pour masquer le jeu dans OBS sans fermer PassView.",
                &s.virtualCamEnabled, inner))
            out.cameraToggled = out.settingsChanged = true;

        RowSeparator(inner);
        ImGui::BeginDisabled(!s.frameGen);
        const Badge camBadge = !s.frameGen           ? Badge{}
                               : s.frameGenPredict ? Badge{"0 ms", Cost::Free}
                                                   : Badge{s.frameGenSmooth ? "+50 ms" : "+33 ms", Cost::Add};
        if (SwitchRow("##camFrameGen", "Images générées dans la caméra", camBadge,
                s.frameGen ? "OBS reçoit aussi les images calculées : 60 images/s fluides pour un jeu à 30 images/s."
                           : "Active d'abord « Images générées » dans l'onglet Fluidité.",
                &s.virtualCamFrameGen, inner))
            out.settingsChanged = true;
        ImGui::EndDisabled();
    }

    RowSeparator(inner);
    RowTitle("Nom dans OBS", {}, inner);
    if (!cameraNameInit_) {
        strncpy_s(cameraNameBuf_, s.virtualCamName.c_str(), _TRUNCATE);
        cameraNameInit_ = true;
    }
    const float applyW = S(96);
    ImGui::SetNextItemWidth(inner - applyW - S(6));
    ImGui::InputText("##vcamname", cameraNameBuf_, sizeof(cameraNameBuf_));
    ImGui::SameLine(0, S(6));
    const std::string typed = cameraNameBuf_;
    const bool nameChanged = !typed.empty() && typed != s.virtualCamName;
    const bool needsRename = installed && Utf8(info.Name()) != typed && !typed.empty();
    ImGui::BeginDisabled(!(nameChanged || needsRename));
    if (ImGui::Button(installed ? "Renommer" : "OK", ImVec2(applyW, 0))) {
        s.virtualCamName = typed;
        out.settingsChanged = true;
        if (installed) out.cameraInstall = true;
    }
    ImGui::EndDisabled();
    Tooltip("Après un changement de nom, choisis à nouveau la caméra dans OBS.");
    ImGui::EndDisabled();
    EndCard(w);

    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::BeginDisabled(in.cameraBusy);
    if (!installed) {
        if (PrimaryButton(ICON_DOWNLOAD "  Installer la caméra virtuelle", ImVec2(w, S(40)))) out.cameraInstall = true;
        FaintNote("Pour ton compte Windows, sans droits administrateur. Visible dans OBS, Discord, Teams, Zoom…", w);
    } else {
        if (ImGui::Button(ICON_TRASH "  Désinstaller la caméra virtuelle", ImVec2(w, 0))) out.cameraUninstall = true;
    }
    if (!info.machine) {
        if (ImGui::Button(ICON_SHIELD "  Installer pour tous les comptes (admin)", ImVec2(w, 0))) out.cameraInstallMachine = true;
        Tooltip("Seulement si une application ne voit pas la caméra installée pour ton compte.");
    }
    ImGui::EndDisabled();
    ImGui::Dummy(ImVec2(0, S(2)));
    const std::string guide = "Image en 1920 × 1080 (bandes noires si besoin). Dans OBS : Sources > + > Périphérique de "
                              "capture vidéo > « " +
                              (installed ? Utf8(info.Name()) : s.virtualCamName) + " ».";
    FaintNote(guide.c_str(), w);
}

// ---- Avancé

void UiLayer::DrawAdvancedTab(const UiFrameInput& in, UiActions& out, float w)
{
    Settings& s = *settings_;
    const PipelineStatus& st = *in.status;
    const float inner = w - S(28);

    BeginCard("MESURES");
    if (SwitchRow("##stats", "Afficher les mesures (F3)", {}, "Ce que PassView ajoute vraiment, image par image.",
            &s.showStats, inner))
        out.settingsChanged = true;
    EndCard(w);

    // Only for cards that send JPEG (USB 2.0).
    if (CompressesOverUsb(st.usb) || st.mode.format == PixelFormat::MJPEG) {
        BeginCard("DÉCODAGE DU JPEG DE LA CARTE");
        RowTitle("Décodeur", {}, inner);
        RowHelp("libjpeg-turbo, celui de PassView, est le plus rapide et permet de nettoyer la compression.", inner);
        int dec = s.mjpegWithMediaFoundation ? 1 : 0;
        if (Segmented("##dec", &dec, {"libjpeg-turbo", "Media Foundation"}, inner)) {
            s.mjpegWithMediaFoundation = dec == 1;
            out.videoSourceChanged = out.settingsChanged = true;
        }
        if (!s.mjpegWithMediaFoundation) {
            RowSeparator(inner);
            if (SwitchRow("##jpeggpu", "Décompresser sur la carte graphique", {"−1 ms", Cost::Gain},
                    "Même image, prête environ 1 ms plus tôt. À couper seulement si l'image s'affiche mal.",
                    &s.mjpegGpuDecode, inner))
                out.settingsChanged = true;
        }
        EndCard(w);
    }

    BeginCard("APPLICATION");
    if (SwitchRow("##updates", "Chercher les nouvelles versions", {},
            "Au démarrage, demande à GitHub si une version plus récente existe. Rien d'autre n'est envoyé.",
            &s.checkUpdates, inner))
        out.settingsChanged = true;
    EndCard(w);

    ImGui::Dummy(ImVec2(0, S(4)));
    if (ImGui::Button(ICON_FOLDER_OPEN "  Ouvrir le dossier des journaux", ImVec2(w, 0))) out.openLogsFolder = true;
    if (ImGui::Button(ICON_CIRCLE_INFO "  Revoir l'écran d'accueil", ImVec2(w, 0))) {
        welcomeDismissed_ = false;
        s.firstRunDone = false;
        settingsOpen_ = false;
    }
    ImGui::Dummy(ImVec2(0, S(8)));
    ImGui::PushFont(nullptr, size::Small);
    ImGui::TextColored(color::TextFaint, "PassView %s · licence MIT", PASSVIEW_VERSION);
    ImGui::PopFont();
}

// ---------------------------------------------------------------------------------------------
// Welcome screen (first launch)

void UiLayer::DrawWelcome(const UiFrameInput& in, UiActions& out)
{
    const PipelineStatus& st = *in.status;
    const float a = welcomeAnim_.value;
    const ImGuiViewport* vp = ImGui::GetMainViewport();

    // Dim whatever is behind (live video if the card already streams).
    ImGui::GetBackgroundDrawList()->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y),
        U32(color::Background, 0.97f * a));

    const float width = std::min(vp->WorkSize.x - S(48), S(540));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f + (1.0f - a) * S(20)),
        ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(width, 0));
    ImGui::SetNextWindowBgAlpha(0.0f);
    ImGui::Begin("##welcome", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize);
    const float inner = width - ImGui::GetStyle().WindowPadding.x * 2;

    const float logoH = S(76);
    const float logoW = wordmark_.WidthFor(logoH);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (inner - logoW) * 0.5f);
    wordmark_.Draw(in.device, logoH, a);
    ImGui::Dummy(ImVec2(0, S(6)));

    ImGui::PushFont(fonts_.regular, size::Body + 2);
    CenteredWrapped("Joue sur ta console dans cette fenêtre, sans latence ajoutée.\nEt partage le même flux dans OBS.",
        inner, color::TextDim);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, S(18)));

    // Detection card
    ImGui::PushStyleColor(ImGuiCol_ChildBg, color::Surface); // opaque: the video behind must not bleed through
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(16));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(18), S(16)));
    ImGui::BeginChild("##detect", ImVec2(inner, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    const bool found = !st.deviceName.empty() &&
                       (st.state == PipelineState::Streaming || st.state == PipelineState::Opening || st.state == PipelineState::NoSignal);
    if (found) {
        ImGui::PushFont(fonts_.semibold, size::Title);
        ImGui::TextColored(color::Good, ICON_CHECK);
        ImGui::PopFont();
        ImGui::SameLine(0, S(14));
        ImGui::BeginGroup();
        ImGui::PushFont(fonts_.semibold, size::Body + 1);
        ImGui::Text("%s détectée", Utf8(st.deviceName).c_str());
        ImGui::PopFont();
        const VideoMode& m = st.mode;
        ImGui::TextColored(color::TextDim, "Meilleur mode : %s", LongMode(m).c_str());
        if (st.state == PipelineState::NoSignal) ImGui::TextColored(color::Warn, "Pas encore d'image : allume ta console.");
        ImGui::EndGroup();
    } else if (st.state == PipelineState::DeviceBusy || st.state == PipelineState::Error) {
        ImGui::PushFont(fonts_.semibold, size::Title);
        ImGui::TextColored(color::Warn, ICON_TRIANGLE_EXCLAMATION);
        ImGui::PopFont();
        ImGui::SameLine(0, S(14));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner - S(80));
        ImGui::TextWrapped("%s", st.message.c_str());
        ImGui::PopTextWrapPos();
    } else {
        Spinner(S(13), S(3), U32(color::Accent));
        ImGui::SameLine(0, S(14));
        ImGui::BeginGroup();
        ImGui::PushFont(fonts_.semibold, size::Body + 1);
        ImGui::TextUnformatted("Recherche de ta carte de capture…");
        ImGui::PopFont();
        ImGui::TextColored(color::TextDim, "Branche-la en USB : PassView la trouve tout seul.");
        ImGui::EndGroup();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    ImGui::Dummy(ImVec2(0, S(22)));
    const ImVec2 bsize(S(240), S(50));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (inner - bsize.x) * 0.5f);
    ImGui::PushFont(fonts_.semibold, size::Body + 2);
    if (PrimaryButton(found ? "C'est parti  " ICON_ARROW_RIGHT : "Continuer  " ICON_ARROW_RIGHT, bsize)) {
        settings_->firstRunDone = true;
        welcomeDismissed_ = true;
        out.settingsChanged = true;
        // The virtual camera is ready for OBS right away (per-user install, no UAC prompt).
        if (in.cameraInstall && !in.cameraInstall->Installed() && settings_->virtualCamEnabled) out.cameraInstall = true;
    }
    ImGui::PopFont();

    ImGui::Dummy(ImVec2(0, S(18)));
    ImGui::PushFont(nullptr, size::Small);
    CenteredWrapped("F11 ou double-clic : plein écran   ·   M : couper le son   ·   F3 : mesures   ·   Ctrl+, : réglages",
        inner, color::TextFaint);
    ImGui::PopFont();

    ImGui::End();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------------------------------------

void UiLayer::DrawToast(float dt)
{
    if (toastTime_ > 0.0f) toastTime_ -= dt;
    toastAnim_.Update(toastTime_ > 0.0f ? 1.0f : 0.0f, dt, 14.0f);
    if (toastAnim_.value < 0.01f || toast_.empty()) return;

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, toastAnim_.value);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, S(20));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(18), S(10)));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.067f, 0.075f, 0.102f, 0.92f));
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + S(22) - (1.0f - toastAnim_.value) * S(10)),
        ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::Begin("##toast", nullptr,
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav);
    if (toastIcon_) {
        ImGui::TextColored(color::AccentHover, "%s", toastIcon_);
        ImGui::SameLine(0, S(10));
    }
    ImGui::TextUnformatted(toast_.c_str());
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

} // namespace pv::ui
