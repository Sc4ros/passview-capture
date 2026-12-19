#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace pv {

// One record per presented frame. All times are QPC ticks.
struct FrameTiming {
    uint64_t seq = 0;
    int64_t tDevice = 0;   // driver timestamp (0 = unknown)
    int64_t tArrival = 0;  // sample handed to PassView by Media Foundation
    int64_t tDecoded = 0;  // MJPEG decoded (0 = no decoding needed)
    int64_t tUploaded = 0; // pixels copied into the GPU texture
    int64_t tPresented = 0; // IDXGISwapChain::Present returned
    float gpuMs = -1.0f;   // GPU time for conversion + scaling + UI (-1 = not yet known)
};

struct StatSummary {
    double avg = 0, p99 = 0, max = 0;
};

class LatencyStats {
public:
    static constexpr size_t kCapacity = 7200; // 2 minutes at 60 fps, for CSV export

    void Add(const FrameTiming& t);
    void SetGpuTime(uint64_t seq, float ms);
    void Reset();

    size_t Count() const { return count_; }
    // i = 0 is the oldest kept record.
    const FrameTiming& At(size_t i) const { return ring_[(head_ + kCapacity - count_ + i) % kCapacity]; }

    // Summaries over the most recent `window` frames.
    StatSummary ArrivalToPresent(size_t window) const;
    StatSummary ArrivalToDecoded(size_t window) const;
    StatSummary DecodedToPresent(size_t window) const; // upload + render + Present, CPU side
    StatSummary DeviceToArrival(size_t window) const;  // driver → app (Media Foundation overhead)
    StatSummary Gpu(size_t window) const;
    StatSummary PresentInterval(size_t window) const;

    // Fills the last `n` values of a metric for graphs (oldest first).
    void History(size_t n, std::vector<float>& latencyMs, std::vector<float>& intervalMs) const;

    bool ExportCsv(const std::filesystem::path& file) const;

private:
    template <class F> StatSummary Summarize(size_t window, F metric) const;

    std::vector<FrameTiming> ring_ = std::vector<FrameTiming>(kCapacity);
    size_t head_ = 0; // next write position
    size_t count_ = 0;
    // GPU times of frames not recorded yet: with generated frames a picture reaches the screen (and
    // its record) two or three capture frames after its GPU work was timed.
    struct EarlyGpu {
        uint64_t seq = 0;
        float ms = -1.0f;
    };
    std::array<EarlyGpu, 8> early_{};
    size_t earlyNext_ = 0;
};

} // namespace pv
