#pragma once

#include <algorithm>
#include <array>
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
// returns, for a picture between them (halfway, or at any other moment: Job::timestep), where each
// pixel comes from in A and in B (two motion vectors) and how much of each to use (mask). FrameGen
// then builds the full-resolution picture from the full-resolution A and B with a D3D11 shader, so
// the result stays sharp while the network only works on a quarter of the pixels.
class RifeEngine {
public:
    enum class State { Off, Loading, Ready, Failed };

    // Pictures and results travel as half floats (IEEE fp16, the network's own storage format), one
    // plane after the other, each plane PaddedWidth x PaddedHeight (multiples of 32, as RIFE needs).
    struct Job {
        uint64_t id = 0;
        uint32_t width = 0, height = 0; // work size (see WorkSize); the planes are padded beyond it
        uint32_t nextWidth = 0, nextHeight = 0; // size the next job most likely has (0: this one's)
        float timestep = 0.5f;          // when the in-between is: 0 = A, 1 = B, 0.5 = halfway
        std::vector<uint16_t> a, b;     // 3 planes: red, green, blue (0..1), black in the padding
    };
    struct Result {
        uint64_t id = 0;
        uint32_t width = 0, height = 0;
        std::vector<uint16_t> flow; // 4 planes: offset into A (x, then y), into B (x, then y), in work-size pixels
        std::vector<uint16_t> mask; // 1 plane: weight of A before the sigmoid (FrameGen's shader applies it)
        float ms = 0;               // time spent on the GPU thread
        int64_t doneQpc = 0;        // when it was done (time::Now())
        size_t invalid = 0;         // infinities / NaNs RIFE gave, already replaced by 0 in flow and mask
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
    // Half the work size also ran at load time (FrameGen uses it for very fast camera turns).
    bool HalfSizeOk() const { return halfOk_.load(); }

    // Queues a job. Queued jobs that have not started yet are replaced (they are no longer needed).
    // `job` gets an old job back, whose memory the next one can reuse.
    void Submit(Job& job);
    // Queues a job after those already waiting, none replaced (several in-betweens of the same two
    // pictures, "Fluidité max"). When kQueue jobs already wait, the oldest is dropped: it would come
    // too late anyway.
    void Queue(Job& job);
    // Takes the result for this job id, waiting at most maxWaitMs for it. False when it is not there in
    // time (the caller then shows another picture instead of this in-between). What `out` held before
    // is given back to the engine, which reuses its memory. The last kQueue results are kept until taken.
    bool Take(uint64_t id, Result& out, double maxWaitMs);
    static constexpr int kQueue = 3;

    // Tools only, before Start(): loads <dir>\flownet.param and flownet.bin instead of the network
    // embedded in PassView.exe, with the plane padding that model needs (32, 64 or 128).
    void UseModelFiles(const std::string& dir, uint32_t padding);
    // Tools only, before Start(): ncnn options to compare on a GPU (-1: PassView's own choice).
    struct NetOptions {
        int winograd = -1, fp16Arithmetic = -1, cooperativeMatrix = -1;
    };
    void UseNetOptions(const NetOptions& options) { netOptions_ = options; }

    // Largest width RIFE works at: the picture is shrunk to it (same aspect ratio). FrameGen picks
    // the new size up on its next picture.
    void SetMaxWorkWidth(uint32_t width) { maxWidth_ = std::max(64u, width); }
    void WorkSize(uint32_t width, uint32_t height, uint32_t& w, uint32_t& h) const;
    // Plane size for a work size: rounded up to the model's padding (a multiple of 32).
    uint32_t Padded(uint32_t size) const
    {
        const uint32_t p = padding_.load();
        return (size + p - 1) / p * p;
    }

private:
    void Run(std::string preferredGpu);
    void Fail(const std::string& reason);
    void Push(Job& job, bool replace);
    int FindResult(uint64_t id) const; // index in results_, or -1 (mutex_ held)

    std::thread thread_;
    std::atomic<State> state_{State::Off};
public:
    uint64_t InvalidResults() const { return badResults_.load(); } // results that held infinities / NaNs
private:
    std::atomic<bool> stop_{false};
    std::atomic<float> averageMs_{0.0f};
    std::atomic<bool> halfOk_{false};
    std::atomic<uint64_t> badResults_{0}; // results that held an infinity or a NaN
    std::atomic<uint32_t> maxWidth_{960};
    std::atomic<uint32_t> padding_{32};
    std::string modelDir_; // tools only: model files instead of the embedded network
    NetOptions netOptions_; // tools only

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::array<Job, kQueue> jobs_;          // waiting, oldest first; then spare ones (their memory)
    int jobCount_ = 0;
    std::array<Result, kQueue> results_;    // done, not taken yet (hasResult_)
    std::array<bool, kQueue> hasResult_{};
    std::string description_;
};

} // namespace pv
