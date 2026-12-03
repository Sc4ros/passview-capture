#include "app/App.h"

#include <avrt.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <mfapi.h>
#include <shellapi.h>

#include <filesystem>
#include <format>

#include "ui/StatusScreen.h"
#include "util/HResult.h"
#include "util/Strings.h"
#include "util/Threading.h"
#include "util/Time.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace pv {
namespace {

constexpr UINT_PTR kSizeMoveTimer = 1;
// Without video, the UI is redrawn at ~60 Hz. With video, only when a frame arrives.
constexpr double kIdleRedrawMs = 16.0;
// If frames stop while "streaming", still refresh the UI this often.
constexpr double kStallRedrawMs = 100.0;

ImGuiStyle MakeBaseStyle()
{
    ImGuiStyle s;
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 12.0f;
    s.FrameRounding = 8.0f;
    s.GrabRounding = 8.0f;
    s.WindowBorderSize = 0.0f;
    s.FramePadding = ImVec2(12, 7);
    s.ItemSpacing = ImVec2(10, 7);
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.059f, 0.067f, 0.090f, 0.94f); // #0F1117
    c[ImGuiCol_Button] = ImVec4(0.486f, 0.361f, 1.0f, 0.75f);     // #7C5CFF
    c[ImGuiCol_ButtonHovered] = ImVec4(0.56f, 0.45f, 1.0f, 1.0f);
    c[ImGuiCol_ButtonActive] = ImVec4(0.42f, 0.30f, 0.92f, 1.0f);
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.08f);
    c[ImGuiCol_PlotLines] = ImVec4(0.62f, 0.65f, 0.72f, 1.0f);
    c[ImGuiCol_FrameBg] = ImVec4(1, 1, 1, 0.05f);
    return s;
}

} // namespace

int App::Run(const AppOptions& options)
{
    options_ = options;
    vsync_ = options.vsync;
    showStats_ = options.showStats || options.runSeconds > 0;

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        log::Error("MFStartup: {}", HrToString(hr));
        MessageBoxW(nullptr,
            L"Media Foundation n'est pas disponible sur ce Windows.\n\nSur les éditions « N » de Windows, installe le "
            L"Media Feature Pack (Paramètres > Applications > Fonctionnalités facultatives).",
            L"PassView", MB_ICONERROR);
        return 1;
    }
    // Media Foundation's internal work queues (where capture callbacks run) get MMCSS "Capture" priority.
    DWORD mmcssTask = 0;
    PV_LOG_IF_FAILED(MFRegisterPlatformWithMMCSS(L"Capture", &mmcssTask, 0));
    DisablePowerThrottling();
    // The UI/render thread: MMCSS "Games", high priority.
    MmcssScope mmcss(L"Games", AVRT_PRIORITY_HIGH);

    if (!window_.Create(L"PassView", 1280, 720, [this](HWND h, UINT m, WPARAM w, LPARAM l) { return OnMessage(h, m, w, l); })) {
        MessageBoxW(nullptr, L"Impossible de créer la fenêtre PassView.", L"PassView", MB_ICONERROR);
        return 1;
    }
    dpiScale_ = window_.DpiScale();
    if (!InitGraphics()) {
        const std::wstring msg = L"Impossible d'initialiser Direct3D 11.\n\nMets à jour le pilote de ta carte "
                                 L"graphique puis relance PassView.\n\nDétails dans :\n" +
                                 log::LogFilePath().wstring();
        MessageBoxW(window_.Handle(), msg.c_str(), L"PassView", MB_ICONERROR);
        return 1;
    }
    if (options.fullscreen) window_.SetFullscreen(true);

    pipeline_.Start(options.pipeline);

    const int64_t start = time::Now();
    const HANDLE frameEvent = pipeline_.FrameReadyEvent();
    bool running = true;
    while (running) {
        const PipelineState state = pipeline_.Status().state;
        const DWORD timeout = state == PipelineState::Streaming ? static_cast<DWORD>(kStallRedrawMs) : static_cast<DWORD>(kIdleRedrawMs);
        // Wakes up the instant a frame is ready OR a window message arrives: no fixed-rate loop.
        MsgWaitForMultipleObjectsEx(1, &frameEvent, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!running) break;

        Tick(false);

        if (options.runSeconds > 0 && time::ToMs(time::Now() - start) >= options.runSeconds * 1000.0) {
            LogSummary();
            ExportCsv();
            window_.Destroy();
        }
    }

    pipeline_.Stop();
    ShutdownGraphics();
    MFUnregisterPlatformFromMMCSS();
    MFShutdown();
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}

bool App::InitGraphics()
{
    if (FAILED(renderer_.Init(window_.Handle()))) return false;
    InitImGui();
    return true;
}

