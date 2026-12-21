#include "app/App.h"

#include <avrt.h>
#include <dbt.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <mfapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <future>
#include <mutex>
#include <thread>

#include "ui/Icons.h"
#include "ui/Theme.h"
#include "util/HResult.h"
#include "util/Strings.h"
#include "util/Threading.h"
#include "util/Time.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace pv {
namespace {

constexpr UINT_PTR kSizeMoveTimer = 1;
// Without video, the UI is redrawn at ~60 Hz. With video, only when a frame arrives.
constexpr double kIdleRedrawMs = 16.0;
// If frames stop while "streaming", still refresh the UI this often.
constexpr double kStallRedrawMs = 100.0;
// Settings are written this long after the last change (and on exit).
constexpr double kSaveDelayMs = 500.0;
// The screen is kept on this long after the video stops, so a console restart or a resolution
// change does not turn it off.
constexpr double kKeepAwakeGraceMs = 60000.0;
// VSync catch-up (App::NoteVsyncWait): after kCatchUpStreak frames in a row (half a second) that
// waited for the screen long enough, one frame is not presented (App::Tick): the next one whose picture
// is the one already on screen (a copy: nothing changes), or any after kCatchUpGrace more frames.
constexpr double kQueuedMs = 6.0; // shorter waits are left alone (the next frames would miss their refresh)
constexpr int kCatchUpStreak = 30;
constexpr int kCatchUpMaxStreak = 960; // when skipping did not help: doubled each time, up to ~16 s
constexpr int kCatchUpGrace = 180;     // 3 s
// "Carte à 30 images/s : 60 à l'écran" (App::Doubling) for cards sending fewer images per second than this.
constexpr double kDoubleBelowFps = 40.0;

std::mutex g_saveMutex;

// Opens a folder, a web page or Explorer on a file away from the picture: ShellExecute waits for
// Explorer or the browser to start, and frames arriving meanwhile never reached the screen.
void ShellOpenInBackground(std::wstring file, std::wstring params = {})
{
    std::thread([file = std::move(file), params = std::move(params)] {
        SetCurrentThreadName(L"PassView ouverture");
        // Asked by ShellExecute's documentation: Shell extensions may be involved.
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ShellExecuteW(nullptr, L"open", file.c_str(), params.empty() ? nullptr : params.c_str(), nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

PixelFormat ParseFormat(const std::string& s)
{
    if (s == "NV12") return PixelFormat::NV12;
    if (s == "YUY2") return PixelFormat::YUY2;
    if (s == "MJPEG") return PixelFormat::MJPEG;
    return PixelFormat::Unknown;
}

} // namespace

int App::Run(const AppOptions& options)
{
    options_ = options;
    settings_ = LoadSettings();
    // A benchmark run (--run-seconds) must not touch the user's settings.
    persistSettings_ = options.runSeconds <= 0 && options.pipeline.testPattern.empty() && options.frameGen == 0 &&
                       options.precision == 0 && options.smooth == 0 && options.jpegCleanup == 0 && options.double30 == 0;
    if (options.vsync) settings_.vsync = true;
    if (options.showStats || options.runSeconds > 0) settings_.showStats = true;
    if (options.frameGen) settings_.frameGen = options.frameGen >= 2;
    if (options.precision) settings_.frameGenHighPrecision = options.precision >= 2;
    if (options.smooth) {
        settings_.frameGenSmooth = options.smooth == 2;
        settings_.frameGenPredict = options.smooth == 3;
    }
    if (options.double30) settings_.frameGenDouble = options.double30 >= 2;
    if (options.jpegCleanup) settings_.jpegCleanup = options.jpegCleanup >= 2;
    if (options.runSeconds > 0) settings_.firstRunDone = true;
    ui_.Init(&settings_);
    if (options.settingsTab >= 0) ui_.OpenSettings(options.settingsTab);

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        log::Error("MFStartup: {}", HrToString(hr));
        MessageBoxW(nullptr,
            L"Media Foundation n'est pas disponible sur ce Windows.\n\nSur les éditions « N » de Windows, installe le "
            L"Media Feature Pack (Paramètres > Applications > Fonctionnalités facultatives).",
            L"PassView", MB_ICONERROR);
        return 1;
    }
    // Media Foundation's internal work queues (where capture callbacks run) get MMCSS "Capture" priority.
    DWORD mmcssTask = 0;
    PV_LOG_IF_FAILED(MFRegisterPlatformWithMMCSS(L"Capture", &mmcssTask, 0));
    DisablePowerThrottling();
    // The UI/render thread: MMCSS "Games", high priority.
    MmcssScope mmcss(L"Games", AVRT_PRIORITY_HIGH);

    if (!window_.Create(L"PassView", 1280, 720, [this](HWND h, UINT m, WPARAM w, LPARAM l) { return OnMessage(h, m, w, l); })) {
        MessageBoxW(nullptr, L"Impossible de créer la fenêtre PassView.", L"PassView", MB_ICONERROR);
        return 1;
    }
    window_.RestorePlacement(settings_.windowX, settings_.windowY, settings_.windowW, settings_.windowH, settings_.windowMaximized);
    dpiScale_ = window_.DpiScale();
    if (!InitGraphics()) {
        const std::wstring msg = L"Impossible d'initialiser Direct3D 11.\n\nMets à jour le pilote de ta carte "
                                 L"graphique puis relance PassView.\n\nDétails dans :\n" +
                                 log::LogFilePath().wstring();
        MessageBoxW(window_.Handle(), msg.c_str(), L"PassView", MB_ICONERROR);
        return 1;
    }
    if (options.fullscreen || settings_.fullscreen) SetFullscreen(true);

    pipeline_.Start(MakePipelineConfig());

    // Virtual camera: (re)register it for this account if this version's DLL is not the
    // registered one (first run after an update), then start feeding it.
    RefreshCameraInstall();
    if (options.runSeconds <= 0 && cameraInstall_.user && !UserCameraIsCurrent(cameraInstall_)) {
        log::Info("Caméra virtuelle: mise à jour de l'enregistrement");
        StartCameraJob(true, false, true);
    }
    camera_.SetEnabled(settings_.virtualCamEnabled);
    camera_.Start();

    // New version? Asked once in the background, never during test runs.
    if (settings_.checkUpdates && options_.runSeconds <= 0 && options_.pipeline.testPattern.empty()) updates_.Start();

    // Sound: starts on its own as soon as the card's audio input shows up.
    audio_.SetVolume(settings_.volume, settings_.muted);
    audio_.Start(MakeAudioConfig(pipeline_.Status()));

    const int64_t start = time::Now();
    const HANDLE frameEvent = pipeline_.FrameReadyEvent();
    // The halfway copy of a card at 30 images/s (see Doubling) must come on time: a high-resolution timer
    // (Windows 10 1803 and later), else a plain one (timeBeginPeriod(1) keeps it within about 1 ms).
    halfTimer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!halfTimer_) halfTimer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    const HANDLE waits[2] = {frameEvent, halfTimer_};
    bool running = true;
    while (running) {
        const PipelineState state = pipeline_.Status().state;
        const bool idleUi = state == PipelineState::Streaming && !ui_.IsInteractive();
        const DWORD timeout = idleUi ? static_cast<DWORD>(kStallRedrawMs) : static_cast<DWORD>(kIdleRedrawMs);
        // Wakes up the instant a frame is ready OR a window message arrives: no fixed-rate loop.
        MsgWaitForMultipleObjectsEx(halfTimer_ ? 2 : 1, waits, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running) break;

        Tick(false);
        UpdateKeepAwake(state);

        if (settingsDirtyQpc_ && time::ToMs(time::Now() - settingsDirtyQpc_) > kSaveDelayMs) SaveSettingsNow(true);

        if (options.runSeconds > 0 && time::ToMs(time::Now() - start) >= options.runSeconds * 1000.0) {
            LogSummary();
            if (exportJob_.valid()) exportJob_.wait();
            PollExport();
            ExportCsv(false);
            exportJob_.wait(); // the run ends here: the file must be complete
            PollExport();
            window_.Destroy();
        }
    }

    SetThreadExecutionState(ES_CONTINUOUS); // the screen may turn off again
    if (halfTimer_) {
        CloseHandle(halfTimer_);
        halfTimer_ = nullptr;
    }
    audio_.Stop();
    camera_.Stop();
    if (cameraJob_.joinable()) cameraJob_.join();
    pipeline_.Stop();
    ShutdownGraphics();
    SaveSettingsNow(false);
    MFUnregisterPlatformFromMMCSS();
    MFShutdown();
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}

PipelineConfig App::MakePipelineConfig() const
{
    PipelineConfig c;
    c.deviceLink = settings_.deviceLink;
    c.deviceName = settings_.deviceName;
    if (!settings_.autoMode && settings_.modeWidth) {
        ModeRequest r;
        r.width = settings_.modeWidth;
        r.height = settings_.modeHeight;
        r.fps = settings_.modeFps;
        r.format = ParseFormat(settings_.modeFormat);
        c.mode = r;
    }
    c.decodeMjpegWithMediaFoundation = settings_.mjpegWithMediaFoundation;
    c.cardJpeg = settings_.jpegCleanup;
    // Command-line options win over saved settings for this run.
    if (!options_.pipeline.deviceName.empty()) {
        c.deviceLink.clear();
        c.deviceName = options_.pipeline.deviceName;
    }
    if (options_.pipeline.mode) c.mode = options_.pipeline.mode;
    if (options_.pipeline.decodeMjpegWithMediaFoundation) c.decodeMjpegWithMediaFoundation = true;
    c.testPattern = options_.pipeline.testPattern;
    c.testMjpeg = options_.pipeline.testMjpeg;
    c.testMjpegNoisy = options_.pipeline.testMjpegNoisy;
    c.testJpegDir = options_.pipeline.testJpegDir;
    c.dumpJpegDir = options_.pipeline.dumpJpegDir;
    c.testFps = options_.pipeline.testFps;
    return c;
}

bool App::InitGraphics()
{
    if (FAILED(renderer_.Init(window_.Handle()))) return false;
    InitImGui();
    if (!frameGen_.Init(renderer_.Device(), renderer_.Context()))
        log::Warn("Images générées: initialisation GPU impossible, option sans effet");
    frameGen_.SetDeferredStore(true); // AfterPresent() below, right after every Present
    frameGen_.SetSmooth(settings_.frameGenSmooth);
    frameGen_.SetPredict(settings_.frameGenPredict);
    renderer_.SetSignatureEnabled(settings_.frameGen || settings_.vsync);
    UpdateRife();
    if (!camera_.InitGpu(renderer_.Device(), renderer_.Context()))
        log::Warn("Caméra virtuelle: initialisation GPU impossible, OBS affichera « Pas de signal »");
    return true;
}

void App::ShutdownGraphics()
{
    camera_.ReleaseGpu();
    displaySrv_.Reset();
    frameGen_.Release();
    ui_.ReleaseGpu();
    if (imguiReady_) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        imguiReady_ = false;
    }
    renderer_.Shutdown();
}

void App::InitImGui()
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // PassView keeps its own settings.json
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange; // PassView owns the cursor (auto-hide)
#ifdef NDEBUG
    io.ConfigErrorRecoveryEnableTooltip = false; // ImGui developer hints never reach end users
#endif
    ui_.SetFonts(ui::LoadFonts());

