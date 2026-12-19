#include "render/Renderer.h"

#include <mfapi.h>
#include <mfidl.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include "CSDeblock.h"
#include "PSBlit.h"
#include "PSBlitSharp.h"
#include "Sharpen.h"
#include "PSNv12.h"
#include "PSPlanar.h"
#include "PSYuy2.h"
#include "VSFullscreen.h"
#include "util/HResult.h"
#include "util/Log.h"
#include "util/Time.h"
#include "util/Strings.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

struct ColorParams {
    float rowR[4];
    float rowG[4];
    float rowB[4];
    float range[4];
    float size[4];
};
static_assert(sizeof(ColorParams) % 16 == 0);

// cbuffer DeblockParams of Deblock.hlsl.
struct DeblockParams {
    float quant[64];
    uint32_t size[2];
    float threshold;
    float unused;
};
static_assert(sizeof(DeblockParams) % 16 == 0);

// Shifted-grid coefficients below this fraction of the card's step are dropped (measured best: 0.3 to 0.5).
constexpr float kDeblockThreshold = 0.4f;

constexpr float kBackgroundIdle[4] = {15 / 255.f, 17 / 255.f, 23 / 255.f, 1.f}; // #0F1117
constexpr float kBackgroundVideo[4] = {0.f, 0.f, 0.f, 1.f};

} // namespace

HRESULT Renderer::Init(HWND hwnd)
{
    PV_CHECK(CreateDevice());
    PV_CHECK(CreateSwapChain(hwnd));
    PV_CHECK(CreatePipelineObjects());
    return S_OK;
}

void Renderer::Shutdown()
{
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    for (auto& t : timers_) t = GpuTimer{};
    timerRead_ = timerWrite_ = 0;
    yuy2_ = lumaY_ = chromaUV_ = planeCb_ = planeCr_ = DynTex{};
    frameTex_.Reset();
    frameRtv_.Reset();
    frameSrv_.Reset();
    frameW_ = frameH_ = 0;
    hasFrame_ = false;
    neutralChroma_.Reset();
    for (CleanPlane& c : clean_) c = CleanPlane{};
    csDeblock_.Reset();
    deblockCb_.Reset();
    jpegCleanupUsed_ = false;
    colorCb_.Reset();
    sharpenCb_.Reset();
    for (float& v : sharpenParams_) v = 0.0f;
    rasterizer_.Reset();
    linearClamp_.Reset();
    psBlit_.Reset();
    psBlitSharp_.Reset();
    psPlanar_.Reset();
    psNv12_.Reset();
    psYuy2_.Reset();
    vsFullscreen_.Reset();
    backbufferRtv_.Reset();
    if (waitable_) {
        CloseHandle(waitable_);
        waitable_ = nullptr;
    }
    swapChain_.Reset();
    factory_.Reset();
    context_.Reset();
    device_.Reset();
}

HRESULT Renderer::CreateDevice()
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifndef NDEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
        D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG)) {
        flags &= ~D3D11_CREATE_DEVICE_DEBUG; // debug layer not installed
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
            D3D11_SDK_VERSION, &device_, nullptr, &context_);
    }
    if (FAILED(hr)) {
        // Last resort so PassView still opens (e.g. broken GPU driver): software rendering.
        log::Error("Pas de GPU Direct3D 11 utilisable ({}), passage en rendu logiciel WARP", HrToString(hr));
        PV_CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
            D3D11_SDK_VERSION, &device_, nullptr, &context_));
        usingWarp_ = true;
    }

    ComPtr<IDXGIDevice1> dxgiDevice;
    PV_CHECK(device_.As(&dxgiDevice));
    // Never let the driver queue more than one frame ahead.
    PV_LOG_IF_FAILED(dxgiDevice->SetMaximumFrameLatency(1));
    // Best effort: raise GPU scheduling priority for our work (ignored if not permitted).
    dxgiDevice->SetGPUThreadPriority(7);

    ComPtr<IDXGIAdapter> adapter;
    PV_CHECK(dxgiDevice->GetAdapter(&adapter));
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(adapter->GetDesc(&desc))) adapterName_ = Utf8(desc.Description);
    PV_CHECK(adapter->GetParent(IID_PPV_ARGS(&factory_)));

    ComPtr<IDXGIFactory5> factory5;
    BOOL tearing = FALSE;
    if (SUCCEEDED(factory_.As(&factory5)) &&
        SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
        tearingSupported_ = tearing == TRUE;
    }
    log::Info("GPU: {} | tearing (VSync OFF réel): {}{}", adapterName_, tearingSupported_ ? "oui" : "NON",
        usingWarp_ ? " | WARP" : "");
    return S_OK;
}

