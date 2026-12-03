#pragma once

#include <imgui.h>

namespace pv::ui {

// PassView palette (see assets/brand/README.md).
namespace color {
inline constexpr ImVec4 Accent{0.486f, 0.361f, 1.000f, 1.0f};       // #7C5CFF
inline constexpr ImVec4 AccentHover{0.580f, 0.478f, 1.000f, 1.0f};  // lighter
inline constexpr ImVec4 AccentActive{0.420f, 0.300f, 0.920f, 1.0f}; // darker
inline constexpr ImVec4 Background{0.059f, 0.067f, 0.090f, 1.0f};   // #0F1117
inline constexpr ImVec4 Surface{0.086f, 0.094f, 0.125f, 1.0f};      // #161820
inline constexpr ImVec4 SurfaceHigh{0.122f, 0.133f, 0.173f, 1.0f};  // #1F222C
inline constexpr ImVec4 Text{0.953f, 0.957f, 0.973f, 1.0f};
inline constexpr ImVec4 TextDim{0.612f, 0.635f, 0.706f, 1.0f};
inline constexpr ImVec4 TextFaint{0.420f, 0.440f, 0.510f, 1.0f};
inline constexpr ImVec4 Good{0.290f, 0.851f, 0.549f, 1.0f};
inline constexpr ImVec4 Warn{1.000f, 0.741f, 0.302f, 1.0f};
inline constexpr ImVec4 Bad{1.000f, 0.420f, 0.420f, 1.0f};
} // namespace color

inline ImU32 U32(const ImVec4& c, float alphaMul = 1.0f)
{
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * alphaMul));
}

struct Fonts {
    ImFont* regular = nullptr;  // Inter Regular + Font Awesome icons
    ImFont* semibold = nullptr; // Inter SemiBold + Font Awesome icons
};

// Loads Inter and Font Awesome from the exe's resources (falls back to Segoe UI).
Fonts LoadFonts();

// Base sizes in unscaled pixels (DPI scaling is applied by ImGui via FontScaleDpi).
namespace size {
inline constexpr float Body = 15.0f;
inline constexpr float Small = 13.0f;
inline constexpr float Title = 22.0f;
inline constexpr float Hero = 30.0f;
} // namespace size

void ApplyStyle(float dpiScale);

} // namespace pv::ui
