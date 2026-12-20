#include "render/Predictor.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "CSPredictCut.h"
#include "CSPredictDisplay.h"
#include "CSPredictDisplayGrow.h"
#include "CSPredictDisplayShrink.h"
#include "CSPredictDraw.h"
#include "CSPredictFixed.h"
#include "CSPredictFront.h"
#include "CSPredictHandOn.h"
#include "CSPredictLetters.h"
#include "CSPredictMask.h"
#include "CSPredictMotionX.h"
#include "CSPredictMotionY.h"
#include "CSPredictOutline.h"
#include "CSPredictOverlay.h"
#include "CSPredictPanels.h"
#include "CSPredictShorten.h"
#include "CSPredictShortenSmooth.h"
#include "CSPredictSmall.h"
#include "CSPredictStrokes.h"
#include "CSPredictTiny.h"
#include "util/HResult.h"
#include "util/Half.h"

namespace pv {
namespace {
constexpr uint32_t kSmallHeight = 540; // the layers are told apart at about this height: half of 1080p, a quarter of 4K
constexpr uint32_t kCell = 4;          // Predict.hlsl's kCell
} // namespace

bool Predictor::Init(ID3D11Device* device, ID3D11DeviceContext* context)
{
    Release();
    device_ = device;
    context_ = context;
    const auto make = [&](Shader s, const BYTE* code, size_t size) {
        return SUCCEEDED(PV_LOG_IF_FAILED(device->CreateComputeShader(code, size, nullptr, &shaders_[s])));
    };
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(Params);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (make(Small, g_CSPredictSmall, sizeof g_CSPredictSmall) && make(MotionX, g_CSPredictMotionX, sizeof g_CSPredictMotionX) &&
        make(MotionY, g_CSPredictMotionY, sizeof g_CSPredictMotionY) && make(Overlay, g_CSPredictOverlay, sizeof g_CSPredictOverlay) &&
        make(Tiny, g_CSPredictTiny, sizeof g_CSPredictTiny) && make(Letters, g_CSPredictLetters, sizeof g_CSPredictLetters) &&
        make(Panels, g_CSPredictPanels, sizeof g_CSPredictPanels) && make(Display, g_CSPredictDisplay, sizeof g_CSPredictDisplay) &&
        make(DisplayGrow, g_CSPredictDisplayGrow, sizeof g_CSPredictDisplayGrow) &&
        make(DisplayShrink, g_CSPredictDisplayShrink, sizeof g_CSPredictDisplayShrink) &&
        make(Strokes, g_CSPredictStrokes, sizeof g_CSPredictStrokes) && make(Fixed, g_CSPredictFixed, sizeof g_CSPredictFixed) &&
        make(Cut, g_CSPredictCut, sizeof g_CSPredictCut) &&
        make(Front, g_CSPredictFront, sizeof g_CSPredictFront) && make(HandOn, g_CSPredictHandOn, sizeof g_CSPredictHandOn) &&
        make(Mask, g_CSPredictMask, sizeof g_CSPredictMask) && make(Outline, g_CSPredictOutline, sizeof g_CSPredictOutline) &&
        make(Shorten, g_CSPredictShorten, sizeof g_CSPredictShorten) &&
        make(ShortenSmooth, g_CSPredictShortenSmooth, sizeof g_CSPredictShortenSmooth) &&
        make(Paint, g_CSPredictDraw, sizeof g_CSPredictDraw) &&
        SUCCEEDED(PV_LOG_IF_FAILED(device->CreateBuffer(&cb, nullptr, &buffer_))) &&
        SUCCEEDED(PV_LOG_IF_FAILED(device->CreateSamplerState(&sd, &sampler_))))
        return true;
    Release();
    return false;
}

void Predictor::Release()
{
    for (auto& s : shaders_) s.Reset();
    sampler_.Reset();
    buffer_.Reset();
    for (int i = 0; i < 2; ++i) {
        small_[i] = evidence_[i] = mask_[i] = short_[i] = overlay_[i] = motion_[i] = Texture{};
        past_[i] = panels_[i] = display_[i] = Texture{};
    }
    outline_ = flow_ = scene_ = sceneGrid_ = frontGrid_ = tiny_ = letters_ = letterCells_ = strokes_ = fixed_ = cutCells_ = cut_ = Texture{};
    width_ = height_ = smallW_ = smallH_ = failedW_ = failedH_ = 0;
    lowW_ = lowH_ = padW_ = padH_ = 0;
    cols_ = rows_ = 0;
    context_.Reset();
    device_ = nullptr;
    Reset();
}

void Predictor::Reset()
{
    smallCount_ = 0;
    maskRight_ = false;
    overlayClear_ = true;
    layers_.Reset();
}

bool Predictor::Make(Texture& t, uint32_t w, uint32_t h, DXGI_FORMAT format, bool write)
{
    t = Texture{};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (write ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    return SUCCEEDED(PV_LOG_IF_FAILED(device_->CreateTexture2D(&td, nullptr, &t.tex))) &&
           SUCCEEDED(PV_LOG_IF_FAILED(device_->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv))) &&
           (!write || SUCCEEDED(PV_LOG_IF_FAILED(device_->CreateUnorderedAccessView(t.tex.Get(), nullptr, &t.uav))));
}

bool Predictor::EnsureSize(uint32_t width, uint32_t height)
{
    if (width == width_ && height == height_) return true;
    if (!width || !height || (width == failedW_ && height == failedH_)) return false;
    failedW_ = width;
    failedH_ = height;
    width_ = height_ = 0;
    Reset();
    const uint32_t by = std::max(2u, (height + kSmallHeight / 2) / kSmallHeight);
    smallW_ = std::max(1u, width / by);
    smallH_ = std::max(1u, height / by);
    cellsW_ = (smallW_ + kCell - 1) / kCell;
    cellsH_ = (smallH_ + kCell - 1) / kCell;
    for (int i = 0; i < 2; ++i) {
        if (!Make(small_[i], smallW_, smallH_, DXGI_FORMAT_R8G8B8A8_UNORM, true) ||
            !Make(evidence_[i], smallW_, smallH_, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
            !Make(mask_[i], smallW_, smallH_, DXGI_FORMAT_R8_UNORM, true) ||
            !Make(short_[i], smallW_, smallH_, DXGI_FORMAT_R16G16_FLOAT, true) ||
            !Make(overlay_[i], width, height, DXGI_FORMAT_R8_UNORM, true) ||
            !Make(past_[i], smallW_, smallH_, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
            !Make(panels_[i], cellsW_, cellsH_, DXGI_FORMAT_R16G16B16A16_FLOAT, true) ||
            !Make(display_[i], cellsW_, cellsH_, DXGI_FORMAT_R16G16_FLOAT, true))
            return false;
    }
    if (!Make(outline_, width, height, DXGI_FORMAT_R8_UNORM, true) || !Make(strokes_, width, height, DXGI_FORMAT_R8_UNORM, true) ||
        !Make(fixed_, width, height, DXGI_FORMAT_R16G16_FLOAT, true) || !Make(letters_, smallW_, smallH_, DXGI_FORMAT_R8_UNORM, true) ||
        !Make(letterCells_, cellsW_, cellsH_, DXGI_FORMAT_R8_UNORM, true) ||
        !Make(cutCells_, cellsW_, cellsH_, DXGI_FORMAT_R16G16_FLOAT, true) || !Make(cut_, 1, 1, DXGI_FORMAT_R16_FLOAT, true) || !Make(tiny_, cellsW_, cellsH_, DXGI_FORMAT_R8G8B8A8_UNORM, true))
        return false;
    width_ = width;
    height_ = height;
    failedW_ = failedH_ = 0;
    return true;
}

bool Predictor::EnsureWork(const SceneLayers::Flow& f)
{
    if (f.width != lowW_ || f.height != lowH_ || f.planeWidth != padW_ || f.planeHeight != padH_) {
        lowW_ = lowH_ = padW_ = padH_ = 0;
        if (!Make(flow_, f.planeWidth, f.planeHeight * 4, DXGI_FORMAT_R16_FLOAT, false) ||
            !Make(motion_[0], f.width, f.height, DXGI_FORMAT_R16G16_FLOAT, true) ||
            !Make(motion_[1], f.width, f.height, DXGI_FORMAT_R16G16_FLOAT, true) ||
            !Make(scene_, f.width, f.height, DXGI_FORMAT_R16G16B16A16_FLOAT, true))
            return false;
        lowW_ = f.width;
        lowH_ = f.height;
        padW_ = f.planeWidth;
        padH_ = f.planeHeight;
    }
    if (layers_.Cols() != cols_ || layers_.Rows() != rows_) {
        cols_ = rows_ = 0;
        const uint32_t w = static_cast<uint32_t>(layers_.Cols()), h = static_cast<uint32_t>(layers_.Rows());
        if (!Make(sceneGrid_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, false) || !Make(frontGrid_, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, false))
            return false;
        cols_ = layers_.Cols();
        rows_ = layers_.Rows();
    }
    return true;
}

void Predictor::SetParams()
{
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context_->Map(buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    std::memcpy(m.pData, &params_, sizeof params_);
    context_->Unmap(buffer_.Get(), 0);
}

void Predictor::Run(Shader shader, std::initializer_list<In> in, std::initializer_list<Out> out, uint32_t w, uint32_t h)
{
    SetParams();
    ID3D11Buffer* cb = buffer_.Get();
    ID3D11SamplerState* smp = sampler_.Get();
    context_->CSSetConstantBuffers(0, 1, &cb);
    context_->CSSetSamplers(0, 1, &smp);
    context_->CSSetShader(shaders_[shader].Get(), nullptr, 0);
    for (const In& i : in) context_->CSSetShaderResources(i.slot, 1, &i.srv);
    for (const Out& o : out) context_->CSSetUnorderedAccessViews(o.slot, 1, &o.uav, nullptr);
    context_->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ID3D11ShaderResourceView* none = nullptr;
    ID3D11UnorderedAccessView* nowhere = nullptr;
    for (const Out& o : out) context_->CSSetUnorderedAccessViews(o.slot, 1, &nowhere, nullptr);
    for (const In& i : in) context_->CSSetShaderResources(i.slot, 1, &none);
    context_->CSSetShader(nullptr, nullptr, 0);
}

void Predictor::AddPicture(ID3D11ShaderResourceView* picture, uint32_t width, uint32_t height)
{
    if (!device_ || !picture || !EnsureSize(width, height)) return;
    Params& p = params_;
    p.outSize[0] = static_cast<float>(width);
    p.outSize[1] = static_cast<float>(height);
    p.smallSize[0] = static_cast<float>(smallW_);
    p.smallSize[1] = static_cast<float>(smallH_);
    for (int i = 0; i < 2; ++i) {
        p.invOutSize[i] = 1.0f / p.outSize[i];
        p.invSmallSize[i] = 1.0f / p.smallSize[i];
        p.smallScale[i] = p.outSize[i] / p.smallSize[i];
        p.invCellSpan[i] = 1.0f / static_cast<float>((i ? cellsH_ : cellsW_) * kCell);
    }
    smallNow_ = 1 - smallNow_;
    smallCount_ = std::min(2, smallCount_ + 1);
    Run(Small, {{1, picture}}, {{0, small_[smallNow_].uav.Get()}}, smallW_, smallH_);
    Run(Tiny, {{4, small_[smallNow_].srv.Get()}}, {{0, tiny_.uav.Get()}}, cellsW_, cellsH_);
}

void Predictor::NoteMotion(const SceneLayers::Flow& flow, bool follows, int frames)
{
    layers_.Update(flow, follows, frames);
    maskRight_ = false; // the last one drawn is another pair's
}

bool Predictor::SetMotion(ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, const SceneLayers::Flow& flow, bool follows, int frames)
{
    const bool memory = maskRight_ && follows;
    NoteMotion(flow, follows, frames);
    if (!device_ || !a || !b || !width_ || smallCount_ < 2 || !EnsureWork(flow)) return false;
    context_->UpdateSubresource(flow_.tex.Get(), 0, nullptr, flow.planes, flow.planeWidth * 2, 0);
    halves_.resize(layers_.Scene().size());
    FloatsToHalves(layers_.Scene().data(), halves_.data(), halves_.size());
    context_->UpdateSubresource(sceneGrid_.tex.Get(), 0, nullptr, halves_.data(), static_cast<UINT>(cols_) * 8, 0);
    FloatsToHalves(layers_.Front().data(), halves_.data(), halves_.size());
    context_->UpdateSubresource(frontGrid_.tex.Get(), 0, nullptr, halves_.data(), static_cast<UINT>(cols_) * 8, 0);

    Params& p = params_;
    p.flowScale[0] = flow.scaleX;
    p.flowScale[1] = flow.scaleY;
    p.lowSize[0] = static_cast<float>(flow.width);
    p.lowSize[1] = static_cast<float>(flow.height);
    p.padSize[0] = static_cast<float>(flow.planeWidth);
    p.padSize[1] = static_cast<float>(flow.planeHeight);
    p.invGridSize[0] = 1.0f / static_cast<float>(cols_ * SceneLayers::kCell);
    p.invGridSize[1] = 1.0f / static_cast<float>(rows_ * SceneLayers::kCell);
    p.share = layers_.Share();
    p.memory = memory ? 1.0f : 0.0f;

    Run(MotionX, {{2, flow_.srv.Get()}}, {{2, motion_[0].uav.Get()}}, flow.width, flow.height);
    Run(MotionY, {{5, motion_[0].srv.Get()}, {7, sceneGrid_.srv.Get()}}, {{2, motion_[1].uav.Get()}, {3, scene_.uav.Get()}}, flow.width,
        flow.height);
    ID3D11ShaderResourceView *motion = motion_[1].srv.Get(), *scene = scene_.srv.Get(), *front = frontGrid_.srv.Get();

    if (overlayClear_) {
        const float zero[4]{};
        context_->ClearUnorderedAccessViewFloat(overlay_[overlayNow_].uav.Get(), zero);
        context_->ClearUnorderedAccessViewFloat(past_[pastNow_].uav.Get(), zero);
        context_->ClearUnorderedAccessViewFloat(panels_[pastNow_].uav.Get(), zero);
        overlayClear_ = false;
    }
    ID3D11ShaderResourceView *smallA = small_[1 - smallNow_].srv.Get(), *smallB = small_[smallNow_].srv.Get();
    const int past = pastNow_;
    pastNow_ = 1 - pastNow_;
    Run(Letters, {{4, smallB}, {6, scene}, {16, past_[past].srv.Get()}, {17, tiny_.srv.Get()}},
        {{1, letters_.uav.Get()}, {3, past_[pastNow_].uav.Get()}}, smallW_, smallH_);
    Run(Panels, {{3, smallA}, {4, smallB}, {6, scene}, {8, front}, {18, letters_.srv.Get()}, {19, panels_[past].srv.Get()}},
        {{1, letterCells_.uav.Get()}, {3, panels_[pastNow_].uav.Get()}, {4, cutCells_.uav.Get()}}, cellsW_, cellsH_);
    Run(Cut, {{23, cutCells_.srv.Get()}}, {{1, cut_.uav.Get()}}, 8, 8); // one group of 16x16
    Run(Display, {{19, panels_[pastNow_].srv.Get()}, {20, letterCells_.srv.Get()}}, {{2, display_[0].uav.Get()}}, cellsW_, cellsH_);
    Run(DisplayGrow, {{15, display_[0].srv.Get()}}, {{2, display_[1].uav.Get()}}, cellsW_, cellsH_);
    Run(DisplayShrink, {{15, display_[1].srv.Get()}}, {{2, display_[0].uav.Get()}}, cellsW_, cellsH_);
    Run(Strokes, {{1, b}, {15, display_[0].srv.Get()}, {16, past_[pastNow_].srv.Get()}, {17, tiny_.srv.Get()}}, {{1, strokes_.uav.Get()}},
        width_, height_);
    Run(Overlay, {{0, a}, {1, b}, {5, motion}, {6, scene}, {8, front}, {9, overlay_[overlayNow_].srv.Get()}},
        {{1, overlay_[1 - overlayNow_].uav.Get()}}, width_, height_);
    overlayNow_ = 1 - overlayNow_;
    Run(Fixed, {{9, overlay_[overlayNow_].srv.Get()}, {21, strokes_.srv.Get()}}, {{2, fixed_.uav.Get()}}, width_, height_);

    Run(Front, {{3, smallA}, {4, smallB}, {5, motion}, {6, scene}, {8, front}, {12, mask_[maskNow_].srv.Get()}},
        {{3, evidence_[0].uav.Get()}}, smallW_, smallH_);
    for (int i = 0; i < 4; ++i) {
        p.reach = 1 << i;
        Run(HandOn, {{4, smallB}, {10, evidence_[i & 1].srv.Get()}}, {{3, evidence_[1 - (i & 1)].uav.Get()}}, smallW_, smallH_);
    }
    maskNow_ = 1 - maskNow_;
    maskRight_ = true;
    Run(Mask, {{10, evidence_[0].srv.Get()}}, {{1, mask_[maskNow_].uav.Get()}}, smallW_, smallH_);
    Run(Outline, {{1, b}, {4, smallB}, {11, mask_[maskNow_].srv.Get()}}, {{1, outline_.uav.Get()}}, width_, height_);
    return true;
}

void Predictor::Draw(ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, float step, ID3D11UnorderedAccessView* out)
{
    if (!maskRight_) return;
    params_.step = step;
    ID3D11ShaderResourceView *scene = scene_.srv.Get(), *front = frontGrid_.srv.Get();
    Run(Shorten, {{6, scene}, {8, front}, {11, mask_[maskNow_].srv.Get()}}, {{4, short_[0].uav.Get()}}, smallW_, smallH_);
    Run(ShortenSmooth, {{14, short_[0].srv.Get()}}, {{4, short_[1].uav.Get()}}, smallW_, smallH_);
    Run(Paint, {{0, a}, {1, b}, {6, scene}, {8, front}, {22, fixed_.srv.Get()}, {12, mask_[1 - maskNow_].srv.Get()}, {13, outline_.srv.Get()},
                   {14, short_[1].srv.Get()}, {15, display_[0].srv.Get()}, {24, cut_.srv.Get()}},
        {{0, out}}, width_, height_);
}

} // namespace pv
