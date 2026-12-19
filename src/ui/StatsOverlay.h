#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "pipeline/LatencyStats.h"
#include "pipeline/VideoPipeline.h"

namespace pv::ui {

struct OverlayInputs {
    const LatencyStats* stats = nullptr;
    const PipelineStatus* status = nullptr;
    uint64_t capturedFrames = 0;
    uint64_t presentedFrames = 0; // video frames presented (not UI-only redraws)
    uint64_t droppedFrames = 0;
    uint64_t corruptFrames = 0;
    bool vsync = false;
    bool tearingSupported = false;
    bool fullscreen = false;
    std::string gpuName;
    int frameGen = 0; // 0 = off, 1 = on but the game already sends 60 images/s, 2 = generating
    int frameGenDelayFrames = 2;  // capture frames generated frames hold each real picture back (3: Fluidité max)
    bool halfFrames = false;      // a card at 30 images/s made 60 (App::Doubling): those frames are half frames
    uint64_t generatedFrames = 0;
    int rifeState = 0;            // RifeEngine::State
    float rifeMs = 0;
    uint64_t rifeFrames = 0, rifeLate = 0;
};

// F3 measurement overlay: proves how much time PassView itself adds,
// from the moment Media Foundation hands over a frame to Present().
class StatsOverlay {
public:
    void Draw(const OverlayInputs& in);

    bool ConsumeExportRequest() { return std::exchange(exportRequested_, false); }
    bool ConsumeResetRequest() { return std::exchange(resetRequested_, false); }
    void SetExportResult(std::string text) { exportResult_ = std::move(text); }

private:
    void UpdateRates(const OverlayInputs& in);

    bool exportRequested_ = false;
    bool resetRequested_ = false;
    std::string exportResult_;

    int64_t rateT0_ = 0;
    uint64_t rateCaptured0_ = 0;
    uint64_t ratePresented0_ = 0;
    uint64_t presentedTotal_ = 0;
    uint64_t rateGenerated0_ = 0;
    double captureFps_ = 0;
    double presentFps_ = 0;   // real pictures shown per second
    double generatedFps_ = 0; // computed pictures shown per second
    std::vector<float> latency_, interval_;
    float lastHeight_ = 0;    // the panel's full content height last frame
    bool showGraphs_ = true;  // dropped when the window is too short for them
};

} // namespace pv::ui