HRESULT Renderer::CreateSwapChain(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    swapFlags_ = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (tearingSupported_) swapFlags_ |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    sd.Flags = swapFlags_;

    ComPtr<IDXGISwapChain1> sc1;
    PV_CHECK(factory_->CreateSwapChainForHwnd(device_.Get(), hwnd, &sd, nullptr, nullptr, &sc1));
    PV_CHECK(sc1.As(&swapChain_));
    // PassView handles fullscreen itself (borderless, Independent Flip eligible): no exclusive mode.
    PV_LOG_IF_FAILED(factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER));
    PV_CHECK(swapChain_->SetMaximumFrameLatency(1));
    waitable_ = swapChain_->GetFrameLatencyWaitableObject();

    DXGI_SWAP_CHAIN_DESC1 actual{};
    swapChain_->GetDesc1(&actual);
    backW_ = actual.Width;
    backH_ = actual.Height;
    return CreateBackbufferView();
}

HRESULT Renderer::CreateBackbufferView()
{
    ComPtr<ID3D11Texture2D> back;
    PV_CHECK(swapChain_->GetBuffer(0, IID_PPV_ARGS(&back)));
    PV_CHECK(device_->CreateRenderTargetView(back.Get(), nullptr, &backbufferRtv_));
    return S_OK;
}

HRESULT Renderer::Resize(uint32_t width, uint32_t height)
{
    if (!swapChain_ || width == 0 || height == 0 || (width == backW_ && height == backH_)) return S_OK;
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    backbufferRtv_.Reset();
    context_->Flush();
    PV_CHECK(swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, swapFlags_));
    backW_ = width;
    backH_ = height;
    return CreateBackbufferView();
}

bool Renderer::WaitForFrameSlot(DWORD timeoutMs)
{
    return !waitable_ || WaitForSingleObjectEx(waitable_, timeoutMs, TRUE) == WAIT_OBJECT_0;
}

HRESULT Renderer::CreatePipelineObjects()
{
    PV_CHECK(device_->CreateVertexShader(g_VSFullscreen, sizeof(g_VSFullscreen), nullptr, &vsFullscreen_));
    PV_CHECK(device_->CreatePixelShader(g_PSYuy2, sizeof(g_PSYuy2), nullptr, &psYuy2_));
    PV_CHECK(device_->CreatePixelShader(g_PSNv12, sizeof(g_PSNv12), nullptr, &psNv12_));
    PV_CHECK(device_->CreatePixelShader(g_PSPlanar, sizeof(g_PSPlanar), nullptr, &psPlanar_));
    PV_CHECK(device_->CreatePixelShader(g_PSBlit, sizeof(g_PSBlit), nullptr, &psBlit_));
    PV_CHECK(device_->CreatePixelShader(g_PSBlitSharp, sizeof(g_PSBlitSharp), nullptr, &psBlitSharp_));
    // Optional ("Nettoyer la compression"): without it, MJPEG is shown as decoded.
    if (FAILED(device_->CreateComputeShader(g_CSDeblock, sizeof(g_CSDeblock), nullptr, &csDeblock_))) csDeblock_.Reset();
    // Optional too: without it, MJPEG is decoded on the CPU.
    jpegGpu_.Init(device_.Get());

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    PV_CHECK(device_->CreateSamplerState(&samp, &linearClamp_));

    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    PV_CHECK(device_->CreateRasterizerState(&rs, &rasterizer_));

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(ColorParams);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    PV_CHECK(device_->CreateBuffer(&cb, nullptr, &colorCb_));
    cb.ByteWidth = sizeof(sharpenParams_);
    PV_CHECK(device_->CreateBuffer(&cb, nullptr, &sharpenCb_));
    cb.ByteWidth = sizeof(DeblockParams);
    if (FAILED(device_->CreateBuffer(&cb, nullptr, &deblockCb_))) deblockCb_.Reset();

    const uint8_t mid = 128;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 1;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{&mid, 1, 0};
    ComPtr<ID3D11Texture2D> neutral;
    PV_CHECK(device_->CreateTexture2D(&td, &init, &neutral));
    PV_CHECK(device_->CreateShaderResourceView(neutral.Get(), nullptr, &neutralChroma_));

    for (auto& t : timers_) {
        D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        PV_CHECK(device_->CreateQuery(&qd, &t.disjoint));
        qd.Query = D3D11_QUERY_TIMESTAMP;
        PV_CHECK(device_->CreateQuery(&qd, &t.begin));
        PV_CHECK(device_->CreateQuery(&qd, &t.end));
    }
    return S_OK;
}

