#include "render/FrameGen.h"

#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include "CSRifeDown.h"
#include "CSRifeOverlay.h"
#include "CSRifeWarp.h"
#include "CSRifePredict.h"
#include "CSPredictMotionX.h"
#include "CSPredictMotionY.h"
#include "CSPredictSureX.h"
#include "CSPredictSureY.h"
#include "util/HResult.h"
#include "util/Time.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

// When a frame is ready to be shown: its arrival, or its decoding (MJPEG).
int64_t DueQpc(const FrameTiming& t) { return std::max(t.tArrival, t.tDecoded); }

// Half-size pictures for RIFE are made by the CPU with F16C (every x64 CPU since 2012-2013).
bool HasF16c()
{
    int r[4]{};
    __cpuid(r, 1);
    const bool f16c = (r[2] & (1 << 29)) != 0, avx = (r[2] & (1 << 28)) != 0, osxsave = (r[2] & (1 << 27)) != 0;
    return f16c && avx && osxsave && (_xgetbv(0) & 6) == 6;
}
const bool kF16c = HasF16c();

// RIFE's input (3 fp16 planes of sw x sh, the picture in their top-left lw x lh) at half size, into
// dst (planes of dw x dh, the picture in hw x hh, black around it, as RIFE wants): 2x2 averages.
void HalvePlanes(const uint16_t* src, uint32_t sw, uint32_t sh, uint32_t lw, uint32_t lh, uint16_t* dst, uint32_t dw,
    uint32_t dh, uint32_t hw, uint32_t hh)
{
    auto toFloat = [](uint16_t h) { return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128(h))); };
    auto toHalf = [](float f) { return static_cast<uint16_t>(_mm_extract_epi16(_mm_cvtps_ph(_mm_set_ss(f), 0), 0)); };
    const __m128 quarter = _mm_set1_ps(0.25f);
    for (uint32_t c = 0; c < 3; ++c) {
        const uint16_t* s = src + size_t(c) * sw * sh;
        uint16_t* d = dst + size_t(c) * dw * dh;
        for (uint32_t y = 0; y < dh; ++y) {
            uint16_t* row = d + size_t(y) * dw;
            std::fill_n(row, dw, uint16_t{0});
            if (y >= hh) continue;
            const uint16_t* r0 = s + size_t(std::min(2 * y, lh - 1)) * sw;
            const uint16_t* r1 = s + size_t(std::min(2 * y + 1, lh - 1)) * sw;
            uint32_t x = 0;
            for (; x + 4 <= hw && 2 * x + 8 <= lw; x += 4) {
                const __m128 a0 = _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(r0 + 2 * x)));
                const __m128 a1 = _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(r0 + 2 * x + 4)));
                const __m128 b0 = _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(r1 + 2 * x)));
                const __m128 b1 = _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(r1 + 2 * x + 4)));
                const __m128 v = _mm_mul_ps(_mm_hadd_ps(_mm_add_ps(a0, b0), _mm_add_ps(a1, b1)), quarter);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(row + x), _mm_cvtps_ph(v, 0));
            }
            for (; x < hw; ++x) {
                const uint32_t x0 = std::min(2 * x, lw - 1), x1 = std::min(2 * x + 1, lw - 1);
                row[x] = toHalf(0.25f * (toFloat(r0[x0]) + toFloat(r0[x1]) + toFloat(r1[x0]) + toFloat(r1[x1])));
            }
        }
    }
}

struct RifeParams {
    float outSize[2];
    float invOutSize[2];
    float lowSize[2];
    float invLowSize[2];
    float flowScale[2];
    float padSize[2]; // RIFE's planes: work size rounded up to multiples of 32
    float predict[4]; // "Fluidité : Prédiction" (see Rife.hlsl)
};
static_assert(sizeof(RifeParams) == 64);

// "Fluidité : Prédiction": the newest picture has been on screen this many capture frames (a quarter of a second)
// without a new one: the game stopped there (a pause, a loading), the picture itself is shown again.
constexpr int kPredictSettle = 15;
// The same limits as Rife.hlsl's (kGoesOn, kOffBase, kOffAlong, kOffSide), for ScorePrediction.
constexpr float kGoesOn = 2.0f, kOffBase = 2.5f, kOffAlong = 0.40f, kOffSide = 0.45f;
constexpr int kScoreStep = 16; // one point every 16 work-size pixels

float HalfToFloat(uint16_t h) // finite values only (RifeEngine replaces the others); the tiny ones become 0
{
    const uint32_t e = (h >> 10) & 0x1F;
    return e ? std::bit_cast<float>(uint32_t(h & 0x8000) << 16 | (e + 112) << 23 | uint32_t(h & 0x3FF) << 13) : 0.0f;
}

uint32_t DivUp(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

bool MakeTexture(ID3D11Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt, UINT bind, ComPtr<ID3D11Texture2D>& tex,
    ID3D11ShaderResourceView** srv, ID3D11UnorderedAccessView** uav)
{
    D3D11_TEXTURE2D_DESC td{};
    td.Width = std::max(1u, w);
    td.Height = std::max(1u, h);
    td.MipLevels = td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bind;
    if (FAILED(PV_LOG_IF_FAILED(dev->CreateTexture2D(&td, nullptr, &tex)))) return false;
    if (srv && FAILED(PV_LOG_IF_FAILED(dev->CreateShaderResourceView(tex.Get(), nullptr, srv)))) return false;
    if (uav && FAILED(PV_LOG_IF_FAILED(dev->CreateUnorderedAccessView(tex.Get(), nullptr, uav)))) return false;
    return true;
}

} // namespace

bool FrameGen::Init(ID3D11Device* device, ID3D11DeviceContext* context)
{
    Release();
    device_ = device;
    context_ = context;
    auto cs = [&](const BYTE* code, size_t size, ComPtr<ID3D11ComputeShader>& out) {
        return SUCCEEDED(PV_LOG_IF_FAILED(device->CreateComputeShader(code, size, nullptr, &out)));
    };
    if (!cs(g_CSRifeDown, sizeof(g_CSRifeDown), csRifeDown_) || !cs(g_CSRifeOverlay, sizeof(g_CSRifeOverlay), csRifeOverlay_) ||
        !cs(g_CSRifeWarp, sizeof(g_CSRifeWarp), csRifeWarp_) ||
        !cs(g_CSRifePredict, sizeof(g_CSRifePredict), csRifePredict_) ||
        !cs(g_CSPredictMotionX, sizeof(g_CSPredictMotionX), csPredict_[0]) ||
        !cs(g_CSPredictMotionY, sizeof(g_CSPredictMotionY), csPredict_[1]) ||
        !cs(g_CSPredictSureX, sizeof(g_CSPredictSureX), csPredict_[2]) ||
        !cs(g_CSPredictSureY, sizeof(g_CSPredictSureY), csPredict_[3])) {
        Release();
        return false;
    }

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(RifeParams);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(PV_LOG_IF_FAILED(device->CreateBuffer(&cb, nullptr, &rifeParams_)))) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(PV_LOG_IF_FAILED(device->CreateSamplerState(&sd, &sampler_)))) return false;

    return true;
}

