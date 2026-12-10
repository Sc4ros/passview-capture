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

float PictureChange(const FrameSignature& a, const FrameSignature& b)
{
    if (!a.Valid() || a.cols != b.cols || a.rows != b.rows || a.sums.size() != b.sums.size()) return 1e6f;
    int first = 0, second = 0; // the two largest changes
    const size_t n = a.sums.size();
    for (size_t i = 0; i < n; ++i) {
        const int d = std::abs(int{a.sums[i]} - int{b.sums[i]});
        if (d <= second) continue;
        if (d > first) {
            second = first;
            first = d;
        } else {
            second = d;
        }
    }
    return static_cast<float>(second) / 16.0f; // 16 samples per block
}

} // namespace pv