bool Renderer::EnsureDynamic(DynTex& t, DXGI_FORMAT fmt, uint32_t w, uint32_t h)
{
    if (t.tex && t.w == w && t.h == h && t.fmt == fmt) return true;
    t = DynTex{};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(PV_LOG_IF_FAILED(device_->CreateTexture2D(&td, nullptr, &t.tex)))) return false;
    if (FAILED(PV_LOG_IF_FAILED(device_->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv)))) return false;
    t.w = w;
    t.h = h;
    t.fmt = fmt;
    return true;
}

bool Renderer::EnsureFrameTarget(uint32_t w, uint32_t h)
{
    if (frameTex_ && frameW_ == w && frameH_ == h) return true;
    frameTex_.Reset();
    frameRtv_.Reset();
    frameSrv_.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(PV_LOG_IF_FAILED(device_->CreateTexture2D(&td, nullptr, &frameTex_)))) return false;
    if (FAILED(PV_LOG_IF_FAILED(device_->CreateRenderTargetView(frameTex_.Get(), nullptr, &frameRtv_)))) return false;
    if (FAILED(PV_LOG_IF_FAILED(device_->CreateShaderResourceView(frameTex_.Get(), nullptr, &frameSrv_)))) return false;
    frameW_ = w;
    frameH_ = h;
    log::Info("Image interne {}x{}", w, h);
    return true;
}

bool Renderer::UploadPlane(DynTex& t, const uint8_t* src, int64_t srcPitch, uint32_t rowBytes, uint32_t rows)
{
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context_->Map(t.tex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    auto* dst = static_cast<uint8_t*>(m.pData);
    if (srcPitch == static_cast<int64_t>(m.RowPitch) && srcPitch == rowBytes) {
        std::memcpy(dst, src, static_cast<size_t>(rowBytes) * rows); // single copy, best case
    } else {
        for (uint32_t y = 0; y < rows; ++y) std::memcpy(dst + size_t{m.RowPitch} * y, src + srcPitch * y, rowBytes);
    }
    context_->Unmap(t.tex.Get(), 0);
    return true;
}

void Renderer::SetColorParams(bool bt709, bool fullRange, uint32_t w, uint32_t h)
{
    ColorParams p{};
    if (bt709) {
        const float r[4] = {1.f, 0.f, 1.5748f, 0.f}, g[4] = {1.f, -0.187324f, -0.468124f, 0.f}, b[4] = {1.f, 1.8556f, 0.f, 0.f};
        std::memcpy(p.rowR, r, sizeof r);
        std::memcpy(p.rowG, g, sizeof g);
        std::memcpy(p.rowB, b, sizeof b);
    } else {
        const float r[4] = {1.f, 0.f, 1.402f, 0.f}, g[4] = {1.f, -0.344136f, -0.714136f, 0.f}, b[4] = {1.f, 1.772f, 0.f, 0.f};
        std::memcpy(p.rowR, r, sizeof r);
        std::memcpy(p.rowG, g, sizeof g);
        std::memcpy(p.rowB, b, sizeof b);
    }
    if (fullRange) {
        p.range[0] = 0.f;
        p.range[1] = 1.f;
        p.range[2] = 128.f / 255.f;
        p.range[3] = 1.f;
    } else {
        p.range[0] = 16.f / 255.f;
        p.range[1] = 255.f / 219.f;
        p.range[2] = 128.f / 255.f;
        p.range[3] = 255.f / 224.f;
    }
    p.size[0] = static_cast<float>(w);
    p.size[1] = static_cast<float>(h);
    p.size[2] = static_cast<float>(w / 2);

    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(context_->Map(colorCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &p, sizeof p);
        context_->Unmap(colorCb_.Get(), 0);
    }
}

void Renderer::Convert(ID3D11PixelShader* ps, ID3D11ShaderResourceView* const* srvs, UINT count)
{
    D3D11_VIEWPORT vp{0.f, 0.f, static_cast<float>(frameW_), static_cast<float>(frameH_), 0.f, 1.f};
    ID3D11RenderTargetView* rtv = frameRtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->RSSetViewports(1, &vp);
    context_->RSSetState(rasterizer_.Get());
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vsFullscreen_.Get(), nullptr, 0);
    context_->PSSetShader(ps, nullptr, 0);
    ID3D11Buffer* cb = colorCb_.Get();
    context_->PSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* s = linearClamp_.Get();
    context_->PSSetSamplers(0, 1, &s);
    context_->PSSetShaderResources(0, count, srvs);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView* nulls[3]{};
    context_->PSSetShaderResources(0, 3, nulls);
    hasFrame_ = true;
}