void FrameGen::Release()
{
    for (auto& s : slots_) s = Slot{};
    outSrv_.Reset();
    outUav_.Reset();
    for (auto& v : overlaySrv_) v.Reset();
    for (auto& v : overlayUav_) v.Reset();
    sampler_.Reset();
    csRifeDown_.Reset();
    csRifeOverlay_.Reset();
    csRifeWarp_.Reset();
    csRifePredict_.Reset();
    for (auto& c : csPredict_) c.Reset();
    rifeParams_.Reset();
    lowTex_.Reset();
    lowStaging_.Reset();
    flowTex_.Reset();
    maskTex_.Reset();
    lowUav_.Reset();
    flowSrv_.Reset();
    maskSrv_.Reset();
    lowW_ = lowH_ = lowForW_ = lowForH_ = lowWantW_ = lowWantH_ = 0;
    lowFailed_ = false;
    context_.Reset();
    device_ = nullptr;
    width_ = height_ = 0;
    failedW_ = failedH_ = 0;
    Reset();
}

void FrameGen::Reset()
{
    prev_ = pending_ = -1;
    cadence_.Reset();
    frameId_ = shownId_ = 0;
    generating_ = false;
    pairRife_ = false;
    midShown_ = false;
    jobId_ = 0;
    deferred_ = {};
    overlayClear_ = true;
    for (auto& s : slots_) {
        s.signature.Clear();
        s.low.clear();
    }
    DropSmooth();
    overlayA_ = overlayB_ = 0;
    ResetPrediction();
    flowPrevValid_ = false;
    motionCount_ = 0;
}

void FrameGen::SetSmooth(bool on)
{
    if (smooth_ == on) return;
    smooth_ = on;
    Reset();
}

void FrameGen::SetPredict(bool on)
{
    if (predict_ == on) return;
    predict_ = on;
    Reset();
}

void FrameGen::SetRife(RifeEngine* engine)
{
    if (rife_ == engine) return;
    rife_ = engine;
    Reset();
}

bool FrameGen::EnsureSize(uint32_t width, uint32_t height)
{
    if (width == width_ && height == height_ && outSrv_) return true;
    // Out of video memory or similar: pictures go straight through, once logged; retry on a new size.
    if (width == failedW_ && height == failedH_) return false;
    failedW_ = width;
    failedH_ = height;
    for (auto& s : slots_) s = Slot{};
    outSrv_.Reset();
    outUav_.Reset();
    for (auto& v : overlaySrv_) v.Reset();
    for (auto& v : overlayUav_) v.Reset();
    width_ = height_ = 0;
    Reset();

    const UINT rw = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> tex;
    for (auto& s : slots_) {
        if (!MakeTexture(device_, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, s.color, &s.colorSrv, nullptr))
            return false;
    }
    if (!MakeTexture(device_, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, rw, tex, &outSrv_, &outUav_)) return false;
    for (int i = 0; i < 2; ++i) {
        if (!MakeTexture(device_, width, height, DXGI_FORMAT_R8_UNORM, rw, tex, &overlaySrv_[i], &overlayUav_[i])) return false;
    }
    overlayClear_ = true;
    width_ = width;
    height_ = height;
    failedW_ = failedH_ = 0;
    log::Info("Images générées: ressources {}x{} prêtes", width, height);
    return true;
}

void FrameGen::Unbind()
{
    ID3D11ShaderResourceView* srvs[7]{};
    ID3D11UnorderedAccessView* uavs[4]{};
    context_->CSSetShaderResources(0, 7, srvs);
    context_->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
}

int FrameGen::FreeSlot() const
{
    for (int i = 0; i < static_cast<int>(slots_.size()); ++i)
        if (i != prev_ && i != pending_) return i;
    return 0;
}

void FrameGen::StoreFrame(int slot, ID3D11Texture2D* frame, const FrameSignature& sig, const FrameTiming& timing, bool shrink)
{
    Slot& s = slots_[slot];
    s.signature = sig;
    s.timing = timing;
    s.low.clear();
    s.id = ++pictureIds_;
    if (deferStore_ && shrink && pacedByDisplay_) {
        // Queued now, ahead of the picture drawn on screen: RIFE's input is then back from the GPU
        // while the screen is awaited (TryFlush). If the downscale cannot run, no RIFE job starts
        // and the real picture is shown instead of the in-between, as below.
        context_->CopyResource(s.color.Get(), frame);
        if (QueueShrink(s)) {
            deferred_ = {slot, nullptr, true, true, -1};
            context_->Flush(); // sent to the GPU now: D3D11 would otherwise keep it until Present
        }
        return;
    }
    if (deferStore_) {
        deferred_ = {slot, frame, shrink, false, -1};
        return;
    }
    CopyPicture(slot, frame, shrink);
}

void FrameGen::CopyPicture(int slot, ID3D11Texture2D* frame, bool shrink)
{
    Slot& s = slots_[slot];
    context_->CopyResource(s.color.Get(), frame);
    if (shrink) Shrink(s);
}

void FrameGen::FlushStore()
{
    if (deferred_.slot < 0) return;
    const DeferredStore d = std::exchange(deferred_, DeferredStore{});
    if (d.queued) ReadShrunk(slots_[d.slot], true);
    else CopyPicture(d.slot, d.frame, d.shrink);
    if (d.rifeFrom >= 0) StartRife(d.rifeFrom, d.slot);
    for (int i = 0; i < d.planCount; ++i) StartPlanned(d.plans[i]);
}

bool FrameGen::TryFlush()
{
    if (deferred_.slot < 0 || !deferred_.queued) return true;
    if (ReadShrunk(slots_[deferred_.slot], false) < 0) return false; // still on the GPU
    const DeferredStore d = std::exchange(deferred_, DeferredStore{});
    if (d.rifeFrom >= 0) StartRife(d.rifeFrom, d.slot); // (no job if the readback failed)
    for (int i = 0; i < d.planCount; ++i) StartPlanned(d.plans[i]);
    return true;
}

void FrameGen::AfterPresent() { FlushStore(); }

void FrameGen::QueueRife(int a, int b)
{
    jobId_ = 0; // until started: FinishRife finds no job and the real picture is shown
    if (deferred_.slot == b) deferred_.rifeFrom = a;
    else StartRife(a, b);
}

