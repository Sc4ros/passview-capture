#include "render/JpegGpuDecoder.h"

#include <algorithm>
#include <cstring>

#include "CSJpegHuffman.h"
#include "CSJpegIdct.h"

namespace pv {

namespace {

// cbuffer JpegParams of JpegDecode.hlsl.
struct JpegParams {
    uint32_t intervals, restart, mcusPerRow, totalMcus;
    uint32_t components, pad0[3];
    uint32_t samp[3][4];
    uint32_t blocks[3][4];
    uint32_t comp, planeW, planeH, pad1;
    uint32_t quant[64];
};
static_assert(sizeof(JpegParams) == 400);

} // namespace

bool JpegGpuDecoder::Init(ID3D11Device* device)
{
    device_ = device;
    huffman_.Reset();
    idct_.Reset();
    if (!device_) return false;
    if (FAILED(device_->CreateComputeShader(g_CSJpegHuffman, sizeof(g_CSJpegHuffman), nullptr, &huffman_)) ||
        FAILED(device_->CreateComputeShader(g_CSJpegIdct, sizeof(g_CSJpegIdct), nullptr, &idct_))) {
        huffman_.Reset();
        idct_.Reset();
        return false;
    }
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(JpegParams);
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&cb, nullptr, &params_))) {
        huffman_.Reset();
        idct_.Reset();
        return false;
    }
    return true;
}

bool JpegGpuDecoder::Upload(ID3D11DeviceContext* ctx, Buf& b, const void* src, uint32_t count, uint32_t stride)
{
    const uint32_t bytes = std::max<uint32_t>(count, 16);
    if (!b.buf || b.bytes < bytes) {
        b = Buf{};
        const uint32_t size = (bytes + bytes / 4 + 255) & ~255u; // room to grow a little
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = size;
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.MiscFlags = stride ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        d.StructureByteStride = stride;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        if (stride) {
            v.Format = DXGI_FORMAT_UNKNOWN;
            v.BufferEx.NumElements = size / stride;
        } else {
            v.Format = DXGI_FORMAT_R32_TYPELESS;
            v.BufferEx.NumElements = size / 4;
            v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        }
        if (FAILED(device_->CreateBuffer(&d, nullptr, &b.buf)) || FAILED(device_->CreateShaderResourceView(b.buf.Get(), &v, &b.srv))) {
            b = Buf{};
            return false;
        }
        b.bytes = size;
    }
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(b.buf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
    std::memcpy(m.pData, src, count);
    ctx->Unmap(b.buf.Get(), 0);
    return true;
}

bool JpegGpuDecoder::EnsurePlane(PlaneTex& p, uint32_t w, uint32_t h)
{
    if (p.tex && p.w == w && p.h == h) return true;
    p = PlaneTex{};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &p.tex)) ||
        FAILED(device_->CreateShaderResourceView(p.tex.Get(), nullptr, &p.srv)) ||
        FAILED(device_->CreateUnorderedAccessView(p.tex.Get(), nullptr, &p.uav))) {
        p = PlaneTex{};
        return false;
    }
    p.w = w;
    p.h = h;
    return true;
}