void App::ShutdownGraphics()
{
    if (imguiReady_) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        imguiReady_ = false;
    }
    renderer_.Shutdown();
}

void App::InitImGui()
{
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // settings live in PassView's own JSON (step 5)
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

    // Step 1 uses Segoe UI (always present on Windows). Step 2 embeds Inter + icons.
    wchar_t winDir[MAX_PATH]{};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const std::string font = Utf8(std::wstring(winDir) + L"\\Fonts\\segoeui.ttf");
    if (std::filesystem::exists(Wide(font))) io.Fonts->AddFontFromFileTTF(font.c_str(), 17.0f);
    else io.Fonts->AddFontDefault();

    ImGui_ImplWin32_Init(window_.Handle());
    ImGui_ImplDX11_Init(renderer_.Device(), renderer_.Context());
    imguiReady_ = true;
    ApplyDpi(dpiScale_);
}

void App::ApplyDpi(float scale)
{
    dpiScale_ = scale;
    ImGuiStyle& style = ImGui::GetStyle();
    style = MakeBaseStyle();
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
}

std::optional<LRESULT> App::OnMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (imguiReady_ && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;

    switch (msg) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) resizePending_ = true;
        return std::nullopt;
    case WM_ENTERSIZEMOVE:
        // Windows runs a modal loop while the window is dragged: keep the video alive with a timer.
        inSizeMove_ = true;
        SetTimer(hwnd, kSizeMoveTimer, 1, nullptr);
        return 0;
    case WM_EXITSIZEMOVE:
        inSizeMove_ = false;
        KillTimer(hwnd, kSizeMoveTimer);
        return 0;
    case WM_TIMER:
        if (wp == kSizeMoveTimer) {
            Tick(false);
            return 0;
        }
        return std::nullopt;
    case WM_DPICHANGED:
        if (imguiReady_) ApplyDpi(static_cast<float>(HIWORD(wp)) / 96.0f);
        return std::nullopt; // Window resizes itself to the suggested rect
    case WM_LBUTTONDBLCLK:
        if (!imguiReady_ || !ImGui::GetIO().WantCaptureMouse) window_.ToggleFullscreen();
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29))) { // Alt+Entrée
            window_.ToggleFullscreen();
            return 0;
        }
        return std::nullopt;
    case WM_KEYDOWN:
        if (lp & (1 << 30)) return 0; // ignore auto-repeat
        switch (wp) {
        case VK_F3: showStats_ = !showStats_; return 0;
        case VK_F11: window_.ToggleFullscreen(); return 0;
        case VK_ESCAPE: window_.SetFullscreen(false); return 0;
        case 'V':
            vsync_ = !vsync_;
            log::Info("VSync: {}", vsync_ ? "ON" : "OFF");
            stats_.Reset();
            return 0;
        default: return std::nullopt;
        }
    default: return std::nullopt;
    }
}

