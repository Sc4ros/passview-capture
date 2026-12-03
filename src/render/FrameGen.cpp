#include "render/FrameGen.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string>

#include "CSDense.h"
#include "CSInterpolate.h"
#include "CSLumaDown.h"
#include "CSLumaFromColor.h"
#include "CSSearchCoarse.h"
#include "CSSearchRefine.h"
#include "CSSmooth.h"
#include "util/HResult.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

struct Params {
    float srcSize[2];
    float invSrcSize[2];
    uint32_t gridSize[2];
    uint32_t parentSize[2];
    uint32_t outSize[2];
    float lambda;
    float radius;
    float badCost;
    float cutBlocks;
    float fadeLo;
    float fadeHi;
};
static_assert(sizeof(Params) == 64);

constexpr uint32_t kBlock = 8;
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
    if (!cs(g_CSLumaFromColor, sizeof(g_CSLumaFromColor), csLumaColor_) || !cs(g_CSLumaDown, sizeof(g_CSLumaDown), csLumaDown_) ||
        !cs(g_CSSearchCoarse, sizeof(g_CSSearchCoarse), csCoarse_) || !cs(g_CSSearchRefine, sizeof(g_CSSearchRefine), csRefine_) ||
        !cs(g_CSSmooth, sizeof(g_CSSmooth), csSmooth_) || !cs(g_CSDense, sizeof(g_CSDense), csDense_) ||
        !cs(g_CSInterpolate, sizeof(g_CSInterpolate), csInterp_)) {
        Release();
        return false;
    }

    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(Params);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(PV_LOG_IF_FAILED(device->CreateBuffer(&cb, nullptr, &params_)))) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(PV_LOG_IF_FAILED(device->CreateSamplerState(&sd, &sampler_)))) return false;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (FAILED(PV_LOG_IF_FAILED(device->CreateBuffer(&bd, nullptr, &counter_)))) return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 4;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (FAILED(PV_LOG_IF_FAILED(device->CreateUnorderedAccessView(counter_.Get(), &ud, &counterUav_)))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srd{};
    srd.Format = DXGI_FORMAT_R32_TYPELESS;
    srd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    srd.BufferEx.NumElements = 4;
    srd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    if (FAILED(PV_LOG_IF_FAILED(device->CreateShaderResourceView(counter_.Get(), &srd, &counterSrv_)))) return false;
    return true;
}

void FrameGen::Release()
{
    for (auto& s : slots_) s = Slot{};
    for (auto& f : field_) f = Grid{};
    smooth_ = dense_ = Grid{};
    outSrv_.Reset();
    outUav_.Reset();
    counterSrv_.Reset();
    counterUav_.Reset();
    counter_.Reset();
    sampler_.Reset();
    params_.Reset();
    csLumaColor_.Reset();
    csLumaDown_.Reset();
    csCoarse_.Reset();
    csRefine_.Reset();
    csSmooth_.Reset();
    csDense_.Reset();
    csInterp_.Reset();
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
    for (auto& s : slots_) s.signature.Clear();
}

bool FrameGen::EnsureSize(uint32_t width, uint32_t height)
{
    if (width == width_ && height == height_ && outSrv_) return true;
    // Out of video memory or similar: pictures go straight through, once logged; retry on a new size.
    if (width == failedW_ && height == failedH_) return false;
    failedW_ = width;
    failedH_ = height;
    for (auto& s : slots_) s = Slot{};
    for (auto& f : field_) f = Grid{};
    smooth_ = dense_ = Grid{};
    outSrv_.Reset();
    outUav_.Reset();
    width_ = height_ = 0;
    Reset();

    uint32_t w = width, h = height;
    for (int l = 0; l < kLevels; ++l) {
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
        levelW_[l] = w;
        levelH_[l] = h;
        gridW_[l] = DivUp(w, kBlock);
        gridH_[l] = DivUp(h, kBlock);
    }

    const UINT rw = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> tex;
    for (auto& s : slots_) {
        if (!MakeTexture(device_, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, s.color, &s.colorSrv, nullptr))
            return false;
        for (int l = 0; l < kLevels; ++l) {
            if (!MakeTexture(device_, levelW_[l], levelH_[l], DXGI_FORMAT_R16_FLOAT, rw, tex, &s.lumaSrv[l], &s.lumaUav[l])) return false;
        }
    }
    for (int l = 0; l < kLevels; ++l) {
        if (!MakeTexture(device_, gridW_[l], gridH_[l], DXGI_FORMAT_R16G16B16A16_FLOAT, rw, tex, &field_[l].srv, &field_[l].uav))
            return false;
    }
    if (!MakeTexture(device_, gridW_[0], gridH_[0], DXGI_FORMAT_R16G16B16A16_FLOAT, rw, tex, &smooth_.srv, &smooth_.uav)) return false;
    if (!MakeTexture(device_, levelW_[0], levelH_[0], DXGI_FORMAT_R16G16B16A16_FLOAT, rw, tex, &dense_.srv, &dense_.uav)) return false;
    if (!MakeTexture(device_, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, rw, tex, &outSrv_, &outUav_)) return false;
    width_ = width;
    height_ = height;
    failedW_ = failedH_ = 0;
    log::Info("Images générées: ressources {}x{} prêtes", width, height);
    return true;
}

