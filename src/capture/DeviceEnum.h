#pragma once

#include <mfidl.h>

#include <optional>
#include <vector>

#include "capture/CaptureTypes.h"

namespace pv {

HRESULT EnumerateVideoDevices(std::vector<CaptureDeviceInfo>& out);

// Lists the modes the device really advertises (native media types of stream 0).
HRESULT EnumerateModes(const std::wstring& symbolicLink, std::vector<VideoMode>& out);

HRESULT CreateVideoSource(const std::wstring& symbolicLink, IMFMediaSource** source);

// Best mode for gaming: 1080p at ~60 fps first, then highest frame rate, then
// highest resolution (<= 1080p), then the format needing the least work.
std::optional<size_t> PickBestMode(const std::vector<VideoMode>& modes);

// Applies a user request (--mode). Returns nothing if no mode matches.
std::optional<size_t> PickRequestedMode(const std::vector<VideoMode>& modes, const ModeRequest& req);

// Virtual cameras (OBS, PassView itself, Softcam...) are never auto-selected:
// that would create a feedback loop.
bool LooksLikeVirtualCamera(const CaptureDeviceInfo& dev);

} // namespace pv