bool Renderer::SubmitRaw(const RawFrame& f)
{
    jpegCleanupUsed_ = false; // NV12 / YUY2: nothing to clean
    if (!f.sample || f.width < 2 || f.height < 2) return false;
    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(f.sample->GetBufferByIndex(0, &buffer))) return false;

    // Prefer IMF2DBuffer: it gives the real pitch (rows may be padded) without any copy.
    ComPtr<IMF2DBuffer> buffer2d;
    BYTE* scan0 = nullptr;
    LONG pitch = 0;
    DWORD length = 0;
    bool locked2d = false;
    if (SUCCEEDED(buffer.As(&buffer2d)) && SUCCEEDED(buffer2d->Lock2D(&scan0, &pitch))) {
        locked2d = true;
        buffer2d->GetContiguousLength(&length);
    } else {
        DWORD maxLen = 0;
        if (FAILED(buffer->Lock(&scan0, &maxLen, &length))) return false;
        pitch = f.defaultStride;
        if (pitch < 0) scan0 += static_cast<int64_t>(-pitch) * (f.height - 1); // bottom-up buffer
    }

    bool ok = false;
    const uint64_t absPitch = static_cast<uint64_t>(pitch < 0 ? -pitch : pitch);
    if (f.format == PixelFormat::YUY2) {
        const uint32_t rowBytes = f.width * 2;
        if (absPitch >= rowBytes && (length == 0 || uint64_t{length} >= absPitch * (f.height - 1) + rowBytes) &&
            EnsureDynamic(yuy2_, DXGI_FORMAT_R8G8B8A8_UNORM, f.width / 2, f.height) && EnsureFrameTarget(f.width, f.height) &&
            UploadPlane(yuy2_, scan0, pitch, rowBytes, f.height)) {
            if (signatureEnabled_) ComputeSignature(scan0, pitch, 2, f.width, f.height, signature_);
            SetColorParams(f.bt709, FullRange(f.fullRange), f.width, f.height);
            ID3D11ShaderResourceView* srv = yuy2_.srv.Get();
            Convert(psYuy2_.Get(), &srv, 1);
            ok = true;
        }
    } else if (f.format == PixelFormat::NV12 && pitch > 0) {
        // Chroma plane follows the luma plane; some drivers pad the luma height (e.g. 1088).
        uint32_t lumaRows = f.height;
        if (length >= absPitch * f.height * 3 / 2) {
            const uint64_t padded = (uint64_t{length} * 2) / (3 * absPitch);
            if (padded >= f.height && padded <= f.height + 64) lumaRows = static_cast<uint32_t>(padded);
        }
        const uint64_t needed = absPitch * lumaRows + absPitch * (f.height / 2);
        if (absPitch >= f.width && (length == 0 || length >= needed) &&
            EnsureDynamic(lumaY_, DXGI_FORMAT_R8_UNORM, f.width, f.height) &&
            EnsureDynamic(chromaUV_, DXGI_FORMAT_R8G8_UNORM, f.width / 2, f.height / 2) &&
            EnsureFrameTarget(f.width, f.height) && UploadPlane(lumaY_, scan0, pitch, f.width, f.height) &&
            UploadPlane(chromaUV_, scan0 + absPitch * lumaRows, pitch, f.width, f.height / 2)) {
            if (signatureEnabled_) ComputeSignature(scan0, pitch, 1, f.width, f.height, signature_);
            SetColorParams(f.bt709, FullRange(f.fullRange), f.width, f.height);
            ID3D11ShaderResourceView* srvs[2] = {lumaY_.srv.Get(), chromaUV_.srv.Get()};
            Convert(psNv12_.Get(), srvs, 2);
            ok = true;
        }
    }

    if (locked2d) buffer2d->Unlock2D();
    else buffer->Unlock();
    return ok;
}

