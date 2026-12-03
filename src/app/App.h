#pragma once

#include <windows.h>

#include <optional>
#include <vector>

#include "app/CommandLine.h"
#include "app/Window.h"
#include "config/Settings.h"
#include "pipeline/LatencyStats.h"
#include "pipeline/VideoPipeline.h"
#include "render/Renderer.h"
#include "ui/UiLayer.h"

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
    void Tick(bool force);
    void ApplyUiActions(const ui::UiActions& a);
    void UpdateCursor();
    void SetFullscreen(bool on);
    void MarkSettingsDirty();
    void SaveSettingsNow(bool async);
    void ExportCsv();
    void LogSummary();

    AppOptions options_;
    Settings settings_;
    bool persistSettings_ = true;
    Window window_;
    Renderer renderer_;
    VideoPipeline pipeline_;
    LatencyStats stats_;
    ui::UiLayer ui_;
    std::vector<DeviceEntry> devicesCache_;

    bool resizePending_ = false;
    bool imguiReady_ = false;
    bool trackingMouse_ = false;
    bool cursorHidden_ = false;
    POINT lastMouse_{-1, -1};
    float dpiScale_ = 1.0f;
    int64_t lastRenderQpc_ = 0;
    int64_t lastFrameQpc_ = 0;
    int64_t settingsDirtyQpc_ = 0;
    uint64_t presentedFrames_ = 0;
};

} // namespace pv