bool JpegGpuDecoder::Decode(ID3D11DeviceContext* ctx, const JpegGpuJob& job, const int planeW[3], const int planeH[3])
{
    if (!Ready() || job.data.empty() || job.intervals.size() < 2 || job.blockCount == 0) return false;
    const uint32_t intervals = static_cast<uint32_t>(job.intervals.size() / 2);

    // Coefficient buffer: 128 bytes per block, written by the Huffman pass, read by the IDCT.
    const uint32_t coefBytes = job.blockCount * 128u;
    if (!coef_.buf || coef_.bytes < coefBytes) {
        coef_ = Buf{};
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = coefBytes;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_TYPELESS;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sv.BufferEx.NumElements = coefBytes / 4;
        sv.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = coefBytes / 4;
        uv.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (FAILED(device_->CreateBuffer(&d, nullptr, &coef_.buf)) ||
            FAILED(device_->CreateShaderResourceView(coef_.buf.Get(), &sv, &coef_.srv)) ||
            FAILED(device_->CreateUnorderedAccessView(coef_.buf.Get(), &uv, &coef_.uav))) {
            coef_ = Buf{};
            return false;
        }
        coef_.bytes = coefBytes;
    }
    const int planes = job.components;
    for (int p = 0; p < planes; ++p)
        if (!EnsurePlane(planes_[p], uint32_t(planeW[p]), uint32_t(planeH[p]))) return false;

    if (!Upload(ctx, data_, job.data.data(), static_cast<uint32_t>(job.data.size()), 0) ||
        !Upload(ctx, intervals_, job.intervals.data(), static_cast<uint32_t>(job.intervals.size() * 4), 8) ||
        !Upload(ctx, huff_, job.huff.data(), static_cast<uint32_t>(job.huff.size() * 4), 4)) {
        return false;
    }

    JpegParams prm{};
    prm.intervals = intervals;
    prm.restart = static_cast<uint32_t>(job.restartInterval);
    prm.mcusPerRow = static_cast<uint32_t>(job.mcusPerRow);
    prm.totalMcus = static_cast<uint32_t>(job.mcusPerRow * job.mcuRows);
    prm.components = static_cast<uint32_t>(job.components);
    for (int c = 0; c < planes; ++c) {
        prm.samp[c][0] = uint32_t(job.hSamp[c]);
        prm.samp[c][1] = uint32_t(job.vSamp[c]);
        prm.samp[c][2] = uint32_t(job.dcSel[c]);       // DC slots are 0..3
        prm.samp[c][3] = 4u + uint32_t(job.acSel[c]);  // AC slots are 4..7
        prm.blocks[c][0] = uint32_t(job.blocksW[c]);
        prm.blocks[c][1] = uint32_t(job.blocksH[c]);
        prm.blocks[c][2] = job.blockBase[c];
    }
    auto setParams = [&]() {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
        std::memcpy(m.pData, &prm, sizeof prm);
        ctx->Unmap(params_.Get(), 0);
        return true;
    };
    if (!setParams()) return false;

    ID3D11Buffer* cb = params_.Get();
    ctx->CSSetConstantBuffers(0, 1, &cb);
    ID3D11ShaderResourceView* srvs[3] = {data_.srv.Get(), intervals_.srv.Get(), huff_.srv.Get()};
    ctx->CSSetShaderResources(0, 3, srvs);
    ID3D11UnorderedAccessView* uav = coef_.uav.Get();
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx->CSSetShader(huffman_.Get(), nullptr, 0);
    ctx->Dispatch((intervals + 63) / 64, 1, 1);

    ID3D11ShaderResourceView* nulls[3] = {};
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    ctx->CSSetShaderResources(0, 3, nulls);

    ctx->CSSetShader(idct_.Get(), nullptr, 0);
    ID3D11ShaderResourceView* coefSrv = coef_.srv.Get();
    ctx->CSSetShaderResources(0, 1, &coefSrv);
    for (int c = 0; c < planes; ++c) {
        prm.comp = uint32_t(c);
        prm.planeW = uint32_t(planeW[c]);
        prm.planeH = uint32_t(planeH[c]);
        for (int i = 0; i < 64; ++i) prm.quant[i] = job.quant[c][i];
        if (!setParams()) return false;
        ID3D11UnorderedAccessView* pu = planes_[c].uav.Get();
        ctx->CSSetUnorderedAccessViews(0, 1, &pu, nullptr);
        const uint32_t blocks = uint32_t(job.blocksW[c]) * uint32_t(job.blocksH[c]);
        ctx->Dispatch((blocks + 7) / 8, 1, 1);
    }
    ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    ctx->CSSetShaderResources(0, 1, nulls);
    return true;
}

} // namespace pv