    ImGui_ImplWin32_Init(window_.Handle());
    ImGui_ImplDX11_Init(renderer_.Device(), renderer_.Context());
    imguiReady_ = true;
    ApplyDpi(dpiScale_);
}

void App::ApplyDpi(float scale)
{
    dpiScale_ = scale;
    ui::ApplyStyle(scale);
}

void App::SetFullscreen(bool on)
{
    window_.SetFullscreen(on);
    if (settings_.fullscreen != on) {
        settings_.fullscreen = on;
        MarkSettingsDirty();
    }
}

void App::MarkSettingsDirty()
{
    if (persistSettings_) settingsDirtyQpc_ = time::Now();
}

void App::SaveSettingsNow(bool async)
{
    if (!persistSettings_) return;
    settingsDirtyQpc_ = 0;
    if (window_.Handle()) {
        window_.NormalPlacement(settings_.windowX, settings_.windowY, settings_.windowW, settings_.windowH, settings_.windowMaximized);
    }
    Settings copy = settings_;
    auto save = [copy] {
        std::lock_guard lock(g_saveMutex);
        SaveSettings(copy);
    };
    // Disk I/O never runs on the render thread during play.
    if (async) std::thread(save).detach();
    else save();
}

bool App::OnKey(WPARAM key)
{
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    switch (key) {
    case VK_F3:
        settings_.showStats = !settings_.showStats;
        MarkSettingsDirty();
        return true;
    case VK_F11: SetFullscreen(!window_.IsFullscreen()); return true;
    case VK_ESCAPE:
        if (!ui_.CloseTopmost()) SetFullscreen(false);
        return true;
    case 'M':
        if (ctrl) return false;
        settings_.muted = !settings_.muted;
        ApplyVolume();
        ui_.ShowToast(settings_.muted ? "Son coupé" : "Son rétabli", settings_.muted ? ICON_VOLUME_XMARK : ICON_VOLUME_HIGH);
        MarkSettingsDirty();
        return true;
    case 'G':
        if (ctrl) return false;
        SetFrameGen(!settings_.frameGen);
        ui_.ShowToast(!settings_.frameGen            ? "Images générées désactivées"
                      : settings_.frameGenPredict ? "Images générées activées (prédiction : sans délai)"
                      : settings_.frameGenSmooth  ? "Images générées activées (+50 ms si le jeu est à 30 i/s)"
                                                  : "Images générées activées (+33 ms si le jeu est à 30 i/s)",
            ICON_FILM);
        MarkSettingsDirty();
        return true;
    case 'V':
        if (ctrl) return false;
        settings_.vsync = !settings_.vsync;
        log::Info("VSync: {}", settings_.vsync ? "ON" : "OFF");
        ui_.ShowToast(settings_.vsync ? "VSync activée" : "VSync désactivée : latence minimale", ICON_DISPLAY);
        stats_.Reset();
        MarkSettingsDirty();
        return true;
    case VK_OEM_COMMA:
        if (!ctrl) return false;
        ui_.ToggleSettings();
        return true;
    default: return false;
    }
}