bool FrameGen::EnsureRifeSize()
{
    // The work size follows the picture size and RIFE's largest work width (Précision setting).
    uint32_t w = 0, h = 0;
    rife_->WorkSize(width_, height_, w, h);
    const bool same = lowForW_ == width_ && lowForH_ == height_ && lowWantW_ == w && lowWantH_ == h;
    if (same && lowW_) return true;
    if (same && lowFailed_) return false;
    // Pictures already shrunk to the old size can no longer be paired: those in-betweens are skipped.
    for (auto& s : slots_) s.low.clear();
    lowWantW_ = w;
    lowWantH_ = h;
    lowTex_.Reset();
    lowStaging_.Reset();
    flowTex_.Reset();
    maskTex_.Reset();
    lowUav_.Reset();
    flowSrv_.Reset();
    maskSrv_.Reset();
    flowTexHalf_.Reset();
    maskTexHalf_.Reset();
    flowSrvHalf_.Reset();
    maskSrvHalf_.Reset();
    flowPrevTex_.Reset();
    flowPrevSrv_.Reset();
    flowPrevValid_ = false;
    for (int i = 0; i < 2; ++i) {
        fieldSrv_[i].Reset();
        fieldUav_[i].Reset();
    }
    motionCount_ = 0;
    lowW_ = lowH_ = 0;
    halfW_ = halfH_ = 0;
    lowForW_ = width_;
    lowForH_ = height_;
    lowFailed_ = true;
    // RIFE's own format both ways: fp16 planes stacked vertically (3 for the picture, 4 for the flow).
    const uint32_t pw = rife_->Padded(w), ph = rife_->Padded(h);
    if (!MakeTexture(device_, pw, ph * 3, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_UNORDERED_ACCESS, lowTex_, nullptr, &lowUav_) ||
        !MakeTexture(device_, pw, ph * 4, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE, flowTex_, &flowSrv_, nullptr) ||
        !MakeTexture(device_, pw, ph, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE, maskTex_, &maskSrv_, nullptr) ||
        !MakeTexture(device_, pw, ph * 4, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE, flowPrevTex_, &flowPrevSrv_, nullptr))
        return false;
    for (int i = 0; i < 2; ++i) {
        ComPtr<ID3D11Texture2D> field;
        if (!MakeTexture(device_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                field, &fieldSrv_[i], &fieldUav_[i]))
            return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    lowTex_->GetDesc(&td);
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(PV_LOG_IF_FAILED(device_->CreateTexture2D(&td, nullptr, &lowStaging_)))) return false;
    // RIFE's answers at half that size (very fast camera turns, see StartRife).
    const uint32_t hw = (w + 1) / 2, hh = (h + 1) / 2;
    if (kF16c && hw >= 64 && hh >= 64 &&
        MakeTexture(device_, rife_->Padded(hw), rife_->Padded(hh) * 4, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
            flowTexHalf_, &flowSrvHalf_, nullptr) &&
        MakeTexture(device_, rife_->Padded(hw), rife_->Padded(hh), DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
            maskTexHalf_, &maskSrvHalf_, nullptr)) {
        halfW_ = hw;
        halfH_ = hh;
    }
    lowW_ = w;
    lowH_ = h;
    lowFailed_ = false;
    log::Info("Images générées: RIFE travaille en {}x{} pour une image {}x{}", w, h, width_, height_);
    return true;
}

void FrameGen::SetRifeParams(uint32_t lw, uint32_t lh, const float* predict)
{
    if (!lw || !lh) {
        lw = lowW_;
        lh = lowH_;
    }
    RifeParams p{};
    p.outSize[0] = static_cast<float>(width_);
    p.outSize[1] = static_cast<float>(height_);
    p.invOutSize[0] = 1.0f / p.outSize[0];
    p.invOutSize[1] = 1.0f / p.outSize[1];
    p.lowSize[0] = static_cast<float>(lw);
    p.lowSize[1] = static_cast<float>(lh);
    p.invLowSize[0] = 1.0f / p.lowSize[0];
    p.invLowSize[1] = 1.0f / p.lowSize[1];
    p.flowScale[0] = p.outSize[0] / p.lowSize[0];
    p.flowScale[1] = p.outSize[1] / p.lowSize[1];
    p.padSize[0] = static_cast<float>(rife_->Padded(lw));
    p.padSize[1] = static_cast<float>(rife_->Padded(lh));
    if (predict) std::memcpy(p.predict, predict, sizeof p.predict);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(context_->Map(rifeParams_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &p, sizeof p);
        context_->Unmap(rifeParams_.Get(), 0);
    }
    ID3D11Buffer* cb = rifeParams_.Get();
    context_->CSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* smp = sampler_.Get();
    context_->CSSetSamplers(0, 1, &smp);
}

bool FrameGen::QueueShrink(Slot& s)
{
    if (!lowW_) return false;
    context_->CSSetShader(csRifeDown_.Get(), nullptr, 0);
    SetRifeParams();
    ID3D11ShaderResourceView* src = s.colorSrv.Get();
    context_->CSSetShaderResources(0, 1, &src);
    ID3D11UnorderedAccessView* uav = lowUav_.Get();
    context_->CSSetUnorderedAccessViews(1, 1, &uav, nullptr);
    const uint32_t pw = rife_->Padded(lowW_), ph = rife_->Padded(lowH_);
    context_->Dispatch(DivUp(pw, 8), DivUp(ph, 8), 1);
    Unbind();
    context_->CSSetShader(nullptr, nullptr, 0);
    context_->CopyResource(lowStaging_.Get(), lowTex_.Get());
    return true;
}

