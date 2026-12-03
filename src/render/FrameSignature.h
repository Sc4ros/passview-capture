#pragma once

#include <cstdint>
#include <vector>

namespace pv {

// A cheap fingerprint of a frame: the mean luma of every 8x8 block (240 x 135 blocks at 1080p),
// each mean taken over 16 pixels (every other pixel and row), computed while the renderer uploads
// the frame so the pixels are in cache.
// A game running at 30 images/s on a 60 Hz HDMI signal sends every picture twice: comparing
// fingerprints tells the copies from the new pictures without any GPU round trip.
// Block means rather than single pixels: compression noise of MJPEG cards averages out, while
// a real change (even a small sprite moving 2 px) moves a few block means by tens of levels.
struct FrameSignature {
    std::vector<uint16_t> sums; // sum of the 16 samples of each block
    uint32_t cols = 0, rows = 0;
    bool Valid() const { return !sums.empty(); }
    void Clear() { sums.clear(); }
};

// pixelStride: distance in bytes between two luma samples of a row (1 for NV12/planar, 2 for YUY2).
void ComputeSignature(const uint8_t* luma, int64_t pitch, uint32_t pixelStride, uint32_t width, uint32_t height,
    FrameSignature& out);

// Number of blocks whose mean luma changed by more than `tolerance` levels. 0 = same picture.
// Returns UINT32_MAX when the two signatures are not comparable.
uint32_t ChangedBlocks(const FrameSignature& a, const FrameSignature& b, int tolerance);

} // namespace pv
