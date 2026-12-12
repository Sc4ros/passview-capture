#include "render/FrameGen.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string>
#include <utility>

#include "CSRifeDown.h"
#include "CSRifeOverlay.h"
#include "CSRifeWarp.h"
#include "render/RifeEngine.h"
#include "util/HResult.h"
#include "util/Time.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

struct RifeParams {
    float outSize[2];
    float invOutSize[2];
    float lowSize[2];
    float invLowSize[2];
    float flowScale[2];
    float padSize[2]; // RIFE's planes: work size rounded up to multiples of 32
};
static_assert(sizeof(RifeParams) == 48);

// Among the last 16 frames (30 images/s = 8 copies + 8 new pictures, 24 = ~10 copies,
// 20 = ~11, 40 = ~5): generation starts with at least 7 copies and 4 new pictures, so games
// at 40 images/s and more are left alone (a midpoint picture would not make them smoother).
// It stops when copies get rare (game back to 40-60 images/s) or new pictures do (still image,
// menu, pause: nothing to interpolate, so no reason to delay anything).
constexpr int kEnterDups = 7;
constexpr int kEnterNew = 4;
constexpr int kLeaveDups = 5; // 40 images/s gives 5-6 copies: stop (and 7 are needed to start again)
constexpr int kLeaveNew = 1;
// Fast start: the last 8 frames already show a clean "new, copy, new, copy" rhythm (never two
// new pictures in a row): no need to wait for the full 16-frame window.
constexpr int kFastWindow = 8;
constexpr int kFastMin = 3;
// Copies must be spread out, not bunched: "new, copy" must alternate at least this often in the
// 16-frame window. A 60 images/s game turning into a still image (9 new then 7 copies) is not a
// 30 images/s game.
constexpr int kEnterRhythm = 6; // 30 images/s = 8, 24 = 6-7, 40 = 5 at most (20 = 5: fast start)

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
        !cs(g_CSRifeWarp, sizeof(g_CSRifeWarp), csRifeWarp_)) {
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
    dupHistory_ = 0;
    seen_ = 0;
    active_ = false;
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
    ID3D11ShaderResourceView* srvs[6]{};
    ID3D11UnorderedAccessView* uavs[4]{};
    context_->CSSetShaderResources(0, 6, srvs);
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
}

bool FrameGen::TryFlush()
{
    if (deferred_.slot < 0 || !deferred_.queued) return true;
    if (ReadShrunk(slots_[deferred_.slot], false) < 0) return false; // still on the GPU
    const DeferredStore d = std::exchange(deferred_, DeferredStore{});
    if (d.rifeFrom >= 0) StartRife(d.rifeFrom, d.slot); // (no job if the readback failed)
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
    lowW_ = lowH_ = 0;
    lowForW_ = width_;
    lowForH_ = height_;
    lowFailed_ = true;
    // RIFE's own format both ways: fp16 planes stacked vertically (3 for the picture, 4 for the flow).
    const uint32_t pw = rife_->Padded(w), ph = rife_->Padded(h);
    if (!MakeTexture(device_, pw, ph * 3, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_UNORDERED_ACCESS, lowTex_, nullptr, &lowUav_) ||
        !MakeTexture(device_, pw, ph * 4, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE, flowTex_, &flowSrv_, nullptr) ||
        !MakeTexture(device_, pw, ph, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE, maskTex_, &maskSrv_, nullptr))
        return false;
    D3D11_TEXTURE2D_DESC td{};
    lowTex_->GetDesc(&td);
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(PV_LOG_IF_FAILED(device_->CreateTexture2D(&td, nullptr, &lowStaging_)))) return false;
    lowW_ = w;
    lowH_ = h;
    lowFailed_ = false;
    log::Info("Images générées: RIFE travaille en {}x{} pour une image {}x{}", w, h, width_, height_);
    return true;
}

