#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

#include "app/resource.h"
#include "audio/AudioDevices.h"
#include "audio/AudioEngine.h"
#include "config/Settings.h"
#include "vcam/CameraOutput.h"
#include "vcam/CameraRegistration.h"
#include "pipeline/VideoPipeline.h"
#include "ui/StatsOverlay.h"
#include "ui/SvgTexture.h"
#include "ui/Theme.h"
#include "ui/Widgets.h"

namespace pv::ui {

struct UiFrameInput {
    ID3D11Device* device = nullptr;
    const PipelineStatus* status = nullptr;
    const std::vector<DeviceEntry>* devices = nullptr; // only when NeedsDeviceList()
    bool videoVisible = false;
    bool fullscreen = false;
    OverlayInputs overlay;

    const CameraStatus* camera = nullptr;
    const CameraInstallInfo* cameraInstall = nullptr;
    bool cameraBusy = false; // an install/uninstall is running
    bool frameGenActive = false; // a 30 images/s game is being doubled by RIFE
    bool cardAt30 = false;       // the card itself sends 30 images/s (or less): see "Carte à 30 images/s"
    int rifeState = 0;           // RifeEngine::State: 0 off, 1 loading, 2 ready, 3 failed
    std::string rifeInfo;        // GPU name, or why RIFE is unavailable
    bool precisionFallback = false; // a lighter precision than asked used for a while (the GPU did not keep up)
    bool jpegCleaned = false;       // "Nettoyer la compression" cleaned the last picture
    const AudioStatus* audio = nullptr;
    const std::vector<AudioDeviceInfo>* audioInputs = nullptr;  // only when NeedsDeviceList()
    const std::vector<AudioDeviceInfo>* audioOutputs = nullptr;
    std::string newVersion; // newer PassView release on GitHub, empty = none (or not checked)
    double delayMs = 0;     // delay PassView adds, arrival -> screen, over the last second (0 = unknown)
};

// What the user asked for this frame; App applies it.
struct UiActions {
    bool toggleFullscreen = false;
    bool videoSourceChanged = false; // device / mode / decoder → reconfigure the pipeline
    bool refreshDevices = false;
    bool settingsChanged = false;    // persist settings.json
    bool frameGenToggled = false;
    bool precisionChanged = false; // Précision du mouvement
    bool smoothChanged = false;    // Fluidité (normale / max)
    bool doubleChanged = false;    // Carte à 30 images/s : 60 à l'écran
    bool openLogsFolder = false;
    bool openUpdatePage = false; // release page of the newer version, in the browser
    bool exportCsv = false;
    bool resetStats = false;

    bool audioChanged = false;  // enabled / input / output → reconfigure audio
    bool volumeChanged = false; // volume / mute
    bool cameraToggled = false; // send or stop the picture
    bool cameraInstall = false; // (re)register for this account with settings name
    bool cameraInstallMachine = false;
    bool cameraUninstall = false;
};

// Everything drawn on top of the video. When the video plays and the mouse is idle,
// it draws nothing at all: the picture gets 100 % of the window.
class UiLayer {
public:
    void Init(Settings* settings) { settings_ = settings; }
    void SetFonts(const Fonts& f) { fonts_ = f; }
    void ReleaseGpu();

    void NotifyActivity();
    void NotifyMouseLeave();
    bool CursorHidden() const { return cursorHidden_; }
    bool NeedsDeviceList() const { return settingsOpen_ || panelAnim_.value > 0.0f || WelcomeVisible(); }
    bool WelcomeVisible() const { return settings_ && !settings_->firstRunDone && !welcomeDismissed_; }

    // True while the user interacts with the UI: the app then redraws at >= 60 Hz even
    // if the capture delivers fewer frames (e.g. a 30 fps mode).
    bool IsInteractive() const
    {
        return settingsOpen_ || panelAnim_.value > 0.0f || WelcomeVisible() || toastAnim_.value > 0.0f || barAnim_.value > 0.0f;
    }

    void ToggleSettings() { settingsOpen_ = !settingsOpen_; NotifyActivity(); }
    bool CloseTopmost(); // Esc: closes the settings panel first. Returns true if it consumed the key.
    void ShowToast(std::string text, const char* icon = nullptr, float seconds = 1.8f);
    void ForceWelcome() { welcomeDismissed_ = false; }
    void OpenSettings(int tab); // tab: SettingsTab (--reglages)

    void Draw(const UiFrameInput& in, UiActions& out);

private:
    void DrawStatusScreen(const UiFrameInput& in);
    void DrawControlBar(const UiFrameInput& in, UiActions& out, float alpha);
    void DrawSettingsPanel(const UiFrameInput& in, UiActions& out);
    void DrawWelcome(const UiFrameInput& in, UiActions& out);
    void DrawToast(float dt);
    // Settings panel: modes, tabs, and each tab's cards (see DrawSettingsPanel).
    enum SettingsTab { kTabImage, kTabSmooth, kTabAudio, kTabObs, kTabAdvanced, kTabCount };
    void DrawModes(const UiFrameInput& in, UiActions& out, float width);
    void ApplyMode(int mode, const UiFrameInput& in, UiActions& out);
    void DrawTabs(float width);
    void DrawImageTab(const UiFrameInput& in, UiActions& out, float width);
    void DrawSmoothTab(const UiFrameInput& in, UiActions& out, float width);
    void DrawAudioTab(const UiFrameInput& in, UiActions& out, float width);
    void DrawObsTab(const UiFrameInput& in, UiActions& out, float width);
    void DrawAdvancedTab(const UiFrameInput& in, UiActions& out, float width);
    void BeginCard(const char* title); // rounded block of settings (title above it, optional)
    void EndCard(float width);

    int settingsTab_ = kTabImage;
    ImDrawListSplitter cardSplit_; // a card's background is drawn under its content (EndCard)
    ImVec2 cardTop_{};
    char cameraNameBuf_[64]{};
    bool cameraNameInit_ = false;

    Settings* settings_ = nullptr;
    Fonts fonts_;
    SvgTexture symbol_{IDR_LOGO_SYMBOL};
    SvgTexture wordmark_{IDR_LOGO_HORIZONTAL};
    StatsOverlay overlay_;

    int64_t lastActivity_ = 0;
    bool mouseInside_ = true;
    bool cursorHidden_ = false;
    bool settingsOpen_ = false;
    bool welcomeDismissed_ = false;
    bool barHovered_ = false;
    Tween barAnim_;
    Tween panelAnim_;
    Tween welcomeAnim_{1.0f};

    std::string toast_;
    const char* toastIcon_ = nullptr;
    float toastTime_ = 0.0f;
    Tween toastAnim_;
};

} // namespace pv::ui
