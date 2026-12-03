#pragma once

#include <windows.h>

#include <filesystem>
#include <string>

namespace pv {

// Where the virtual camera is registered. "user" needs no administrator rights and is
// what PassView does by default; "machine" (all accounts) goes through a UAC prompt.
struct CameraInstallInfo {
    bool user = false;
    bool machine = false;
    std::wstring userName, machineName;
    std::filesystem::path userDll, machineDll;
    bool userDllPresent = false, machineDllPresent = false;

    bool Installed() const { return (user && userDllPresent) || (machine && machineDllPresent); }
    std::wstring Name() const { return user ? userName : machineName; }
};

CameraInstallInfo QueryCameraInstall();

// PassViewCamera.dll shipped next to PassView.exe.
std::filesystem::path BundledCameraDll();

// True when the per-user registration points at this version's copy of the DLL.
bool UserCameraIsCurrent(const CameraInstallInfo& info);

// Runs inside the helper process (PassView.exe --camera-install/--camera-uninstall).
// Returns the process exit code: 0 on success, otherwise an HRESULT.
int ExecuteCameraCommand(bool install, bool machine, const std::wstring& name);

// Starts the helper process and waits for it (call from a worker thread). Machine scope
// asks for elevation. Returns its exit code, or HRESULT_FROM_WIN32(ERROR_CANCELLED) if
// the user declined the UAC prompt.
HRESULT RunCameraHelper(bool install, bool machine, const std::wstring& name);

std::string DescribeCameraResult(HRESULT hr);

} // namespace pv
