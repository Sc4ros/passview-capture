#include "vcam/CameraOutput.h"

#include <d3d11_4.h> // ID3D11Multithread
#include <objbase.h>

#include <algorithm>
#include <cstring>

#include <softcamcore/SenderAPI.h>

#include "CSPackBgr.h" // compiled at build time (g_CSPackBgr)
#include "app/resource.h"
#include "util/HResult.h"
#include "util/Log.h"
#include "util/Threading.h"
#include "util/Time.h"
#include "vcam/PlaceholderImage.h"

namespace pv {
namespace {

constexpr UINT kWordsPerRow = CameraOutput::kWidth * 3 / 4;
constexpr UINT kPackedBytes = CameraOutput::kWidth * CameraOutput::kHeight * 3;
static_assert(CameraOutput::kWidth * 3 % 4 == 0, "rows must be whole 32-bit words");

struct alignas(16) PackParams {
    UINT dstWidth, dstHeight, wordsPerRow, pad0;
    float content[4];
};

} // namespace

// ---------------------------------------------------------------------------------------------
// Render thread

bool CameraOutput::InitGpu(ID3D11Device* device, ID3D11DeviceContext* context)
{
    ReleaseGpu();
    Microsoft::WRL::ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&mt)))) mt->SetMultithreadProtected(TRUE);

    std::lock_guard lock(gpuMutex_);
    HRESULT hr = device->CreateComputeShader(g_CSPackBgr, sizeof(g_CSPackBgr), nullptr, &cs_);
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = kPackedBytes;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        hr = device->CreateBuffer(&bd, nullptr, &packed_);
    }
    if (SUCCEEDED(hr)) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = kPackedBytes / 4;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        hr = device->CreateUnorderedAccessView(packed_.Get(), &ud, &packedUav_);
    }
    for (auto& s : slots_) {
        if (FAILED(hr)) break;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = kPackedBytes;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = device->CreateBuffer(&bd, nullptr, &s.staging);
        s.state = kFree;
    }
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(PackParams);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = device->CreateBuffer(&bd, nullptr, &params_);
    }
    if (SUCCEEDED(hr)) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        hr = device->CreateSamplerState(&sd, &sampler_);
    }
    if (FAILED(hr)) {
        log::Error("Caméra virtuelle: ressources GPU impossibles à créer: {}", HrToString(hr));
        cs_.Reset();
        packed_.Reset();
        packedUav_.Reset();
        params_.Reset();
        sampler_.Reset();
        for (auto& s : slots_) s.staging.Reset();
        return false;
    }
    context_ = context;
    gpuReady_ = true;
    return true;
}

void CameraOutput::ReleaseGpu()
{
    std::lock_guard lock(gpuMutex_); // waits for an in-progress readback on the camera thread
    gpuReady_ = false;
    for (auto& s : slots_) {
        s.staging.Reset();
        s.state = kFree;
    }
    cs_.Reset();
    packed_.Reset();
    packedUav_.Reset();
    params_.Reset();
    sampler_.Reset();
    context_.Reset();
}

