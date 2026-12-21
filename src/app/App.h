#pragma once

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/CommandLine.h"
#include "app/UpdateCheck.h"
#include "app/Window.h"
#include "audio/AudioDevices.h"
#include "audio/AudioEngine.h"
#include "config/Settings.h"
#include "pipeline/DisplayTracker.h"
#include "pipeline/LatencyStats.h"
#include "pipeline/VideoPipeline.h"
#include "render/FrameGen.h"
#include "render/RifeEngine.h"
#include "render/Renderer.h"
#include "ui/UiLayer.h"
#include "vcam/CameraOutput.h"
#include "vcam/CameraRegistration.h"

namespace pv {

class App {
public:
    int Run(const AppOptions& options);

private:
    bool InitGraphics();
    void ShutdownGraphics();
    void InitImGui();
    void ApplyDpi(float scale);
    std::optional<LRESULT> OnMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool OnKey(WPARAM key);

    PipelineConfig MakePipelineConfig() const;
    AudioConfig MakeAudioConfig(const PipelineStatus& status) const;
    void UpdateAudio(const PipelineStatus& status);
    void ApplyVolume();
    void SetFrameGen(bool on);
    void UpdateRife(); // loads RIFE when generated frames are on, hands it to FrameGen
    // Précision du mouvement: RIFE's work width (Normale 960, Haute 1088), and the watch that falls
    // back to Normale for the session when Haute makes RIFE late too often.
    void ApplyPrecision();
    void WatchPrecision();
    void NoteVsyncWait(double waitedMs, double frameMs, bool keepOne);
    bool CatchUpDue() const { return queuedStreak_ >= catchUpAfter_; }
    bool CatchUpForced() const; // due for a while: no longer waits for a frame repeating the picture on screen
    // "Carte à 30 images/s : 60 à l'écran". A card that sends 30 images/s never sends a picture twice, so
    // generated frames had nothing to replace. With this on, halfway between two of its pictures the last
    // one is given to FrameGen once more, as the copy a 60 Hz signal would carry, and RIFE's in-between takes
    // its place: 60 images/s on screen, with the usual delay of generated frames. FrameGen then counts half
    // frames (FrameTiming::seq = the card's number x 2, + 1 halfway).
    bool Doubling(const PipelineStatus& s) const;
    void ArmHalfTick(int64_t dueQpc); // 0: none due
    // Virtual camera registration runs in a helper process, on a worker thread.
    void StartCameraJob(bool install, bool machine, bool silent);
    void PollCameraJob();
    void RefreshCameraInstall();
    void Tick(bool force);
    void ApplyUiActions(const ui::UiActions& a);
    void UpdateCursor();
    // Playing on the console is not activity for Windows (no mouse, no keyboard): without this the
    // screen turns off mid-game.
    void UpdateKeepAwake(PipelineState state);
    void SetFullscreen(bool on);
    void MarkSettingsDirty();
    void SaveSettingsNow(bool async);
    // Writes the measures to a CSV file in the background; show: then opens Explorer on it (the button).
    void ExportCsv(bool show = true);
    void PollExport(); // export done: toast, Explorer
    void LogSummary();
    // One line a minute while the video flows: what the screen and generated frames did (what went wrong, if
    // anything, in a real game).
    void LogMinute(const PipelineStatus& status);
    struct MinuteLog {
        int64_t qpc = 0;
        uint64_t captured = 0, dropped = 0, generated = 0, rifeMade = 0, late = 0, starts = 0, catchUps = 0, hidden = 0;
        uint64_t fgFrames = 0, fgActive = 0, screenCount = 0, fast = 0, held = 0;
        double screenSumMs = 0;
        double moved = 0, missed = 0; // FrameGen::PredictMoved / PredictMissed
        FrameGen::Doubles doubles;
    } minuteLog_;
    uint64_t fgFrames_ = 0, fgActiveFrames_ = 0; // frames seen with generated frames on, and while they were made

