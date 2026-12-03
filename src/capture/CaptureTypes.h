#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace pv {

// Formats PassView renders natively. Everything else is listed but not selectable.
enum class PixelFormat : uint8_t { Unknown, NV12, YUY2, MJPEG };

const char* ToString(PixelFormat f);

// Lower is better: uncompressed formats need no decoding at all.
int FormatPreference(PixelFormat f);

struct VideoMode {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 0;
    uint32_t fpsDen = 1;
    PixelFormat format = PixelFormat::Unknown;
    GUID subtype{};

    double Fps() const { return fpsDen ? static_cast<double>(fpsNum) / fpsDen : 0.0; }
    bool Supported() const { return format != PixelFormat::Unknown; }
    std::string Describe() const; // "1920x1080 @ 60.00 fps MJPEG"
    std::string SubtypeName() const; // FourCC, e.g. "MJPG", "H264"
    bool SameAs(const VideoMode& o) const
    {
        return width == o.width && height == o.height && fpsNum == o.fpsNum && fpsDen == o.fpsDen &&
               subtype == o.subtype;
    }
};

struct CaptureDeviceInfo {
    std::wstring name;
    std::wstring symbolicLink; // stable identifier, survives replug on the same port
};

// Parsed from "--mode 1920x1080@60" or "1920x1080@60:mjpeg".
struct ModeRequest {
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 0.0;
    PixelFormat format = PixelFormat::Unknown; // Unknown = any
};

} // namespace pv
