#pragma once

#include <cstdint>
#include <vector>

namespace pv {

// A cheap fingerprint of a frame: its luma sampled every 8 pixels and every 8 rows (240 x 135
// samples at 1080p, taken while the renderer uploads the frame, so the pixels are in cache).
// A game running at 30 images/s on a 60 Hz HDMI signal sends every picture twice: comparing
// fingerprints tells the copies from the new pictures without any GPU round trip.
struct FrameSignature {
    std::vector<uint8_t> samples;
    uint32_t cols = 0, rows = 0;
    bool Valid() const { return !samples.empty(); }
};

// pixelStride: distance in bytes between two luma samples of a row (1 for NV12/planar, 2 for YUY2).
void ComputeSignature(const uint8_t* luma, int64_t pitch, uint32_t pixelStride, uint32_t width, uint32_t height,
    FrameSignature& out);

// Fraction (0..1) of samples that changed by more than a few levels. 0 = same picture.
// Returns 1 when the two signatures are not comparable.
float SignatureDifference(const FrameSignature& a, const FrameSignature& b);

} // namespace pv