bool Renderer::SubmitYuv(const YuvFrame& f)
{
    if (f.width < 2 || f.height < 2 || f.planeCount < 1) return false;
    if (!EnsureFrameTarget(f.width, f.height)) return false;
    ID3D11ShaderResourceView* srvs[3] = {nullptr, neutralChroma_.Get(), neutralChroma_.Get()};
    PollGpuCheck();
    if (f.gpuDecode) {
        // Decoded here, on the GPU (JpegDecode.hlsl): the CPU only found the restart intervals.
        if (!jpegGpu_.Decode(context_.Get(), f.gpu, f.planeWidth, f.planeHeight)) {
            if (!jpegGpuFailed_) log::Warn("MJPEG: décodage sur la carte graphique impossible, retour au processeur");
            jpegGpuFailed_ = true;
            return false;
        }
        if (f.verify && !gpuCheck_.pending) StartGpuCheck(f);
        for (int p = 0; p < f.planeCount; ++p) srvs[p] = jpegGpu_.Plane(p);
        if (signatureEnabled_) {
            if (f.signature.Valid()) signature_ = f.signature;
            else signature_.Clear();
        }
        return FinishYuv(f, srvs);
    }
    if (!EnsureDynamic(lumaY_, DXGI_FORMAT_R8_UNORM, static_cast<uint32_t>(f.planeWidth[0]), static_cast<uint32_t>(f.planeHeight[0])) ||
        !UploadPlane(lumaY_, f.plane[0].data(), f.planeWidth[0], static_cast<uint32_t>(f.planeWidth[0]),
            static_cast<uint32_t>(f.planeHeight[0]))) {
        return false;
    }
    if (signatureEnabled_)
        ComputeSignature(f.plane[0].data(), f.planeWidth[0], 1, static_cast<uint32_t>(f.planeWidth[0]),
            static_cast<uint32_t>(f.planeHeight[0]), signature_);
    srvs[0] = lumaY_.srv.Get();
    if (f.planeCount == 3) {
        DynTex* planes[2] = {&planeCb_, &planeCr_};
        for (int p = 1; p < 3; ++p) {
            const auto w = static_cast<uint32_t>(f.planeWidth[p]);
            const auto h = static_cast<uint32_t>(f.planeHeight[p]);
            if (!EnsureDynamic(*planes[p - 1], DXGI_FORMAT_R8_UNORM, w, h) ||
                !UploadPlane(*planes[p - 1], f.plane[p].data(), f.planeWidth[p], w, h)) {
                return false;
            }
            srvs[p] = planes[p - 1]->srv.Get();
        }
    }
    return FinishYuv(f, srvs);
}