int FrameGen::ReadShrunk(Slot& s, bool wait)
{
    // Waiting for the GPU happens after Present in the app (deferred storing), so the picture on
    // its way to the screen never waits for it.
    if (!rife_ || !lowW_ || !lowStaging_) return 0;
    const uint32_t pw = rife_->Padded(lowW_), ph = rife_->Padded(lowH_);
    D3D11_MAPPED_SUBRESOURCE m{};
    const HRESULT hr = context_->Map(lowStaging_.Get(), 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return -1;
    if (FAILED(hr)) return 0;
    s.low.resize(size_t(pw) * ph * 3);
    for (uint32_t y = 0; y < ph * 3; ++y)
        std::memcpy(&s.low[size_t(y) * pw], static_cast<const uint8_t*>(m.pData) + size_t(m.RowPitch) * y, size_t(pw) * 2);
    context_->Unmap(lowStaging_.Get(), 0);
    return 1;
}

void FrameGen::StartRife(int a, int b)
{
    const Ticket k = SubmitRife(a, b, 0.5f, true);
    if (!k.id) return; // a downscale failed: the real picture is shown
    jobId_ = k.id;
    jobHalf_ = k.half;
}

FrameGen::Ticket FrameGen::SubmitRife(int a, int b, float t, bool replace)
{
    Ticket k;
    if (slots_[a].low.empty() || slots_[b].low.empty()) return k; // a downscale failed
    RifeEngine::Job& job = rifeJob_;
    job.id = k.id = nextJobId_++;
    job.timestep = t;
    if (slots_[b].timing.tArrival) rifeStartDelay_.Add(time::ToMs(time::Now() - slots_[b].timing.tArrival));
    // The whole scene sliding very far (a camera turning very fast): half the work size. (Not for the
    // prediction: it compares each pair's motion with the one before, at the same size.)
    k.half = !predict_ && halfW_ && rife_->HalfSizeOk() &&
             GlobalShift(slots_[a].signature, slots_[b].signature) * float(lowW_) / float(width_) >= tuning_.fastWorkShift;
    if (k.half) {
        const uint32_t sw = rife_->Padded(lowW_), sh = rife_->Padded(lowH_);
        const uint32_t dw = rife_->Padded(halfW_), dh = rife_->Padded(halfH_);
        job.width = halfW_;
        job.height = halfH_;
        job.nextWidth = lowW_; // the usual size: RIFE gets ready for it again right after
        job.nextHeight = lowH_;
        job.a.resize(size_t(dw) * dh * 3);
        job.b.resize(job.a.size());
        HalvePlanes(slots_[a].low.data(), sw, sh, lowW_, lowH_, job.a.data(), dw, dh, halfW_, halfH_);
        HalvePlanes(slots_[b].low.data(), sw, sh, lowW_, lowH_, job.b.data(), dw, dh, halfW_, halfH_);
        if (++fastPairs_ == 1)
            log::Info("Images générées: caméra très rapide, RIFE calcule ces images en {}x{} (il y suit mieux les grands "
                      "mouvements)", halfW_, halfH_);
    } else {
        job.width = lowW_;
        job.height = lowH_;
        job.nextWidth = job.nextHeight = 0;
        job.a = slots_[a].low;
        job.b = slots_[b].low;
    }
    if (replace) rife_->Submit(job);
    else rife_->Queue(job);
    return k;
}

bool FrameGen::TakeRife(const Slot& a, const Slot& b, Ticket job, double waitMs, int64_t dueQpc, bool newPair)
{
    RifeEngine::Result& r = rifeResult_;
    if (!rife_ || !job.id) return false;
    const bool half = job.half;
    const uint32_t lw = half ? halfW_ : lowW_, lh = half ? halfH_ : lowH_;
    const uint32_t pw = rife_->Padded(lw), ph = rife_->Padded(lh);
    const int64_t t0 = time::Now();
    const bool taken = rife_->Take(job.id, r, waitMs);
    rifeWaited_.Add(time::ToMs(time::Now() - t0));
    if (!taken || r.width != lw || r.height != lh ||
        r.flow.size() != size_t(pw) * ph * 4 || r.mask.size() != size_t(pw) * ph)
        return false;
    // On a GPU busy with another program too, RIFE now and then gives infinities or NaNs over a whole
    // rectangle (see RifeEngine): replaced by "no motion" they would leave a half-wrong in-between. Beyond
    // a few, the real picture is shown instead, as when RIFE is late.
    if (r.invalid > r.mask.size() / 100) return false;
    if (dueQpc && r.doneQpc) {
        const double ready = time::ToMs(r.doneQpc - dueQpc); // < 0: done before the frame arrived
        rifeReady_.Add(ready);
        if (ready > -1.0) ++rifeTight_;
    }
    ID3D11ShaderResourceView* flowSrv = (half ? flowSrvHalf_ : flowSrv_).Get();
    ID3D11ShaderResourceView* maskSrv = (half ? maskSrvHalf_ : maskSrv_).Get();
    context_->UpdateSubresource((half ? flowTexHalf_ : flowTex_).Get(), 0, nullptr, r.flow.data(), pw * 2, 0);
    context_->UpdateSubresource((half ? maskTexHalf_ : maskTex_).Get(), 0, nullptr, r.mask.data(), pw * 2, 0);
    if (overlayClear_) {
        const float zero[4]{};
        for (auto& v : overlayUav_) context_->ClearUnorderedAccessViewFloat(v.Get(), zero);
        overlayClear_ = false;
    }
    // Still text/HUD sureness with this pair (previous values -> the other texture), then the picture.
    // A second in-between of the same pair ("Fluidité max") uses the values the first one left.
    SetRifeParams(lw, lh);
    ID3D11ShaderResourceView* srvs[5] = {a.colorSrv.Get(), b.colorSrv.Get(), flowSrv, maskSrv, overlaySrv_[overlayCur_].Get()};
    if (newPair) {
        const int next = 1 - overlayCur_;
        context_->CSSetShaderResources(0, 5, srvs);
        ID3D11UnorderedAccessView* overlayOut = overlayUav_[next].Get();
        context_->CSSetUnorderedAccessViews(2, 1, &overlayOut, nullptr);
        context_->CSSetShader(csRifeOverlay_.Get(), nullptr, 0);
        context_->Dispatch(DivUp(width_, 8), DivUp(height_, 8), 1);
        Unbind();
        overlayCur_ = next;
    }

    return true;
}

bool FrameGen::FinishRife(const Slot& a, const Slot& b, Ticket job, double waitMs, int64_t dueQpc, bool newPair)
{
    if (!TakeRife(a, b, job, waitMs, dueQpc, newPair)) return false;
    ID3D11ShaderResourceView* srvs[5] = {a.colorSrv.Get(), b.colorSrv.Get(), (job.half ? flowSrvHalf_ : flowSrv_).Get(),
        (job.half ? maskSrvHalf_ : maskSrv_).Get(), overlaySrv_[overlayCur_].Get()};
    context_->CSSetShaderResources(0, 5, srvs);
    ID3D11UnorderedAccessView* out = outUav_.Get();
    context_->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
    context_->CSSetShader(csRifeWarp_.Get(), nullptr, 0);
    context_->Dispatch(DivUp(width_, 8), DivUp(height_, 8), 1);
    Unbind();
    context_->CSSetShader(nullptr, nullptr, 0);
    return true;
}

FrameGen::Output FrameGen::Process(ID3D11Texture2D* frame, ID3D11ShaderResourceView* frameSrv, uint32_t width,
    uint32_t height, const FrameSignature& signature, const FrameTiming& timing)
{
    Output out = ProcessFrame(frame, frameSrv, width, height, signature, timing);
    if (!out.inBetweenDue && !idSet_) NoteShown(out, frameSrv);
    return out;
}

void FrameGen::NoteShown(Output& out, ID3D11ShaderResourceView* frameSrv)
{
    uint64_t id = 0;
    if (out.generated) {
        id = drawnId_ = ++pictureIds_;
    } else if (out.srv == outSrv_.Get()) {
        id = drawnId_; // the picture drawn last, once more
    } else if (out.srv == frameSrv) {
        id = frameId_;
    } else {
        for (const Slot& s : slots_)
            if (out.srv == s.colorSrv.Get()) id = s.id;
    }
    out.repeat = id != 0 && id == shownId_;
    if (out.repeat && generating_) ++held_;
    shownId_ = id;
}

FrameGen::Output FrameGen::ProcessFrame(ID3D11Texture2D* frame, ID3D11ShaderResourceView* frameSrv, uint32_t width,
    uint32_t height, const FrameSignature& signature, const FrameTiming& timing)
{
    Output out;
    out.srv = frameSrv;
    out.showsReal = true;
    out.timing = timing;
    frameId_ = 0; // unknown until the frame is compared with the stored pictures
    idSet_ = false;
    if (!device_ || !frame || !EnsureSize(width, height)) return out;
    if (deferred_.queued) {
        FlushStore(); // AfterPresent() was skipped: the readback is still due (lowStaging_ is reused below)
    } else if (deferred_.slot >= 0) {
        // AfterPresent() was skipped: `frame` already holds a newer picture, so that one is lost.
        log::Warn("Images générées: image précédente non conservée, reprise de zéro");
        Reset();
    }

    // Copy of the newest real picture (the one not shown yet, if any; with the prediction, the one on screen:
    // pending_ then holds the picture before it)?
    const int latest = smooth_ ? newest_ : predict_ || pending_ < 0 ? prev_ : pending_;
    const float change = latest >= 0 && signature.Valid() ? PictureChange(signature, slots_[latest].signature) : 1e6f;
    const bool duplicate = cadence_.IsCopy(change);
    frameId_ = duplicate && latest >= 0 ? slots_[latest].id : 0;
    if (duplicate) copyChangeMax_ = std::max(copyChangeMax_, change);
    else newChangeMin_ = std::min(newChangeMin_, change);
    const Cadence::Event event = cadence_.Add(duplicate, change);
    if (event == Cadence::Event::Started) {
        ++starts_;
        log::Info("Images générées: jeu à 30 images/s (ou moins) détecté, génération active ({})", cadence_.History());
    } else if (event != Cadence::Event::None) {
        log::Info("Images générées: en veille ({}) | écarts: copies jusqu'à {:.1f}, nouvelles dès {:.1f}, plus petit des 16 "
                  "derniers {:.1f}",
            event == Cadence::Event::TooFast ? "jeu à plus de 30 images/s" : "image fixe", copyChangeMax_, newChangeMin_,
            cadence_.CopyNoise());
    }
    if (event != Cadence::Event::None) {
        copyChangeMax_ = 0;
        newChangeMin_ = 1e6f;
    }
    // In-betweens only once RIFE is ready: until then (or if it cannot run) pictures go straight through.
    generating_ = cadence_.Active() && rife_ && rife_->Ready() && EnsureRifeSize();
    if (predict_) return ProcessPredict(frame, signature, timing, duplicate, out);
    if (smooth_) return ProcessSmooth(frame, signature, timing, duplicate, out);

    auto showSlot = [&](int slot) {
        out.srv = slots_[slot].colorSrv.Get();
        out.showsReal = true;
        out.timing = slots_[slot].timing;
    };
    auto showGenerated = [&] {
        ++generated_;
        out.srv = outSrv_.Get();
        out.generated = true;
        out.showsReal = false;
    };

    if (duplicate) {
        if (pending_ >= 0 && prev_ >= 0 && !midShown_) {
            // The in-between of (prev_, pending_), computed by RIFE during the last frame.
            midShown_ = true;
            if (pacedByDisplay_) {
                out.inBetweenDue = true; // RIFE is awaited once the screen is ready (FinishInBetween)
                return out;
            }
            if (FinishRife(slots_[prev_], slots_[pending_], {jobId_, jobHalf_}, tuning_.rifeWaitMs, DueQpc(timing))) {
                ++rifeFrames_;
                showGenerated();
                return out;
            }
            ++rifeLate_; // RIFE late: the real picture now, without an in-between (below)
            ++rifeTight_;
        }
        if (pending_ >= 0) { // the real picture whose in-between was shown last time
            showSlot(pending_);
            prev_ = pending_;
            pending_ = -1;
        } else { // nothing new: keep showing the last picture
            out.srv = generating_ && prev_ >= 0 ? slots_[prev_].colorSrv.Get() : frameSrv;
            out.showsReal = !generating_; // without generation, every captured frame counts as before
        }
        return out;
    }

    // A new picture.
    const int slot = FreeSlot();
    StoreFrame(slot, frame, signature, timing, generating_);
    frameId_ = slots_[slot].id;
    // (Stored later when deferred: RIFE then starts in AfterPresent, and if the downscale fails there,
    // no job is started and the real picture is shown instead of the in-between.)
    const bool rifePair = generating_ && (deferStore_ || !slots_[slot].low.empty());
    if (!generating_) {
        prev_ = slot;
        pending_ = -1;
        return out; // shown right away: no added latency
    }
    if (pending_ >= 0) {
        // The waiting real picture goes on screen now (the normal case after its in-between, or two
        // new pictures in a row), and the next in-between starts.
        showSlot(pending_);
        prev_ = pending_;
        pending_ = slot;
        pairRife_ = rifePair && !slots_[prev_].low.empty();
        midShown_ = !pairRife_;
        if (pairRife_) QueueRife(prev_, slot);
        return out;
    }
    if (prev_ < 0) {
        FlushStore(); // shown now
        showSlot(slot);
        prev_ = slot;
        return out;
    }
    if (rifePair && !slots_[prev_].low.empty()) {
        // The in-between is computed while the previous picture stays one more frame.
        pending_ = slot;
        pairRife_ = true;
        midShown_ = false;
        QueueRife(prev_, slot);
        out.srv = slots_[prev_].colorSrv.Get();
        out.showsReal = false;
        return out;
    }
    // No in-between for this pair (the previous picture was stored before generation started, or a
    // downscale failed): the new picture is shown now.
    pairRife_ = false;
    midShown_ = true;
    FlushStore();
    showSlot(slot);
    prev_ = slot;
    return out;
}

FrameGen::Output FrameGen::FinishInBetween(ID3D11ShaderResourceView* frameSrv, const FrameTiming& timing, double waitMs)
{
    if (smooth_ && !predict_) return FinishSmooth(frameSrv, timing, waitMs);
    if (predict_) {
        Output out;
        out.srv = frameSrv;
        out.showsReal = true;
        out.timing = timing;
        ShowPrediction(timing, waitMs, out);
        NoteShown(out, frameSrv);
        return out;
    }
    Output out;
    out.srv = frameSrv;
    out.showsReal = true;
    out.timing = timing;
    if (prev_ < 0 || pending_ < 0) { // reset meanwhile
        frameId_ = 0;
        NoteShown(out, frameSrv);
        return out;
    }
    if (FinishRife(slots_[prev_], slots_[pending_], {jobId_, jobHalf_}, waitMs, DueQpc(timing))) {
        ++rifeFrames_;
        ++generated_;
        out.srv = outSrv_.Get();
        out.generated = true;
        out.showsReal = false;
        NoteShown(out, frameSrv);
        return out;
    }
    ++rifeLate_; // RIFE late: the real picture now, without an in-between (as in Process)
    ++rifeTight_;
    out.srv = slots_[pending_].colorSrv.Get();
    out.timing = slots_[pending_].timing;
    prev_ = pending_;
    pending_ = -1;
    NoteShown(out, frameSrv);
    return out;
}

// ---- "Fluidité : Prédiction" ----------------------------------------------------------------------------
//
// Each new picture goes on screen the moment it arrives (no delay). RIFE then works out the motion from the
// picture before to it, and the frames after it, until the next picture comes, show it pushed further along that
// motion (Rife.hlsl): half a game picture further for the copy a 30 images/s game sends, a little more when the
// next picture is late. RIFE late, or no motion to go by: the newest picture stays for that frame, as without
// generated frames.

void FrameGen::ResetPrediction()
{
    predictDue_ = predictLate_ = fieldReady_ = false;
    predictStep_ = 0;
}

// Share of the last motion to push the newest picture by, `after` capture frames after it arrived.
float FrameGen::PredictStep(int after) const
{
    if (after < 1 || after >= kPredictSettle) return 0.0f;
    const int span = std::clamp(pairSpan_, 2, 4); // capture frames from the picture before to the newest one
    if (after < span) return static_cast<float>(after) / static_cast<float>(span);
    // The next picture should be there by now. Measured two frames after a picture, on 36 moving moments of game
    // recordings, against the picture held: staying at 1/2 +1.05 dB, 3/4 +1.52 dB (never worse than held), a
    // whole motion +1.54 dB (0.24 dB worse at times).
    return 1.0f - 0.5f / static_cast<float>(span);
}

FrameGen::Output FrameGen::ProcessPredict(ID3D11Texture2D* frame, const FrameSignature& signature, const FrameTiming& timing,
    bool duplicate, Output out)
{
    if (duplicate) {
        if (!generating_) return out; // the frame as captured
        if (predictDue_ && pacedByDisplay_) {
            out.inBetweenDue = true; // RIFE is awaited once the screen is ready (FinishInBetween)
            return out;
        }
        ShowPrediction(timing, tuning_.rifeWaitMs, out);
        return out;
    }

    // A new picture: shown now, as captured (out), and kept, with its RIFE copy, for its predictions.
    if (predictDue_) flowPrevValid_ = false; // the motion of the last pair was never taken: none just before this one
    ResetPrediction();
    const int a = prev_;
    pending_ = -1;
    const int slot = FreeSlot(); // never prev_: A
    StoreFrame(slot, frame, signature, timing, generating_);
    frameId_ = slots_[slot].id;
    prev_ = slot;
    // (No scene cut test: a high-contrast object moving fast changes the signature as much as a cut. After a cut
    // RIFE's motion does not go on from the one before it, so next to nothing is pushed.)
    if (generating_ && a >= 0 && !slots_[a].low.empty() && (deferStore_ || !slots_[slot].low.empty())) {
        const uint64_t from = slots_[a].timing.seq;
        pairSpan_ = timing.seq > from ? static_cast<int>(std::min<uint64_t>(timing.seq - from, 100)) : 2;
        pending_ = a; // A stays until RIFE's motion is taken
        QueueRife(a, slot);
        predictDue_ = true;
    } else {
        flowPrevValid_ = false;
    }
    return out;
}

void FrameGen::ShowPrediction(const FrameTiming& timing, double waitMs, Output& out)
{
    if (prev_ < 0) return; // reset meanwhile: the frame as captured
    const Slot& b = slots_[prev_];
    const int after = timing.seq > b.timing.seq ? static_cast<int>(std::min<uint64_t>(timing.seq - b.timing.seq, 1000)) : 1;
    const float step = PredictStep(after);
    if (predictDue_ && step > 0.0f) {
        // (A second try, for a late picture, only looks whether RIFE is done by now.)
        if (pending_ >= 0 && TakeRife(slots_[pending_], b, {jobId_, jobHalf_}, predictLate_ ? 0.0 : waitMs, DueQpc(timing), true)) {
            MakeField();
            ++rifeFrames_;
            predictDue_ = false;
            fieldReady_ = true;
            pending_ = -1;
        } else if (!predictLate_) {
            predictLate_ = true;
            ++rifeLate_;
            ++rifeTight_;
        }
    }
    out.showsReal = false;
    out.generated = false;
    if (fieldReady_ && step > 0.0f) {
        if (step != predictStep_) {
            DrawPrediction(b, step);
            predictStep_ = step;
            ++generated_;
            out.generated = true;
        }
        out.srv = outSrv_.Get();
        return;
    }
    out.srv = b.colorSrv.Get();
    predictStep_ = 0;
}

void FrameGen::MakeField()
{
    ScorePrediction();
    const float params[4] = {flowPrevValid_ ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f}; // no motion before: nothing is pushed
    SetRifeParams(lowW_, lowH_, params);
    for (int i = 0; i < 4; ++i) {
        const int out = i & 1; // 0, 1, 0, 1: the last pass leaves the field in the second texture
        ID3D11ShaderResourceView* flow = flowSrv_.Get();
        ID3D11ShaderResourceView* before[2] = {flowPrevSrv_.Get(), i ? fieldSrv_[1 - out].Get() : nullptr};
        context_->CSSetShaderResources(2, 1, &flow);
        context_->CSSetShaderResources(5, 2, before);
        ID3D11UnorderedAccessView* uav = fieldUav_[out].Get();
        context_->CSSetUnorderedAccessViews(3, 1, &uav, nullptr);
        context_->CSSetShader(csPredict_[i].Get(), nullptr, 0);
        context_->Dispatch(DivUp(lowW_, 8), DivUp(lowH_, 8), 1);
        Unbind();
    }
    context_->CSSetShader(nullptr, nullptr, 0);
    // This pair's motion is the next pair's "motion before"; the next answer goes over the older one.
    std::swap(flowTex_, flowPrevTex_);
    std::swap(flowSrv_, flowPrevSrv_);
    flowPrevValid_ = true;
}

void FrameGen::DrawPrediction(const Slot& b, float step)
{
    const float params[4] = {1.0f, step, 0.0f, 0.0f};
    SetRifeParams(lowW_, lowH_, params);
    ID3D11ShaderResourceView* srvs[7] = {nullptr, b.colorSrv.Get(), nullptr, nullptr, overlaySrv_[overlayCur_].Get(), nullptr,
        fieldSrv_[1].Get()};
    context_->CSSetShaderResources(0, 7, srvs);
    ID3D11UnorderedAccessView* out = outUav_.Get();
    context_->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
    context_->CSSetShader(csRifePredict_.Get(), nullptr, 0);
    context_->Dispatch(DivUp(width_, 8), DivUp(height_, 8), 1);
    Unbind();
    context_->CSSetShader(nullptr, nullptr, 0);
}

// How much of the game's motion the predictions really followed, for the log: RIFE's motion from B to C, just
// in, against what was pushed from B (the motion A -> B, as far as it was judged to go on). A few hundred points,
// no picture kept.
void FrameGen::ScorePrediction()
{
    const uint32_t pw = rife_->Padded(lowW_), ph = rife_->Padded(lowH_);
    const int gw = static_cast<int>(lowW_) / kScoreStep, gh = static_cast<int>(lowH_) / kScoreStep;
    if (gw < 2 || gh < 2 || rifeResult_.flow.size() < size_t(pw) * ph * 4) return;
    if (!flowPrevValid_) motionCount_ = 0;
    std::rotate(motion_.begin(), motion_.end() - 1, motion_.end()); // the oldest one's memory is reused
    motion_[0].resize(size_t(gw) * gh);
    const float scale = static_cast<float>(width_) / static_cast<float>(lowW_);
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x) {
            const size_t at = size_t(y * kScoreStep + kScoreStep / 2) * pw + size_t(x * kScoreStep + kScoreStep / 2);
            const auto plane = [&](size_t p) { return HalfToFloat(rifeResult_.flow[p * pw * ph + at]); };
            motion_[0][size_t(y) * gw + x] = {(plane(2) - plane(0)) * scale, (plane(3) - plane(1)) * scale};
        }
    if (++motionCount_ < 3) return;
    // A motion field read at a position in points, bilinear, kept inside.
    const auto read = [&](const std::vector<Motion>& m, float x, float y) {
        x = std::clamp(x, 0.0f, float(gw - 1) - 1e-3f);
        y = std::clamp(y, 0.0f, float(gh - 1) - 1e-3f);
        const int ix = static_cast<int>(x), iy = static_cast<int>(y);
        const float fx = x - float(ix), fy = y - float(iy);
        const Motion &p = m[size_t(iy) * gw + ix], &q = m[size_t(iy) * gw + ix + 1], &r = m[size_t(iy + 1) * gw + ix],
                     &t = m[size_t(iy + 1) * gw + ix + 1];
        return Motion{(p.x * (1 - fx) + q.x * fx) * (1 - fy) + (r.x * (1 - fx) + t.x * fx) * fy,
            (p.y * (1 - fx) + q.y * fx) * (1 - fy) + (r.y * (1 - fx) + t.y * fx) * fy};
    };
    const float toPoints = 1.0f / (scale * kScoreStep);
    double total = 0, missed = 0;
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x) {
            const Motion n = motion_[0][size_t(y) * gw + x];
            const float px = float(x) - n.x * toPoints, py = float(y) - n.y * toPoints; // where it was one picture before
            const Motion d = read(motion_[1], px, py);
            const Motion z = read(motion_[2], px - d.x * toPoints, py - d.y * toPoints);
            const float len = std::max(std::hypot(d.x, d.y), 1e-3f);
            const float along = (z.x * d.x + z.y * d.y) / len;
            const float side = std::hypot(z.x - along * d.x / len, z.y - along * d.y / len);
            const float a = std::max({along - kGoesOn * len, -along, 0.0f}) / (kOffBase + kOffAlong * len);
            const float b = side / (kOffBase + kOffSide * len);
            const float sure = std::exp(-(a * a + b * b));
            total += std::hypot(n.x, n.y);
            missed += std::hypot(n.x - sure * d.x, n.y - sure * d.y);
        }
    if (total < double(gw) * gh) return; // less than a pixel on average: nothing moves
    moved_ += total;
    missed_ += missed;
}

