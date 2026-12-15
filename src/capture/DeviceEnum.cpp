#include "capture/DeviceEnum.h"

#include <mfapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>

#include "capture/UsbLink.h"
#include "util/HResult.h"
#include "util/Strings.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

PixelFormat FormatFromSubtype(const GUID& g)
{
    if (g == MFVideoFormat_NV12) return PixelFormat::NV12;
    if (g == MFVideoFormat_YUY2) return PixelFormat::YUY2;
    if (g == MFVideoFormat_MJPG) return PixelFormat::MJPEG;
    return PixelFormat::Unknown;
}

std::wstring GetString(IMFActivate* a, const GUID& key)
{
    wchar_t* value = nullptr;
    UINT32 len = 0;
    std::wstring out;
    if (SUCCEEDED(a->GetAllocatedString(key, &value, &len)) && value) out.assign(value, len);
    CoTaskMemFree(value);
    return out;
}

} // namespace

HRESULT EnumerateVideoDevices(std::vector<CaptureDeviceInfo>& out)
{
    out.clear();
    ComPtr<IMFAttributes> attrs;
    PV_CHECK(MFCreateAttributes(&attrs, 1));
    PV_CHECK(attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    PV_CHECK(MFEnumDeviceSources(attrs.Get(), &devices, &count));
    for (UINT32 i = 0; i < count; ++i) {
        CaptureDeviceInfo info;
        info.name = GetString(devices[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
        info.symbolicLink = GetString(devices[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK);
        if (!info.symbolicLink.empty()) out.push_back(std::move(info));
        devices[i]->Release();
    }
    CoTaskMemFree(devices);
    return S_OK;
}

HRESULT CreateVideoSource(const std::wstring& symbolicLink, IMFMediaSource** source)
{
    ComPtr<IMFAttributes> attrs;
    PV_CHECK(MFCreateAttributes(&attrs, 2));
    PV_CHECK(attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));
    PV_CHECK(attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, symbolicLink.c_str()));
    // No PV_CHECK here: a busy or unplugged device is an expected, user-visible state.
    return MFCreateDeviceSource(attrs.Get(), source);
}

HRESULT EnumerateModes(const std::wstring& symbolicLink, std::vector<VideoMode>& out)
{
    out.clear();
    ComPtr<IMFMediaSource> source;
    HRESULT hr = CreateVideoSource(symbolicLink, &source);
    if (FAILED(hr)) return hr;

    ComPtr<IMFPresentationDescriptor> pd;
    ComPtr<IMFStreamDescriptor> sd;
    ComPtr<IMFMediaTypeHandler> handler;
    BOOL selected = FALSE;
    DWORD typeCount = 0;
    hr = source->CreatePresentationDescriptor(&pd);
    if (SUCCEEDED(hr)) hr = pd->GetStreamDescriptorByIndex(0, &selected, &sd);
    if (SUCCEEDED(hr)) hr = sd->GetMediaTypeHandler(&handler);
    if (SUCCEEDED(hr)) hr = handler->GetMediaTypeCount(&typeCount);

    for (DWORD i = 0; SUCCEEDED(hr) && i < typeCount; ++i) {
        ComPtr<IMFMediaType> type;
        if (FAILED(handler->GetMediaTypeByIndex(i, &type))) continue;
        VideoMode m;
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &m.subtype))) continue;
        if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &m.width, &m.height))) continue;
        if (FAILED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &m.fpsNum, &m.fpsDen)) || m.fpsDen == 0) {
            m.fpsNum = 0;
            m.fpsDen = 1;
        }
        m.format = FormatFromSubtype(m.subtype);
        const bool dup = std::any_of(out.begin(), out.end(), [&](const VideoMode& o) { return o.SameAs(m); });
        if (!dup) out.push_back(m);
    }
    source->Shutdown();
    if (FAILED(hr)) log::Warn("Lecture des modes impossible: {}", HrToString(hr));
    return hr;
}

std::optional<size_t> PickBestMode(const std::vector<VideoMode>& modes, bool cardJpegFirst)
{
    auto decodedByWindows = [&](const VideoMode& m) {
        if (!cardJpegFirst || (m.format != PixelFormat::NV12 && m.format != PixelFormat::YUY2)) return false;
        const double bytes = double(m.width) * m.height * (m.format == PixelFormat::YUY2 ? 2.0 : 1.5) * m.Fps();
        if (bytes <= kUsb2BytesPerSecond) return false;
        return std::any_of(modes.begin(), modes.end(), [&](const VideoMode& o) {
            return o.format == PixelFormat::MJPEG && o.width == m.width && o.height == m.height &&
                   std::abs(o.Fps() - m.Fps()) < 0.5;
        });
    };
    std::optional<size_t> best;
    auto key = [&](const VideoMode& m) {
        const bool is1080p60 = m.width == 1920 && m.height == 1080 && m.Fps() >= 59.0;
        const bool fluid = m.Fps() >= 49.0;
        const uint64_t pixels = std::min<uint64_t>(uint64_t{m.width} * m.height, 1920ull * 1080ull);
        // Higher tuple wins.
        const int preference = decodedByWindows(m) ? 3 : FormatPreference(m.format); // 3: after MJPEG (2)
        return std::make_tuple(is1080p60, fluid, pixels, std::lround(m.Fps()), -preference);
    };
    for (size_t i = 0; i < modes.size(); ++i) {
        if (!modes[i].Supported() || modes[i].width % 2 != 0) continue;
        if (!best || key(modes[i]) > key(modes[*best])) best = i;
    }
    return best;
}

std::optional<size_t> PickRequestedMode(const std::vector<VideoMode>& modes, const ModeRequest& req)
{
    std::optional<size_t> best;
    for (size_t i = 0; i < modes.size(); ++i) {
        const VideoMode& m = modes[i];
        if (!m.Supported()) continue;
        if (req.width && (m.width != req.width || m.height != req.height)) continue;
        if (req.fps > 0 && std::abs(m.Fps() - req.fps) > 0.6) continue;
        if (req.format != PixelFormat::Unknown && m.format != req.format) continue;
        if (!best || FormatPreference(m.format) < FormatPreference(modes[*best].format) ||
            (FormatPreference(m.format) == FormatPreference(modes[*best].format) && m.Fps() > modes[*best].Fps())) {
            best = i;
        }
    }
    return best;
}

bool LooksLikeVirtualCamera(const CaptureDeviceInfo& dev)
{
    static const wchar_t* kMarkers[] = {L"passview", L"virtual", L"obs", L"softcam", L"snap camera", L"xsplit",
        L"nvidia broadcast", L"droidcam", L"manycam"};
    for (const wchar_t* m : kMarkers) {
        if (ContainsI(dev.name, m)) return true;
    }
    // Real UVC devices expose a "\\?\usb#..." symbolic link; software cameras don't.
    return !ContainsI(dev.symbolicLink, L"usb#") && !ContainsI(dev.symbolicLink, L"pci#");
}

} // namespace pv