std::optional<LRESULT> App::OnMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (imguiReady_ && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;

    switch (msg) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) resizePending_ = true;
        return std::nullopt;
    case WM_ENTERSIZEMOVE:
        // Windows runs a modal loop while the window is dragged: keep the video alive with a timer.
        SetTimer(hwnd, kSizeMoveTimer, 1, nullptr);
        return 0;
    case WM_EXITSIZEMOVE:
        KillTimer(hwnd, kSizeMoveTimer);
        MarkSettingsDirty(); // window position changed
        return 0;
    case WM_TIMER:
        if (wp == kSizeMoveTimer) {
            Tick(false);
            return 0;
        }
        return std::nullopt;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) {
            // Back from sleep: USB capture and audio endpoints are often stale. Start fresh.
            log::Info("Sortie de veille : réouverture de la carte et du son");
            pipeline_.RequestReopen();
            audio_.Restart();
            stats_.Reset();
        }
        return std::nullopt;
    case WM_DEVICECHANGE:
        // A USB device came or went (card replugged, headset...): rescan right away.
        if (wp == DBT_DEVNODES_CHANGED || wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE) {
            pipeline_.RequestDeviceRefresh();
            audioListQpc_ = 0;
        }
        return std::nullopt;
    case WM_SYSCOMMAND:
        // SetThreadExecutionState does not stop screen savers: refusing this message does.
        if ((wp & 0xFFF0) == SC_SCREENSAVE && keepAwake_) return 0;
        return std::nullopt;
    case WM_DISPLAYCHANGE:
        window_.RefitFullscreen();
        resizePending_ = true;
        return std::nullopt;
    case WM_DPICHANGED:
        if (imguiReady_) ApplyDpi(static_cast<float>(HIWORD(wp)) / 96.0f);
        return std::nullopt; // Window resizes itself to the suggested rect
    case WM_MOUSEMOVE: {
        const POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (p.x != lastMouse_.x || p.y != lastMouse_.y) { // some drivers send moves without motion
            lastMouse_ = p;
            ui_.NotifyActivity();
            UpdateCursor();
        }
        if (!trackingMouse_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            trackingMouse_ = TrackMouseEvent(&tme) != FALSE;
        }
        return std::nullopt;
    }
    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        lastMouse_ = POINT{-1, -1};
        ui_.NotifyMouseLeave();
        return std::nullopt;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(cursorHidden_ ? nullptr : LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        return std::nullopt;
    case WM_LBUTTONDBLCLK:
        if (!imguiReady_ || !ImGui::GetIO().WantCaptureMouse) SetFullscreen(!window_.IsFullscreen());
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29))) { // Alt+Entrée
            SetFullscreen(!window_.IsFullscreen());
            return 0;
        }
        return std::nullopt;
    case WM_KEYDOWN:
        if (lp & (1 << 30)) return 0; // ignore auto-repeat
        if (imguiReady_ && ImGui::GetIO().WantTextInput) return std::nullopt; // typing in a field
        if (OnKey(wp)) return 0;
        return std::nullopt;
    default: return std::nullopt;
    }
}

void App::UpdateCursor()
{
    const bool hide = ui_.CursorHidden();
    if (hide == cursorHidden_) return;
    cursorHidden_ = hide;
    POINT p;
    RECT rc;
    GetCursorPos(&p);
    ScreenToClient(window_.Handle(), &p);
    GetClientRect(window_.Handle(), &rc);
    if (PtInRect(&rc, p) && GetForegroundWindow() == window_.Handle()) {
        SetCursor(hide ? nullptr : LoadCursorW(nullptr, IDC_ARROW));
    }
}

void App::UpdateKeepAwake(PipelineState state)
{
    const int64_t now = time::Now();
    const bool minimized = IsIconic(window_.Handle()) != FALSE;
    if (state == PipelineState::Streaming && !minimized) keepAwakeQpc_ = now;
    const bool keep = !minimized && keepAwakeQpc_ && time::ToMs(now - keepAwakeQpc_) < kKeepAwakeGraceMs;
    if (keep == keepAwake_) return;
    // The request belongs to this thread and lasts until it is replaced: one call per change.
    const EXECUTION_STATE wanted = keep ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED : ES_CONTINUOUS;
    if (!SetThreadExecutionState(wanted)) log::Warn("Mise en veille: Windows a refusé la demande");
    keepAwake_ = keep;
    log::Info("Écran gardé allumé: {}", keep ? "oui" : "non");
}

void App::ApplyUiActions(const ui::UiActions& a)
{
    if (a.toggleFullscreen) SetFullscreen(!window_.IsFullscreen());
    if (a.videoSourceChanged) {
        pipeline_.Reconfigure(MakePipelineConfig());
        frameGen_.Reset();
        displaySrv_.Reset();
        stats_.Reset();
    }
    if (a.refreshDevices) pipeline_.RequestDeviceRefresh();
    if (a.settingsChanged) MarkSettingsDirty();
    if (a.openLogsFolder) ShellOpenInBackground(log::LogFilePath().parent_path().wstring());
    if (a.openUpdatePage && !newVersion_.empty()) ShellOpenInBackground(UpdateCheck::ReleasePage(newVersion_));
    if (a.exportCsv) ExportCsv();
    if (a.resetStats) stats_.Reset();
    if (a.volumeChanged) ApplyVolume();
    if (a.frameGenToggled) SetFrameGen(settings_.frameGen);
    if (a.precisionChanged) {
        precisionDrop_ = 0; // the user asks again: the precision asked gets another chance
        precisionRetryMs_ = 0;
        ApplyPrecision();
    }
    if (a.smoothChanged) {
        frameGen_.SetSmooth(settings_.frameGenSmooth);
        frameGen_.SetPredict(settings_.frameGenPredict);
        displaySrv_.Reset();
        stats_.Reset(); // the latency changes: start the measurement again
        log::Info("Images générées: fluidité {}", settings_.frameGenPredict ? "prédiction (sans délai, expérimental)"
                                                 : settings_.frameGenSmooth  ? "max (+1 image de délai)"
                                                                             : "normale");
        ApplyPrecision(); // the prediction has RIFE work at its own size
    }
    if (a.doubleChanged)
        log::Info("Images générées: carte à 30 images/s : 60 à l'écran {}", settings_.frameGenDouble ? "activé" : "désactivé");
    if (a.audioChanged) audio_.Configure(MakeAudioConfig(pipeline_.Status()));
    if (a.cameraToggled) {
        camera_.SetEnabled(settings_.virtualCamEnabled);
        ui_.ShowToast(settings_.virtualCamEnabled ? "Caméra virtuelle : image envoyée" : "Caméra virtuelle en pause",
            ICON_VIDEO);
    }
    if (!cameraBusy_) {
        if (a.cameraUninstall) StartCameraJob(false, false, false);
        else if (a.cameraInstallMachine) StartCameraJob(true, true, false);
        // A rename keeps the scope the camera is installed in.
        else if (a.cameraInstall) StartCameraJob(true, cameraInstall_.machine && !cameraInstall_.user, false);
    }
}

AudioConfig App::MakeAudioConfig(const PipelineStatus& status) const
{
    AudioConfig c;
    c.enabled = settings_.audioEnabled && options_.runSeconds <= 0 && options_.pipeline.testPattern.empty();
    c.inputId = settings_.audioInputId;
    c.outputId = settings_.audioOutputId;
    c.videoLink = status.deviceLink;
    c.videoName = status.deviceName;
    return c;
}

void App::UpdateAudio(const PipelineStatus& status)
{
    // The automatic input follows the video card: reconfigure when the card changes.
    if (status.deviceLink == audioVideoLink_ && status.deviceName == audioVideoName_) return;
    audioVideoLink_ = status.deviceLink;
    audioVideoName_ = status.deviceName;
    audio_.Configure(MakeAudioConfig(status));
}

