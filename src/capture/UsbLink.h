#pragma once

#include <string>

namespace pv {

// Speed of the USB link a capture device is plugged with, as its hub reports it.
enum class UsbSpeed { Unknown, Low, Full, High, Super };

// For a Media Foundation video device (its symbolic link): walks up the device tree to the USB hub port
// and asks the hub. Unknown if the device is not on USB or Windows does not say. Takes ~1 ms.
UsbSpeed QueryUsbSpeed(const std::wstring& symbolicLink);

const char* ToString(UsbSpeed s); // "USB 2.0", ...

// A USB 2.0 link carries at most ~40 MB/s: an uncompressed 1080p60 picture (NV12: 186 MB/s) cannot come
// through it. When such a device offers NV12 or YUY2 that big, Windows made it by decoding the card's
// MJPEG; PassView can decode that MJPEG itself instead.
constexpr double kUsb2BytesPerSecond = 60e6; // USB 2.0's raw rate: above it, a picture cannot be raw
inline bool CompressesOverUsb(UsbSpeed s)
{
    return s == UsbSpeed::Low || s == UsbSpeed::Full || s == UsbSpeed::High;
}

} // namespace pv
