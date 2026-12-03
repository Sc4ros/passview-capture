#include "ui/Widgets.h"

#include <imgui_internal.h>

#include <algorithm>

#include "ui/Theme.h"

namespace pv::ui {

void Tooltip(const char* text)
{
    if (text && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(10), S(7)));
        ImGui::SetTooltip("%s", text);
        ImGui::PopStyleVar();
    }
}

bool ToggleSwitch(const char* id, bool* value)
{
    const float h = ImGui::GetFrameHeight() * 0.82f;
    const float w = h * 1.75f;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (clicked) *value = !*value;

    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID animId = ImGui::GetID(id);
    float t = storage->GetFloat(animId, *value ? 1.0f : 0.0f);
    const float target = *value ? 1.0f : 0.0f;
    t += (target - t) * (1.0f - std::exp(-ImGui::GetIO().DeltaTime * 18.0f));
    if (std::fabs(target - t) < 0.01f) t = target;
    storage->SetFloat(animId, t);

    const bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
    const float a = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 off(1, 1, 1, ImGui::IsItemHovered() ? 0.16f : 0.12f);
    const ImVec4 on = color::Accent;
    const ImVec4 track(off.x + (on.x - off.x) * t, off.y + (on.y - off.y) * t, off.z + (on.z - off.z) * t,
        off.w + (on.w - off.w) * t);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), U32(track, a), h * 0.5f);
    const float r = h * 0.5f - S(2.5f);
    const ImVec2 knob(p.x + h * 0.5f + t * (w - h), p.y + h * 0.5f);
    dl->AddCircleFilled(ImVec2(knob.x, knob.y + S(1)), r, IM_COL32(0, 0, 0, static_cast<int>(60 * a)));
    dl->AddCircleFilled(knob, r, U32(ImVec4(1, 1, 1, 1), a));
    return clicked;
}

bool SlimSlider(const char* id, float* value, float width, float height)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton(id, ImVec2(width, height));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    const bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
    const float a = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;

    const float knobR = S(6);
    const float x0 = p.x + knobR;
    const float x1 = p.x + width - knobR;
    bool changed = false;
    if (held && x1 > x0) {
        const float v = std::clamp((ImGui::GetIO().MousePos.x - x0) / (x1 - x0), 0.0f, 1.0f);
        if (v != *value) {
            *value = v;
            changed = true;
        }
    }
    const float v = std::clamp(*value, 0.0f, 1.0f);
    const float cy = p.y + height * 0.5f;
    const float th = S(4);
    const float kx = x0 + (x1 - x0) * v;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(x0, cy - th * 0.5f), ImVec2(x1, cy + th * 0.5f), IM_COL32(255, 255, 255, static_cast<int>(34 * a)), th);
    if (v > 0.0f) dl->AddRectFilled(ImVec2(x0, cy - th * 0.5f), ImVec2(kx, cy + th * 0.5f), U32(color::Accent, a), th);
    const float r = (held || hovered) && !disabled ? knobR : knobR * 0.8f;
    dl->AddCircleFilled(ImVec2(kx, cy + S(1)), r, IM_COL32(0, 0, 0, static_cast<int>(70 * a)));
    dl->AddCircleFilled(ImVec2(kx, cy), r, U32(ImVec4(1, 1, 1, 1), a));
    return changed;
}

bool IconButton(const char* id, const char* icon, float diameter, bool active, const char* tooltip)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(diameter, diameter));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();
    const bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
    const float a = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + diameter * 0.5f, p.y + diameter * 0.5f);
    if (active) dl->AddCircleFilled(c, diameter * 0.5f, U32(color::Accent, (held ? 0.45f : hovered ? 0.36f : 0.26f) * a));
    else if (hovered || held) dl->AddCircleFilled(c, diameter * 0.5f, IM_COL32(255, 255, 255, static_cast<int>((held ? 40 : 26) * a)));

    const ImVec2 ts = ImGui::CalcTextSize(icon);
    dl->AddText(ImVec2(std::floor(c.x - ts.x * 0.5f), std::floor(c.y - ts.y * 0.5f)),
        U32(active ? color::Text : (hovered ? color::Text : color::TextDim), a), icon);
    Tooltip(tooltip);
    return clicked;
}

bool PrimaryButton(const char* label, ImVec2 size)
{
    ImGui::PushStyleColor(ImGuiCol_Button, color::Accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, color::AccentHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, color::AccentActive);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, size.y * 0.5f);
    const bool r = ImGui::Button(label, size);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return r;
}