void App::SetFrameGen(bool on)
{
    settings_.frameGen = on;
    renderer_.SetSignatureEnabled(on || settings_.vsync);
    shownSig_.Clear();
    frameGen_.Reset();
    displaySrv_.Reset();
    stats_.Reset(); // the latency changes: start the measurement again
    log::Info("Images générées: {}", on ? "option activée" : "option désactivée");
    UpdateRife();
}

void App::UpdateRife()
{
    // Loaded the first time the option is on, then kept (loading takes a second or two).
    ApplyPrecision(); // before Start: RIFE warms up at the size it will work at
    if (settings_.frameGen) rife_.Start(renderer_.AdapterName());
    frameGen_.SetRife(&rife_);
}

namespace {
// RIFE's work width: Haute 1088x612 for a 1080p picture (~1.3x the pixels of Normale; 1280 measured too slow, 21 ms),
// Normale 960x540; then, while the GPU does not keep up (another program uses it: a recording, a browser), lighter
// ones: a picture computed with less precision is better than one late, which shows as a hitch. (RX 9060 XT: 15, 11,
// 8 and 6.7 ms.)
constexpr uint32_t kWidths[] = {1088, 960, 800, 640};
constexpr int kLightest = 3;
// "Fluidité : Prédiction": RIFE must be done before the next capture frame (~17 ms after the picture arrived,
// about 5 of which go to getting the picture to it). 640x360: 6.7 ms on an RX 9060 XT (960x540: 10.8 ms,
// 95 % under 15.8), and the same predictions within 0.1 dB.
constexpr uint32_t kPredictWidth = 640;
constexpr uint64_t kWatchSkip = 30;     // pairs ignored after a change (the first runs at a new size are slower)
constexpr uint64_t kWatchPairs = 150;   // watch window: 5 s of a 30 images/s game
constexpr uint64_t kWatchMaxLate = 8;   // more late in-betweens than this in a window (> 5 %): one step lighter...
constexpr double kRetryFirstMs = 60000.0;  // ...for a minute, then one step back up...
constexpr double kRetryMaxMs = 600000.0;   // ...and twice as long each time it fails again (10 min at most)
constexpr int kGoodWindows = 4;            // this many good windows in a row (20 s): the GPU does keep up
} // namespace

void App::ApplyPrecision()
{
    if (settings_.frameGenPredict) {
        rife_.SetMaxWorkWidth(kPredictWidth);
        log::Info("Images générées: prédiction, RIFE travaille en {} de large", kPredictWidth);
        return;
    }
    const int asked = settings_.frameGenHighPrecision ? 0 : 1;
    const int used = std::min(asked + precisionDrop_, kLightest);
    rife_.SetMaxWorkWidth(kWidths[used]);
    precisionFrom_ = frameGen_.RifeFrames() + frameGen_.RifeLate() + kWatchSkip;
    precisionLateFrom_ = 0; // taken when the window really begins
    log::Info("Images générées: précision du mouvement {} ({} de large){}", used == 0 ? "haute" : used == 1 ? "normale" : "allégée",
        kWidths[used], used > asked ? ", la carte graphique était trop occupée" : "");
}

void App::WatchPrecision()
{
    if (settings_.frameGenPredict) return;
    if (precisionDrop_ > 0 && time::Now() >= precisionRetryQpc_) {
        // Something else was using the GPU (a recording starting, another program): it may be over.
        --precisionDrop_;
        precisionRetryQpc_ = time::Now() + time::FromMs(precisionRetryMs_);
        ApplyPrecision();
        return;
    }
    const uint64_t late = frameGen_.RifeLate();
    const uint64_t pairs = frameGen_.RifeFrames() + late;
    if (pairs < precisionFrom_) return; // still skipping the first pairs after a change
    if (precisionLateFrom_ == 0) precisionLateFrom_ = late + 1; // window begins (+1: 0 means "not yet")
    const uint64_t lateInWindow = late - (precisionLateFrom_ - 1);
    if (lateInWindow > kWatchMaxLate) {
        const int asked = settings_.frameGenHighPrecision ? 0 : 1;
        if (asked + precisionDrop_ >= kLightest) { // nothing lighter: watch the next window
            precisionFrom_ = pairs;
            precisionLateFrom_ = late + 1;
            return;
        }
        log::Warn("Images générées: {} images calculées en retard sur {}", lateInWindow, pairs - precisionFrom_);
        const bool first = precisionRetryMs_ == 0;
        precisionRetryMs_ = first ? kRetryFirstMs : std::min(precisionRetryMs_ * 2.0, kRetryMaxMs);
        precisionRetryQpc_ = time::Now() + time::FromMs(precisionRetryMs_);
        precisionGoodWindows_ = 0;
        ++precisionDrop_;
        ApplyPrecision();
        if (first)
            ui_.ShowToast("Carte graphique très occupée : précision allégée, elle reviendra toute seule", ICON_FILM, 4.0f);
        return;
    }
    if (pairs - precisionFrom_ >= kWatchPairs) { // a good window: watch the next one
        precisionFrom_ = pairs;
        precisionLateFrom_ = late + 1;
        if (++precisionGoodWindows_ >= kGoodWindows) precisionRetryMs_ = 0;
    }
}

void App::LogMinute(const PipelineStatus& status)
{
    const int64_t now = time::Now();
    const MinuteLog m{now, pipeline_.CapturedFrames(), pipeline_.DroppedFrames(), frameGen_.Generated(), frameGen_.RifeFrames(),
        frameGen_.RifeLate(), frameGen_.Starts(), catchUps_, catchUpsHidden_, fgFrames_, fgActiveFrames_, display_.ScreenCount(),
        frameGen_.FastPairs(), frameGen_.Held(), display_.ScreenSumMs(), frameGen_.PredictMoved(), frameGen_.PredictMissed(),
        frameGen_.DoublePictures()};
    const MinuteLog& o = minuteLog_;
    // A new start: no video, first call, or a counter started again from zero (statistics reset).
    if (status.state != PipelineState::Streaming || !o.qpc || m.captured < o.captured || m.dropped < o.dropped ||
        m.screenCount < o.screenCount) {
        minuteLog_ = status.state == PipelineState::Streaming ? m : MinuteLog{};
        return;
    }
    if (time::ToMs(now - o.qpc) < 60000.0) return;
    std::string line = std::format("Bilan de la minute : {} images reçues de la carte, {} perdues", m.captured - o.captured,
        m.dropped - o.dropped);
    if (settings_.vsync) {
        line += " | VSync";
        if (m.screenCount > o.screenCount)
            line += std::format(" : image à l'écran {:.0f} ms après son arrivée en moyenne",
                (m.screenSumMs - o.screenSumMs) / double(m.screenCount - o.screenCount));
        line += std::format(", {} image(s) sautée(s) pour rattraper l'écran, dont {} invisible(s)", m.catchUps - o.catchUps,
            m.hidden - o.hidden);
    }
    if (settings_.frameGen && m.fgFrames > o.fgFrames) {
        const uint64_t late = m.late - o.late, pairs = m.rifeMade - o.rifeMade + late;
        line += std::format(" | Images générées : actives {:.0f} % du temps, {} démarrage(s), {} calculées, {} en retard ({:.1f} %), "
                            "{} image(s) restée(s) une fois de plus à l'écran (à-coups), RIFE {:.1f} ms par image en {}{}",
            100.0 * double(m.fgActive - o.fgActive) / double(m.fgFrames - o.fgFrames), m.starts - o.starts, m.generated - o.generated,
            late, pairs ? 100.0 * double(late) / double(pairs) : 0.0, m.held - o.held, rife_.AverageMs(),
            settings_.frameGenPredict                                  ? "prédiction"
            : (settings_.frameGenHighPrecision ? 0 : 1) + precisionDrop_ == 0 ? "Haute"
            : (settings_.frameGenHighPrecision ? 0 : 1) + precisionDrop_ == 1 ? "Normale"
                                                                             : "allégée",
            settings_.frameGenSmooth && !settings_.frameGenPredict ? ", fluidité max" : "");
        if (settings_.frameGenPredict && m.moved > o.moved)
            line += std::format(", {:.0f} % du mouvement du jeu bien deviné",
                100.0 * std::max(0.0, 1.0 - (m.missed - o.missed) / (m.moved - o.moved)));
        if (const uint64_t twice = m.doubles.all - o.doubles.all)
            line += std::format(", {} images coup sur coup (dont {} où seul un détail change, {} coupées en deux)", twice,
                m.doubles.details - o.doubles.details, m.doubles.parts - o.doubles.parts);
        if (doubling_) line += ", carte à 30 images/s doublée";
        if (m.fast > o.fast) line += std::format(", dont {} en caméra très rapide (RIFE en demi-taille)", m.fast - o.fast);
    }
    log::Info("{}", line);
    minuteLog_ = m;
}

