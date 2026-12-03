// PassView - zero-latency capture card viewer & virtual camera for Windows.
// MIT License.

#include <windows.h>
#include <mfapi.h>
#include <objbase.h>

#include <algorithm>
#include <format>

#include "app/App.h"
#include "app/CommandLine.h"
#include "capture/DeviceEnum.h"
#include "util/HResult.h"
#include "util/Log.h"
#include "util/Strings.h"
#include "vcam/CameraRegistration.h"

namespace {

std::wstring OsVersion()
{
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{sizeof(v)};
    if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))) fn(&v);
    return std::format(L"{}.{}.{}", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
}

int ListModes()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);

    std::wstring out = L"PassView - cartes de capture détectées\n\n";
    std::vector<pv::CaptureDeviceInfo> devices;
    pv::EnumerateVideoDevices(devices);
    if (devices.empty()) out += L"Aucun périphérique vidéo trouvé.\n";

    for (const auto& d : devices) {
        out += std::format(L"■ {}{}\n  {}\n", d.name, pv::LooksLikeVirtualCamera(d) ? L"  (caméra virtuelle / logicielle, ignorée en auto)" : L"",
            d.symbolicLink);
        std::vector<pv::VideoMode> modes;
        const HRESULT hr = pv::EnumerateModes(d.symbolicLink, modes);
        if (FAILED(hr)) {
            out += pv::Wide(std::format("  impossible de lire les modes : {}\n\n", pv::HrToString(hr)));
            continue;
        }
        std::sort(modes.begin(), modes.end(), [](const pv::VideoMode& a, const pv::VideoMode& b) {
            if (a.width * a.height != b.width * b.height) return a.width * a.height > b.width * b.height;
            if (a.Fps() != b.Fps()) return a.Fps() > b.Fps();
            return pv::FormatPreference(a.format) < pv::FormatPreference(b.format);
        });
        const auto best = pv::PickBestMode(modes);
        for (size_t i = 0; i < modes.size(); ++i) {
            const bool isBest = best && *best == i;
            out += pv::Wide(std::format("  {} {}{}\n", isBest ? "★" : " ", modes[i].Describe(),
                modes[i].Supported() ? "" : "  (format non pris en charge)"));
        }
        out += L"\n";
    }
    out += L"★ = mode choisi automatiquement par PassView\n";

    pv::log::Info("--list-modes:\n{}", pv::Utf8(out));
    const auto file = pv::log::AppDataDir() / L"modes.txt";
    if (FILE* f = _wfopen(file.c_str(), L"wb")) {
        const std::string u = pv::Utf8(out);
        fwrite(u.data(), 1, u.size(), f);
        fclose(f);
    }
    if (!pv::WriteToParentConsole(out + L"\n(copie dans " + file.wstring() + L")\n")) {
        MessageBoxW(nullptr, out.c_str(), L"PassView - modes", MB_ICONINFORMATION);
    }
    MFShutdown();
    CoUninitialize();
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    pv::log::Init();
    pv::log::Info("PassView {} démarre | Windows {} | ligne de commande: {}", PASSVIEW_VERSION, pv::Utf8(OsVersion()),
        pv::Utf8(GetCommandLineW()));

    const pv::AppOptions options = pv::ParseCommandLine();
    if (!options.error.empty() || options.showHelp) {
        const std::wstring text = (options.error.empty() ? L"" : pv::Wide(options.error) + L"\n\n") + pv::HelpText();
        if (!pv::WriteToParentConsole(text)) MessageBoxW(nullptr, text.c_str(), L"PassView", MB_ICONINFORMATION);
        return options.error.empty() ? 0 : 2;
    }

    int rc = 0;
    if (options.cameraCommand != pv::AppOptions::CameraCommand::None) {
        rc = pv::ExecuteCameraCommand(options.cameraCommand == pv::AppOptions::CameraCommand::Install, options.cameraMachine,
            options.cameraName);
    } else if (options.listModes) {
        rc = ListModes();
    } else {
        pv::App app;
        rc = app.Run(options);
    }
    pv::log::Info("PassView quitte (code {})", rc);
    pv::log::Shutdown();
    return rc;
}
