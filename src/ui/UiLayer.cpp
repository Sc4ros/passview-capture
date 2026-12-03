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

void UiLayer::ShowToast(std::string text, const char* icon)
{
    toast_ = std::move(text);
    toastIcon_ = icon;
    toastTime_ = 1.8f;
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

    // Volume (audio arrives in a later version: shown, not yet active).
    separator();
    ImGui::BeginDisabled(true);
    const char* volIcon = settings_->muted || settings_->volume <= 0.0f ? ICON_VOLUME_XMARK
                        : settings_->volume < 0.5f                     ? ICON_VOLUME_LOW
                                                                       : ICON_VOLUME_HIGH;
    IconButton("##mute", volIcon, btn, false, "Son de la carte : bientôt disponible");
    ImGui::SameLine(0, S(2));
    vcenter(btn);
    SlimSlider("##vol", &settings_->volume, S(88), btn);
    Tooltip("Son de la carte : bientôt disponible");
    ImGui::EndDisabled();

    // Virtual camera (next step): button with its LED.
    separator();
    ImGui::BeginDisabled(true);
    {
        const char* label = "Caméra virtuelle";
        const float w = S(30) + ImGui::CalcTextSize(ICON_VIDEO).x + S(8) + ImGui::CalcTextSize(label).x + S(14);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##vcam", ImVec2(w, btn));
        Tooltip("Caméra virtuelle pour OBS : bientôt disponible");
        const float a = ImGui::GetStyle().DisabledAlpha;
        Led(dl, ImVec2(p.x + S(16), p.y + btn * 0.5f), S(4), U32(color::TextFaint, a), false);
        const float ty = p.y + (btn - ImGui::GetFontSize()) * 0.5f;
        dl->AddText(ImVec2(p.x + S(30), ty), U32(color::TextDim, a), ICON_VIDEO);
        dl->AddText(ImVec2(p.x + S(30) + ImGui::CalcTextSize(ICON_VIDEO).x + S(8), ty), U32(color::TextDim, a), label);
    }
    ImGui::EndDisabled();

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
    if (IconButton("##settings", ICON_GEAR, btn, settingsOpen_, "Réglages (Ctrl+,)")) settingsOpen_ = !settingsOpen_;

    barHovered_ = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem |
                                         ImGuiHoveredFlags_AllowWhenDisabled);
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
    ImGui::BeginGroup();
    SettingLabel("VSync", "Désactivée = latence minimale (recommandé). Active-la seulement si tu vois des déchirures gênantes.");
    ImGui::EndGroup();
    {
        const float sw = ImGui::GetFrameHeight() * 0.82f * 1.75f;
        ImGui::SameLine(full - sw);
        if (ToggleSwitch("##vsync", &s.vsync)) out.settingsChanged = true;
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

    // ---- Audio (later step)
    SectionHeader("AUDIO", "bientôt");
    ImGui::BeginDisabled(true);
    ImGui::TextUnformatted("Périphérique audio");
    ImGui::SetNextItemWidth(full);
    if (ImGui::BeginCombo("##audio", "Entrée audio de la carte")) ImGui::EndCombo();
    ImGui::EndDisabled();

    // ---- Virtual camera (later step)
    SectionHeader("CAMÉRA VIRTUELLE", "bientôt");
    ImGui::BeginDisabled(true);
    ImGui::TextUnformatted("Nom dans OBS");
    char name[64]{};
    strncpy_s(name, s.virtualCamName.c_str(), _TRUNCATE);
    ImGui::SetNextItemWidth(full);
    ImGui::InputText("##vcamname", name, sizeof(name));
    ImGui::EndDisabled();

    // ---- Advanced
    SectionHeader("AVANCÉ");
    SettingLabel("Décodeur MJPEG", "Utilisé seulement si la carte envoie du MJPEG. libjpeg-turbo est le plus rapide.");
    int dec = s.mjpegWithMediaFoundation ? 1 : 0;
    if (Segmented("##dec", &dec, {"libjpeg-turbo", "Media Foundation"}, full)) {
        s.mjpegWithMediaFoundation = dec == 1;
        out.videoSourceChanged = out.settingsChanged = true;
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
