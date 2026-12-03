#pragma once

#include <d3d11.h>
#include <imgui.h>
#include <wrl/client.h>

#include <string>

namespace pv::ui {

// An SVG embedded in the exe, rasterized (nanosvg) at the exact pixel size it is
// displayed at, so the logo stays crisp at any DPI. Re-rasterized only when the
// requested height changes.
class SvgTexture {
public:
    explicit SvgTexture(int resourceId) : resourceId_(resourceId) {}

    // Draws the image with ImGui at the cursor. height in physical pixels.
    void Draw(ID3D11Device* device, float height, float alpha = 1.0f);
    // Draws at an absolute position into a draw list.
    void DrawAt(ID3D11Device* device, ImDrawList* dl, ImVec2 pos, float height, float alpha = 1.0f);
    // Width for a given height, from the SVG's aspect ratio.
    float WidthFor(float height);
    void Release();

private:
    bool Ensure(ID3D11Device* device, int heightPx);
    bool LoadSource();

    int resourceId_;
    std::string svg_;
    float aspect_ = 1.0f;
    bool sourceLoaded_ = false;
    bool sourceFailed_ = false;
    int heightPx_ = 0;
    int widthPx_ = 0;
    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_;
};

} // namespace pv::ui
