#pragma once

#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

#include "config/Settings.h"
#include "pipeline/Frames.h"
#include "render/FrameSignature.h"
#include "render/JpegGpuDecoder.h"

namespace pv {

enum class ScaleMode { KeepAspect, Stretch };

// Direct3D 11 renderer built for the lowest possible latency:
//  - flip-model swap chain (FLIP_DISCARD), 2 buffers, max frame latency 1,
//  - ALLOW_TEARING + Present(0) when vsync is off: the frame hits the screen now,
//  - frame latency waitable object so the CPU never queues work ahead of the GPU,
//  - YUV → RGB conversion in a pixel shader (no CPU color conversion at all).
class Renderer {
public:
    Renderer() = default;
    ~Renderer() { Shutdown(); }
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    HRESULT Init(HWND hwnd);
    void Shutdown();

    ID3D11Device* Device() const { return device_.Get(); }
    ID3D11DeviceContext* Context() const { return context_.Get(); }
    bool TearingSupported() const { return tearingSupported_; }
    bool UsingWarp() const { return usingWarp_; }
    std::string AdapterName() const { return adapterName_; }

    // Blocks until DXGI can accept a new frame without queuing (normally returns at once).
    bool WaitForFrameSlot(DWORD timeoutMs); // true once DXGI has a free slot, false on timeout

    HRESULT Resize(uint32_t width, uint32_t height);

    // Upload + convert to the internal RGBA frame. Returns false if the frame was unusable.
    bool SubmitRaw(const RawFrame& frame);
    bool SubmitYuv(const YuvFrame& frame);
    void DropFrame() { hasFrame_ = false; }
    void SetColorRange(ColorRangeOverride r) { colorRange_ = r; }
    // "Nettoyer la compression": MJPEG decoded by PassView is cleaned on the GPU (CSDeblock) before
    // the conversion, with the JPEG's own quantization steps. No effect on NV12 / YUY2.
    void SetJpegCleanup(bool on) { jpegCleanup_ = on; }
    bool JpegCleanupUsed() const { return jpegCleanupUsed_; } // the last frame was cleaned
    // MJPEG can be decoded on this GPU (YuvFrame::gpuDecode frames).
    // Turns false for good if a GPU decode ever fails: the decoder then goes back to the CPU.
    bool JpegGpuReady() const { return jpegGpu_.Ready() && !jpegGpuFailed_; }
    bool HasFrame() const { return hasFrame_; }
    // Current picture as RGBA at native size (input of the virtual camera).
    ID3D11ShaderResourceView* FrameSrv() const { return hasFrame_ ? frameSrv_.Get() : nullptr; }
    ID3D11Texture2D* FrameTexture() const { return hasFrame_ ? frameTex_.Get() : nullptr; }
    uint32_t FrameWidth() const { return frameW_; }
    // Fingerprint of the last submitted frame (frame generation spots repeated pictures with it).
    void SetSignatureEnabled(bool on) { signatureEnabled_ = on; if (!on) signature_.Clear(); }
    const FrameSignature& Signature() const { return signature_; }
    uint32_t FrameHeight() const { return frameH_; }

    // Frame order: BeginFrame → (Submit*) → DrawVideo → UI → EndFrame → Present.
    void BeginGpuTimer(uint64_t seq);
    void BeginFrame(bool videoVisible);
    // source: picture to draw instead of the current frame (frame generation), same size.
    // sharpness: "Netteté", 0 = off (plain bilinear), up to 1 (AMD CAS, see Shaders.hlsl).
    void DrawVideo(ScaleMode mode, ID3D11ShaderResourceView* source = nullptr, float sharpness = 0.0f);
    void EndFrame();
    HRESULT Present(bool vsync);
    // DXGI id of the last successful Present.
    uint32_t LastPresentId() const { return lastPresentId_; }
    // Newest present that reached the screen (DXGI frame statistics), if it changed since the last
    // call: its id, the screen refresh that showed it, and when (QPC, 0 if unknown).
    bool PollDisplayed(uint32_t& presentId, uint32_t& refresh, int64_t& qpc);