bool Renderer::FinishYuv(const YuvFrame& f, ID3D11ShaderResourceView* srvs[3])
{
    // "Nettoyer la compression": each plane cleaned with its own steps (no GPU objects: shown as decoded).
    jpegCleanupUsed_ = false;
    if (jpegCleanup_ && f.hasQuant && csDeblock_ && deblockCb_) {
        bool ok = true;
        for (int p = 0; p < f.planeCount && ok; ++p) {
            ok = CleanPlaneJpeg(srvs[p], static_cast<uint32_t>(f.planeWidth[p]), static_cast<uint32_t>(f.planeHeight[p]),
                f.quant[p], clean_[p]);
        }
        if (ok) {
            for (int p = 0; p < f.planeCount; ++p) srvs[p] = clean_[p].srv.Get();
            jpegCleanupUsed_ = true;
        }
    }
    // JPEG (JFIF) is always BT.601, full range.
    SetColorParams(false, FullRange(true), f.width, f.height);
    Convert(psPlanar_.Get(), srvs, 3);
    return true;
}

void Renderer::StartGpuCheck(const YuvFrame& f)
{
    GpuCheck& c = gpuCheck_;
    for (int p = 0; p < f.planeCount; ++p) {
        const auto w = static_cast<uint32_t>(f.planeWidth[p]), h = static_cast<uint32_t>(f.planeHeight[p]);
        if (f.plane[p].size() < size_t(w) * h || !jpegGpu_.PlaneTexture(p)) return;
        D3D11_TEXTURE2D_DESC td{};
        if (c.staging[p]) c.staging[p]->GetDesc(&td);
        if (!c.staging[p] || td.Width != w || td.Height != h) {
            c.staging[p].Reset();
            td = {};
            td.Width = w;
            td.Height = h;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &c.staging[p]))) return;
        }
        // The GPU plane may be larger (whole blocks): only this plane's size is copied.
        const D3D11_BOX box{0, 0, 0, w, h, 1};
        context_->CopySubresourceRegion(c.staging[p].Get(), 0, 0, 0, 0, jpegGpu_.PlaneTexture(p), 0, &box);
        c.cpu[p] = f.plane[p];
        c.w[p] = static_cast<int>(w);
        c.h[p] = static_cast<int>(h);
    }
    c.planes = f.planeCount;
    c.jpeg = f.jpeg;
    c.pending = true;
    c.waits = 0;
}

void Renderer::PollGpuCheck()
{
    GpuCheck& c = gpuCheck_;
    if (!c.pending) return;
    // Read once the GPU is done with it, never waiting (the next frames come first).
    D3D11_MAPPED_SUBRESOURCE m[3]{};
    int mapped = 0;
    for (; mapped < c.planes; ++mapped) {
        if (FAILED(context_->Map(c.staging[mapped].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[mapped]))) break;
    }
    if (mapped < c.planes) {
        for (int p = 0; p < mapped; ++p) context_->Unmap(c.staging[p].Get(), 0);
        if (++c.waits > 60) c.pending = false; // never ready: give this one up
        return;
    }
    c.pending = false;
    uint64_t differ = 0;
    int firstP = -1, firstX = 0, firstY = 0, worst = 0;
    for (int p = 0; p < c.planes; ++p) {
        for (int y = 0; y < c.h[p]; ++y) {
            const uint8_t* g = static_cast<const uint8_t*>(m[p].pData) + size_t(m[p].RowPitch) * y;
            const uint8_t* r = c.cpu[p].data() + size_t(c.w[p]) * y;
            if (std::memcmp(g, r, size_t(c.w[p])) == 0) continue;
            for (int x = 0; x < c.w[p]; ++x) {
                if (g[x] == r[x]) continue;
                if (!differ++) firstP = p, firstX = x, firstY = y;
                worst = std::max(worst, std::abs(int(g[x]) - int(r[x])));
            }
        }
    }
    for (int p = 0; p < c.planes; ++p) context_->Unmap(c.staging[p].Get(), 0);
    if (!differ) {
        if (++gpuChecksOk_ == 1) log::Info("MJPEG: décodage sur la carte graphique vérifié, identique au processeur");
        return;
    }
    // Not the picture libjpeg-turbo gives: the GPU decode stops for this run (the CPU decodes from the next
    // frame on), and the JPEG is kept next to the log so that the case can be found again.
    std::string kept;
    if (gpuCheckFiles_ < 3 && !c.jpeg.empty()) {
        std::error_code ec;
        const auto dir = log::AppDataDir() / L"logs";
        std::filesystem::create_directories(dir, ec);
        const auto file = dir / std::format(L"jpeg-gpu-different-{}.jpg", ++gpuCheckFiles_);
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(c.jpeg.data()), static_cast<std::streamsize>(c.jpeg.size()));
        if (out.good()) kept = " | JPEG gardé : " + Utf8(file.wstring());
    }
    log::Warn("MJPEG: le décodage sur la carte graphique diffère du processeur ({} pixel(s), plan {}, le premier en "
              "{},{}, écart jusqu'à {}) : retour au processeur{}",
        differ, firstP, firstX, firstY, worst, kept);
    jpegGpuFailed_ = true;
}

