#pragma once

#include <cstddef>
#include <cstdint>

namespace pv {

// Half floats (fp16), the format RIFE's pictures and motion travel in.

// Does this CPU convert them itself (F16C: every x64 CPU since 2012-2013)?
bool HasF16c();

// Finite values only; the tiny ones (under 0.00006) become 0.
float HalfToFloat(uint16_t h);
void HalvesToFloats(const uint16_t* in, float* out, size_t count);
// Values beyond what fp16 holds (65504) become the largest.
void FloatsToHalves(const float* in, uint16_t* out, size_t count);

} // namespace pv
