#pragma once

#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <string>

#include "capture/CaptureTypes.h"
#include "pipeline/Frames.h"

namespace pv {

class ICaptureSink {
public:
    virtual ~ICaptureSink() = default;
    // Called on a Media Foundation work-queue thread. Must return quickly.
    virtual void OnFrame(RawFrame&& frame) = 0;
    // The device stopped (unplugged, taken by another app...). No more frames will come.
    virtual void OnCaptureError(HRESULT hr) = 0;
};

// Media Foundation Source Reader in asynchronous mode with MF_LOW_LATENCY.
// Exactly one ReadSample request is ever outstanding: the next one is issued
// from inside the callback, so samples never pile up in a queue.
class MfCapture final : public IMFSourceReaderCallback {
public:
    static Microsoft::WRL::ComPtr<MfCapture> Create();

    struct OpenOptions {
        std::wstring symbolicLink;
        VideoMode mode;
        bool decodeMjpegWithMediaFoundation = false; // experimental: let MF insert its MJPEG decoder
    };

    HRESULT Open(const OpenOptions& options, ICaptureSink* sink);
    void Close();

    // What actually arrives in OnFrame (differs from mode when MF decodes MJPEG).
    PixelFormat OutputFormat() const { return outFormat_; }
    uint32_t OutputWidth() const { return outWidth_; }
    uint32_t OutputHeight() const { return outHeight_; }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID iid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // IMFSourceReaderCallback
    STDMETHODIMP OnReadSample(HRESULT hrStatus, DWORD streamIndex, DWORD streamFlags, LONGLONG timestamp,
        IMFSample* sample) override;
    STDMETHODIMP OnFlush(DWORD streamIndex) override;
    STDMETHODIMP OnEvent(DWORD streamIndex, IMFMediaEvent* event) override;

private:
    MfCapture();
    ~MfCapture();

    HRESULT SelectNativeType(IMFMediaSource* source, const VideoMode& mode);
    HRESULT ReadOutputType();
    HRESULT RequestNext();
    void ReportError(HRESULT hr);

    std::atomic<ULONG> refs_{1};
    Microsoft::WRL::ComPtr<IMFSourceReader> reader_;
    ICaptureSink* sink_ = nullptr;
    HANDLE flushed_ = nullptr;
    std::atomic<bool> closing_{false};
    std::atomic<bool> errorReported_{false};

    PixelFormat outFormat_ = PixelFormat::Unknown;
    uint32_t outWidth_ = 0;
    uint32_t outHeight_ = 0;
    int32_t outStride_ = 0;
    bool outBt709_ = true;
    bool outFullRange_ = false;
    uint64_t seq_ = 0;

    // Driver timestamps: some drivers give absolute QPC (100 ns) sample times,
    // others relative ones. Detected on the first samples.
    enum class TsMode { Unknown, Absolute, Relative } tsMode_ = TsMode::Unknown;
    int tsProbeCount_ = 0;
};

} // namespace pv
