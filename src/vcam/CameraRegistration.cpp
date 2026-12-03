#include "vcam/CameraRegistration.h"

#include <shellapi.h>
#include <shlobj.h>

#include <format>
#include <system_error>

#include "util/HResult.h"
#include "util/Log.h"
#include "util/Strings.h"
#include "vcam/CameraIds.h"

namespace pv {
namespace fs = std::filesystem;
namespace {

constexpr wchar_t kVideoInputCategory[] = L"{860BB310-5D01-11D0-BD3B-00A0C911CE86}";

std::wstring ReadString(HKEY root, const std::wstring& subkey, const wchar_t* value)
{
    wchar_t buf[1024]{};
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, subkey.c_str(), value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
    return buf;
}

fs::path KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR p = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

fs::path ExePath()
{
    wchar_t path[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return path;
}

fs::path CameraRoot(bool machine)
{
    return KnownFolder(machine ? FOLDERID_ProgramFiles : FOLDERID_LocalAppData) / L"PassView" / L"camera";
}

// Versioned folder: a new PassView never has to overwrite a DLL that OBS keeps loaded.
fs::path CameraTarget(bool machine) { return CameraRoot(machine) / Wide(PASSVIEW_VERSION) / PASSVIEW_CAMERA_DLL_NAME; }

void ReadScope(HKEY root, bool& installed, std::wstring& name, fs::path& dll, bool& present)
{
    const std::wstring instance = std::wstring(L"Software\\Classes\\CLSID\\") + kVideoInputCategory + L"\\Instance\\" +
                                  PASSVIEW_CAMERA_CLSID_STRING;
    name = ReadString(root, instance, L"FriendlyName");
    installed = !name.empty();
    dll = ReadString(root, std::wstring(L"Software\\Classes\\CLSID\\") + PASSVIEW_CAMERA_CLSID_STRING + L"\\InprocServer32", nullptr);
    std::error_code ec;
    present = !dll.empty() && fs::exists(dll, ec);
}

using DllInstallFn = HRESULT(STDAPICALLTYPE*)(BOOL, LPCWSTR);

HRESULT CallDllInstall(const fs::path& dll, bool install, const std::wstring& arg)
{
    HMODULE m = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) return HRESULT_FROM_WIN32(GetLastError());
    HRESULT hr = E_NOINTERFACE;
    if (auto fn = reinterpret_cast<DllInstallFn>(GetProcAddress(m, "DllInstall"))) hr = fn(install ? TRUE : FALSE, arg.c_str());
    FreeLibrary(m);
    return hr;
}

void RemoveOtherVersions(bool machine, const fs::path& keep)
{
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(CameraRoot(machine), ec)) {
        if (!keep.empty() && e.path() == keep.parent_path()) continue;
        fs::remove_all(e.path(), ec); // a copy still loaded by OBS stays until next time
    }
}

} // namespace

CameraInstallInfo QueryCameraInstall()
{
    CameraInstallInfo i;
    ReadScope(HKEY_CURRENT_USER, i.user, i.userName, i.userDll, i.userDllPresent);
    ReadScope(HKEY_LOCAL_MACHINE, i.machine, i.machineName, i.machineDll, i.machineDllPresent);
    return i;
}

fs::path BundledCameraDll() { return ExePath().parent_path() / PASSVIEW_CAMERA_DLL_NAME; }

bool UserCameraIsCurrent(const CameraInstallInfo& info)
{
    std::error_code ec;
    return info.user && info.userDllPresent && fs::equivalent(info.userDll, CameraTarget(false), ec);
}

int ExecuteCameraCommand(bool install, bool machine, const std::wstring& name)
{
    const wchar_t* scope = machine ? L"machine" : L"user";
    HRESULT hr = S_OK;
    std::error_code ec;
    if (install) {
        const fs::path src = BundledCameraDll();
        const fs::path dst = CameraTarget(machine);
        if (!fs::exists(src, ec)) {
            log::Error("Caméra virtuelle: {} introuvable", Utf8(src.wstring()));
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        fs::create_directories(dst.parent_path(), ec);
        if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            const DWORD err = GetLastError();
            // Locked by an app that has the camera open: fine if it is the same file.
            if (!(fs::exists(dst, ec) && fs::file_size(dst, ec) == fs::file_size(src, ec))) {
                log::Error("Caméra virtuelle: copie vers {} impossible ({})", Utf8(dst.wstring()), err);
                return HRESULT_FROM_WIN32(err);
            }
        }
        const std::wstring arg = std::wstring(scope) + L":" + (name.empty() ? PASSVIEW_CAMERA_DEFAULT_NAME : name);
        hr = CallDllInstall(dst, true, arg);
        log::Info("Caméra virtuelle: installation ({}) « {} » -> {}", Utf8(scope), Utf8(name), HrToString(hr));
        if (SUCCEEDED(hr)) RemoveOtherVersions(machine, dst);
    } else {
        CameraInstallInfo info = QueryCameraInstall();
        fs::path dll = machine ? info.machineDll : info.userDll;
        if (dll.empty() || !fs::exists(dll, ec)) dll = BundledCameraDll();
        hr = CallDllInstall(dll, false, scope);
        log::Info("Caméra virtuelle: désinstallation ({}) -> {}", Utf8(scope), HrToString(hr));
        if (SUCCEEDED(hr)) RemoveOtherVersions(machine, {});
    }
    return static_cast<int>(hr);
}

HRESULT RunCameraHelper(bool install, bool machine, const std::wstring& name)
{
    const fs::path exe = ExePath();
    std::wstring params = std::format(L"{} {}", install ? L"--camera-install" : L"--camera-uninstall", machine ? L"machine" : L"user");
    if (install) {
        std::wstring safe = name;
        std::erase(safe, L'"');
        params += L" \"" + safe + L"\"";
    }
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    sei.lpVerb = machine ? L"runas" : L"open";
    sei.lpFile = exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        const DWORD err = GetLastError();
        return HRESULT_FROM_WIN32(err);
    }
    if (!sei.hProcess) return E_FAIL;
    WaitForSingleObject(sei.hProcess, 60000);
    DWORD code = static_cast<DWORD>(E_FAIL);
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return static_cast<HRESULT>(code);
}

std::string DescribeCameraResult(HRESULT hr)
{
    if (SUCCEEDED(hr)) return {};
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return "Installation annulée (autorisation administrateur refusée).";
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
        return "PassViewCamera.dll est introuvable à côté de PassView.exe. Réinstalle PassView depuis le zip complet.";
    if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED))
        return "Accès refusé par Windows (antivirus ou droits insuffisants).";
    return "Échec de l'opération : " + HrToString(hr);
}

} // namespace pv
