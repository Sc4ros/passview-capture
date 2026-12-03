#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

#include "pipeline/LatencyStats.h"
#include "render/FrameSignature.h"

namespace pv {

// "Images générées": turns a game running at 30 images/s into 60 on screen.
//
// On a 60 Hz HDMI signal a 30 images/s game sends every picture twice. PassView spots the
// copies (FrameSignature) and shows a computed in-between picture instead:
//
//   arrives:  A   A   B   B   C   C
//   shown:    ·  A    A|B  B   B|C  C        (A|B = picture computed halfway between A and B)
//
// The in-between picture needs B, so each real picture is shown one capture frame later
// (≈ 17 ms at 60 Hz). That is the price, and it is why this is an option, off by default.
// When the game already sends 60 different pictures per second, PassView detects it and
// shows them straight away: nothing is added.
class FrameGen {
public:
    struct Output {
        ID3D11ShaderResourceView* srv = nullptr; // picture to show now
        bool generated = false;                  // srv is a computed picture
        bool showsReal = false;                  // a real picture reaches the screen now...
        FrameTiming timing;                      // ...and this is its timing (for the F3 stats)
    };

    FrameGen() = default;
    FrameGen(const FrameGen&) = delete;
    FrameGen& operator=(const FrameGen&) = delete;

    bool Init(ID3D11Device* device, ID3D11DeviceContext* context);
    void Release();
    void Reset(); // forget the history (source changed, option toggled)

    // Called for every captured frame, after the renderer converted it to RGBA.
    Output Process(ID3D11Texture2D* frame, ID3D11ShaderResourceView* frameSrv, uint32_t width, uint32_t height,
        const FrameSignature& signature, const FrameTiming& timing);

    bool Active() const { return active_; } // a 30 images/s game was detected
    uint64_t Generated() const { return generated_; }

    // Tuning knobs (exposed for the offline test tool).
    struct Tuning {
        float lambda = 0.0015f;   // smoothness penalty per pixel of vector deviation
        float radius = 8.0f;      // coarse search radius (1/16 resolution pixels): +-128 px at 1080p
        float radiusMid = 10.0f;  // extra full search at 1/8 resolution (small fast objects), +-80 px
        float badCost = 0.05f;    // block mean luma error considered "not found"
        float cutRatio = 0.35f;   // scene cut when this fraction of blocks is not found
        // Cross-fade fallback where no motion fits (fades, transparency). Kept for clear failures
        // only: blending the two pictures around a moving object is what draws a double outline.
        float fadeLo = 0.15f;     // per-pixel error where the cross-fade fallback starts
        float fadeHi = 0.40f;     // ...and fully replaces the warped picture
        int dupTolerance = 10;       // a block mean changing by more than this many levels...
        uint32_t dupMaxBlocks = 1;   // ...in more than this many blocks makes a new picture
    };
    Tuning& TuningParams() { return tuning_; }

    // For the test tool: interpolate between two frames directly (both already copied in).
    ID3D11ShaderResourceView* InterpolateForTest(ID3D11Texture2D* a, ID3D11Texture2D* b, uint32_t width, uint32_t height);
    // For the test tool: blocks counted as unmatched by the last interpolation (GPU readback).
    uint32_t UnmatchedBlocksForTest(uint32_t* total);

private:
    static constexpr int kLevels = 4;
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> color;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> colorSrv;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lumaSrv[kLevels];
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lumaUav[kLevels];
        FrameSignature signature;
        FrameTiming timing;
    };
    struct Grid {
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };

    bool EnsureSize(uint32_t width, uint32_t height);
    int FreeSlot() const;
    void StoreFrame(int slot, ID3D11Texture2D* frame, const FrameSignature& sig, const FrameTiming& timing);
    void BuildPyramid(Slot& s);
    void Interpolate(const Slot& a, const Slot& b);
    void SetParams(uint32_t srcW, uint32_t srcH, uint32_t gridW, uint32_t gridH, uint32_t parentW, uint32_t parentH,
        uint32_t outW, uint32_t outH, float radius = 0.0f);
    void Unbind();

    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csLumaColor_, csLumaDown_, csCoarse_, csRefine_, csSmooth_, csDense_, csInterp_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> params_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> counter_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> counterUav_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> counterSrv_;

    uint32_t width_ = 0, height_ = 0;
    uint32_t failedW_ = 0, failedH_ = 0; // size whose resources could not be created (not retried)
    uint32_t levelW_[kLevels]{}, levelH_[kLevels]{};
    uint32_t gridW_[kLevels]{}, gridH_[kLevels]{};
    std::array<Slot, 3> slots_;
    Grid field_[kLevels];
    Grid smooth_, dense_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> outSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outUav_;

    int prev_ = -1;    // last real picture on screen
    int pending_ = -1; // newest real picture, not shown yet
    uint32_t dupHistory_ = 0; // 1 bit per frame, newest in bit 0
    uint64_t seen_ = 0;       // frames since Reset()
    bool active_ = false;
    uint64_t generated_ = 0;
    Tuning tuning_;
};

} // namespace pv