ID3D11ShaderResourceView* FrameGen::PredictForTest(ID3D11Texture2D* z, ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width,
    uint32_t height, float step)
{
    if (!device_ || !rife_ || !rife_->Ready() || !EnsureSize(width, height) || !EnsureRifeSize()) return nullptr;
    const bool was = std::exchange(predict_, true);
    const FrameTiming timing{};
    StoreFrame(0, z, FrameSignature{}, timing, true);
    StoreFrame(1, a, FrameSignature{}, timing, true);
    StoreFrame(2, b, FrameSignature{}, timing, true);
    flowPrevValid_ = false;
    bool ok = TakeRife(slots_[0], slots_[1], SubmitRife(0, 1, 0.5f, true), 10000.0, 0, true); // the motion before
    if (ok) MakeField();
    ok = ok && TakeRife(slots_[1], slots_[2], SubmitRife(1, 2, 0.5f, true), 10000.0, 0, true);
    if (ok) {
        MakeField();
        DrawPrediction(slots_[2], step);
    }
    predict_ = was;
    Reset();
    return ok ? outSrv_.Get() : nullptr;
}

// ---- "Fluidité max" ---------------------------------------------------------------------------------
//
// Each capture frame shows the game as it was kSmoothLag frames earlier (tau = seq - kSmoothLag): the real
// picture that arrived then, else an in-between of the pictures around that moment, which RIFE computed for
// that very moment as soon as the later picture arrived. A game picture that stays 3 frames thus gets two
// in-betweens (1/3 and 2/3) instead of being shown twice:
//
//   arrives:  A  ·  B  ·  ·  C  ·  D
//   shown:             A  ½  B  ⅓  ⅔  C  ½  D      (every picture 3 frames after it arrived)
//
// A regular in-between is due 2 frames after the later picture arrived (1 without this mode), the first of
// a 3-frame picture's two after 1 frame. When nothing new is ready for a frame (the game stopped longer
// than that, RIFE late), the picture shown last stays: never a step back in time.