bool Renderer::CleanPlaneJpeg(ID3D11ShaderResourceView* in, uint32_t w, uint32_t h, const float steps[64], CleanPlane& out)
{
    if (out.w != w || out.h != h || !out.tex) {
        out = CleanPlane{};
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16_FLOAT; // keeps the in-between levels: smooth gradients stay smooth
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &out.tex)) ||
            FAILED(device_->CreateShaderResourceView(out.tex.Get(), nullptr, &out.srv)) ||
            FAILED(device_->CreateUnorderedAccessView(out.tex.Get(), nullptr, &out.uav))) {
            out = CleanPlane{};
            return false;
        }
        out.w = w;
        out.h = h;
    }
    DeblockParams p{};
    std::memcpy(p.quant, steps, sizeof p.quant);
    p.size[0] = w;
    p.size[1] = h;
    p.threshold = kDeblockThreshold;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context_->Map(deblockCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    std::memcpy(m.pData, &p, sizeof p);
    context_->Unmap(deblockCb_.Get(), 0);

    context_->CSSetShader(csDeblock_.Get(), nullptr, 0);
    ID3D11Buffer* cb = deblockCb_.Get();
    context_->CSSetConstantBuffers(0, 1, &cb);
    context_->CSSetShaderResources(0, 1, &in);
    ID3D11UnorderedAccessView* uav = out.uav.Get();
    context_->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    context_->Dispatch((w + 31) / 32, (h + 31) / 32, 1); // one group per 32x32 tile
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    context_->CSSetShaderResources(0, 1, &nullSrv);
    return true;
}

void Renderer::BeginGpuTimer(uint64_t seq)
{
    GpuTimer& t = timers_[timerWrite_];
    if (t.pending) return; // results not read yet: skip timing this frame rather than wait
    context_->Begin(t.disjoint.Get());
    context_->End(t.begin.Get());
    t.seq = seq;
    t.open = true;
}

void Renderer::BeginFrame(bool videoVisible)
{
    ID3D11RenderTargetView* rtv = backbufferRtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->ClearRenderTargetView(rtv, videoVisible ? kBackgroundVideo : kBackgroundIdle);
    D3D11_VIEWPORT vp{0.f, 0.f, static_cast<float>(backW_), static_cast<float>(backH_), 0.f, 1.f};
    context_->RSSetViewports(1, &vp);
}

