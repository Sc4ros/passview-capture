#include "capture/UsbLink.h"

#include <windows.h>
#include <winioctl.h> // CTL_CODE, used by usbioctl.h
// Order matters: initguid defines GUID_DEVINTERFACE_USB_HUB and the device property keys in this file.
#include <initguid.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <usbiodef.h>
#include <usbioctl.h>

#include <vector>

#pragma comment(lib, "cfgmgr32.lib")

namespace pv {

namespace {

std::wstring DeviceId(DEVINST inst)
{
    wchar_t id[MAX_DEVICE_ID_LEN + 1]{};
    if (CM_Get_Device_IDW(inst, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) return {};
    return id;
}

// Path of the hub interface of this device instance, empty if it is not a USB hub.
std::wstring HubPath(const std::wstring& instanceId)
{
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, const_cast<GUID*>(&GUID_DEVINTERFACE_USB_HUB),
            const_cast<wchar_t*>(instanceId.c_str()), CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || len <= 1) {
        return {};
    }
    std::vector<wchar_t> list(len);
    if (CM_Get_Device_Interface_ListW(const_cast<GUID*>(&GUID_DEVINTERFACE_USB_HUB), const_cast<wchar_t*>(instanceId.c_str()),
            list.data(), len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) {
        return {};
    }
    return list.data(); // first path of the multi-string
}

UsbSpeed AskHub(const std::wstring& hubPath, ULONG port)
{
    HANDLE hub = CreateFileW(hubPath.c_str(), GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hub == INVALID_HANDLE_VALUE) return UsbSpeed::Unknown;
    UsbSpeed speed = UsbSpeed::Unknown;

    // V2 (Windows 8+) says whether the device works at SuperSpeed.
    USB_NODE_CONNECTION_INFORMATION_EX_V2 v2{};
    v2.ConnectionIndex = port;
    v2.Length = sizeof v2;
    v2.SupportedUsbProtocols.Usb110 = 1;
    v2.SupportedUsbProtocols.Usb200 = 1;
    v2.SupportedUsbProtocols.Usb300 = 1;
    DWORD got = 0;
    if (DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2, &v2, sizeof v2, &v2, sizeof v2, &got, nullptr) &&
        (v2.Flags.DeviceIsOperatingAtSuperSpeedOrHigher || v2.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher)) {
        speed = UsbSpeed::Super;
    }
    if (speed == UsbSpeed::Unknown) {
        // The connection information plus room for the pipes that follow it.
        std::vector<BYTE> buf(sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 32 * sizeof(USB_PIPE_INFO));
        auto* info = reinterpret_cast<USB_NODE_CONNECTION_INFORMATION_EX*>(buf.data());
        info->ConnectionIndex = port;
        if (DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX, info, static_cast<DWORD>(buf.size()), info,
                static_cast<DWORD>(buf.size()), &got, nullptr) &&
            info->ConnectionStatus == DeviceConnected) {
            switch (info->Speed) {
            case UsbLowSpeed: speed = UsbSpeed::Low; break;
            case UsbFullSpeed: speed = UsbSpeed::Full; break;
            case UsbHighSpeed: speed = UsbSpeed::High; break;
            default: speed = info->Speed >= UsbSuperSpeed ? UsbSpeed::Super : UsbSpeed::Unknown; break;
            }
        }
    }
    CloseHandle(hub);
    return speed;
}

} // namespace

UsbSpeed QueryUsbSpeed(const std::wstring& symbolicLink)
{
    // Interface (\\?\usb#vid_...#{guid}) → its device instance (e.g. USB\VID_xxxx&PID_xxxx&MI_00\...).
    wchar_t instanceId[MAX_DEVICE_ID_LEN + 1]{};
    ULONG size = sizeof instanceId;
    DEVPROPTYPE type = 0;
    if (CM_Get_Device_Interface_PropertyW(symbolicLink.c_str(), &DEVPKEY_Device_InstanceId, &type,
            reinterpret_cast<PBYTE>(instanceId), &size, 0) != CR_SUCCESS || type != DEVPROP_TYPE_STRING) {
        return UsbSpeed::Unknown;
    }
    DEVINST node = 0;
    if (CM_Locate_DevNodeW(&node, instanceId, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return UsbSpeed::Unknown;

    // Up the tree (camera function → composite device → hub) until the parent is a USB hub: the node
    // below it is the device on the hub's port, its address is the port number.
    for (int depth = 0; depth < 6; ++depth) {
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS) break;
        const std::wstring hub = HubPath(DeviceId(parent));
        if (!hub.empty()) {
            ULONG port = 0;
            ULONG len = sizeof port;
            DEVPROPTYPE t = 0;
            if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_Address, &t, reinterpret_cast<PBYTE>(&port), &len, 0) !=
                    CR_SUCCESS || t != DEVPROP_TYPE_UINT32 || port == 0) {
                return UsbSpeed::Unknown;
            }
            return AskHub(hub, port);
        }
        node = parent;
    }
    return UsbSpeed::Unknown;
}

const char* ToString(UsbSpeed s)
{
    switch (s) {
    case UsbSpeed::Low: return "USB 1.0";
    case UsbSpeed::Full: return "USB 1.1";
    case UsbSpeed::High: return "USB 2.0";
    case UsbSpeed::Super: return "USB 3";
    default: return "inconnue";
    }
}

} // namespace pv