void FrameGen::DropSmooth()
{
    for (auto& p : planned_) p.valid = false;
    for (auto& s : slots_) s.kept = s.forRife = false;
    newest_ = due_ = -1;
    last_ = {};
    lastSeq_ = 0;
}

void FrameGen::ShowId(Output& out, uint64_t id)
{
    out.repeat = id != 0 && id == shownId_;
    if (out.repeat && generating_) ++held_;
    shownId_ = id;
    idSet_ = true;
}

int FrameGen::SmoothAt(uint64_t tau, int* next) const
{
    int p = -1, n = -1;
    for (int i = 0; i < kSlots; ++i) {
        const Slot& s = slots_[i];
        if (!s.kept) continue;
        const uint64_t seq = s.timing.seq;
        if (seq <= tau) {
            if (p < 0 || seq > slots_[p].timing.seq) p = i;
        } else if (n < 0 || seq < slots_[n].timing.seq) {
            n = i;
        }
    }
    if (next) *next = n;
    return p;
}

int FrameGen::SmoothFreeSlot(uint64_t tau) const
{
    // A slot out of the timeline, else the oldest picture before the one of this moment: nothing will
    // show it or interpolate from it again (the picture shown last is that one or a newer one).
    const int p = SmoothAt(tau, nullptr);
    int oldest = -1;
    for (int i = 0; i < kSlots; ++i) {
        const Slot& s = slots_[i];
        if (!s.kept) return i;
        if (p >= 0 && s.timing.seq < slots_[p].timing.seq && (oldest < 0 || s.timing.seq < slots_[oldest].timing.seq))
            oldest = i;
    }
    return oldest;
}

