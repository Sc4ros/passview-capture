#pragma once

#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "capture/UsbLink.h"
#include "capture/MfCapture.h"
#include "capture/TestSource.h"
#include "pipeline/Frames.h"
#include "pipeline/MjpegDecoder.h"

namespace pv {

enum class PipelineState {
    Searching,  // no capture card found yet
    Opening,    // opening the device
    Streaming,  // frames are flowing
    NoSignal,   // device open but no frame for a while (console off, HDCP, cable...)
    DeviceBusy, // another app holds the card, or camera access is blocked
    Error,
};

struct PipelineConfig {
    std::wstring deviceLink;          // exact device (symbolic link); empty = automatic
    std::wstring deviceName;          // fallback when the link changed (other USB port), or --device
    std::optional<ModeRequest> mode;  // empty = best mode
    bool decodeMjpegWithMediaFoundation = false;
    // "Nettoyer la compression": on a USB 2.0 card, PassView takes the card's MJPEG instead of the NV12
    // Windows decodes from it (see PickBestMode), so that the renderer can clean the JPEG.
    bool cardJpeg = true;
    // --test-source: a synthetic card instead of a real one (see TestSource).
    std::wstring testPattern;
    bool testMjpeg = false, testMjpegNoisy = false;
    double testFps = 60.0; // real rate of the test source (a card's "60" is often 59.93)
    std::wstring testJpegDir; // --test-jpeg-dir: the test source sends these JPEG files (a card's MJPEG)
    std::wstring dumpJpegDir; // --dump-jpeg: the card's first JPEG frames are written there, to replay them
};

struct PipelineStatus {
    PipelineState state = PipelineState::Searching;
    std::wstring deviceName;
    std::wstring deviceLink;
    VideoMode mode;
    std::optional<VideoMode> bestMode; // what "Automatic" picks on this device
    PixelFormat deliveredFormat = PixelFormat::Unknown;
    std::string decoder;  // "aucun", "libjpeg-turbo", "Media Foundation"
    UsbSpeed usb = UsbSpeed::Unknown; // link of the open card
    std::string message;  // human-readable detail for the UI
};

struct DeviceEntry {
    CaptureDeviceInfo info;
    std::vector<VideoMode> modes; // empty if not probed (virtual cameras are probed on demand)
    bool isVirtual = false;
};

// Owns the capture device and the decoder. A control thread opens the card,
// watches it and reopens it automatically: the UI thread never waits on a device.
class VideoPipeline final : public ICaptureSink {
public:
    VideoPipeline();
    ~VideoPipeline() override;

    void Start(const PipelineConfig& config);
    void Stop();
    // Switches device/mode without blocking the caller: the control thread reopens.
    void Reconfigure(const PipelineConfig& config);
    void RequestDeviceRefresh();
    // Close and reopen the card (after sleep/resume): USB capture often stays silent otherwise.
    void RequestReopen();
    std::vector<DeviceEntry> Devices() const;

    // Auto-reset event signaled whenever a new frame is ready for the renderer.
    HANDLE FrameReadyEvent() const { return frameReady_; }

    PipelineStatus Status() const;

    // Render thread: newest frame since the last call (raw formats), or nothing.
    std::optional<RawFrame> TakeRawFrame() { return raw_.Take(); }
    // Render thread: newest decoded MJPEG frame since the last call, or nullptr.
    const YuvFrame* AcquireDecodedFrame() { return decoder_.Output().AcquireLatest(); }

    uint64_t CapturedFrames() const { return captured_.load(); }
    uint64_t DroppedFrames() const { return droppedRaw_.load() + decoder_.DroppedFrames(); }
    uint64_t CorruptFrames() const { return decoder_.CorruptFrames(); }
    // MJPEG on the GPU when the renderer can (see JpegGpu.h); fingerprints for GPU-decoded frames.
    void SetJpegGpu(bool on) { decoder_.SetGpuDecode(on); }
    void SetSignatureWanted(bool on) { decoder_.SetSignatureWanted(on); }

    // ICaptureSink (Media Foundation thread)
    void OnFrame(RawFrame&& frame) override;
    void OnCaptureError(HRESULT hr) override;

private:
    void Run();
    bool TryOpen();
    bool OpenTestSource();
    void CloseCapture();
    void SetState(PipelineState s, std::string message = {});
    void PublishDevices(const std::vector<CaptureDeviceInfo>& found, bool probeAll);

    PipelineConfig config_;
    std::mutex configMutex_;
    PipelineConfig pendingConfig_;
    std::atomic<bool> reconfigure_{false};
    std::atomic<bool> refreshDevices_{false};
    std::atomic<bool> reopen_{false};
    bool quietReopen_ = false;      // keep the "no signal" message while reopening
    int64_t lastOpenQpc_ = 0;
    int64_t lastCloseQpc_ = 0; // when an open card was last closed (kSettleMs before the next open)
    double noSignalRetryMs_ = 0;    // back-off for the no-signal watchdog
    std::thread thread_;
    HANDLE wake_ = nullptr;
    HANDLE frameReady_ = nullptr;
    std::atomic<bool> stop_{false};

    Microsoft::WRL::ComPtr<MfCapture> capture_;
    std::unique_ptr<TestSource> test_;
    MjpegDecoder decoder_;
    std::atomic<bool> useDecoder_{false};
    LatestSlot<RawFrame> raw_;

    std::atomic<bool> captureFailed_{false};
    std::atomic<HRESULT> captureError_{S_OK};
    std::atomic<int64_t> lastFrameQpc_{0};
    std::atomic<uint64_t> captured_{0};
    std::atomic<uint64_t> droppedRaw_{0};
    uint64_t capturedAtOpen_ = 0;

    mutable std::mutex statusMutex_;
    PipelineStatus status_;
    std::vector<DeviceEntry> devices_; // guarded by statusMutex_
};

const char* ToString(PipelineState s);

} // namespace pv
