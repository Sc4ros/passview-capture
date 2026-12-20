#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <initializer_list>

#include "render/SceneLayers.h"

namespace pv {

// "Fluidité : Prédiction": draws the frame after the newest game picture B from B, the picture before it (A) and RIFE's
// motion between them (see Predict.hlsl for how). D3D11 compute, on the renderer's device and thread.
//
// For each game picture: AddPicture, then SetMotion once RIFE has answered for the pair it ends, then Draw for each frame
// shown after it.
class Predictor {
public:
    Predictor() = default;
    Predictor(const Predictor&) = delete;
    Predictor& operator=(const Predictor&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* context);
    void Release();
    void Reset(); // forget the pictures so far (source changed, option toggled)

    // The newest game picture, once kept (RGBA). One small compute pass, not awaited.
    void AddPicture(ID3D11ShaderResourceView* picture, uint32_t width, uint32_t height);
    // RIFE's motion from a to b, the last two pictures added. follows: from the picture a came after to a, the motion was
    // given too. frames: capture frames from a to b. False when b cannot be pushed along it.
    bool SetMotion(ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, const SceneLayers::Flow& flow, bool follows, int frames);
    // Only its motion, to judge the next pair's by: b was already followed by another picture.
    void NoteMotion(const SceneLayers::Flow& flow, bool follows, int frames);
    // b, step times the way from a to b further (0.5: half a game picture later).
    void Draw(ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b, float step, ID3D11UnorderedAccessView* out);

    const SceneLayers& Layers() const { return layers_; }
    ID3D11ShaderResourceView* OutlineForTest() const { return outline_.srv.Get(); } // what is in front (R8, the picture's size)
    ID3D11ShaderResourceView* DisplayForTest() const { return display_[0].srv.Get(); } // the game's display (RG16F, cells)
    ID3D11ShaderResourceView* FixedForTest() const { return fixed_.srv.Get(); }        // ...to the pixel (RG16F, the picture's size)
    ID3D11ShaderResourceView* PanelsForTest() const { return panels_[pastNow_].srv.Get(); } // its averages (RGBA16F, cells)
    ID3D11ShaderResourceView* CutForTest() const { return cut_.srv.Get(); } // how new the scene is (R16F, 1x1)

private:
    struct Texture {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };
    struct Params { // Predict.hlsl's PredictParams
        float outSize[2], invOutSize[2];
        float smallSize[2], invSmallSize[2];
        float smallScale[2], flowScale[2];
        float lowSize[2], padSize[2];
        float invGridSize[2], share, step;
        int reach;
        float memory, invCellSpan[2];
    };
    static_assert(sizeof(Params) == 96);
    enum Shader {
        Small, Tiny, MotionX, MotionY, Letters, Panels, Display, DisplayGrow, DisplayShrink, Strokes, Cut, Overlay, Fixed, Front,
        HandOn, Mask, Outline, Shorten, ShortenSmooth, Paint, ShaderCount
    };
    struct In {
        UINT slot;
        ID3D11ShaderResourceView* srv;
    };
    struct Out {
        UINT slot;
        ID3D11UnorderedAccessView* uav;
    };

    bool Make(Texture& t, uint32_t w, uint32_t h, DXGI_FORMAT format, bool write);
    bool EnsureSize(uint32_t width, uint32_t height);
    bool EnsureWork(const SceneLayers::Flow& flow);
    void SetParams();
    void Run(Shader shader, std::initializer_list<In> in, std::initializer_list<Out> out, uint32_t w, uint32_t h);

    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> shaders_[ShaderCount];
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> buffer_;
    Params params_{};

    uint32_t width_ = 0, height_ = 0, smallW_ = 0, smallH_ = 0;
    uint32_t failedW_ = 0, failedH_ = 0; // a size whose textures could not be created (not tried again)
    Texture small_[2], evidence_[2], mask_[2], short_[2], overlay_[2], outline_;
    uint32_t cellsW_ = 0, cellsH_ = 0; // the game's display, remembered (see CSPredictLetters)
    Texture tiny_, past_[2], letters_, letterCells_, panels_[2], display_[2], strokes_, fixed_;
    Texture cutCells_, cut_; // a new scene (see CSPredictCut)
    uint32_t lowW_ = 0, lowH_ = 0, padW_ = 0, padH_ = 0; // RIFE's work size, its planes
    int cols_ = 0, rows_ = 0;                            // SceneLayers' grid
    Texture flow_, motion_[2], scene_, sceneGrid_, frontGrid_;

    int smallNow_ = 0, smallCount_ = 0;     // small_: the newest picture's, how many are right
    int maskNow_ = 0, overlayNow_ = 0;      // mask_, overlay_: the latest
    bool maskRight_ = false;                // ...mask_ is the newest pair's
    int pastNow_ = 0;                       // past_, panels_: the latest
    bool overlayClear_ = true;              // forget overlay_, past_ and panels_ before using them
    SceneLayers layers_;
    std::vector<uint16_t> halves_;
};

} // namespace pv