void FrameGen::SetParams(uint32_t srcW, uint32_t srcH, uint32_t gridW, uint32_t gridH, uint32_t parentW, uint32_t parentH,
    uint32_t outW, uint32_t outH, float radius)
{
    Params p{};
    p.srcSize[0] = static_cast<float>(srcW);
    p.srcSize[1] = static_cast<float>(srcH);
    p.invSrcSize[0] = 1.0f / static_cast<float>(srcW);
    p.invSrcSize[1] = 1.0f / static_cast<float>(srcH);
    p.gridSize[0] = gridW;
    p.gridSize[1] = gridH;
    p.parentSize[0] = parentW;
    p.parentSize[1] = parentH;
    p.outSize[0] = outW;
    p.outSize[1] = outH;
    p.lambda = tuning_.lambda;
    p.radius = radius;
    p.badCost = tuning_.badCost;
    p.cutBlocks = tuning_.cutRatio * static_cast<float>(gridW_[0] * gridH_[0]);
    p.fadeLo = tuning_.fadeLo;
    p.fadeHi = tuning_.fadeHi;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(context_->Map(params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &p, sizeof p);
        context_->Unmap(params_.Get(), 0);
    }
    ID3D11Buffer* cb = params_.Get();
    context_->CSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* s = sampler_.Get();
    context_->CSSetSamplers(0, 1, &s);
}

void FrameGen::Unbind()
{
    ID3D11ShaderResourceView* srvs[6]{};
    ID3D11UnorderedAccessView* uavs[4]{};
    context_->CSSetShaderResources(0, 6, srvs);
    context_->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
}

void FrameGen::BuildPyramid(Slot& s)
{
    context_->CSSetShader(csLumaColor_.Get(), nullptr, 0);
    SetParams(width_, height_, 0, 0, 0, 0, levelW_[0], levelH_[0]);
    ID3D11ShaderResourceView* color = s.colorSrv.Get();
    context_->CSSetShaderResources(0, 1, &color);
    ID3D11UnorderedAccessView* uav = s.lumaUav[0].Get();
    context_->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    context_->Dispatch(DivUp(levelW_[0], 8), DivUp(levelH_[0], 8), 1);
    Unbind();

    context_->CSSetShader(csLumaDown_.Get(), nullptr, 0);
    for (int l = 1; l < kLevels; ++l) {
        SetParams(levelW_[l - 1], levelH_[l - 1], 0, 0, 0, 0, levelW_[l], levelH_[l]);
        ID3D11ShaderResourceView* src = s.lumaSrv[l - 1].Get();
        context_->CSSetShaderResources(4, 1, &src);
        uav = s.lumaUav[l].Get();
        context_->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        context_->Dispatch(DivUp(levelW_[l], 8), DivUp(levelH_[l], 8), 1);
        Unbind();
    }
}

void FrameGen::Interpolate(const Slot& a, const Slot& b)
{
    const UINT zero[4]{};
    context_->ClearUnorderedAccessViewUint(counterUav_.Get(), zero);

    // Coarse to fine block matching.
    for (int l = kLevels - 1; l >= 0; --l) {
        const bool coarse = l == kLevels - 1;
        context_->CSSetShader(coarse ? csCoarse_.Get() : csRefine_.Get(), nullptr, 0);
        const float radius = coarse ? tuning_.radius : (l == kLevels - 2 ? tuning_.radiusMid : 0.0f);
        SetParams(levelW_[l], levelH_[l], gridW_[l], gridH_[l], coarse ? 0 : gridW_[l + 1], coarse ? 0 : gridH_[l + 1], 0, 0,
            radius);
        ID3D11ShaderResourceView* lumas[2] = {a.lumaSrv[l].Get(), b.lumaSrv[l].Get()};
        context_->CSSetShaderResources(4, 2, lumas);
        if (!coarse) {
            ID3D11ShaderResourceView* parent = field_[l + 1].srv.Get();
            context_->CSSetShaderResources(2, 1, &parent);
        }
        ID3D11UnorderedAccessView* out = field_[l].uav.Get();
        context_->CSSetUnorderedAccessViews(1, 1, &out, nullptr);
        context_->Dispatch(gridW_[l], gridH_[l], 1);
        Unbind();
    }

    // Median smoothing + unmatched block count.
    {
        context_->CSSetShader(csSmooth_.Get(), nullptr, 0);
        SetParams(levelW_[0], levelH_[0], gridW_[0], gridH_[0], 0, 0, 0, 0);
        ID3D11ShaderResourceView* f = field_[0].srv.Get();
        context_->CSSetShaderResources(2, 1, &f);
        ID3D11UnorderedAccessView* uavs[3] = {smooth_.uav.Get(), nullptr, counterUav_.Get()};
        context_->CSSetUnorderedAccessViews(1, 3, uavs, nullptr);
        context_->Dispatch(DivUp(gridW_[0], 8), DivUp(gridH_[0], 8), 1);
        Unbind();
    }

    // Per-pixel vector choice at half resolution.
    {
        context_->CSSetShader(csDense_.Get(), nullptr, 0);
        SetParams(levelW_[0], levelH_[0], gridW_[0], gridH_[0], 0, 0, levelW_[0], levelH_[0]);
        ID3D11ShaderResourceView* f = smooth_.srv.Get();
        context_->CSSetShaderResources(2, 1, &f);
        ID3D11ShaderResourceView* lumas[2] = {a.lumaSrv[0].Get(), b.lumaSrv[0].Get()};
        context_->CSSetShaderResources(4, 2, lumas);
        ID3D11UnorderedAccessView* out = dense_.uav.Get();
        context_->CSSetUnorderedAccessViews(1, 1, &out, nullptr);
        context_->Dispatch(DivUp(levelW_[0], 8), DivUp(levelH_[0], 8), 1);
        Unbind();
    }

    // Final picture.
    {
        context_->CSSetShader(csInterp_.Get(), nullptr, 0);
        SetParams(width_, height_, gridW_[0], gridH_[0], 0, 0, width_, height_);
        ID3D11ShaderResourceView* srvs[6] = {a.colorSrv.Get(), b.colorSrv.Get(), dense_.srv.Get(), counterSrv_.Get(),
            a.lumaSrv[0].Get(), b.lumaSrv[0].Get()};
        context_->CSSetShaderResources(0, 6, srvs);
        ID3D11UnorderedAccessView* out = outUav_.Get();
        context_->CSSetUnorderedAccessViews(2, 1, &out, nullptr);
        context_->Dispatch(DivUp(width_, 8), DivUp(height_, 8), 1);
        Unbind();
    }
    context_->CSSetShader(nullptr, nullptr, 0);
}