void FrameGen::SetRifeParams()
{
    RifeParams p{};
    p.outSize[0] = static_cast<float>(width_);
    p.outSize[1] = static_cast<float>(height_);
    p.invOutSize[0] = 1.0f / p.outSize[0];
    p.invOutSize[1] = 1.0f / p.outSize[1];
    p.lowSize[0] = static_cast<float>(lowW_);
    p.lowSize[1] = static_cast<float>(lowH_);
    p.invLowSize[0] = 1.0f / p.lowSize[0];
    p.invLowSize[1] = 1.0f / p.lowSize[1];
    p.flowScale[0] = p.outSize[0] / p.lowSize[0];
    p.flowScale[1] = p.outSize[1] / p.lowSize[1];
    p.padSize[0] = static_cast<float>(rife_->Padded(lowW_));
    p.padSize[1] = static_cast<float>(rife_->Padded(lowH_));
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
    if (slots_[a].low.empty() || slots_[b].low.empty()) return; // a downscale failed: the real picture is shown
    RifeEngine::Job job;
    job.id = jobId_ = nextJobId_++;
    if (slots_[b].timing.tArrival) rifeStartDelay_.Add(time::ToMs(time::Now() - slots_[b].timing.tArrival));
    job.width = lowW_;
    job.height = lowH_;
    job.a = slots_[a].low;
    job.b = slots_[b].low;
    rife_->Submit(std::move(job));
}

