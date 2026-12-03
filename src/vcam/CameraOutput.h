#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pv {

struct CameraStatus {
    bool enabled = false;   // the user wants the camera
    bool active = false;    // the camera exists (OBS sees PassView's picture)
    bool connected = false; // at least one app (OBS, Discord...) is reading it
    uint64_t sentFrames = 0;
    std::string problem;    // plain-language error, empty when fine
};

// Feeds the "PassView Camera" virtual webcam (Softcam shared-memory protocol).
//
// Latency rule: nothing here can delay the game window. The render thread only records
// a compute dispatch + a copy AFTER Present; the readback (Map) and the 6 MB memcpy into
// shared memory run on the camera thread. If every readback slot is busy, the camera
// simply skips that frame. When no app reads the camera, no GPU work is done at all.
class CameraOutput {
public:
    static constexpr int kWidth = 1920;
    static constexpr int kHeight = 1080;

    CameraOutput() = default;
    CameraOutput(const CameraOutput&) = delete;
    CameraOutput& operator=(const CameraOutput&) = delete;
    ~CameraOutput() { Stop(); }

    void Start();
    void Stop();
    void SetEnabled(bool on);

    // Render thread. InitGpu turns on D3D11 multithread protection (the camera thread maps
    // the readback buffers through the same immediate context).
    bool InitGpu(ID3D11Device* device, ID3D11DeviceContext* context);
    void ReleaseGpu();
    // Render thread, after Present, for each new picture.
    void Submit(ID3D11ShaderResourceView* frame, uint32_t width, uint32_t height);

    CameraStatus Status() const;

private:
    void ThreadMain();
    void SendPending();
    void SendPlaceholder();

    enum SlotState : int { kFree = 0, kWriting, kPending, kReading };
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
        std::atomic<int> state{kFree};
        uint64_t seq = 0;
    };

    // GPU (created/destroyed on the render thread; gpuMutex_ keeps the camera thread out).
    std::mutex gpuMutex_;
    bool gpuReady_ = false;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> packed_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> packedUav_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> params_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    std::array<Slot, 3> slots_;
    uint64_t submitSeq_ = 0;

    // Camera thread
    std::thread thread_;
    std::mutex wakeMutex_;
    std::condition_variable wake_;
    bool wakeFlag_ = false;
    std::atomic<bool> quit_{false};
    std::atomic<bool> enabled_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> connected_{false};
    std::atomic<uint64_t> sentFrames_{0};
    void* camera_ = nullptr;
    int64_t lastLiveQpc_ = 0;
    int64_t lastPlaceholderQpc_ = 0;
    int64_t lastCreateAttemptQpc_ = 0;
    bool createFailureLogged_ = false;
    std::vector<uint8_t> placeholder_;

    mutable std::mutex statusMutex_;
    std::string problem_;
};

} // namespace pv