bool App::CatchUpForced() const { return queuedStreak_ >= catchUpAfter_ + kCatchUpGrace; }

bool App::Doubling(const PipelineStatus& s) const
{
    const double fps = s.mode.Fps();
    return settings_.frameGen && settings_.frameGenDouble && s.state == PipelineState::Streaming && fps > 1.0 &&
           fps < kDoubleBelowFps;
}

void App::ArmHalfTick(int64_t dueQpc)
{
    halfDueQpc_ = dueQpc;
    if (!halfTimer_) return;
    if (!dueQpc) {
        CancelWaitableTimer(halfTimer_);
        return;
    }
    // Relative time, in 100 ns units (negative = from now); at least 1 so that it is never absolute.
    LARGE_INTEGER due;
    due.QuadPart = -std::max<LONGLONG>(1, static_cast<LONGLONG>(time::ToMs(dueQpc - time::Now()) * 10000.0));
    SetWaitableTimer(halfTimer_, &due, 0, nullptr, nullptr, FALSE);
}

void App::NoteVsyncWait(double waitedMs, double frameMs, bool keepOne)
{
    // waitedMs: from the frame's arrival until the screen could take it. Up to one frame time, one
    // picture is queued ahead of it (the one about to go on screen); beyond that, more. Skipping a
    // frame removes one. With generated pictures one stays queued on purpose (RIFE then gets a whole
    // refresh): only more than that is removed.
    const bool waited = waitedMs > kQueuedMs + (keepOne ? frameMs : 0.0);
    if (catchUpCheck_) {
        catchUpCheck_ = false;
        // Still waiting right after a skip: the screen's queue was not the (only) cause, so the
        // next skip needs a longer streak.
        if (waited) catchUpAfter_ = std::min(catchUpAfter_ * 2, kCatchUpMaxStreak);
    }
    if (waited) {
        ++queuedStreak_;
    } else {
        queuedStreak_ = 0;
        catchUpAfter_ = kCatchUpStreak;
    }
}

void App::ApplyVolume()
{
    audio_.SetVolume(settings_.volume, settings_.muted);
}

void App::RefreshCameraInstall()
{
    cameraInstall_ = QueryCameraInstall();
}

void App::StartCameraJob(bool install, bool machine, bool silent)
{
    if (cameraBusy_) return;
    if (cameraJob_.joinable()) cameraJob_.join();
    cameraBusy_ = true;
    cameraJobDone_ = false;
    cameraJobInstall_ = install;
    cameraJobSilent_ = silent;
    const std::wstring name = Wide(settings_.virtualCamName);
    const bool alsoMachine = !install && cameraInstall_.machine; // uninstall everywhere
    const bool user = !install ? cameraInstall_.user || !cameraInstall_.machine : !machine;
    cameraJob_ = std::thread([this, install, machine, name, alsoMachine, user] {
        HRESULT hr = S_OK;
        if (install) {
            hr = RunCameraHelper(true, machine, name);
        } else {
            if (user) hr = RunCameraHelper(false, false, name);
            if (SUCCEEDED(hr) && alsoMachine) hr = RunCameraHelper(false, true, name);
        }
        cameraJobResult_ = hr;
        cameraJobDone_ = true;
        PostMessageW(window_.Handle(), WM_NULL, 0, 0); // wake the loop
    });
}

void App::PollCameraJob()
{
    if (!cameraBusy_ || !cameraJobDone_) return;
    if (cameraJob_.joinable()) cameraJob_.join();
    cameraBusy_ = false;
    RefreshCameraInstall();
    const HRESULT hr = cameraJobResult_;
    if (SUCCEEDED(hr)) {
        log::Info("Caméra virtuelle {}: {}", cameraJobInstall_ ? "installée" : "désinstallée", Utf8(cameraInstall_.Name()));
        if (!cameraJobSilent_)
            ui_.ShowToast(cameraJobInstall_ ? "Caméra « " + Utf8(cameraInstall_.Name()) + " » prête pour OBS"
                                            : std::string("Caméra virtuelle désinstallée"),
                ICON_CHECK);
    } else {
        log::Error("Caméra virtuelle: {}", HrToString(hr));
        if (!cameraJobSilent_ || cameraJobInstall_) ui_.ShowToast(DescribeCameraResult(hr), ICON_TRIANGLE_EXCLAMATION);
    }
}

