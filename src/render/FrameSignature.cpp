#include "render/FrameSignature.h"

#include <cstdlib>

namespace pv {

namespace {
constexpr uint32_t kBlock = 8;
} // namespace

void ComputeSignature(const uint8_t* luma, int64_t pitch, uint32_t pixelStride, uint32_t width, uint32_t height,
    FrameSignature& out)
{
    out.cols = width / kBlock;
    out.rows = height / kBlock;
    out.sums.assign(size_t{out.cols} * out.rows, 0);
    if (!luma || out.sums.empty()) {
        out.sums.clear();
        return;
    }
    const size_t step = size_t{2} * pixelStride; // every other pixel
    for (uint32_t r = 0; r < out.rows; ++r) {
        uint16_t* dst = &out.sums[size_t{r} * out.cols];
        for (uint32_t k = 0; k < kBlock; k += 2) { // every other row of the block
            const uint8_t* row = luma + pitch * static_cast<int64_t>(r * kBlock + k);
            for (uint32_t c = 0; c < out.cols; ++c) {
                const uint8_t* p = row + size_t{c} * kBlock * pixelStride;
                dst[c] = static_cast<uint16_t>(dst[c] + p[0] + p[step] + p[2 * step] + p[3 * step]);
            }
        }
    }
}

uint32_t ChangedBlocks(const FrameSignature& a, const FrameSignature& b, int tolerance)
{
    if (!a.Valid() || a.cols != b.cols || a.rows != b.rows || a.sums.size() != b.sums.size()) return UINT32_MAX;
    const int limit = tolerance * 16;
    uint32_t changed = 0;
    const size_t n = a.sums.size();
    for (size_t i = 0; i < n; ++i) changed += std::abs(int{a.sums[i]} - int{b.sums[i]}) > limit;
    return changed;
}

} // namespace pv