void FrameGen::PlanInBetweens(int a, int b, uint64_t seq)
{
    const uint64_t sa = slots_[a].timing.seq, sb = slots_[b].timing.seq;
    if (sb <= sa + 1 || sb - sa > kSmoothMaxGap) return; // the very next frame, or after a long stop
    for (uint64_t s = sa + 1; s < sb; ++s) {
        const uint64_t show = s + kSmoothLag;
        if (show <= seq) continue; // due now already: no time to compute it (the screen keeps its picture)
        int i = 0; // a free place, else the one due first (it would come too late anyway)
        for (int j = 0; j < static_cast<int>(planned_.size()); ++j) {
            if (!planned_[j].valid) {
                i = j;
                break;
            }
            if (planned_[j].showSeq < planned_[i].showSeq) i = j;
        }
        Planned& p = planned_[i];
        p = Planned{};
        p.valid = true;
        p.showSeq = show;
        p.a = a;
        p.b = b;
        p.aId = slots_[a].id;
        p.bId = slots_[b].id;
        p.when = static_cast<double>(s);
        p.t = static_cast<float>(double(s - sa) / double(sb - sa));
        if (deferred_.slot != b) StartPlanned(i);
        else if (deferred_.planCount < static_cast<int>(deferred_.plans.size())) deferred_.plans[deferred_.planCount++] = i;
    }
}

