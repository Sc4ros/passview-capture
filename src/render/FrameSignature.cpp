#include "render/FrameSignature.h"

#include <cstdlib>

namespace pv {

namespace {
constexpr uint32_t kStep = 8;
// HDMI is digital: a repeated picture arrives bit-identical. A few levels of tolerance absorb
// cards that dither or re-encode.
constexpr int kTolerance = 6;
} // namespace

void ComputeSignature(const uint8_t* luma, int64_t pitch, uint32_t pixelStride, uint32_t width, uint32_t height,
    FrameSignature& out)
{
    out.cols = width / kStep;
    out.rows = height / kStep;
    out.samples.resize(size_t{out.cols} * out.rows);
    if (!luma || out.samples.empty()) {
        out.samples.clear();
        return;
    }
    uint8_t* dst = out.samples.data();
    for (uint32_t r = 0; r < out.rows; ++r) {
        const uint8_t* row = luma + pitch * static_cast<int64_t>(r * kStep + kStep / 2);
        for (uint32_t c = 0; c < out.cols; ++c) *dst++ = row[size_t{c * kStep + kStep / 2} * pixelStride];
    }
}

float SignatureDifference(const FrameSignature& a, const FrameSignature& b)
{
    if (!a.Valid() || a.cols != b.cols || a.rows != b.rows || a.samples.size() != b.samples.size()) return 1.0f;
    size_t changed = 0;
    const size_t n = a.samples.size();
    for (size_t i = 0; i < n; ++i) changed += std::abs(int{a.samples[i]} - int{b.samples[i]}) > kTolerance;
    return static_cast<float>(changed) / static_cast<float>(n);
}

} // namespace pv