void App::Tick(bool force)
{
    if (!imguiReady_) return;

    // 1. Newest frame only (anything older was already dropped upstream).
    std::optional<RawFrame> raw = pipeline_.TakeRawFrame();
    const YuvFrame* yuv = raw ? nullptr : pipeline_.AcquireDecodedFrame();
    const bool newFrame = raw.has_value() || yuv != nullptr;

    const PipelineStatus status = pipeline_.Status();
    const bool streaming = status.state == PipelineState::Streaming;
    const int64_t now = time::Now();
    const double sinceRender = time::ToMs(now - lastRenderQpc_);
    if (!newFrame && !force && !resizePending_) {
        if (streaming && sinceRender < kStallRedrawMs) return;
        if (!streaming && sinceRender < kIdleRedrawMs - 1.0) return;
    }

    // 2. Make sure DXGI has a free slot (returns immediately unless VSync is on).
    renderer_.WaitForFrameSlot(100);

    if (resizePending_) {
        UINT w = 0, h = 0;
        window_.ClientSize(w, h);
        PV_LOG_IF_FAILED(renderer_.Resize(w, h));
        resizePending_ = false;
    }

    // 3. Upload + YUV→RGB on the GPU.
    FrameTiming ft;
    bool submitted = false;
    if (newFrame) {
        ft.seq = raw ? raw->seq : yuv->seq;
        ft.tArrival = raw ? raw->tArrival : yuv->tArrival;
        ft.tDevice = raw ? raw->tDevice : yuv->tDevice;
        ft.tDecoded = yuv ? yuv->tDecoded : 0;
        renderer_.BeginGpuTimer(ft.seq);
        submitted = raw ? renderer_.SubmitRaw(*raw) : renderer_.SubmitYuv(*yuv);
        raw.reset(); // hand the buffer back to Media Foundation right away
        ft.tUploaded = time::Now();
        if (submitted) lastFrameQpc_ = ft.tUploaded;
    }
    if (!streaming && renderer_.HasFrame() && time::ToMs(now - lastFrameQpc_) > 500.0) renderer_.DropFrame();

    // 4. Draw video, then UI on top.
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    const bool videoVisible = renderer_.HasFrame();
    renderer_.BeginFrame(videoVisible);
    renderer_.DrawVideo(ScaleMode::KeepAspect);

    if (!videoVisible) ui::DrawStatusScreen(status);
    if (showStats_) {
        ui::OverlayInputs in;
        in.stats = &stats_;
        in.status = &status;
        in.capturedFrames = pipeline_.CapturedFrames();
        in.presentedFrames = presentedFrames_;
        in.droppedFrames = pipeline_.DroppedFrames();
        in.corruptFrames = pipeline_.CorruptFrames();
        in.vsync = vsync_;
        in.tearingSupported = renderer_.TearingSupported();
        in.fullscreen = window_.IsFullscreen();
        in.gpuName = renderer_.AdapterName();
        overlay_.Draw(in);
        if (overlay_.ConsumeExportRequest()) ExportCsv();
        if (overlay_.ConsumeResetRequest()) stats_.Reset();
    }

    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    renderer_.EndFrame();

    // 5. Present immediately (tearing allowed when VSync is off).
    const HRESULT hr = renderer_.Present(vsync_);
    ft.tPresented = time::Now();
    lastRenderQpc_ = ft.tPresented;
    if (newFrame && submitted) {
        stats_.Add(ft);
        ++presentedFrames_;
    }

    uint64_t gpuSeq = 0;
    float gpuMs = 0;
    while (renderer_.PollGpuTime(gpuSeq, gpuMs)) stats_.SetGpuTime(gpuSeq, gpuMs);

    if (Renderer::IsDeviceLost(hr)) {
        log::Error("GPU perdu (pilote réinitialisé ?) : recréation du rendu");
        ShutdownGraphics();
        if (!InitGraphics()) {
            MessageBoxW(window_.Handle(), L"Le GPU ne répond plus. Redémarre PassView.", L"PassView", MB_ICONERROR);
            window_.Destroy();
        }
    }
}

void App::ExportCsv()
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    const auto file = log::AppDataDir() / L"mesures" /
                      std::format(L"latence-{:04}{:02}{:02}-{:02}{:02}{:02}.csv", st.wYear, st.wMonth, st.wDay, st.wHour,
                          st.wMinute, st.wSecond);
    if (stats_.ExportCsv(file)) {
        log::Info("Mesures exportées: {}", Utf8(file.wstring()));
        overlay_.SetExportResult("Exporté : " + Utf8(file.filename().wstring()));
        if (options_.runSeconds <= 0) {
            ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + file.wstring() + L"\"").c_str(), nullptr,
                SW_SHOWNORMAL);
        }
    } else {
        overlay_.SetExportResult("Échec de l'export (voir le log)");
        log::Error("Impossible d'écrire {}", Utf8(file.wstring()));
    }
}

void App::LogSummary()
{
    const size_t n = stats_.Count();
    const PipelineStatus s = pipeline_.Status();
    auto fmt = [](const StatSummary& x) { return std::format("moy {:.3f} ms | p99 {:.3f} ms | max {:.3f} ms", x.avg, x.p99, x.max); };
    log::Info("=== Résumé de mesure ({} images affichées) ===", n);
    log::Info("Carte: {} | mode: {} | décodeur: {} | état: {}", Utf8(s.deviceName), s.mode.Describe(), s.decoder, ToString(s.state));
    log::Info("Capturées: {} | perdues: {} | illisibles: {} | VSync: {} | tearing: {}", pipeline_.CapturedFrames(),
        pipeline_.DroppedFrames(), pipeline_.CorruptFrames(), vsync_ ? "ON" : "OFF", renderer_.TearingSupported() ? "oui" : "non");
    log::Info("Arrivée -> Present : {}", fmt(stats_.ArrivalToPresent(n)));
    log::Info("Arrivée -> décodé  : {}", fmt(stats_.ArrivalToDecoded(n)));
    log::Info("Décodé -> Present  : {}", fmt(stats_.DecodedToPresent(n)));
    log::Info("GPU                : {}", fmt(stats_.Gpu(n)));
    log::Info("Carte -> arrivée   : {}  (horodatage de la carte, transfert USB inclus)", fmt(stats_.DeviceToArrival(n)));
    log::Info("Intervalle         : {}", fmt(stats_.PresentInterval(n)));
}

} // namespace pv
