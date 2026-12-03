// PassViewCamera.dll: the DirectShow source filter that OBS, Discord, Teams... see as a
// webcam. It reads the frames PassView.exe writes to shared memory (Softcam protocol).
//
// Registration (see CameraRegistration.h for the PassView side):
//   DllInstall(TRUE,  L"user:<name>")    per-user, no administrator rights needed
//   DllInstall(TRUE,  L"machine:<name>") all users (administrator)
//   DllInstall(FALSE, L"user" | L"machine")
//   DllRegisterServer / DllUnregisterServer = machine scope with the default name
//   (so "regsvr32 PassViewCamera.dll" still works).

#include <baseclasses/streams.h>

#include <initguid.h>
#include <olectl.h>

#include <string>

#include <softcamcore/DShowSoftcam.h>

#include "vcam/CameraIds.h"

namespace {

const AMOVIESETUP_MEDIATYPE s_pinTypes[] = {{&MEDIATYPE_Video, &MEDIASUBTYPE_NULL}};

const AMOVIESETUP_PIN s_pins[] = {{
    const_cast<LPWSTR>(L"Capture"), // pin name
    FALSE,                          // rendered
    TRUE,                           // output
    FALSE,                          // can have none
    FALSE,                          // can have many
    &CLSID_NULL,                    // connects to filter
    nullptr,                        // connects to pin
    1,                              // number of media types
    s_pinTypes,
}};

const REGFILTER2 s_regFilter2 = {1, MERIT_DO_NOT_USE, 1, s_pins};

CUnknown* WINAPI CreateCameraInstance(LPUNKNOWN outer, HRESULT* hr)
{
    return softcam::Softcam::CreateInstance(outer, CLSID_PassViewCamera, hr);
}

std::wstring GuidString(const GUID& g)
{
    wchar_t buf[64]{};
    StringFromGUID2(g, buf, 64);
    return buf;
}

std::wstring ModulePath()
{
    wchar_t path[MAX_PATH * 2]{};
    GetModuleFileNameW(g_hInst, path, static_cast<DWORD>(std::size(path)));
    return path;
}

LONG SetString(HKEY root, const std::wstring& subkey, const wchar_t* name, const std::wstring& value)
{
    HKEY k = nullptr;
    LONG r = RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r;
}

// Every HKEY_CLASSES_ROOT access made by this process (including the in-process filter
// mapper) is redirected to `classes` while this object lives. That is how a per-user
// registration works without administrator rights.
class ClassesRootOverride {
public:
    explicit ClassesRootOverride(HKEY classes) { ok_ = RegOverridePredefKey(HKEY_CLASSES_ROOT, classes) == ERROR_SUCCESS; }
    ~ClassesRootOverride()
    {
        if (ok_) RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
    }
    bool ok() const { return ok_; }

private:
    bool ok_ = false;
};

HRESULT Register(bool machine, const std::wstring& name)
{
    HKEY classes = nullptr;
    LONG r = RegCreateKeyExW(machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, L"Software\\Classes", 0, nullptr, 0,
        KEY_ALL_ACCESS, nullptr, &classes, nullptr);
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);

    // 1. COM server: CLSID\{clsid}\InprocServer32 = this DLL.
    const std::wstring clsidKey = L"CLSID\\" + GuidString(CLSID_PassViewCamera);
    r = SetString(classes, clsidKey, nullptr, name);
    if (r == ERROR_SUCCESS) r = SetString(classes, clsidKey + L"\\InprocServer32", nullptr, ModulePath());
    if (r == ERROR_SUCCESS) r = SetString(classes, clsidKey + L"\\InprocServer32", L"ThreadingModel", L"Both");
    if (r != ERROR_SUCCESS) {
        RegCloseKey(classes);
        return HRESULT_FROM_WIN32(r);
    }

    // 2. Video capture category entry, written by the system filter mapper itself (it
    //    produces the binary FilterData and refreshes the device enumerator cache).
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED(hr);
    IFilterMapper2* mapper = nullptr;
    hr = CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER, IID_IFilterMapper2,
        reinterpret_cast<void**>(&mapper));
    if (SUCCEEDED(hr)) {
        ClassesRootOverride redirect(classes);
        if (!redirect.ok()) {
            hr = E_FAIL;
        } else {
            mapper->UnregisterFilter(&CLSID_VideoInputDeviceCategory, nullptr, CLSID_PassViewCamera);
            hr = mapper->RegisterFilter(CLSID_PassViewCamera, name.c_str(), nullptr, &CLSID_VideoInputDeviceCategory,
                nullptr, &s_regFilter2);
        }
        mapper->Release();
    }
    if (uninit) CoUninitialize();
    RegCloseKey(classes);
    return hr;
}

HRESULT Unregister(bool machine)
{
    HKEY classes = nullptr;
    LONG r = RegOpenKeyExW(machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, L"Software\\Classes", 0, KEY_ALL_ACCESS, &classes);
    if (r != ERROR_SUCCESS) return HRESULT_FROM_WIN32(r);

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED(hr);
    IFilterMapper2* mapper = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FilterMapper2, nullptr, CLSCTX_INPROC_SERVER, IID_IFilterMapper2,
            reinterpret_cast<void**>(&mapper)))) {
        ClassesRootOverride redirect(classes);
        if (redirect.ok()) mapper->UnregisterFilter(&CLSID_VideoInputDeviceCategory, nullptr, CLSID_PassViewCamera);
        mapper->Release();
    }
    if (uninit) CoUninitialize();

    // Belt and braces: remove whatever is left, whoever wrote it.
    const std::wstring cat = GuidString(CLSID_VideoInputDeviceCategory);
    const std::wstring clsid = GuidString(CLSID_PassViewCamera);
    RegDeleteTreeW(classes, (L"CLSID\\" + cat + L"\\Instance\\" + clsid).c_str());
    r = RegDeleteTreeW(classes, (L"CLSID\\" + clsid).c_str());
    RegCloseKey(classes);
    return (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND) ? S_OK : HRESULT_FROM_WIN32(r);
}

} // namespace

CFactoryTemplate g_Templates[] = {
    {L"PassView Camera", &CLSID_PassViewCamera, &CreateCameraInstance, nullptr, nullptr},
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);

STDAPI DllInstall(BOOL install, LPCWSTR cmdLine)
{
    std::wstring cmd = cmdLine ? cmdLine : L"user";
    std::wstring name = PASSVIEW_CAMERA_DEFAULT_NAME;
    if (const size_t colon = cmd.find(L':'); colon != std::wstring::npos) {
        if (colon + 1 < cmd.size()) name = cmd.substr(colon + 1);
        cmd.resize(colon);
    }
    const bool machine = _wcsicmp(cmd.c_str(), L"machine") == 0;
    if (!machine && _wcsicmp(cmd.c_str(), L"user") != 0) return E_INVALIDARG;
    if (name.empty() || name.size() > 120) return E_INVALIDARG;
    return install ? Register(machine, name) : Unregister(machine);
}

STDAPI DllRegisterServer() { return DllInstall(TRUE, L"machine"); }
STDAPI DllUnregisterServer() { return DllInstall(FALSE, L"machine"); }

extern "C" BOOL WINAPI DllEntryPoint(HINSTANCE, ULONG, LPVOID);

BOOL APIENTRY DllMain(HANDLE module, DWORD reason, LPVOID reserved)
{
    return DllEntryPoint(static_cast<HINSTANCE>(module), reason, reserved);
}
