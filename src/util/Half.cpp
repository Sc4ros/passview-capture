#include "util/Half.h"

#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <bit>

namespace pv {

bool HasF16c()
{
    static const bool has = [] {
        int r[4]{};
        __cpuid(r, 1);
        const bool f16c = (r[2] & (1 << 29)) != 0, avx = (r[2] & (1 << 28)) != 0, osxsave = (r[2] & (1 << 27)) != 0;
        return f16c && avx && osxsave && (_xgetbv(0) & 6) == 6;
    }();
    return has;
}

float HalfToFloat(uint16_t h)
{
    const uint32_t e = (h >> 10) & 0x1F;
    return e ? std::bit_cast<float>(uint32_t(h & 0x8000) << 16 | (e + 112) << 23 | uint32_t(h & 0x3FF) << 13) : 0.0f;
}

void HalvesToFloats(const uint16_t* in, float* out, size_t count)
{
    size_t i = 0;
    if (HasF16c())
        for (; i + 4 <= count; i += 4) _mm_storeu_ps(out + i, _mm_cvtph_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(in + i))));
    for (; i < count; ++i) out[i] = HalfToFloat(in[i]);
}

void FloatsToHalves(const float* in, uint16_t* out, size_t count)
{
    constexpr float kMax = 65504.0f;
    size_t i = 0;
    if (HasF16c()) {
        const __m128 hi = _mm_set1_ps(kMax), lo = _mm_set1_ps(-kMax);
        for (; i + 4 <= count; i += 4) {
            const __m128 v = _mm_max_ps(_mm_min_ps(_mm_loadu_ps(in + i), hi), lo);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(out + i), _mm_cvtps_ph(v, 0));
        }
    }
    for (; i < count; ++i) {
        const uint32_t x = std::bit_cast<uint32_t>(std::clamp(in[i], -kMax, kMax));
        const uint32_t sign = (x >> 16) & 0x8000u;
        const int32_t e = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
        if (e <= 0) {
            out[i] = static_cast<uint16_t>(sign); // tiny: 0
            continue;
        }
        const uint32_t h = (static_cast<uint32_t>(e) << 10) | ((x & 0x7FFFFFu) >> 13);
        out[i] = static_cast<uint16_t>(sign | std::min<uint32_t>(h + ((x >> 12) & 1u), 0x7BFFu));
    }
}

} // namespace pv
