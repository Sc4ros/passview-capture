#pragma once

#include <algorithm>
#include <cstdint>

namespace pv {

// Constants of PSBlitSharp (Shaders.hlsl, register b1) for the "Netteté" setting, 0 to 1: the first
// half of the range brings AMD CAS in at its gentlest (peak -1/8, partly mixed with the picture), the
// second half raises its peak up to its strongest (-1/5), as CasSetup() does with its sharpness knob.
// Returns false at 0: plain PSBlit then.
inline bool SharpenParams(float amount, uint32_t frameW, uint32_t frameH, float out[4])
{
    amount = std::clamp(amount, 0.0f, 1.0f);
    if (!(amount > 0.0f)) return false;
    const float knob = std::clamp(amount * 2.0f - 1.0f, 0.0f, 1.0f);
    out[0] = static_cast<float>(frameW);
    out[1] = static_cast<float>(frameH);
    out[2] = -1.0f / (8.0f + (5.0f - 8.0f) * knob); // CasSetup: -1 / lerp(8, 5, sharpness)
    out[3] = std::min(1.0f, amount * 2.0f);
    return true;
}

} // namespace pv
