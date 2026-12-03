#pragma once

#include <windows.h>

#include <optional>

#include "app/CommandLine.h"
#include "app/Window.h"
#include "pipeline/LatencyStats.h"
#include "pipeline/VideoPipeline.h"
#include "render/Renderer.h"
#include "ui/StatsOverlay.h"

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

    // Renders if there is something new to show. `force` redraws even without a new frame.
    void Tick(bool force);
    void ExportCsv();
    void LogSummary();

    AppOptions options_;
    Window window_;
    Renderer renderer_;
    VideoPipeline pipeline_;
    LatencyStats stats_;
    ui::StatsOverlay overlay_;

    bool vsync_ = false;
    bool showStats_ = false;
    bool resizePending_ = false;
    bool imguiReady_ = false;
    bool inSizeMove_ = false;
    float dpiScale_ = 1.0f;
    int64_t lastRenderQpc_ = 0;
    int64_t lastFrameQpc_ = 0;
    uint64_t presentedFrames_ = 0;
};

} // namespace pv