int FrameGen::FreeSlot() const
{
    for (int i = 0; i < static_cast<int>(slots_.size()); ++i)
        if (i != prev_ && i != pending_) return i;
    return 0;
}

void FrameGen::StoreFrame(int slot, ID3D11Texture2D* frame, const FrameSignature& sig, const FrameTiming& timing)
{
    Slot& s = slots_[slot];
    context_->CopyResource(s.color.Get(), frame);
    s.signature = sig;
    s.timing = timing;
    BuildPyramid(s);
}

FrameGen::Output FrameGen::Process(ID3D11Texture2D* frame, ID3D11ShaderResourceView* frameSrv, uint32_t width,
    uint32_t height, const FrameSignature& signature, const FrameTiming& timing)
{
    Output out;
    out.srv = frameSrv;
    out.showsReal = true;
    out.timing = timing;
    if (!device_ || !frame || !EnsureSize(width, height)) return out;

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

    auto showSlot = [&](int slot) {
        out.srv = slots_[slot].colorSrv.Get();
        out.showsReal = true;
        out.timing = slots_[slot].timing;
    };

    if (duplicate) {
        if (pending_ >= 0) { // the real picture whose in-between was shown last time
            showSlot(pending_);
            prev_ = pending_;
            pending_ = -1;
        } else { // nothing new: keep showing the last picture
            out.srv = active_ && prev_ >= 0 ? slots_[prev_].colorSrv.Get() : frameSrv;
            out.showsReal = !active_; // without generation, every captured frame counts as before
        }
        return out;
    }

    // A new picture.
    const int slot = FreeSlot();
    StoreFrame(slot, frame, signature, timing);
    if (!active_) {
        prev_ = slot;
        pending_ = -1;
        return out; // shown right away: no added latency
    }
    if (pending_ >= 0) { // two new pictures in a row: catch up, no in-between
        showSlot(pending_);
        prev_ = pending_;
        pending_ = slot;
        return out;
    }
    if (prev_ < 0) {
        showSlot(slot);
        prev_ = slot;
        return out;
    }
    Interpolate(slots_[prev_], slots_[slot]);
    pending_ = slot;
    ++generated_;
    out.srv = outSrv_.Get();
    out.generated = true;
    out.showsReal = false;
    return out;
}

uint32_t FrameGen::UnmatchedBlocksForTest(uint32_t* total)
{
    if (total) *total = gridW_[0] * gridH_[0];
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> staging;
    if (FAILED(device_->CreateBuffer(&bd, nullptr, &staging))) return 0;
    context_->CopyResource(staging.Get(), counter_.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    uint32_t v = 0;
    if (SUCCEEDED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        v = *static_cast<const uint32_t*>(m.pData);
        context_->Unmap(staging.Get(), 0);
    }
    return v;
}

ID3D11ShaderResourceView* FrameGen::InterpolateForTest(ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width, uint32_t height)
{
    if (!device_ || !EnsureSize(width, height)) return nullptr;
    const FrameTiming t{};
    StoreFrame(0, a, {}, t);
    StoreFrame(1, b, {}, t);
    Interpolate(slots_[0], slots_[1]);
    Reset();
    return outSrv_.Get();
}

} // namespace pv