void CameraOutput::Submit(ID3D11ShaderResourceView* frame, uint32_t width, uint32_t height)
{
    if (!gpuReady_ || !frame || !width || !height) return;
    if (!active_.load(std::memory_order_relaxed) || !connected_.load(std::memory_order_relaxed)) return;

    Slot* slot = nullptr;
    for (auto& s : slots_) {
        int expected = kFree;
        if (s.state.compare_exchange_strong(expected, kWriting)) {
            slot = &s;
            break;
        }
    }
    if (!slot) return; // camera thread is behind: skip this frame for the camera only

    // Letterbox into the fixed camera size.
    const float scale = std::min(static_cast<float>(kWidth) / static_cast<float>(width),
        static_cast<float>(kHeight) / static_cast<float>(height));
    const float cw = static_cast<float>(width) * scale;
    const float ch = static_cast<float>(height) * scale;
    PackParams p{kWidth, kHeight, kWordsPerRow, 0, {(kWidth - cw) * 0.5f, (kHeight - ch) * 0.5f, cw, ch}};

    ID3D11DeviceContext* ctx = context_.Get();
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        slot->state = kFree;
        return;
    }
    std::memcpy(m.pData, &p, sizeof p);
    ctx->Unmap(params_.Get(), 0);

    ID3D11Buffer* cb = params_.Get();
    ID3D11SamplerState* smp = sampler_.Get();
    ID3D11UnorderedAccessView* uav = packedUav_.Get();
    ctx->CSSetShader(cs_.Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, &cb);
    ctx->CSSetSamplers(0, 1, &smp);
    ctx->CSSetShaderResources(0, 1, &frame);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx->Dispatch((kWordsPerRow + 15) / 16, (kHeight + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx->CSSetShaderResources(0, 1, &nullSrv);
    ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    ctx->CSSetShader(nullptr, nullptr, 0);
    ctx->CopyResource(slot->staging.Get(), packed_.Get());
    ctx->Flush(); // start the GPU now so the readback is ready as early as possible

    slot->seq = ++submitSeq_;
    slot->state = kPending;
    {
        std::lock_guard lk(wakeMutex_);
        wakeFlag_ = true;
    }
    wake_.notify_one();
}

// ---------------------------------------------------------------------------------------------
// Camera thread

void CameraOutput::Start()
{
    if (thread_.joinable()) return;
    quit_ = false;
    thread_ = std::thread([this] { ThreadMain(); });
}

void CameraOutput::Stop()
{
    if (!thread_.joinable()) return;
    quit_ = true;
    {
        std::lock_guard lk(wakeMutex_);
        wakeFlag_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

void CameraOutput::SetEnabled(bool on)
{
    enabled_ = on;
    {
        std::lock_guard lk(wakeMutex_);
        wakeFlag_ = true;
    }
    wake_.notify_one();
}

CameraStatus CameraOutput::Status() const
{
    CameraStatus s;
    s.enabled = enabled_;
    s.active = active_;
    s.connected = connected_;
    s.sentFrames = sentFrames_;
    std::lock_guard lock(statusMutex_);
    s.problem = problem_;
    return s;
}

void CameraOutput::ThreadMain()
{
    SetCurrentThreadName(L"PassView camera");
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED); // WIC (placeholder)

    while (!quit_) {
        {
            std::unique_lock lk(wakeMutex_);
            wake_.wait_for(lk, std::chrono::milliseconds(100), [this] { return wakeFlag_; });
            wakeFlag_ = false;
        }
        if (quit_) break;
        const int64_t now = time::Now();

        if (!enabled_) {
            if (camera_) {
                softcam::sender::DeleteCamera(camera_);
                camera_ = nullptr;
                active_ = false;
                connected_ = false;
                log::Info("Caméra virtuelle arrêtée");
            }
            continue;
        }

        if (!camera_) {
            if (lastCreateAttemptQpc_ && time::ToMs(now - lastCreateAttemptQpc_) < 1000.0) continue;
            lastCreateAttemptQpc_ = now;
            camera_ = softcam::sender::CreateCamera(kWidth, kHeight, 0.0f); // 0 = never sleep inside scSendFrame
            if (!camera_) {
                if (!createFailureLogged_) {
                    log::Warn("Caméra virtuelle: création impossible (une autre instance de PassView l'utilise ?)");
                    createFailureLogged_ = true;
                }
                std::lock_guard lock(statusMutex_);
                problem_ = "La caméra virtuelle est déjà utilisée par une autre fenêtre PassView.";
                continue;
            }
            createFailureLogged_ = false;
            {
                std::lock_guard lock(statusMutex_);
                problem_.clear();
            }
            active_ = true;
            lastLiveQpc_ = 0;
            log::Info("Caméra virtuelle prête ({}x{})", kWidth, kHeight);
        }

        const bool connected = softcam::sender::IsConnected(camera_);
        if (connected != connected_.load()) log::Info("Caméra virtuelle: {}", connected ? "une application la lit" : "plus aucune application ne la lit");
        connected_ = connected;
        if (!connected) {
            for (auto& s : slots_) {
                int expected = kPending;
                s.state.compare_exchange_strong(expected, kFree);
            }
            continue;
        }

        SendPending();
        // No live picture for a while (no signal, card unplugged): show the placeholder.
        if (time::ToMs(time::Now() - lastLiveQpc_) > 500.0 && time::ToMs(time::Now() - lastPlaceholderQpc_) > 200.0)
            SendPlaceholder();
    }

    if (camera_) {
        softcam::sender::DeleteCamera(camera_);
        camera_ = nullptr;
    }
    active_ = false;
    connected_ = false;
    if (SUCCEEDED(co)) CoUninitialize();
}

void CameraOutput::SendPending()
{
    std::lock_guard lock(gpuMutex_);
    if (!gpuReady_ || !context_) return;

    // Newest pending readback; older ones are dropped (only the latest picture matters).
    Slot* best = nullptr;
    for (auto& s : slots_)
        if (s.state.load() == kPending && (!best || s.seq > best->seq)) best = &s;
    if (!best) return;
    for (auto& s : slots_) {
        if (&s == best) continue;
        int expected = kPending;
        s.state.compare_exchange_strong(expected, kFree);
    }
    int expected = kPending;
    if (!best->state.compare_exchange_strong(expected, kReading)) return;

    D3D11_MAPPED_SUBRESOURCE m{};
    HRESULT hr = DXGI_ERROR_WAS_STILL_DRAWING;
    const int64_t t0 = time::Now();
    while (!quit_) {
        hr = context_->Map(best->staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING || time::ToMs(time::Now() - t0) > 200.0) break;
        Sleep(1);
    }
    if (SUCCEEDED(hr)) {
        softcam::sender::SendFrame(camera_, m.pData);
        context_->Unmap(best->staging.Get(), 0);
        sentFrames_.fetch_add(1, std::memory_order_relaxed);
        lastLiveQpc_ = time::Now();
    }
    best->state = kFree;
}

void CameraOutput::SendPlaceholder()
{
    if (placeholder_.empty() &&
        !DecodeResourceToBgr(GetModuleHandleW(nullptr), IDR_CAMERA_PLACEHOLDER, kWidth, kHeight, placeholder_)) {
        placeholder_.assign(static_cast<size_t>(kWidth) * kHeight * 3, 0x10); // dark gray fallback
    }
    softcam::sender::SendFrame(camera_, placeholder_.data());
    lastPlaceholderQpc_ = time::Now();
}

} // namespace pv
