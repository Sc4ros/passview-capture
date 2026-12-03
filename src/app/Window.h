#pragma once

#include <windows.h>

#include <functional>
#include <optional>

namespace pv {

// Main Win32 window: per-monitor DPI aware (manifest), dark title bar, and a
// borderless fullscreen that exactly covers the monitor so DWM can hand the
// swap chain straight to the display (Independent Flip = no compositor delay).
class Window {
public:
    using MessageHandler = std::function<std::optional<LRESULT>(HWND, UINT, WPARAM, LPARAM)>;

    bool Create(const wchar_t* title, int clientWidth, int clientHeight, MessageHandler handler);
    void Destroy();

    HWND Handle() const { return hwnd_; }
    bool IsFullscreen() const { return fullscreen_; }
    void SetFullscreen(bool on);
    void ToggleFullscreen() { SetFullscreen(!fullscreen_); }
    float DpiScale() const;
    void ClientSize(UINT& w, UINT& h) const;

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void ApplyDarkTitleBar();

    HWND hwnd_ = nullptr;
    MessageHandler handler_;
    bool fullscreen_ = false;
    WINDOWPLACEMENT savedPlacement_{sizeof(WINDOWPLACEMENT)};
    LONG_PTR savedStyle_ = 0;
};

} // namespace pv
