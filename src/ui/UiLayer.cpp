#include "ui/UiLayer.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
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
            tip = "Images générées actives : RIFE calcule une image sur deux (+33 ms).";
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

void UiLayer::DrawSettingsPanel(const UiFrameInput& in, UiActions& out)
{
    Settings& s = *settings_;
    const PipelineStatus& st = *in.status;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float width = std::min(S(400), vp->WorkSize.x * 0.9f);
    const float t = EaseOutCubic(panelAnim_.value);
    const float margin = S(12);
    const float x = vp->WorkPos.x + vp->WorkSize.x - (width + margin) * t;

    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::min(1.0f, panelAnim_.value * 1.4f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(22), S(18)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.071f, 0.078f, 0.106f, 0.97f));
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

    ImGui::BeginChild("##scroll", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    const float full = ImGui::GetContentRegionAvail().x - S(8); // keep air between controls and the scrollbar

    // ---- Newer version on GitHub (only when the startup check found one)
    if (!in.newVersion.empty()) {
        ImGui::Dummy(ImVec2(0, S(6)));
        ImGui::TextColored(color::AccentHover, ICON_DOWNLOAD "  PassView %s est disponible", in.newVersion.c_str());
        ImGui::PushFont(nullptr, size::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full);
        ImGui::TextWrapped("Tu as la version %s. La page de téléchargement s'ouvre dans ton navigateur.", PASSVIEW_VERSION);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
        if (PrimaryButton("Télécharger la nouvelle version", ImVec2(full, S(38)))) out.openUpdatePage = true;
    }

    // ---- Video source
    SectionHeader("SOURCE VIDÉO");
    const DeviceEntry* current = nullptr;
    if (in.devices) {
        for (const auto& d : *in.devices)
            if (d.info.symbolicLink == st.deviceLink) current = &d;
    }
    ImGui::TextUnformatted("Carte de capture");
    {
        const std::string preview = s.deviceLink.empty()
                                        ? (st.deviceName.empty() ? std::string("Automatique") : "Automatique · " + Utf8(st.deviceName))
                                        : Utf8(s.deviceName);
        ImGui::SetNextItemWidth(full - S(44));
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
        ImGui::SameLine(0, S(6));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - S(2));
        if (IconButton("##refresh", ICON_ROTATE, S(36), false, "Rechercher à nouveau les cartes")) out.refreshDevices = true;
    }

    ImGui::TextUnformatted("Résolution, fréquence et format");
    {
        std::string preview = s.autoMode ? "Automatique" : std::format("{} × {} · {:.4g} fps · {}", s.modeWidth, s.modeHeight, s.modeFps, s.modeFormat);
        if (s.autoMode && st.bestMode) preview += " · " + ShortMode(*st.bestMode);
        ImGui::SetNextItemWidth(full);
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
    {
        // Current state line
        const bool live = st.state == PipelineState::Streaming;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        Led(ImGui::GetWindowDrawList(), ImVec2(p.x + S(5), p.y + ImGui::GetTextLineHeight() * 0.5f), S(3.5f),
            U32(live ? color::Good : color::Warn), live);
        ImGui::SetCursorScreenPos(ImVec2(p.x + S(16), p.y));
        ImGui::PushFont(nullptr, size::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full - S(16));
        if (live && st.mode.width) {
            std::string line = "En direct : " + LongMode(st.mode);
            if (!st.decoder.empty() && st.decoder != "aucun") line += " · décodage " + st.decoder;
            ImGui::TextWrapped("%s", line.c_str());
        } else {
            ImGui::TextWrapped("%s", ToString(st.state));
        }
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    // ---- Display
    SectionHeader("AFFICHAGE");
    ImGui::TextUnformatted("Image");
    int scale = s.stretch ? 1 : 0;
    if (Segmented("##scale", &scale, {"Conserver le ratio", "Étirer"}, full)) {
        s.stretch = scale == 1;
        out.settingsChanged = true;
    }

    ImGui::Dummy(ImVec2(0, S(4)));
    {
        const int pct = static_cast<int>(std::lround(s.sharpness * 100.0f));
        const std::string value = pct <= 0 ? "Désactivée" : std::format("{} %", pct);
        ImGui::BeginGroup();
        SettingLabel("Netteté",
            "Rend l'image plus nette à l'écran (AMD FidelityFX CAS), images générées comprises : les bords et les "
            "petits détails ressortent, sans halo sur les zones unies. Aucune latence en plus. 50 % est un bon "
            "départ ; trop haut, le bruit de la carte ressort aussi. La caméra virtuelle reçoit l'image d'origine.");
        ImGui::EndGroup();
        ImGui::SameLine(full - ImGui::CalcTextSize(value.c_str()).x);
        ImGui::PushStyleColor(ImGuiCol_Text, pct <= 0 ? color::TextFaint : color::TextDim);
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopStyleColor();
        float v = s.sharpness;
        if (SlimSlider("##sharpness", &v, full, ImGui::GetFrameHeight())) {
            s.sharpness = std::round(v * 20.0f) / 20.0f; // steps of 5 %
            out.settingsChanged = true;
        }
    }

    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::BeginGroup();
    SettingLabel("Nettoyer la compression (expérimental)",
        "Désactivé par défaut : avec une vraie carte USB 2.0, il a fait perdre des images et un PC s'est figé "
        "peu après ; la cause est encore cherchée. "
        "Les cartes USB 2.0 compressent l'image en JPEG, comme une photo : petits carrés, contours qui "
        "bavent. PassView reçoit alors ce JPEG lui-même et en efface les défauts sur la carte graphique "
        "(≈ 1 ms de calcul), sans jamais s'éloigner de ce que la carte a envoyé. Ne change rien pour les "
        "cartes qui envoient l'image sans compression (USB 3).");
    ImGui::EndGroup();
    {
        const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
        ImGui::SameLine(full - sw);
        if (ToggleSwitch("##jpegclean", &s.jpegCleanup)) {
            out.settingsChanged = true;
            // On USB 2.0 the card's mode changes (its JPEG, or Windows' decode of it): reopen it.
            if (in.status && CompressesOverUsb(in.status->usb)) out.videoSourceChanged = true;
        }
    }
    if (s.jpegCleanup && in.status && in.status->state == PipelineState::Streaming) {
        ImGui::Dummy(ImVec2(0, S(2)));
        const VideoMode& m = in.status->mode;
        const bool raw = m.format == PixelFormat::NV12 || m.format == PixelFormat::YUY2;
        const double bytes = double(m.width) * m.height * (m.format == PixelFormat::YUY2 ? 2.0 : 1.5) * m.Fps();
        const bool windowsDecodes = CompressesOverUsb(in.status->usb) && raw && bytes > kUsb2BytesPerSecond;
        const char* state =
            in.jpegCleaned                                                       ? "Actif : ta carte envoie du JPEG, ses défauts sont effacés."
            : m.format == PixelFormat::MJPEG && in.status->decoder == "Media Foundation"
                ? "Inactif : le décodeur MJPEG « Media Foundation » est choisi (Avancé). Le nettoyage marche avec celui de PassView."
            : windowsDecodes ? "Inactif : ce mode est décompressé par Windows. Mets la résolution sur « Automatique »."
                             : "Rien à nettoyer : ta carte envoie l'image sans compression.";
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImVec4 led = in.jpegCleaned ? color::Good : color::TextFaint;
        Led(ImGui::GetWindowDrawList(), ImVec2(p.x + S(5), p.y + ImGui::GetTextLineHeight() * 0.5f), S(3.5f), U32(led),
            in.jpegCleaned);
        ImGui::SetCursorScreenPos(ImVec2(p.x + S(16), p.y));
        ImGui::PushFont(nullptr, size::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full - S(16));
        ImGui::TextWrapped("%s", state);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::BeginGroup();
    SettingLabel("VSync", "Désactivée = latence minimale (recommandé). Active-la seulement si tu vois des déchirures gênantes.");
    ImGui::EndGroup();
    {
        const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
        ImGui::SameLine(full - sw);
        if (ToggleSwitch("##vsync", &s.vsync)) out.settingsChanged = true;
    }

    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::BeginGroup();
    SettingLabel("Images générées (30 → 60 i/s)",
        "Pour les jeux à 30 images/s : RIFE, un réseau de neurones, calcule l'image manquante entre deux images "
        "du jeu. Plus fluide, mais ajoute 33 ms de latence (50 ms en fluidité Max, touche G). Le son est retardé "
        "d'autant : il reste synchronisé. Demande une carte graphique compatible Vulkan.");
    ImGui::EndGroup();
    {
        const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
        ImGui::SameLine(full - sw);
        if (ToggleSwitch("##framegen", &s.frameGen)) out.frameGenToggled = out.settingsChanged = true;
    }
    if (s.frameGen) {
        ImGui::Dummy(ImVec2(0, S(2)));
        std::string state;
        if (in.rifeState == 3)
            state = "RIFE indisponible (" + in.rifeInfo + ") : les images passent sans images générées.";
        else if (in.rifeState != 2)
            state = "Chargement de RIFE… (les images passent directement en attendant)";
        else if (in.frameGenActive)
            state = "Actif : une image sur deux est calculée par RIFE sur " + in.rifeInfo + ".";
        else if (in.cardAt30 && !s.frameGenDouble)
            state = "En veille : ta carte n'envoie que 30 images/s. Active « Carte à 30 images/s » plus bas.";
        else
            state = "En veille : rien n'est ajouté (jeu à plus de 30 images/s ou image fixe).";
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImVec4 led = in.frameGenActive ? color::Good : color::TextFaint;
        Led(ImGui::GetWindowDrawList(), ImVec2(p.x + S(5), p.y + ImGui::GetTextLineHeight() * 0.5f), S(3.5f), U32(led),
            in.frameGenActive);
        ImGui::SetCursorScreenPos(ImVec2(p.x + S(16), p.y));
        ImGui::PushFont(nullptr, size::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full - S(16));
        ImGui::TextWrapped("%s", state.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();

        ImGui::Dummy(ImVec2(0, S(4)));
        SettingLabel("Précision du mouvement",
            "Haute : RIFE regarde l'image en 1088 pixels de large au lieu de 960. Les petits objets et les "
            "mouvements fins sont plus justes, sans latence en plus, mais la carte graphique travaille ≈ 30 % "
            "de plus. Si elle est trop occupée, PassView passe en Normale, puis réessaie la Haute tout seul.");
        int precision = s.frameGenHighPrecision ? 1 : 0;
        if (Segmented("##precision", &precision, {"Normale", "Haute"}, full)) {
            s.frameGenHighPrecision = precision == 1;
            out.precisionChanged = out.settingsChanged = true;
        }
        if (in.precisionFallback) {
            ImGui::PushFont(nullptr, size::Small);
            ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full);
            ImGui::TextWrapped("La carte graphique est très occupée : Normale est utilisée en attendant, la Haute "
                               "reviendra toute seule.");
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }

        ImGui::Dummy(ImVec2(0, S(4)));
        SettingLabel("Fluidité",
            "Max : chaque image attend une image de plus (50 ms de latence au lieu de 33). Quand le jeu envoie une "
            "image en retard, RIFE calcule deux images au lieu de montrer la même deux fois : moins d'à-coups. RIFE "
            "a aussi deux fois plus de temps pour chaque image, ce qui aide la précision Haute.");
        int smooth = s.frameGenSmooth ? 1 : 0;
        if (Segmented("##smooth", &smooth, {"Normale", "Max"}, full)) {
            s.frameGenSmooth = smooth == 1;
            out.smoothChanged = out.settingsChanged = true;
        }

        ImGui::Dummy(ImVec2(0, S(4)));
        ImGui::BeginGroup();
        SettingLabel("Carte à 30 images/s : 60 à l'écran",
            "Pour les cartes qui n'envoient que 30 images/s au PC : PassView ajoute une image calculée par RIFE "
            "entre deux images de la carte. Même délai que les images générées (33 ms, 50 en fluidité Max). "
            "Sans effet avec une carte à 60 images/s.");
        ImGui::EndGroup();
        {
            const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
            ImGui::SameLine(full - sw);
            if (ToggleSwitch("##double30", &s.frameGenDouble)) out.doubleChanged = out.settingsChanged = true;
        }
    }

    ImGui::Dummy(ImVec2(0, S(4)));
    SettingLabel("Plage de couleurs", "Si les noirs paraissent gris ou les ombres bouchées, essaie une autre plage.");
    int range = static_cast<int>(s.colorRange);
    if (Segmented("##range", &range, {"Auto", "Limitée", "Complète"}, full)) {
        s.colorRange = static_cast<ColorRangeOverride>(range);
        out.settingsChanged = true;
    }

    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::BeginGroup();
    SettingLabel("Mesures de latence (F3)", "Affiche ce que PassView ajoute réellement, image par image.");
    ImGui::EndGroup();
    {
        const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
        ImGui::SameLine(full - sw);
        if (ToggleSwitch("##stats", &s.showStats)) out.settingsChanged = true;
    }

    DrawAudioSection(in, out, full);
    DrawCameraSection(in, out, full);

    // ---- Advanced
    SectionHeader("AVANCÉ");
    SettingLabel("Décodeur MJPEG", "Utilisé seulement si la carte envoie du MJPEG. libjpeg-turbo est le plus rapide.");
    int dec = s.mjpegWithMediaFoundation ? 1 : 0;
    if (Segmented("##dec", &dec, {"libjpeg-turbo", "Media Foundation"}, full)) {
        s.mjpegWithMediaFoundation = dec == 1;
        out.videoSourceChanged = out.settingsChanged = true;
    }
    if (!s.mjpegWithMediaFoundation) {
        ImGui::Dummy(ImVec2(0, S(4)));
        ImGui::BeginGroup();
        SettingLabel("Décompresser sur la carte graphique",
            "Même image, prête environ 1 ms plus tôt. À couper seulement si l'image MJPEG s'affiche mal.");
        ImGui::EndGroup();
        const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
        ImGui::SameLine(full - sw);
        if (ToggleSwitch("##jpeggpu", &s.mjpegGpuDecode)) out.settingsChanged = true;
    }
    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::BeginGroup();
    SettingLabel("Chercher les nouvelles versions", "Au démarrage, demande à GitHub si une version plus récente existe. Rien d'autre n'est envoyé.");
    ImGui::EndGroup();
    {
        const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
        ImGui::SameLine(full - sw);
        if (ToggleSwitch("##updates", &s.checkUpdates)) out.settingsChanged = true;
    }
    ImGui::Dummy(ImVec2(0, S(6)));
    if (ImGui::Button(ICON_FOLDER_OPEN "  Ouvrir le dossier des journaux", ImVec2(full, 0))) out.openLogsFolder = true;
    if (ImGui::Button(ICON_CIRCLE_INFO "  Revoir l'écran d'accueil", ImVec2(full, 0))) {
        welcomeDismissed_ = false;
        s.firstRunDone = false;
        settingsOpen_ = false;
    }

    ImGui::Dummy(ImVec2(0, S(14)));
    ImGui::PushFont(nullptr, size::Small);
    ImGui::TextColored(color::TextFaint, "PassView %s · licence MIT", PASSVIEW_VERSION);
    ImGui::PopFont();
    ImGui::EndChild();

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

// ---------------------------------------------------------------------------------------------
// Settings: audio

namespace {

// Right-aligned switch on the same line as a SettingLabel group.
bool RightSwitch(const char* id, bool* v, float full)
{
    const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
    ImGui::SameLine(full - sw);
    return ToggleSwitch(id, v);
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

void UiLayer::DrawAudioSection(const UiFrameInput& in, UiActions& out, float full)
{
    Settings& s = *settings_;
    SectionHeader("AUDIO");

    ImGui::BeginGroup();
    SettingLabel("Jouer le son de la carte", "Le son de la console sort sur tes haut-parleurs ou ton casque.");
    ImGui::EndGroup();
    if (RightSwitch("##audioOn", &s.audioEnabled, full)) out.audioChanged = out.settingsChanged = true;

    ImGui::BeginDisabled(!s.audioEnabled);
    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::TextUnformatted("Entrée (son de la carte)");
    if (AudioCombo("##audioIn", "Automatique : entrée audio de la carte", in.audioInputs, s.audioInputId, s.audioInputName, full))
        out.audioChanged = out.settingsChanged = true;
    ImGui::TextUnformatted("Sortie");
    if (AudioCombo("##audioOut", "Sortie par défaut de Windows", in.audioOutputs, s.audioOutputId, s.audioOutputName, full))
        out.audioChanged = out.settingsChanged = true;

    // Live state: LED + text + level meter.
    if (const AudioStatus* au = in.audio) {
        const bool running = au->state == AudioState::Running;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImVec4 led = running ? color::Good : au->state == AudioState::Error ? color::Bad : color::Warn;
        Led(ImGui::GetWindowDrawList(), ImVec2(p.x + S(5), p.y + ImGui::GetTextLineHeight() * 0.5f), S(3.5f), U32(led), running);
        ImGui::SetCursorScreenPos(ImVec2(p.x + S(16), p.y));
        ImGui::PushFont(nullptr, size::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full - S(16));
        std::string line;
        if (!s.audioEnabled) line = "Son désactivé";
        else if (running) line = std::format("{} → {} · {:.0f} ms en file", Utf8(au->inputName), Utf8(au->outputName), au->bufferedMs);
        else line = au->message.empty() ? "Démarrage…" : au->message;
        ImGui::TextWrapped("%s", line.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
        if (running && au->level >= 0.0f) {
            const ImVec2 m = ImGui::GetCursorScreenPos();
            const float h = S(4);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(ImVec2(m.x + S(16), m.y), ImVec2(m.x + full, m.y + h), IM_COL32(255, 255, 255, 20), h);
            // Perceptual scale: -60 dB .. 0 dB.
            const float db = au->level > 0.0f ? 20.0f * std::log10(au->level) : -60.0f;
            const float t = std::clamp((db + 60.0f) / 60.0f, 0.0f, 1.0f);
            if (t > 0.0f)
                dl->AddRectFilled(ImVec2(m.x + S(16), m.y), ImVec2(m.x + S(16) + (full - S(16)) * t, m.y + h),
                    U32(t > 0.95f ? color::Warn : color::Good), h);
            ImGui::Dummy(ImVec2(full, h + S(2)));
        }
    }
    ImGui::PushFont(nullptr, size::Small);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full);
    ImGui::TextColored(color::TextFaint,
        "Pour OBS : ajoute une source « Capture audio entrant » sur l'entrée audio de la carte (voir le guide OBS).");
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    ImGui::EndDisabled();
}

// ---------------------------------------------------------------------------------------------
// Settings: virtual camera

void UiLayer::DrawCameraSection(const UiFrameInput& in, UiActions& out, float full)
{
    Settings& s = *settings_;
    const CameraInstallInfo info = in.cameraInstall ? *in.cameraInstall : CameraInstallInfo{};
    const bool installed = info.Installed();
    SectionHeader("CAMÉRA VIRTUELLE");

    // State line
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
        const ImVec2 p = ImGui::GetCursorScreenPos();
        Led(ImGui::GetWindowDrawList(), ImVec2(p.x + S(5), p.y + ImGui::GetTextLineHeight() * 0.5f), S(3.5f), U32(led), glow);
        ImGui::SetCursorScreenPos(ImVec2(p.x + S(16), p.y));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full - S(16));
        ImGui::TextWrapped("%s", line.c_str());
        ImGui::PopTextWrapPos();
    }

    ImGui::BeginDisabled(in.cameraBusy);
    if (installed) {
        ImGui::Dummy(ImVec2(0, S(4)));
        ImGui::BeginGroup();
        SettingLabel("Envoyer l'image", "Coupe pour masquer le jeu dans OBS sans fermer PassView.");
        ImGui::EndGroup();
        if (RightSwitch("##camOn", &s.virtualCamEnabled, full)) out.cameraToggled = out.settingsChanged = true;

        ImGui::Dummy(ImVec2(0, S(4)));
        ImGui::BeginDisabled(!s.frameGen);
        ImGui::BeginGroup();
        SettingLabel("Images générées dans la caméra",
            s.frameGen ? "OBS reçoit aussi les images calculées : 60 images/s fluides pour un jeu à 30 images/s. "
                         "Le flux de la caméra prend le même retard que l'écran (33 ms)."
                       : "Active d'abord « Images générées » dans Affichage.");
        ImGui::EndGroup();
        if (RightSwitch("##camFrameGen", &s.virtualCamFrameGen, full)) out.settingsChanged = true;
        ImGui::EndDisabled();
    }

    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::TextUnformatted("Nom dans OBS");
    if (!cameraNameInit_) {
        strncpy_s(cameraNameBuf_, s.virtualCamName.c_str(), _TRUNCATE);
        cameraNameInit_ = true;
    }
    const float applyW = S(96);
    ImGui::SetNextItemWidth(full - applyW - S(6));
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

    ImGui::Dummy(ImVec2(0, S(6)));
    if (!installed) {
        if (PrimaryButton(ICON_DOWNLOAD "  Installer la caméra virtuelle", ImVec2(full, S(40)))) out.cameraInstall = true;
        ImGui::PushFont(nullptr, size::Small);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full);
        ImGui::TextColored(color::TextFaint, "Pour ton compte Windows, sans droits administrateur. Visible dans OBS, Discord, Teams, Zoom…");
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
    } else {
        if (ImGui::Button(ICON_TRASH "  Désinstaller la caméra virtuelle", ImVec2(full, 0))) out.cameraUninstall = true;
    }
    if (!info.machine) {
        if (ImGui::Button(ICON_SHIELD "  Installer pour tous les comptes (admin)", ImVec2(full, 0))) out.cameraInstallMachine = true;
        Tooltip("Seulement si une application ne voit pas la caméra installée pour ton compte.");
    }
    ImGui::EndDisabled();

    ImGui::PushFont(nullptr, size::Small);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + full);
    ImGui::TextColored(color::TextFaint,
        "Image fixe en 1920 × 1080 (bandes noires si besoin). Dans OBS : Sources > + > Périphérique de capture vidéo > « %s ».",
        installed ? Utf8(info.Name()).c_str() : s.virtualCamName.c_str());
    ImGui::PopTextWrapPos();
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
