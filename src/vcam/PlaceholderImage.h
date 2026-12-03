#pragma once

#include <windows.h>

#include <cstdint>
#include <vector>

namespace pv {

// Decodes a PNG/JPEG RCDATA resource with WIC, scales it to width x height and returns
// tightly packed 24-bit BGR rows, top-down. COM must be initialized on the calling thread.
bool DecodeResourceToBgr(HMODULE module, int resourceId, int width, int height, std::vector<uint8_t>& out);

} // namespace pv