bool Segmented(const char* id, int* current, std::initializer_list<const char*> labels, float width)
{
    ImGui::PushID(id);
    const int n = static_cast<int>(labels.size());
    const float h = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
    const float a = disabled ? ImGui::GetStyle().DisabledAlpha : 1.0f;
    dl->AddRectFilled(p, ImVec2(p.x + width, p.y + h), IM_COL32(255, 255, 255, static_cast<int>(14 * a)), h * 0.5f);

    // Animated pill under the selected segment.
    ImGuiStorage* st = ImGui::GetStateStorage();
    const ImGuiID animId = ImGui::GetID("##pill");
    float pos = st->GetFloat(animId, static_cast<float>(*current));
    pos += (static_cast<float>(*current) - pos) * (1.0f - std::exp(-ImGui::GetIO().DeltaTime * 18.0f));
    if (std::fabs(pos - *current) < 0.01f) pos = static_cast<float>(*current);
    st->SetFloat(animId, pos);
    const float segW = width / static_cast<float>(n);
    const float inset = S(3);
    dl->AddRectFilled(ImVec2(p.x + pos * segW + inset, p.y + inset), ImVec2(p.x + (pos + 1) * segW - inset, p.y + h - inset),
        U32(color::Accent, 0.9f * a), (h - 2 * inset) * 0.5f);

    bool changed = false;
    int i = 0;
    for (const char* label : labels) {
        ImGui::SetCursorScreenPos(ImVec2(p.x + i * segW, p.y));
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##seg", ImVec2(segW, h)) && *current != i) {
            *current = i;
            changed = true;
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        const ImVec2 ts = ImGui::CalcTextSize(label);
        const ImVec4 tc = (i == *current) ? ImVec4(1, 1, 1, 1) : (hovered ? color::Text : color::TextDim);
        dl->AddText(ImVec2(std::floor(p.x + i * segW + (segW - ts.x) * 0.5f), std::floor(p.y + (h - ts.y) * 0.5f)), U32(tc, a), label);
        ++i;
    }
    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy(ImVec2(width, h));
    ImGui::PopID();
    return changed;
}

void Spinner(float radius, float thickness, ImU32 col)
{
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(radius * 2, radius * 2));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + radius, p.y + radius);
    const float t = static_cast<float>(ImGui::GetTime());
    dl->AddCircle(c, radius - thickness * 0.5f, IM_COL32(255, 255, 255, 22), 48, thickness);
    const float start = t * 5.0f;
    const float len = 1.4f + 0.9f * std::sin(t * 2.2f);
    dl->PathArcTo(c, radius - thickness * 0.5f, start, start + len, 32);
    dl->PathStroke(col, ImDrawFlags_None, thickness);
}

void Led(ImDrawList* dl, ImVec2 c, float r, ImU32 col, bool glow)
{
    if (glow) {
        const ImVec4 v = ImGui::ColorConvertU32ToFloat4(col);
        dl->AddCircleFilled(c, r * 2.2f, U32(v, 0.18f));
        dl->AddCircleFilled(c, r * 1.6f, U32(v, 0.25f));
    }
    dl->AddCircleFilled(c, r, col);
}

void SectionHeader(const char* text, const char* badge)
{
    ImGui::Dummy(ImVec2(0, S(10)));
    ImGui::PushFont(nullptr, size::Small);
    ImGui::TextColored(color::TextFaint, "%s", text);
    if (badge) {
        ImGui::SameLine();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImVec2 ts = ImGui::CalcTextSize(badge);
        const ImVec2 pad(S(7), S(2));
        ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + ts.x + pad.x * 2, p.y + ts.y + pad.y * 2),
            U32(color::Accent, 0.22f), S(8));
        ImGui::SetCursorScreenPos(ImVec2(p.x + pad.x, p.y + pad.y * 0.5f));
        ImGui::TextColored(color::AccentHover, "%s", badge);
    }
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, S(2)));
}

void SettingLabel(const char* label, const char* help)
{
    ImGui::TextUnformatted(label);
    if (help) {
        ImGui::PushFont(nullptr, size::Small);
        ImGui::PushStyleColor(ImGuiCol_Text, color::TextDim);
        ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX());
        ImGui::TextWrapped("%s", help);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
}

} // namespace pv::ui
