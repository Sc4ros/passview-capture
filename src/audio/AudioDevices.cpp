#include "audio/AudioDevices.h"

#include <initguid.h> // defines the DEVPKEY/PKEY constants used below in this file
#include <mmdeviceapi.h> // brings PROPERTYKEY (propsys.h)
#include <cfgmgr32.h>
#include <devpkey.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include "util/Strings.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

// {00000000-0000-0000-FFFF-FFFFFFFFFFFF}: "no container" (software and virtual devices).
bool IsNullContainer(const GUID& g)
{
    static const GUID kNone = {0x00000000, 0x0000, 0x0000, {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
    return g == kNone || g == GUID{};
}

std::optional<GUID> ContainerForInstance(const std::wstring& instanceId)
{
    DEVINST inst = 0;
    if (CM_Locate_DevNodeW(&inst, const_cast<DEVINSTID_W>(instanceId.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return std::nullopt;
    DEVPROPTYPE type = 0;
    GUID g{};
    ULONG size = sizeof(g);
    if (CM_Get_DevNode_PropertyW(inst, &DEVPKEY_Device_ContainerId, &type, reinterpret_cast<PBYTE>(&g), &size, 0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_GUID || IsNullContainer(g))
        return std::nullopt;
    return g;
}

} // namespace

std::vector<AudioDeviceInfo> EnumerateAudioDevices(bool capture)
{
    std::vector<AudioDeviceInfo> out;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return out;
    const EDataFlow flow = capture ? eCapture : eRender;
    std::wstring defaultId;
    ComPtr<IMMDevice> def;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(flow, eConsole, &def))) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(def->GetId(&id))) defaultId = id;
        CoTaskMemFree(id);
    }
    ComPtr<IMMDeviceCollection> col;
    if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col))) return out;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> d;
        if (FAILED(col->Item(i, &d))) continue;
        AudioDeviceInfo info;
        LPWSTR id = nullptr;
        if (FAILED(d->GetId(&id))) continue;
        info.id = id;
        CoTaskMemFree(id);
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) info.name = v.pwszVal;
            PropVariantClear(&v);
        }
        if (info.name.empty()) info.name = info.id;
        // The endpoint's devnode is SWD\MMDEVAPI\<endpoint id>.
        info.container = ContainerForInstance(L"SWD\\MMDEVAPI\\" + info.id);
        info.isDefault = info.id == defaultId;
        out.push_back(std::move(info));
    }
    return out;
}

std::optional<GUID> ContainerIdForVideoLink(const std::wstring& symbolicLink)
{
    if (symbolicLink.empty()) return std::nullopt;
    wchar_t instanceId[512]{};
    DEVPROPTYPE type = 0;
    ULONG size = sizeof(instanceId);
    if (CM_Get_Device_Interface_PropertyW(symbolicLink.c_str(), &DEVPKEY_Device_InstanceId, &type,
            reinterpret_cast<PBYTE>(instanceId), &size, 0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_STRING)
        return std::nullopt;
    return ContainerForInstance(instanceId);
}

const AudioDeviceInfo* FindCardAudioInput(const std::vector<AudioDeviceInfo>& inputs, const std::wstring& videoLink,
    const std::wstring& videoName)
{
    if (const auto container = ContainerIdForVideoLink(videoLink)) {
        for (const auto& d : inputs)
            if (d.container && *d.container == *container) return &d;
    }
    // Fallback: "Interface audionumérique (UGREEN 25854)" contains "UGREEN 25854".
    if (!videoName.empty()) {
        for (const auto& d : inputs)
            if (ContainsI(d.name, videoName)) return &d;
    }
    return nullptr;
}

} // namespace pv
