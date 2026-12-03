#include "capture/CaptureTypes.h"

#include <format>

namespace pv {

const char* ToString(PixelFormat f)
{
    switch (f) {
    case PixelFormat::NV12: return "NV12";
    case PixelFormat::YUY2: return "YUY2";
    case PixelFormat::MJPEG: return "MJPEG";
    default: return "?";
    }
}

int FormatPreference(PixelFormat f)
{
    switch (f) {
    case PixelFormat::NV12: return 0;
    case PixelFormat::YUY2: return 1;
    case PixelFormat::MJPEG: return 2;
    default: return 99;
    }
}

std::string VideoMode::SubtypeName() const
{
    // Media Foundation video subtypes are FourCC-based GUIDs: Data1 holds the code.
    const uint32_t c = subtype.Data1;
    std::string s;
    for (int i = 0; i < 4; ++i) {
        const char ch = static_cast<char>((c >> (8 * i)) & 0xFF);
        if (ch < 32 || ch >= 127) return std::format("format {:08X}", c); // not a FourCC (e.g. RGB32)
        s += ch;
    }
    return s;
}

std::string VideoMode::Describe() const
{
    return std::format("{}x{} @ {:.2f} fps {}", width, height, Fps(), Supported() ? ToString(format) : SubtypeName());
}

} // namespace pv