bool FrameGen::FinishRife(const Slot& a, const Slot& b, double waitMs)
{
    RifeEngine::Result r;
    if (!rife_ || !jobId_) return false;
    const uint32_t pw = rife_->Padded(lowW_), ph = rife_->Padded(lowH_);
    const int64_t t0 = time::Now();
    const bool taken = rife_->Take(jobId_, r, waitMs);
    rifeWaited_.Add(time::ToMs(time::Now() - t0));
    if (!taken || r.width != lowW_ || r.height != lowH_ ||
        r.flow.size() != size_t(pw) * ph * 4 || r.mask.size() != size_t(pw) * ph)
        return false;
    context_->UpdateSubresource(flowTex_.Get(), 0, nullptr, r.flow.data(), pw * 2, 0);
    context_->UpdateSubresource(maskTex_.Get(), 0, nullptr, r.mask.data(), pw * 2, 0);
    if (overlayClear_) {
        const float zero[4]{};
        for (auto& v : overlayUav_) context_->ClearUnorderedAccessViewFloat(v.Get(), zero);
        overlayClear_ = false;
    }
    // Still text/HUD sureness with this pair (previous values -> the other texture), then the picture.
    const int next = 1 - overlayCur_;
    SetRifeParams();
    ID3D11ShaderResourceView* srvs[5] = {a.colorSrv.Get(), b.colorSrv.Get(), flowSrv_.Get(), maskSrv_.Get(),
        overlaySrv_[overlayCur_].Get()};
    context_->CSSetShaderResources(0, 5, srvs);
    ID3D11UnorderedAccessView* overlayOut = overlayUav_[next].Get();
    context_->CSSetUnorderedAccessViews(2, 1, &overlayOut, nullptr);
    context_->CSSetShader(csRifeOverlay_.Get(), nullptr, 0);
    context_->Dispatch(DivUp(width_, 8), DivUp(height_, 8), 1);
    Unbind();
    overlayCur_ = next;

    srvs[4] = overlaySrv_[overlayCur_].Get();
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
    Output out;
    out.srv = frameSrv;
    out.showsReal = true;
    out.timing = timing;
    if (!device_ || !frame || !EnsureSize(width, height)) return out;
    if (deferred_.queued) {
        FlushStore(); // AfterPresent() was skipped: the readback is still due (lowStaging_ is reused below)
    } else if (deferred_.slot >= 0) {
        // AfterPresent() was skipped: `frame` already holds a newer picture, so that one is lost.
        log::Warn("Images générées: image précédente non conservée, reprise de zéro");
        Reset();
    }

    // Copy of the newest real picture (the one not shown yet, if any)?
    const int latest = pending_ >= 0 ? pending_ : prev_;
    const bool duplicate = latest >= 0 && signature.Valid() &&
                           ChangedBlocks(signature, slots_[latest].signature, tuning_.dupTolerance) <= tuning_.dupMaxBlocks;
    dupHistory_ = (dupHistory_ << 1) | (duplicate ? 1u : 0u);
    ++seen_;
    const int window = static_cast<int>(std::min<uint64_t>(seen_, 16));
    const int dups = std::popcount(dupHistory_ & 0xFFFFu);
    const int fresh = window - dups;
    const uint32_t freshBits = ~dupHistory_ & 0xFFu; // last 8 frames, 1 = new picture
    const int fastDups = std::popcount(dupHistory_ & 0xFFu);
    const bool fastRhythm = seen_ >= kFastWindow && fastDups >= kFastMin && kFastWindow - fastDups >= kFastMin &&
                            (freshBits & (freshBits >> 1)) == 0;
    const uint32_t dup16 = dupHistory_ & 0xFFFFu, fresh16 = ~dupHistory_ & 0xFFFFu;
    const int rhythm = std::popcount((fresh16 >> 1) & dup16); // a new picture, then its copy
    if (!active_ && ((window >= 16 && dups >= kEnterDups && fresh >= kEnterNew && rhythm >= kEnterRhythm) || fastRhythm)) {
        active_ = true;
        std::string bits; // oldest first: N = new picture, c = copy
        for (int i = window - 1; i >= 0; --i) bits += (dupHistory_ >> i) & 1u ? 'c' : 'N';
        log::Info("Images générées: jeu à 30 images/s (ou moins) détecté, génération active ({}{})", bits,
            fastRhythm ? ", démarrage rapide" : "");
    } else if (active_ && window >= 16 && !fastRhythm && (dups <= kLeaveDups || fresh <= kLeaveNew)) {
        // Judged on a full window, and never while the last 8 frames still show the 30 images/s
        // rhythm (right after a fast start, the window still holds the frames before it).
        active_ = false;
        log::Info("Images générées: en veille ({})", dups <= kLeaveDups ? "jeu à plus de 30 images/s" : "image fixe");
    }
    // In-betweens only once RIFE is ready: until then (or if it cannot run) pictures go straight through.
    generating_ = active_ && rife_ && rife_->Ready() && EnsureRifeSize();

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
            if (FinishRife(slots_[prev_], slots_[pending_], tuning_.rifeWaitMs)) {
                ++rifeFrames_;
                showGenerated();
                return out;
            }
            ++rifeLate_; // RIFE late: the real picture now, without an in-between (below)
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
    Output out;
    out.srv = frameSrv;
    out.showsReal = true;
    out.timing = timing;
    if (prev_ < 0 || pending_ < 0) return out; // reset meanwhile
    if (FinishRife(slots_[prev_], slots_[pending_], waitMs)) {
        ++rifeFrames_;
        ++generated_;
        out.srv = outSrv_.Get();
        out.generated = true;
        out.showsReal = false;
        return out;
    }
    ++rifeLate_; // RIFE late: the real picture now, without an in-between (as in Process)
    out.srv = slots_[pending_].colorSrv.Get();
    out.timing = slots_[pending_].timing;
    prev_ = pending_;
    pending_ = -1;
    return out;
}

ID3D11ShaderResourceView* FrameGen::InterpolateRifeForTest(ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width, uint32_t height)
{
    if (!device_ || !rife_ || !rife_->Ready() || !EnsureSize(width, height) || !EnsureRifeSize()) return nullptr;
    const FrameTiming t{};
    StoreFrame(0, a, {}, t, true);
    StoreFrame(1, b, {}, t, true);
    StartRife(0, 1);
    const bool ok = FinishRife(slots_[0], slots_[1], 10000.0);
    Reset();
    return ok ? outSrv_.Get() : nullptr;
}

} // namespace pv
