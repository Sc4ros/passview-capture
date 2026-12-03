#include "ui/SvgTexture.h"

#include <windows.h>

#include <nanosvg.h>
#include <nanosvgrast.h>

#include <cmath>
#include <vector>

#include "util/Log.h"

namespace pv::ui {

bool SvgTexture::LoadSource()
{
    if (sourceLoaded_ || sourceFailed_) return sourceLoaded_;
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(resourceId_), RT_RCDATA);
    HGLOBAL h = res ? LoadResource(mod, res) : nullptr;
    const char* data = h ? static_cast<const char*>(LockResource(h)) : nullptr;
    if (!data) {
        log::Warn("Logo SVG {} introuvable dans l'exe", resourceId_);
        sourceFailed_ = true;
        return false;
    }
    svg_.assign(data, SizeofResource(mod, res));

    std::string copy = svg_; // nsvgParse modifies its input
    NSVGimage* img = nsvgParse(copy.data(), "px", 96.0f);
    if (!img || img->width <= 0 || img->height <= 0) {
        if (img) nsvgDelete(img);
        sourceFailed_ = true;
        return false;
    }
    aspect_ = img->width / img->height;
    nsvgDelete(img);
    sourceLoaded_ = true;
    return true;
}

float SvgTexture::WidthFor(float height) { return LoadSource() ? height * aspect_ : height; }

bool SvgTexture::Ensure(ID3D11Device* device, int heightPx)
{
    if (!device || heightPx <= 0 || !LoadSource()) return false;
    if (srv_ && device == device_ && heightPx == heightPx_) return true;
    srv_.Reset();

    std::string copy = svg_;
    NSVGimage* img = nsvgParse(copy.data(), "px", 96.0f);
    if (!img) return false;
    const float scale = static_cast<float>(heightPx) / img->height;
    const int w = std::max(1, static_cast<int>(std::ceil(img->width * scale)));
    const int h = heightPx;
    std::vector<unsigned char> pixels(static_cast<size_t>(w) * h * 4);
    NSVGrasterizer* rast = nsvgCreateRasterizer();
    if (rast) nsvgRasterize(rast, img, 0, 0, scale, pixels.data(), w, h, w * 4);
    nsvgDeleteRasterizer(rast);
    nsvgDelete(img);
    if (!rast) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{pixels.data(), static_cast<UINT>(w * 4), 0};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&td, &init, &tex)) || FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv_))) {
        srv_.Reset();
        return false;
    }
    device_ = device;
    heightPx_ = h;
    widthPx_ = w;
    return true;
}

void SvgTexture::Draw(ID3D11Device* device, float height, float alpha)
{
    const int hp = static_cast<int>(std::lround(height));
    if (!Ensure(device, hp)) {
        ImGui::Dummy(ImVec2(WidthFor(height), height));
        return;
    }
    ImGui::ImageWithBg(ImTextureRef(reinterpret_cast<ImTextureID>(srv_.Get())), ImVec2(static_cast<float>(widthPx_), static_cast<float>(heightPx_)),
        ImVec2(0, 0), ImVec2(1, 1), ImVec4(0, 0, 0, 0), ImVec4(1, 1, 1, alpha));
}

void SvgTexture::DrawAt(ID3D11Device* device, ImDrawList* dl, ImVec2 pos, float height, float alpha)
{
    const int hp = static_cast<int>(std::lround(height));
    if (!Ensure(device, hp)) return;
    pos = ImVec2(std::floor(pos.x), std::floor(pos.y)); // pixel-aligned = crisp
    dl->AddImage(ImTextureRef(reinterpret_cast<ImTextureID>(srv_.Get())), pos,
        ImVec2(pos.x + static_cast<float>(widthPx_), pos.y + static_cast<float>(heightPx_)), ImVec2(0, 0), ImVec2(1, 1),
        IM_COL32(255, 255, 255, static_cast<int>(alpha * 255)));
}

void SvgTexture::Release()
{
    srv_.Reset();
    device_ = nullptr;
    heightPx_ = widthPx_ = 0;
}

} // namespace pv::ui