    // Oldest finished GPU timing, if any (non-blocking).
    bool PollGpuTime(uint64_t& seq, float& ms);

    static bool IsDeviceLost(HRESULT hr)
    {
        return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    }

private:
    struct DynTex {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        uint32_t w = 0, h = 0;
        DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    };

    HRESULT CreateDevice();
    HRESULT CreateSwapChain(HWND hwnd);
    HRESULT CreateBackbufferView();
    HRESULT CreatePipelineObjects();
    bool EnsureDynamic(DynTex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h);
    bool EnsureFrameTarget(uint32_t w, uint32_t h);
    bool UploadPlane(DynTex& t, const uint8_t* src, int64_t srcPitch, uint32_t rowBytes, uint32_t rows);
    void SetColorParams(bool bt709, bool fullRange, uint32_t w, uint32_t h);
    void Convert(ID3D11PixelShader* ps, ID3D11ShaderResourceView* const* srvs, UINT count);
    struct CleanPlane {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        uint32_t w = 0, h = 0;
    };
    // Cleans one decoded plane into out (R16_FLOAT). False if the GPU objects could not be made.
    bool CleanPlaneJpeg(ID3D11ShaderResourceView* in, uint32_t w, uint32_t h, const float steps[64], CleanPlane& out);
    // Planes on the GPU: optional cleanup, then the conversion to the RGBA frame.
    bool FinishYuv(const YuvFrame& f, ID3D11ShaderResourceView* srvs[3]);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory_;
    Microsoft::WRL::ComPtr<IDXGISwapChain2> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> backbufferRtv_;
    HANDLE waitable_ = nullptr;
    uint32_t lastPresentId_ = 0, polledPresentId_ = 0;
    UINT swapFlags_ = 0;
    bool tearingSupported_ = false;
    bool usingWarp_ = false;
    std::string adapterName_;
    uint32_t backW_ = 0, backH_ = 0;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vsFullscreen_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> psYuy2_, psNv12_, psPlanar_, psBlit_, psBlitSharp_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearClamp_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> colorCb_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> sharpenCb_;
    float sharpenParams_[4] = {}; // what sharpenCb_ holds
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> neutralChroma_; // 1x1 = 128, for grayscale JPEG
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDeblock_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> deblockCb_;
    CleanPlane clean_[3];
    JpegGpuDecoder jpegGpu_;
    bool jpegGpuFailed_ = false;
    // A GPU-decoded frame waiting to be compared with libjpeg-turbo's planes (YuvFrame::verify).
    struct GpuCheck {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staging[3];
        std::vector<uint8_t> cpu[3];
        int w[3]{}, h[3]{};
        int planes = 0;
        std::vector<uint8_t> jpeg;
        bool pending = false;
        int waits = 0;
    };
    GpuCheck gpuCheck_;
    int gpuChecksOk_ = 0, gpuCheckFiles_ = 0;
    void StartGpuCheck(const YuvFrame& f);
    void PollGpuCheck();
    bool jpegCleanup_ = false;
    bool jpegCleanupUsed_ = false;

    DynTex yuy2_, lumaY_, chromaUV_, planeCb_, planeCr_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> frameTex_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> frameRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> frameSrv_;
    uint32_t frameW_ = 0, frameH_ = 0;
    bool hasFrame_ = false;
    bool signatureEnabled_ = false;
    FrameSignature signature_;
    ColorRangeOverride colorRange_ = ColorRangeOverride::Auto;
    bool FullRange(bool declared) const
    {
        return colorRange_ == ColorRangeOverride::Auto ? declared : colorRange_ == ColorRangeOverride::Full;
    }

    struct GpuTimer {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, begin, end;
        uint64_t seq = 0;
        bool pending = false;
        bool open = false;
    };
    static constexpr int kTimers = 6;
    GpuTimer timers_[kTimers];
    int timerWrite_ = 0;
    int timerRead_ = 0;
};

} // namespace pv