void Renderer::DrawVideo(ScaleMode mode, ID3D11ShaderResourceView* source, float sharpness)
{
    if (!hasFrame_ || !frameSrv_ || backW_ == 0 || backH_ == 0) return;

    float x = 0, y = 0, w = static_cast<float>(backW_), h = static_cast<float>(backH_);
    if (mode == ScaleMode::KeepAspect) {
        const float frameAspect = static_cast<float>(frameW_) / static_cast<float>(frameH_);
        const float backAspect = w / h;
        if (backAspect > frameAspect) {
            const float nw = h * frameAspect;
            x = std::floor((w - nw) * 0.5f);
            w = std::round(nw);
        } else {
            const float nh = w / frameAspect;
            y = std::floor((h - nh) * 0.5f);
            h = std::round(nh);
        }
    }
    D3D11_VIEWPORT vp{x, y, w, h, 0.f, 1.f};
    ID3D11RenderTargetView* rtv = backbufferRtv_.Get();
    context_->OMSetRenderTargets(1, &rtv, nullptr);
    context_->RSSetViewports(1, &vp);
    context_->RSSetState(rasterizer_.Get());
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context_->OMSetDepthStencilState(nullptr, 0);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vsFullscreen_.Get(), nullptr, 0);
    float p[4]{};
    if (psBlitSharp_ && sharpenCb_ && SharpenParams(sharpness, frameW_, frameH_, p)) {
        if (std::memcmp(p, sharpenParams_, sizeof p) != 0) {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(context_->Map(sharpenCb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, p, sizeof p);
                context_->Unmap(sharpenCb_.Get(), 0);
                std::memcpy(sharpenParams_, p, sizeof p);
            }
        }
        ID3D11Buffer* cb = sharpenCb_.Get();
        context_->PSSetConstantBuffers(1, 1, &cb);
        context_->PSSetShader(psBlitSharp_.Get(), nullptr, 0);
    } else {
        context_->PSSetShader(psBlit_.Get(), nullptr, 0);
    }
    ID3D11SamplerState* s = linearClamp_.Get();
    context_->PSSetSamplers(0, 1, &s);
    ID3D11ShaderResourceView* srv = source ? source : frameSrv_.Get();
    context_->PSSetShaderResources(0, 1, &srv);
    context_->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);

    // Restore the full viewport for the UI.
    D3D11_VIEWPORT full{0.f, 0.f, static_cast<float>(backW_), static_cast<float>(backH_), 0.f, 1.f};
    context_->RSSetViewports(1, &full);
}

void Renderer::EndFrame()
{
    GpuTimer& t = timers_[timerWrite_];
    if (!t.open) return;
    context_->End(t.end.Get());
    context_->End(t.disjoint.Get());
    t.open = false;
    t.pending = true;
    timerWrite_ = (timerWrite_ + 1) % kTimers;
}

HRESULT Renderer::Present(bool vsync)
{
    const UINT interval = vsync ? 1 : 0;
    const UINT flags = (!vsync && tearingSupported_) ? DXGI_PRESENT_ALLOW_TEARING : 0;
    const HRESULT hr = swapChain_->Present(interval, flags);
    if (FAILED(hr)) log::Error("Present: {}", HrToString(hr));
    else if (UINT id = 0; SUCCEEDED(swapChain_->GetLastPresentCount(&id))) lastPresentId_ = id;
    return hr;
}

bool Renderer::PollDisplayed(uint32_t& presentId, uint32_t& refresh, int64_t& qpc)
{
    DXGI_FRAME_STATISTICS fs{};
    if (!swapChain_ || FAILED(swapChain_->GetFrameStatistics(&fs))) return false;
    if (fs.PresentCount == 0 || fs.PresentCount == polledPresentId_) return false;
    polledPresentId_ = fs.PresentCount;
    presentId = fs.PresentCount;
    refresh = fs.PresentRefreshCount;
    // The QPC time belongs to the refresh DXGI sampled last: the present's own only if it is that one.
    qpc = fs.SyncRefreshCount == fs.PresentRefreshCount ? fs.SyncQPCTime.QuadPart : 0;
    return true;
}

bool Renderer::PollGpuTime(uint64_t& seq, float& ms)
{
    GpuTimer& t = timers_[timerRead_];
    if (!t.pending) return false;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (context_->GetData(t.disjoint.Get(), &dj, sizeof dj, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return false;
    // Some drivers (AMD) resolve the disjoint query before the timestamps: keep the timer
    // pending and retry on a later frame instead of discarding the measurement.
    UINT64 b = 0, e = 0;
    if (context_->GetData(t.begin.Get(), &b, sizeof b, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return false;
    if (context_->GetData(t.end.Get(), &e, sizeof e, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return false;
    t.pending = false;
    timerRead_ = (timerRead_ + 1) % kTimers;
    if (dj.Disjoint || dj.Frequency == 0 || e < b) return false;
    seq = t.seq;
    ms = static_cast<float>(static_cast<double>(e - b) * 1000.0 / static_cast<double>(dj.Frequency));
    return true;
}

} // namespace pv