void App::Tick(bool force)
{
    if (!imguiReady_) return;

    // 1. Newest frame only (anything older was already dropped upstream).
    std::optional<RawFrame> raw = pipeline_.TakeRawFrame();
    const YuvFrame* yuv = raw ? nullptr : pipeline_.AcquireDecodedFrame();
    const bool realFrame = raw.has_value() || yuv != nullptr;

    PollCameraJob();
    const PipelineStatus status = pipeline_.Status();
    UpdateAudio(status);
    const bool streaming = status.state == PipelineState::Streaming;
    const int64_t now = time::Now();
    // A card at 30 images/s: halfway to its next picture, the last one comes once more (see Doubling).
    const bool doubling = Doubling(status);
    if (doubling != doubling_) {
        doubling_ = doubling;
        ArmHalfTick(0);
        frameGen_.Reset(); // its frame numbers change scale
        displaySrv_.Reset();
        stats_.Reset();
        if (doubling)
            log::Info("Images générées: la carte envoie {:.2f} images/s, PassView en fait {:.2f} (une copie à mi-chemin, "
                      "remplacée par l'image de RIFE)", status.mode.Fps(), status.mode.Fps() * 2.0);
        else if (settings_.frameGen)
            log::Info("Images générées: rythme de la carte gardé tel quel");
    }
    const bool halfTick = !realFrame && doubling && halfDueQpc_ && now >= halfDueQpc_ - time::FromMs(0.3) &&
                          renderer_.HasFrame();
    if (halfTick || realFrame) ArmHalfTick(0); // a picture from the card first: no copy of the one before
    else if (doubling && halfDueQpc_) ArmHalfTick(halfDueQpc_); // woken a little early: wait for it again
    const bool newFrame = realFrame || halfTick;
    const double sinceRender = time::ToMs(now - lastRenderQpc_);
    if (!newFrame && !force && !resizePending_) {
        // No new picture: nothing to present, unless the user is interacting with the UI. While the
        // video flows the UI is redrawn with each frame; in between only once a frame is overdue: with
        // VSync, an extra present takes the screen's next refresh from the next frame, which then
        // reaches the screen a refresh later (and so do all the following ones).
        const double fps = status.mode.Fps();
        const double uiRedrawMs = std::max(kIdleRedrawMs - 1.0, fps > 1.0 ? 1500.0 / fps : 0.0);
        if (streaming && sinceRender < (ui_.IsInteractive() ? uiRedrawMs : kStallRedrawMs)) return;
        if (!streaming && sinceRender < kIdleRedrawMs - 1.0) return;
    }

    // 2. Make sure DXGI has a free slot. VSync off: returns at once. VSync on: it waits for the
    //    screen; with generated pictures that wait comes later (step 4), once RIFE has the new
    //    picture (but before resizing the window's buffers, as always).
    //    VSync catch-up (see NoteVsyncWait): when frames keep waiting for the screen, this one is
    //    not presented if the screen is still busy, so that the next ones no longer wait.
    bool slotReady = false;
    bool skipPresent = false;
    int64_t slotQpc = 0;
    const bool paced = settings_.vsync && settings_.frameGen && !resizePending_; // the wait comes in step 4
    bool catchUpLater = false; // VSync catch-up due: decided in step 4, once this frame's picture is known
    if (!settings_.vsync) {
        queuedStreak_ = 0;
        shownSig_.Clear();
    }
    if (!paced) {
        if (settings_.vsync && newFrame && !resizePending_ && CatchUpDue()) {
            catchUpLater = true;
        } else {
            renderer_.WaitForFrameSlot(100);
            slotQpc = time::Now();
            slotReady = true;
        }
    }

    if (resizePending_) {
        UINT w = 0, h = 0;
        window_.ClientSize(w, h);
        PV_LOG_IF_FAILED(renderer_.Resize(w, h));
        resizePending_ = false;
    }

    // 3. Upload + YUV→RGB on the GPU.
    renderer_.SetColorRange(settings_.colorRange);
    renderer_.SetJpegCleanup(settings_.jpegCleanup);
    renderer_.SetSignatureEnabled(settings_.frameGen || settings_.vsync); // copies are spotted for both
    pipeline_.SetJpegGpu(settings_.mjpegGpuDecode && renderer_.JpegGpuReady());
    pipeline_.SetSignatureWanted(settings_.frameGen || settings_.vsync);
    FrameTiming ft;
    bool submitted = false;
    int64_t frameReady = 0; // this frame's arrival (decoded, for MJPEG)
    if (halfTick) {
        // The card's last picture once more, still in the renderer (its signature too): FrameGen sees the
        // copy a 60 Hz signal would have brought, and shows its in-between instead.
        ft.seq = lastCaptureSeq_ * 2 + 1;
        ft.tArrival = now;
        ft.tUploaded = now;
        frameReady = now;
        submitted = true;
    } else if (newFrame) {
        lastCaptureSeq_ = raw ? raw->seq : yuv->seq;
        ft.seq = doubling ? lastCaptureSeq_ * 2 : lastCaptureSeq_;
        ft.tArrival = raw ? raw->tArrival : yuv->tArrival;
        ft.tDevice = raw ? raw->tDevice : yuv->tDevice;
        ft.tDecoded = yuv ? yuv->tDecoded : 0;
        frameReady = std::max(ft.tArrival, ft.tDecoded);
        renderer_.BeginGpuTimer(ft.seq);
        submitted = raw ? renderer_.SubmitRaw(*raw) : renderer_.SubmitYuv(*yuv);
        raw.reset(); // hand the buffer back to Media Foundation right away
        ft.tUploaded = time::Now();
        if (submitted) lastFrameQpc_ = ft.tUploaded;
        // Its copy: half the card's frame time after this picture was ready.
        if (doubling && submitted) ArmHalfTick(frameReady + time::FromMs(500.0 / status.mode.Fps()));
    }
    // Frame generation: picks what goes on screen (real picture, held picture or computed one).
    bool countFrame = newFrame && submitted;
    bool inBetweenDue = false;
    bool repeat = false; // this frame's picture is the one already on screen (or on its way there)
    auto useFrameGen = [&](const FrameGen::Output& fg) {
        displaySrv_ = fg.srv;
        countFrame = fg.showsReal;
        WatchPrecision();
        if (fg.showsReal) {
            const float gpu = ft.gpuMs;
            ft = fg.timing; // stats follow the real picture reaching the screen now
            ft.gpuMs = gpu;
        }
    };
    if (settings_.frameGen && newFrame && submitted) {
        frameGen_.SetPacedByDisplay(paced);
        frameGen_.SetCompressedSource(status.mode.format == PixelFormat::MJPEG);
        const FrameGen::Output fg = frameGen_.Process(renderer_.FrameTexture(), renderer_.FrameSrv(), renderer_.FrameWidth(),
            renderer_.FrameHeight(), renderer_.Signature(), ft);
        inBetweenDue = fg.inBetweenDue;
        repeat = fg.repeat;
        ++fgFrames_;
        if (frameGen_.Active()) ++fgActiveFrames_;
        if (!inBetweenDue) useFrameGen(fg);
    } else if (settings_.vsync && newFrame && submitted) {
        // A copy of the picture presented last (a game at 30 images/s sends each picture twice)?
        const FrameSignature& sig = renderer_.Signature();
        const float limit = status.mode.format == PixelFormat::MJPEG ? Cadence::kMaxLimit : Cadence::kMinLimitRaw;
        repeat = sig.Valid() && shownSig_.Valid() && PictureChange(sig, shownSig_) <= limit;
    }
    if (newFrame) LogMinute(status);
    // The sound waits for the picture while generated frames hold it back (two capture frames, three
    // with "Fluidité max"). Nothing otherwise.
    {
        const double fps = status.mode.Fps();
        const double frameMs = (fps > 1.0 ? 1000.0 / fps : 1000.0 / 60.0) / (doubling ? 2.0 : 1.0);
        audio_.SetDelay(settings_.frameGen && frameGen_.Active() ? frameGen_.DelayFrames() * frameMs : 0.0);
    }
    if (!streaming && renderer_.HasFrame() && time::ToMs(now - lastFrameQpc_) > 500.0) {
        renderer_.DropFrame();
        frameGen_.Reset();
        displaySrv_.Reset();
    }

    // 4. Draw video, then the UI on top (nothing at all when the controls are hidden).
    if (catchUpLater) {
        // VSync catch-up (step 2): not presented if the screen is still busy and the picture is the one
        // already on screen, so nothing changes on screen; any picture after a long wait for such a frame.
        if (!renderer_.WaitForFrameSlot(0) && (repeat || CatchUpForced())) skipPresent = true;
        else renderer_.WaitForFrameSlot(100);
        slotQpc = time::Now();
        slotReady = true;
    } else if (!slotReady) {
        // VSync on, generated pictures. While the screen is awaited, RIFE starts as soon as its
        // input is back from the GPU; the picture shown now never waits for that input (if the
        // screen is ready first, RIFE starts after Present, as without VSync).
        const bool slotWasFree = renderer_.WaitForFrameSlot(0);
        slotReady = slotWasFree;
        // VSync catch-up, as above. An in-between due is never skipped, but a prediction is: the real picture then
        // stays for one more refresh, as without generated frames, and the next ones no longer wait. (With the
        // prediction no frame repeats another: all of them would wait until the catch-up is forced, 3.5 s.)
        const bool optional = inBetweenDue ? settings_.frameGenPredict : repeat;
        if (!slotWasFree && newFrame && submitted && (optional ? CatchUpDue() : !inBetweenDue && CatchUpForced())) {
            skipPresent = true;
        } else {
            const int64_t giveUp = time::Now() + time::FromMs(100);
            while (!slotReady) {
                if (frameGen_.TryFlush()) break;
                if (time::Now() >= giveUp) break;
                slotReady = renderer_.WaitForFrameSlot(1);
            }
            if (!slotReady) renderer_.WaitForFrameSlot(100);
        }
        slotQpc = time::Now();
        // An in-between due now: when that wait ended at a refresh (the previous picture just went
        // on screen), this one goes on screen at the next refresh whether it is presented now or a
        // few ms later, so RIFE gets that time for free.
        if (inBetweenDue) {
            const FrameGen::Tuning& t = frameGen_.TuningParams();
            useFrameGen(frameGen_.FinishInBetween(renderer_.FrameSrv(), ft, slotWasFree ? t.rifeWaitMs : t.rifeWaitVsyncMs));
        }
    }
    // The camera gets the real frame, or (option) exactly what the screen shows: the pack shader
    // reads it right away (after Present), before the next frame can overwrite it.
    auto submitCamera = [&] {
        if (!newFrame || !submitted) return;
        ID3D11ShaderResourceView* camSrc = renderer_.FrameSrv();
        if (settings_.frameGen && settings_.virtualCamFrameGen && displaySrv_) camSrc = displaySrv_.Get();
        camera_.Submit(camSrc, renderer_.FrameWidth(), renderer_.FrameHeight());
    };
    if (skipPresent) {
        // VSync catch-up: nothing is presented this time, so the picture queued for the screen goes
        // out and the next frame is presented as soon as it arrives.
        renderer_.EndFrame(); // closes the GPU timer of the upload
        queuedStreak_ = 0;
        catchUpCheck_ = true;
        if (repeat) ++catchUpsHidden_;
        if (++catchUps_ <= 5 || catchUps_ % 50 == 0)
            log::Info("VSync : une image non affichée pour vider la file d'attente de l'écran ({} fois, dont {} sans effet "
                      "visible : la même image était déjà à l'écran)", catchUps_, catchUpsHidden_);
        frameGen_.AfterPresent();
        submitCamera();
        return;
    }
    if (!settings_.frameGen && settings_.vsync && newFrame && submitted) shownSig_ = renderer_.Signature();
    if (settings_.vsync && newFrame && submitted && slotQpc) {
        const double fps = status.mode.Fps();
        NoteVsyncWait(time::ToMs(slotQpc - frameReady), (fps > 1.0 ? 1000.0 / fps : 1000.0 / 60.0) / (doubling ? 2.0 : 1.0),
            settings_.frameGen && frameGen_.Active() && !settings_.frameGenPredict); // the prediction keeps no picture ahead
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    const bool videoVisible = renderer_.HasFrame();
    renderer_.BeginFrame(videoVisible);
    renderer_.DrawVideo(settings_.stretch ? ScaleMode::Stretch : ScaleMode::KeepAspect,
        settings_.frameGen && videoVisible ? displaySrv_.Get() : nullptr, settings_.sharpness);

    if (std::string v; updates_.TakeNewVersion(v)) {
        newVersion_ = v;
        ui_.ShowToast("Nouvelle version " + v + " disponible : Réglages pour la télécharger", ICON_DOWNLOAD, 6.0f);
    }
    if (ui_.NeedsDeviceList()) devicesCache_ = pipeline_.Devices();
    ui::UiFrameInput in;
    in.newVersion = newVersion_;
    // The delay in the control bar, refreshed each second: arrival -> screen (DXGI frame statistics, with
    // VSync), else arrival -> Present (without VSync the picture is on screen at once).
    if (!streaming) {
        delayShownMs_ = 0;
        delayQpc_ = 0;
    } else if (!delayQpc_ || time::ToMs(now - delayQpc_) >= 1000.0) {
        const uint64_t n = display_.ScreenCount();
        const double sum = display_.ScreenSumMs();
        if (settings_.vsync && delayQpc_ && n > delayCount_) delayShownMs_ = (sum - delaySum_) / double(n - delayCount_);
        else if (stats_.Count() > 0) delayShownMs_ = stats_.ArrivalToPresent(60).avg;
        delayCount_ = n;
        delaySum_ = sum;
        delayQpc_ = now;
    }
    in.delayMs = delayShownMs_;
    in.device = renderer_.Device();
    in.status = &status;
    in.devices = &devicesCache_;
    in.videoVisible = videoVisible;
    in.fullscreen = window_.IsFullscreen();
    in.overlay.stats = &stats_;
    in.overlay.status = &status;
    in.overlay.capturedFrames = pipeline_.CapturedFrames();
    in.overlay.presentedFrames = presentedFrames_;
    in.overlay.droppedFrames = pipeline_.DroppedFrames();
    in.overlay.corruptFrames = pipeline_.CorruptFrames();
    in.overlay.vsync = settings_.vsync;
    in.overlay.tearingSupported = renderer_.TearingSupported();
    in.overlay.fullscreen = window_.IsFullscreen();
    in.overlay.gpuName = renderer_.AdapterName();
    in.overlay.frameGen = !settings_.frameGen ? 0 : (frameGen_.Active() ? 2 : 1);
    in.overlay.frameGenDelayFrames = frameGen_.DelayFrames();
    in.overlay.halfFrames = doubling;
    in.overlay.generatedFrames = frameGen_.Generated();
    in.overlay.rifeState = static_cast<int>(rife_.GetState());
    in.overlay.rifeMs = rife_.AverageMs();
    in.overlay.rifeFrames = frameGen_.RifeFrames();
    in.overlay.rifeLate = frameGen_.RifeLate();
    in.frameGenActive = settings_.frameGen && frameGen_.Active();
    in.cardAt30 = streaming && status.mode.Fps() > 1.0 && status.mode.Fps() < kDoubleBelowFps;
    in.rifeState = in.overlay.rifeState;
    if (settings_.frameGen) in.rifeInfo = rife_.Description();
    in.precisionFallback = precisionDrop_ > 0;
    in.jpegCleaned = renderer_.JpegCleanupUsed();
    const CameraStatus camStatus = camera_.Status();
    const AudioStatus audioStatus = audio_.Status();
    in.camera = &camStatus;
    in.cameraInstall = &cameraInstall_;
    in.cameraBusy = cameraBusy_;
    in.audio = &audioStatus;
    if (ui_.NeedsDeviceList()) {
        // Audio endpoints change rarely: listing them once a second is plenty.
        if (!audioListQpc_ || time::ToMs(now - audioListQpc_) > 1000.0) {
            audioInputs_ = EnumerateAudioDevices(true);
            audioOutputs_ = EnumerateAudioDevices(false);
            audioListQpc_ = now;
        }
    } else {
        audioListQpc_ = 0;
    }
    in.audioInputs = &audioInputs_;
    in.audioOutputs = &audioOutputs_;
    ui::UiActions actions;
    ui_.Draw(in, actions);

    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    renderer_.EndFrame();

    // 5. Present immediately (tearing allowed when VSync is off).
    const HRESULT hr = renderer_.Present(settings_.vsync);
    ft.tPresented = time::Now();
    lastRenderQpc_ = ft.tPresented;
    if (SUCCEEDED(hr)) display_.Presented(renderer_.LastPresentId(), newFrame && submitted, countFrame ? ft.tArrival : 0, ft.tPresented);
    uint32_t shownId = 0, shownRefresh = 0;
    int64_t shownQpc = 0;
    if (renderer_.PollDisplayed(shownId, shownRefresh, shownQpc)) display_.Displayed(shownId, shownRefresh, shownQpc);
    if (countFrame) {
        stats_.Add(ft);
        ++presentedFrames_;
    }

    // Everything below happens after Present: it can never delay the picture.
    // First the frame generation's own copy of the new picture (and RIFE's start), before the next
    // frame can overwrite it.
    frameGen_.AfterPresent();
    submitCamera();
    ApplyUiActions(actions);
    PollExport();
    UpdateCursor();

    uint64_t gpuSeq = 0;
    float gpuMs = 0;
    while (renderer_.PollGpuTime(gpuSeq, gpuMs)) stats_.SetGpuTime(gpuSeq, gpuMs);

    if (Renderer::IsDeviceLost(hr)) {
        log::Error("GPU perdu (pilote réinitialisé ?) : recréation du rendu");
        ShutdownGraphics();
        if (!InitGraphics()) {
            MessageBoxW(window_.Handle(), L"Le GPU ne répond plus. Redémarre PassView.", L"PassView", MB_ICONERROR);
            window_.Destroy();
        }
    }
}

void App::ExportCsv(bool show)
{
    if (exportJob_.valid()) return; // the previous export is still being written
    SYSTEMTIME st;
    GetLocalTime(&st);
    exportFile_ = log::AppDataDir() / L"mesures" /
                  std::format(L"latence-{:04}{:02}{:02}-{:02}{:02}{:02}.csv", st.wYear, st.wMonth, st.wDay, st.wHour,
                      st.wMinute, st.wSecond);
    exportShow_ = show;
    // Written away from the picture, from a copy of the measures (new ones keep coming); Explorer is
    // opened the same way. Both used to hold up the video: 26 frames lost in a real game.
    exportJob_ = std::async(std::launch::async, [stats = stats_, file = exportFile_] { return stats.ExportCsv(file); });
}

void App::PollExport()
{
    if (!exportJob_.valid() || exportJob_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    if (exportJob_.get()) {
        log::Info("Mesures exportées: {}", Utf8(exportFile_.wstring()));
        ui_.ShowToast("Mesures exportées : " + Utf8(exportFile_.filename().wstring()), ICON_CHECK);
        if (exportShow_) ShellOpenInBackground(L"explorer.exe", L"/select,\"" + exportFile_.wstring() + L"\"");
    } else {
        ui_.ShowToast("Échec de l'export (voir le journal)", ICON_TRIANGLE_EXCLAMATION);
        log::Error("Impossible d'écrire {}", Utf8(exportFile_.wstring()));
    }
}

void App::LogSummary()
{
    const size_t n = stats_.Count();
    const PipelineStatus s = pipeline_.Status();
    auto fmt = [](const StatSummary& x) { return std::format("moy {:.3f} ms | p99 {:.3f} ms | max {:.3f} ms", x.avg, x.p99, x.max); };
    log::Info("=== Résumé de mesure ({} images affichées) ===", n);
    log::Info("Carte: {} | mode: {} | décodeur: {} | état: {}", Utf8(s.deviceName), s.mode.Describe(), s.decoder, ToString(s.state));
    log::Info("Capturées: {} | perdues: {} | illisibles: {} | VSync: {} | tearing: {}", pipeline_.CapturedFrames(),
        pipeline_.DroppedFrames(), pipeline_.CorruptFrames(), settings_.vsync ? "ON" : "OFF", renderer_.TearingSupported() ? "oui" : "non");
    log::Info("Arrivée -> Present : {}", fmt(stats_.ArrivalToPresent(n)));
    log::Info("Arrivée -> décodé  : {}", fmt(stats_.ArrivalToDecoded(n)));
    log::Info("Décodé -> Present  : {}", fmt(stats_.DecodedToPresent(n)));
    log::Info("GPU                : {}", fmt(stats_.Gpu(n)));
    log::Info("Carte -> arrivée   : {}  (horodatage de la carte, transfert USB inclus)", fmt(stats_.DeviceToArrival(n)));
    log::Info("Intervalle         : {}", fmt(stats_.PresentInterval(n)));
    log::Info("Arrivée -> écran   : {}  (statistiques DXGI)", fmt(display_.ArrivalToScreen()));
    log::Info("Écran              : {} images suivies | {} rafraîchissement(s) répété(s) | {} image(s) jamais montrée(s) en entier"
              " | VSync : {} image(s) non affichée(s) pour vider la file d'attente, dont {} sans effet visible",
        display_.Pictures(), display_.Repeats(), display_.Skipped(), catchUps_, catchUpsHidden_);
    if (settings_.frameGen)
        log::Info("Images générées    : {} | dont RIFE: {} | RIFE en retard: {} | RIFE: {:.1f} ms par image | précision {} | "
                  "fluidité {} | {} image(s) restée(s) une fois de plus à l'écran (à-coups)",
            frameGen_.Generated(), frameGen_.RifeFrames(), frameGen_.RifeLate(), rife_.AverageMs(),
            settings_.frameGenPredict ? "640 (prédiction)"
                                      : std::format("{}{}", settings_.frameGenHighPrecision ? "haute" : "normale",
                                            precisionDrop_ > 0 ? std::format(" -> {} de large", rife_.MaxWorkWidth()) : ""),
            settings_.frameGenPredict ? "prédiction" : settings_.frameGenSmooth ? "max" : "normale", frameGen_.Held());
    if (settings_.frameGen && settings_.frameGenPredict && frameGen_.PredictMoved() > 0)
        log::Info("Prédiction         : {:.0f} % du mouvement du jeu bien deviné | préparée en : {}",
            100.0 * std::max(0.0, 1.0 - frameGen_.PredictMissed() / frameGen_.PredictMoved()), fmt(frameGen_.PredictPrepared()));
    if (settings_.frameGen) {
        log::Info("RIFE démarré après : {}  (arrivée de la nouvelle image -> RIFE l'a)", fmt(frameGen_.RifeStartDelay()));
        log::Info("Attente de RIFE    : {}", fmt(frameGen_.RifeWaited()));
        log::Info("Caméra très rapide : {} image(s) calculée(s) en demi-taille", frameGen_.FastPairs());
        log::Info("RIFE prêt          : {}  (après l'arrivée de l'image avec laquelle il est montré ; négatif = avant)",
            fmt(frameGen_.RifeReady()));
        log::Info("Juste à temps      : {} image(s) calculée(s) prête(s) moins d'1 ms avant leur image, ou en retard",
            frameGen_.RifeTight());
    }
}

} // namespace pv