    // First member, so destroyed last: a check still running at exit is waited for once
    // everything else (card, sound, camera) is already released.
    UpdateCheck updates_;
    AppOptions options_;
    Settings settings_;
    bool persistSettings_ = true;
    Window window_;
    Renderer renderer_;
    VideoPipeline pipeline_;
    LatencyStats stats_;
    std::future<bool> exportJob_; // the measures being written to exportFile_ (see ExportCsv)
    std::filesystem::path exportFile_;
    bool exportShow_ = false;
    DisplayTracker display_; // what really reached the screen (repeats, arrival -> screen)
    ui::UiLayer ui_;
    std::vector<DeviceEntry> devicesCache_;

    RifeEngine rife_; // before frameGen_: FrameGen only points to it
    FrameGen frameGen_;
    int precisionDrop_ = 0;                 // steps below the asked precision for a while: the GPU did not keep up
    uint64_t precisionFrom_ = 0;            // RIFE pairs (made + late) when the current watch window began
    uint64_t precisionLateFrom_ = 0;        // ...and the late ones among them
    int64_t precisionRetryQpc_ = 0;         // when Haute gets another chance after a fallback
    double precisionRetryMs_ = 0;           // how long the last fallback lasts (doubles each time)
    int precisionGoodWindows_ = 0;          // good watch windows in a row in Haute
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> displaySrv_; // picture on screen (frame generation)
    // VSync: frames that keep waiting for the screen have pictures queued ahead of them. One frame is
    // then not presented: the queue empties and the next ones reach the screen a refresh sooner.
    int queuedStreak_ = 0;      // new frames in a row that waited (see NoteVsyncWait)
    int catchUpAfter_ = 30;     // ...needed before one is skipped (doubles when a skip did not help)
    bool catchUpCheck_ = false; // a frame was just skipped: did it help?
    uint64_t catchUps_ = 0;
    uint64_t catchUpsHidden_ = 0; // ...of which skipped a picture already on screen (nothing changed)
    FrameSignature shownSig_;     // VSync without generated pictures: the picture presented last

    CameraOutput camera_;
    CameraInstallInfo cameraInstall_;
    std::thread cameraJob_;
    std::atomic<bool> cameraJobDone_{false};
    HRESULT cameraJobResult_ = S_OK;
    bool cameraJobInstall_ = false;
    bool cameraJobSilent_ = false;
    bool cameraBusy_ = false;

    AudioEngine audio_;
    std::string newVersion_; // newer release found on GitHub (empty = none)
    std::wstring audioVideoLink_, audioVideoName_;
    std::vector<AudioDeviceInfo> audioInputs_, audioOutputs_;
    int64_t audioListQpc_ = 0;

    bool resizePending_ = false;
    bool imguiReady_ = false;
    bool trackingMouse_ = false;
    bool cursorHidden_ = false;
    bool keepAwake_ = false;     // Windows is being asked not to turn the screen off
    int64_t keepAwakeQpc_ = 0;   // last time the video was playing in a visible window
    POINT lastMouse_{-1, -1};
    float dpiScale_ = 1.0f;
    int64_t lastRenderQpc_ = 0;
    int64_t lastFrameQpc_ = 0;
    HANDLE halfTimer_ = nullptr;  // wakes the loop when the halfway copy is due (see Doubling)
    int64_t halfDueQpc_ = 0;
    uint64_t lastCaptureSeq_ = 0; // the card's number of its last picture
    bool doubling_ = false;
    int64_t delayQpc_ = 0;        // the control bar's delay (see Tick): when it was last measured...
    uint64_t delayCount_ = 0;     // ...and the screen measures then
    double delaySum_ = 0;
    double delayShownMs_ = 0;
    int64_t settingsDirtyQpc_ = 0;
    uint64_t presentedFrames_ = 0;
};

} // namespace pv
