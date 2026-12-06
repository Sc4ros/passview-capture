#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pv {

// RIFE (Real-Time Intermediate Flow Estimation, hzwer, MIT) on the GPU through ncnn + Vulkan, on its
// own thread. Computes the generated frames ("Images générées").
//
// FrameGen hands it two small pictures (about 960x540) of two consecutive game pictures A and B. It
// returns, for the picture halfway between them, where each pixel comes from in A and in B (two
// motion vectors) and how much of each to use (mask). FrameGen then builds the full-resolution
// picture from the full-resolution A and B with a D3D11 shader, so the result stays sharp while the
// network only works on a quarter of the pixels.
class RifeEngine {
public:
    enum class State { Off, Loading, Ready, Failed };

    // Pictures and results travel as half floats (IEEE fp16, the network's own storage format), one
    // plane after the other, each plane PaddedWidth x PaddedHeight (multiples of 32, as RIFE needs).
    struct Job {
        uint64_t id = 0;
        uint32_t width = 0, height = 0; // work size (see WorkSize); the planes are padded beyond it
        std::vector<uint16_t> a, b;     // 3 planes: red, green, blue (0..1), black in the padding
    };
    struct Result {
        uint64_t id = 0;
        uint32_t width = 0, height = 0;
        std::vector<uint16_t> flow; // 4 planes: offset into A (x, then y), into B (x, then y), in work-size pixels
        std::vector<uint16_t> mask; // 1 plane: weight of A before the sigmoid (FrameGen's shader applies it)
        float ms = 0;               // time spent on the GPU thread
    };

    RifeEngine() = default;
    ~RifeEngine() { Stop(); }
    RifeEngine(const RifeEngine&) = delete;
    RifeEngine& operator=(const RifeEngine&) = delete;

    // Loads the network in the background (a second or two, the first time). Does nothing when it is
    // already loaded or loading. preferredGpu: name of the adapter the picture is drawn on.
    void Start(const std::string& preferredGpu);
    void Stop();

    State GetState() const { return state_.load(); }
    bool Ready() const { return state_.load() == State::Ready; }
    std::string Description() const; // GPU name when ready, reason when it failed
    float AverageMs() const { return averageMs_.load(); }

    // Queues a job. A queued job that has not started yet is replaced (it is no longer needed).
    void Submit(Job job);
    // Takes the result for this job id, waiting at most maxWaitMs for it. False when it is not there in
    // time (the caller then shows the real picture instead of this in-between).
    bool Take(uint64_t id, Result& out, double maxWaitMs);

    // The size RIFE works at for a given picture: at most 960 pixels wide, same aspect ratio.
    static void WorkSize(uint32_t width, uint32_t height, uint32_t& w, uint32_t& h);
    // Plane size for a work size: rounded up to a multiple of 32.
    static uint32_t Padded(uint32_t size) { return (size + 31) / 32 * 32; }

private:
    void Run(std::string preferredGpu);
    void Fail(const std::string& reason);

    std::thread thread_;
    std::atomic<State> state_{State::Off};
    std::atomic<bool> stop_{false};
    std::atomic<float> averageMs_{0.0f};

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool hasJob_ = false;
    Job job_;
    bool hasResult_ = false;
    Result result_;
    std::string description_;
};

} // namespace pv
