#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>

#include "pipeline/JpegGpu.h"

namespace pv {

// Runs JpegDecode.hlsl: a JpegGpuJob (coded bytes + restart intervals + Huffman tables) in, the JPEG's
// planes out (R8_UNORM, as tj3DecompressToYUVPlanes8 would write them), all on the GPU.
class JpegGpuDecoder {
public:
    bool Init(ID3D11Device* device); // false if the shaders or buffers cannot be made
    bool Ready() const { return huffman_ && idct_; }

    // planeW/H: size of each plane (tj3YUVPlaneWidth/Height). False if a GPU object could not be made.
    bool Decode(ID3D11DeviceContext* ctx, const JpegGpuJob& job, const int planeW[3], const int planeH[3]);
    ID3D11ShaderResourceView* Plane(int p) const { return planes_[p].srv.Get(); }
    ID3D11Texture2D* PlaneTexture(int p) const { return planes_[p].tex.Get(); }

private:
    struct Buf {
        Microsoft::WRL::ComPtr<ID3D11Buffer> buf;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        uint32_t bytes = 0;
    };
    struct PlaneTex {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        uint32_t w = 0, h = 0;
    };
    // Dynamic buffer of at least `bytes` (raw when stride is 0, structured otherwise), filled with src.
    bool Upload(ID3D11DeviceContext* ctx, Buf& b, const void* src, uint32_t bytes, uint32_t stride);
    bool EnsurePlane(PlaneTex& p, uint32_t w, uint32_t h);

    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> huffman_, idct_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> params_;
    Buf data_, intervals_, huff_, coef_;
    PlaneTex planes_[3];
};

} // namespace pv
