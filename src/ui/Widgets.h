#pragma once

#include <imgui.h>

#include <cmath>
#include <initializer_list>

namespace pv::ui {

// Frame-rate independent smoothing toward a target (critically damped feel).
struct Tween {
    float value = 0.0f;
    void Update(float target, float dt, float speed = 14.0f)
    {
        value += (target - value) * (1.0f - std::exp(-dt * speed));
        if (std::fabs(target - value) < 0.002f) value = target;
    }
    bool Settled(float target) const { return value == target; }
};

inline float EaseOutCubic(float t)
{
    t = 1.0f - t;
    return 1.0f - t * t * t;
}

// DPI-scaled size helper: S(10) = 10 logical pixels.
inline float S(float v) { return v * ImGui::GetStyle().FontScaleDpi; }

// iOS-style switch. Returns true when toggled.
bool ToggleSwitch(const char* id, bool* value);

// Thin rounded slider (0..1) with a round knob, for the control bar. Returns true when changed.
bool SlimSlider(const char* id, float* value, float width, float height);

// Round, borderless icon button (control bar). `active` tints it with the accent.
bool IconButton(const char* id, const char* icon, float diameter, bool active = false, const char* tooltip = nullptr);

// Accent call-to-action button.
bool PrimaryButton(const char* label, ImVec2 size);

// Segmented control. Returns true when the selection changed.
bool Segmented(const char* id, int* current, std::initializer_list<const char*> labels, float width);

// Rotating arc spinner.
void Spinner(float radius, float thickness, ImU32 color);

// Small round status LED with a soft glow.
void Led(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, bool glow);

// Section title in small caps style, with spacing above.
void SectionHeader(const char* text, const char* badge = nullptr);

// Label on the left, control placed by caller on the right (returns x for the control).
void SettingLabel(const char* label, const char* help = nullptr);

void Tooltip(const char* text);

} // namespace pv::ui
