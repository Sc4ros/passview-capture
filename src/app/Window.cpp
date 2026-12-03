#include "app/Window.h"

#include <dwmapi.h>

#include <cstdint>

#include "app/resource.h"
#include "util/Log.h"

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif

namespace pv {
namespace {
constexpr wchar_t kClassName[] = L"PassViewMainWindow";
}

bool Window::Create(const wchar_t* title, int clientWidth, int clientHeight, MessageHandler handler)
{
    handler_ = std::move(handler);
    HINSTANCE inst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS; // double-click = fullscreen
    wc.lpfnWndProc = &Window::StaticWndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_PASSVIEW));
    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(IDI_PASSVIEW), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr; // no GDI erase: avoids white flashes, D3D paints everything
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        log::Error("RegisterClassExW a échoué: {}", GetLastError());
        return false;
    }

    // Size the client area for the DPI of the primary monitor, centered.
    const POINT origin{0, 0};
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    const UINT dpi = GetDpiForSystem();
    const float scale = static_cast<float>(dpi) / 96.0f;
    RECT rc{0, 0, static_cast<LONG>(clientWidth * scale), static_cast<LONG>(clientHeight * scale)};
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

    hwnd_ = CreateWindowExW(0, kClassName, title, WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, inst, this);
    if (!hwnd_) {
        log::Error("CreateWindowExW a échoué: {}", GetLastError());
        return false;
    }
    ApplyDarkTitleBar();
    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    return true;
}

void Window::Destroy()
{
    if (hwnd_) DestroyWindow(hwnd_);
    hwnd_ = nullptr;
}

void Window::ApplyDarkTitleBar()
{
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const COLORREF caption = RGB(0x0F, 0x11, 0x17); // Windows 11 only; ignored elsewhere
    DwmSetWindowAttribute(hwnd_, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
}

float Window::DpiScale() const { return hwnd_ ? static_cast<float>(GetDpiForWindow(hwnd_)) / 96.0f : 1.0f; }

void Window::RestorePlacement(int x, int y, int w, int h, bool maximized)
{
    if (!hwnd_ || w < 200 || h < 150 || x == INT32_MIN) return;
    RECT r{x, y, x + w, y + h};
    if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) return; // that monitor is gone: keep the centered default
    WINDOWPLACEMENT wp{sizeof(wp)};
    GetWindowPlacement(hwnd_, &wp);
    wp.rcNormalPosition = r;
    wp.showCmd = maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    SetWindowPlacement(hwnd_, &wp);
}

void Window::NormalPlacement(int& x, int& y, int& w, int& h, bool& maximized) const
{
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (fullscreen_) wp = savedPlacement_;
    else GetWindowPlacement(hwnd_, &wp);
    const RECT& r = wp.rcNormalPosition;
    x = r.left;
    y = r.top;
    w = r.right - r.left;
    h = r.bottom - r.top;
    maximized = wp.showCmd == SW_SHOWMAXIMIZED;
}

void Window::ClientSize(UINT& w, UINT& h) const
{
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    w = static_cast<UINT>(rc.right - rc.left);
    h = static_cast<UINT>(rc.bottom - rc.top);
}

void Window::SetFullscreen(bool on)
{
    if (on == fullscreen_ || !hwnd_) return;
    if (on) {
        savedPlacement_.length = sizeof(savedPlacement_);
        GetWindowPlacement(hwnd_, &savedPlacement_);
        savedStyle_ = GetWindowLongPtrW(hwnd_, GWL_STYLE);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        // Plain WS_POPUP covering the whole monitor: DWM promotes it to Independent Flip.
        SetWindowLongPtrW(hwnd_, GWL_STYLE, (savedStyle_ & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrW(hwnd_, GWL_STYLE, savedStyle_ ? savedStyle_ : WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(hwnd_, &savedPlacement_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    fullscreen_ = on;
    log::Info("Plein écran: {}", on ? "oui" : "non");
}

void Window::RefitFullscreen()
{
    if (!fullscreen_ || !hwnd_) return;
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
    SetWindowPos(hwnd_, nullptr, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
        mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
}

LRESULT CALLBACK Window::StaticWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Window* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->WndProc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT Window::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (handler_) {
        if (auto r = handler_(hwnd, msg, wp, lp)) return *r;
    }
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        const float s = DpiScale();
        mmi->ptMinTrackSize.x = static_cast<LONG>(480 * s);
        mmi->ptMinTrackSize.y = static_cast<LONG>(300 * s);
        return 0;
    }
    case WM_DPICHANGED: {
        if (!fullscreen_) {
            const RECT* r = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace pv
