#include "ui/Theme.h"

#include <windows.h>

#include <string>

#include "app/resource.h"
#include "ui/Icons.h"
#include "util/Log.h"
#include "util/Strings.h"

namespace pv::ui {
namespace {

// Returns a pointer to a font embedded as RCDATA (lives as long as the exe is loaded).
bool FindResourceData(int id, void*& data, int& size)
{
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!res) return false;
    HGLOBAL h = LoadResource(mod, res);
    if (!h) return false;
    data = LockResource(h);
    size = static_cast<int>(SizeofResource(mod, res));
    return data && size > 0;
}

ImFont* AddEmbedded(int textId, int iconId)
{
    ImGuiIO& io = ImGui::GetIO();
    void* data = nullptr;
    int size = 0;
    ImFont* font = nullptr;
    if (FindResourceData(textId, data, size)) {
        ImFontConfig cfg;
        cfg.FontDataOwnedByAtlas = false; // memory belongs to the exe image
        cfg.OversampleH = 2;
        font = io.Fonts->AddFontFromMemoryTTF(data, size, size::Body, &cfg);
    }
    if (!font) {
        log::Warn("Police Inter introuvable dans l'exe, repli sur Segoe UI");
        wchar_t winDir[MAX_PATH]{};
        GetWindowsDirectoryW(winDir, MAX_PATH);
        const std::string segoe = Utf8(std::wstring(winDir) + L"\\Fonts\\segoeui.ttf");
        font = io.Fonts->AddFontFromFileTTF(segoe.c_str(), size::Body);
        if (!font) font = io.Fonts->AddFontDefault();
    }
    if (FindResourceData(iconId, data, size)) {
        ImFontConfig cfg;
        cfg.MergeMode = true;
        cfg.FontDataOwnedByAtlas = false;
        cfg.GlyphMinAdvanceX = size::Body * 1.15f; // icons line up like a monospace set
        cfg.GlyphOffset = ImVec2(0.0f, 0.5f);
        static const ImWchar ranges[] = {PV_ICON_MIN, PV_ICON_MAX, 0};
        cfg.GlyphRanges = ranges;
        io.Fonts->AddFontFromMemoryTTF(data, size, size::Body * 0.92f, &cfg);
    }
    return font;
}

} // namespace

Fonts LoadFonts()
{
    Fonts f;
    f.regular = AddEmbedded(IDR_FONT_INTER_REGULAR, IDR_FONT_ICONS);
    f.semibold = AddEmbedded(IDR_FONT_INTER_SEMIBOLD, IDR_FONT_ICONS);
    ImGui::GetIO().FontDefault = f.regular;
    return f;
}

void ApplyStyle(float dpiScale)
{
    ImGuiStyle s;
    ImGui::StyleColorsDark(&s);

    s.WindowPadding = ImVec2(18, 16);
    s.FramePadding = ImVec2(12, 8);
    s.ItemSpacing = ImVec2(10, 10);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.ScrollbarSize = 10;
    s.GrabMinSize = 12;
    s.WindowRounding = 16;
    s.ChildRounding = 12;
    s.FrameRounding = 10;
    s.PopupRounding = 12;
    s.ScrollbarRounding = 8;
    s.GrabRounding = 10;
    s.TabRounding = 8;
    s.WindowBorderSize = 0;
    s.FrameBorderSize = 0;
    s.PopupBorderSize = 1;
    s.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    s.SelectableTextAlign = ImVec2(0.0f, 0.5f);
    s.DisabledAlpha = 0.38f;
    s.AntiAliasedLines = s.AntiAliasedFill = true;

    ImVec4* c = s.Colors;
    c[ImGuiCol_Text] = color::Text;
    c[ImGuiCol_TextDisabled] = color::TextFaint;
    c[ImGuiCol_WindowBg] = ImVec4(color::Background.x, color::Background.y, color::Background.z, 0.96f);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(color::SurfaceHigh.x, color::SurfaceHigh.y, color::SurfaceHigh.z, 0.98f);
    c[ImGuiCol_Border] = ImVec4(1, 1, 1, 0.07f);
    c[ImGuiCol_FrameBg] = ImVec4(1, 1, 1, 0.055f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(1, 1, 1, 0.085f);
    c[ImGuiCol_FrameBgActive] = ImVec4(1, 1, 1, 0.11f);
    c[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_ButtonHovered] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_ButtonActive] = ImVec4(1, 1, 1, 0.14f);
    c[ImGuiCol_Header] = ImVec4(color::Accent.x, color::Accent.y, color::Accent.z, 0.22f);
    c[ImGuiCol_HeaderHovered] = ImVec4(color::Accent.x, color::Accent.y, color::Accent.z, 0.32f);
    c[ImGuiCol_HeaderActive] = ImVec4(color::Accent.x, color::Accent.y, color::Accent.z, 0.42f);
    c[ImGuiCol_CheckMark] = color::Accent;
    c[ImGuiCol_SliderGrab] = color::Accent;
    c[ImGuiCol_SliderGrabActive] = color::AccentHover;
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.07f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, 0.12f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1, 1, 1, 0.2f);
    c[ImGuiCol_ScrollbarGrabActive] = ImVec4(1, 1, 1, 0.28f);
    c[ImGuiCol_PlotLines] = color::TextDim;
    c[ImGuiCol_TextSelectedBg] = ImVec4(color::Accent.x, color::Accent.y, color::Accent.z, 0.35f);
    c[ImGuiCol_NavCursor] = color::Accent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);

    s.ScaleAllSizes(dpiScale);
    s.FontSizeBase = size::Body;
    s.FontScaleDpi = dpiScale;
    ImGui::GetStyle() = s;
}

} // namespace pv::ui