void FrameGen::StartPlanned(int i)
{
    Planned& p = planned_[i];
    if (!p.valid || slots_[p.a].id != p.aId || slots_[p.b].id != p.bId) return;
    p.job = SubmitRife(p.a, p.b, p.t, false); // after the in-betweens still waiting (due before it)
}

FrameGen::Output FrameGen::ProcessSmooth(ID3D11Texture2D* frame, const FrameSignature& signature, const FrameTiming& timing,
    bool duplicate, Output out)
{
    const uint64_t seq = timing.seq;
    if (seq <= lastSeq_) DropSmooth(); // the capture started again: so does the timeline
    lastSeq_ = seq;
    if (!generating_) {
        // Straight through, as without this mode: nothing held back, nothing planned. The newest picture
        // is kept all the same, so that when generation starts the screen can stay on it while the delay
        // builds up.
        for (auto& p : planned_) p.valid = false;
        due_ = -1;
        if (!duplicate) {
            const int slot = newest_ >= 0 ? (newest_ + 1) % kSlots : 0;
            StoreFrame(slot, frame, signature, timing, false);
            newest_ = slot;
            frameId_ = slots_[slot].id;
        }
        for (int i = 0; i < kSlots; ++i) slots_[i].kept = i == newest_;
        if (newest_ >= 0) {
            slots_[newest_].forRife = false;
            last_ = {slots_[newest_].colorSrv.Get(), static_cast<double>(slots_[newest_].timing.seq), slots_[newest_].id};
        }
        return out; // the captured frame itself
    }

    if (!duplicate) {
        // A new picture: kept with its arrival (its moment), and the in-betweens since the one before planned.
        const uint64_t tau = seq > kSmoothLag ? seq - kSmoothLag : 0;
        int slot = SmoothFreeSlot(tau);
        if (slot < 0) { // (cannot happen: 3 pictures at most are still needed) start again from this one
            DropSmooth();
            lastSeq_ = seq;
            slot = 0;
        }
        const int before = newest_;
        StoreFrame(slot, frame, signature, timing, true);
        Slot& s = slots_[slot];
        s.kept = true;
        // (Stored later when deferred: if the downscale fails there, no RIFE job starts and the screen
        // keeps its picture for those frames.)
        s.forRife = deferStore_ || !s.low.empty();
        newest_ = slot;
        frameId_ = s.id;
        if (before >= 0 && before != slot && slots_[before].kept && slots_[before].forRife && s.forRife)
            PlanInBetweens(before, slot, seq);
    }
    return ShowSmooth(timing, out);
}

FrameGen::Output FrameGen::ShowSmooth(const FrameTiming& timing, Output out)
{
    const uint64_t seq = timing.seq;
    const uint64_t tau = seq > kSmoothLag ? seq - kSmoothLag : 0;
    int plan = -1;
    for (int i = 0; i < static_cast<int>(planned_.size()); ++i) {
        Planned& p = planned_[i];
        if (!p.valid) continue;
        if (p.showSeq < seq) p.valid = false; // its frame went by (frames lost on the way)
        else if (p.showSeq == seq) plan = i;
    }
    const int p = SmoothAt(tau, nullptr);
    // The real picture of this moment.
    if (p >= 0 && slots_[p].timing.seq == tau && static_cast<double>(tau) >= last_.when) {
        ShowSmoothSlot(p, out);
        return out;
    }
    // The in-between computed for this moment.
    if (plan >= 0 && planned_[plan].when > last_.when) {
        if (pacedByDisplay_) {
            due_ = plan; // RIFE is awaited once the screen is ready (FinishInBetween)
            out.inBetweenDue = true;
            idSet_ = true;
            return out;
        }
        if (FinishPlanned(plan, tuning_.rifeWaitMs, DueQpc(timing), out)) return out;
    }
    return HoldSmooth(p, out);
}

FrameGen::Output FrameGen::HoldSmooth(int p, Output out)
{
    // Nothing new for this moment: the real picture of the moment before if it never reached the screen
    // (after a late in-between), else the picture given last, once more.
    if (p >= 0 && static_cast<double>(slots_[p].timing.seq) > last_.when) {
        ShowSmoothSlot(p, out);
    } else if (last_.srv) {
        out.srv = last_.srv;
        out.generated = false;
        out.showsReal = false;
        ShowId(out, last_.id);
    } else if (p >= 0) {
        ShowSmoothSlot(p, out);
    } else {
        ShowId(out, 0); // (nothing kept: the captured frame as it is)
    }
    return out;
}

void FrameGen::ShowSmoothSlot(int slot, Output& out)
{
    const Slot& s = slots_[slot];
    out.srv = s.colorSrv.Get();
    out.generated = false;
    out.showsReal = s.id != last_.id; // a picture already on screen does not reach it again
    out.timing = s.timing;
    last_ = {out.srv, static_cast<double>(s.timing.seq), s.id};
    ShowId(out, s.id);
}

bool FrameGen::FinishPlanned(int i, double waitMs, int64_t dueQpc, Output& out)
{
    const Planned p = planned_[i];
    planned_[i].valid = false;
    if (!p.valid || slots_[p.a].id != p.aId || slots_[p.b].id != p.bId) return false;
    const bool newPair = p.aId != overlayA_ || p.bId != overlayB_;
    if (!FinishRife(slots_[p.a], slots_[p.b], p.job, waitMs, dueQpc, newPair)) {
        ++rifeLate_; // RIFE late (or no job): the screen keeps its picture for this frame
        ++rifeTight_;
        return false;
    }
    overlayA_ = p.aId;
    overlayB_ = p.bId;
    ++rifeFrames_;
    ++generated_;
    out.srv = outSrv_.Get();
    out.generated = true;
    out.showsReal = false;
    last_ = {out.srv, p.when, ++pictureIds_};
    ShowId(out, last_.id);
    return true;
}

FrameGen::Output FrameGen::FinishSmooth(ID3D11ShaderResourceView* frameSrv, const FrameTiming& timing, double waitMs)
{
    Output out;
    out.srv = frameSrv;
    out.showsReal = true;
    out.timing = timing;
    const int i = std::exchange(due_, -1);
    if (i >= 0 && FinishPlanned(i, waitMs, DueQpc(timing), out)) return out;
    const uint64_t tau = timing.seq > kSmoothLag ? timing.seq - kSmoothLag : 0;
    return HoldSmooth(SmoothAt(tau, nullptr), out);
}

ID3D11ShaderResourceView* FrameGen::InterpolateRifeForTest(ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width, uint32_t height,
    const FrameSignature* sigA, const FrameSignature* sigB, float t)
{
    if (!device_ || !rife_ || !rife_->Ready() || !EnsureSize(width, height) || !EnsureRifeSize()) return nullptr;
    const FrameTiming timing{};
    StoreFrame(0, a, sigA ? *sigA : FrameSignature{}, timing, true);
    StoreFrame(1, b, sigB ? *sigB : FrameSignature{}, timing, true);
    const Ticket job = SubmitRife(0, 1, t, true);
    const bool ok = FinishRife(slots_[0], slots_[1], job, 10000.0);
    Reset();
    return ok ? outSrv_.Get() : nullptr;
}

} // namespace pv
