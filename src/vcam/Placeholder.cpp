// "No signal" image of the virtual camera (shown while PassView is closed), decoded from
// the DLL's resources with WIC: part of Windows, no extra dependency in the OBS process.

#include <baseclasses/streams.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include <softcamcore/DShowSoftcam.h>

#include "vcam/CameraResource.h"
#include "vcam/PlaceholderImage.h"

namespace softcam {

bool RenderPlaceholderDIB(uint8_t* dib, int width, int height)
{
    // The streaming thread may or may not have COM initialized: handle both.
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<uint8_t> image;
    const bool ok = pv::DecodeResourceToBgr(g_hInst, IDR_CAMERA_PLACEHOLDER, width, height, image);
    if (SUCCEEDED(co)) CoUninitialize();
    if (!ok) return false;

    const size_t row = static_cast<size_t>(width) * 3;
    const size_t dibStride = (row + 3) & ~size_t{3};
    for (int y = 0; y < height; ++y) // DIBs are bottom-up
        std::memcpy(dib + dibStride * static_cast<size_t>(y), image.data() + row * static_cast<size_t>(height - 1 - y), row);
    return true;
}

} // namespace softcam
