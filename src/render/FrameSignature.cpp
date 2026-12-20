#include "render/FrameSignature.h"

#include <cmath>
#include <cstdlib>
#include <vector>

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

ChangedArea WhereChanged(const FrameSignature& a, const FrameSignature& b)
{
    ChangedArea area;
    if (!a.Valid() || a.cols != b.cols || a.rows != b.rows || a.sums.size() != b.sums.size()) return area;
    constexpr int kLimit = 24; // 1.5 levels, 16 samples per block
    size_t changed = 0;
    uint32_t last = 0;
    area.allRows = a.rows;
    for (uint32_t r = 0; r < a.rows; ++r) {
        size_t here = 0;
        for (size_t i = size_t{r} * a.cols, end = i + a.cols; i < end; ++i) here += std::abs(int{a.sums[i]} - int{b.sums[i]}) > kLimit;
        if (!here) continue;
        if (!changed) area.firstRow = r;
        last = r;
        changed += here;
    }
    if (changed) area.rows = last - area.firstRow + 1;
    area.share = static_cast<float>(changed) / static_cast<float>(a.sums.size());
    return area;
}

float GlobalShift(const FrameSignature& a, const FrameSignature& b)
{
    if (!a.Valid() || a.cols != b.cols || a.rows != b.rows || a.sums.size() != b.sums.size()) return 0.0f;
    constexpr int kCell = 4; // blocks per cell side: 32 pixels
    const int cw = static_cast<int>(a.cols) / kCell, ch = static_cast<int>(a.rows) / kCell;
    if (cw < 8 || ch < 8) return 0.0f;
    std::vector<int> ca(size_t(cw) * ch), cb(ca.size());
    for (int y = 0; y < ch; ++y) {
        for (int x = 0; x < cw; ++x) {
            int sa = 0, sb = 0;
            for (int j = 0; j < kCell; ++j) {
                const size_t row = size_t(y * kCell + j) * a.cols + size_t(x) * kCell;
                for (int i = 0; i < kCell; ++i) {
                    sa += a.sums[row + i];
                    sb += b.sums[row + i];
                }
            }
            ca[size_t(y) * cw + x] = sa;
            cb[size_t(y) * cw + x] = sb;
        }
    }
    // b(x + dx, y + dy) against a(x, y), mean difference over the part both pictures show.
    const int maxDx = cw / 3, maxDy = ch / 4;
    double best = 1e300, still = 0.0;
    int bestDx = 0, bestDy = 0;
    for (int dy = -maxDy; dy <= maxDy; ++dy) {
        for (int dx = -maxDx; dx <= maxDx; ++dx) {
            const int x0 = dx < 0 ? -dx : 0, x1 = dx > 0 ? cw - dx : cw;
            const int y0 = dy < 0 ? -dy : 0, y1 = dy > 0 ? ch - dy : ch;
            int64_t sad = 0;
            for (int y = y0; y < y1; ++y) {
                const int* pa = &ca[size_t(y) * cw];
                const int* pb = &cb[size_t(y + dy) * cw + dx];
                for (int x = x0; x < x1; ++x) sad += std::abs(pa[x] - pb[x]);
            }
            const double mean = double(sad) / double((x1 - x0) * (y1 - y0));
            if (dx == 0 && dy == 0) still = mean;
            if (mean < best) {
                best = mean;
                bestDx = dx;
                bestDy = dy;
            }
        }
    }
    // A clear slide: lines the pictures up at least twice as well as no shift at all.
    if (best * 2.0 > still) return 0.0f;
    return std::hypot(float(bestDx), float(bestDy)) * float(kCell * 8);
}

} // namespace pv
