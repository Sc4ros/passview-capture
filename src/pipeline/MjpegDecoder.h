#pragma once

#include <windows.h>

#include <atomic>
#include <thread>

#include "pipeline/Frames.h"
#include "pipeline/JpegStrips.h"

namespace pv {

// Dedicated thread that always decodes the NEWEST compressed frame (older ones are
// skipped, never queued) with libjpeg-turbo (SIMD), straight to planar YCbCr, in bands on
// several threads when the card's restart markers allow it (JpegStripDecoder).
// Color conversion is left to the GPU.
class MjpegDecoder {
public:
    MjpegDecoder() = default;
    ~MjpegDecoder() { Stop(); }

    // frameReady is signaled each time a decoded frame is published.
    void Start(HANDLE frameReady);
    void Stop();

    // Called from the capture callback. Returns true if an undecoded frame was dropped.
    bool Submit(RawFrame&& frame);

    YuvTripleBuffer& Output() { return output_; }

    uint64_t DroppedFrames() const { return dropped_.load(); }
    uint64_t CorruptFrames() const { return corrupt_.load(); }
    double LastDecodeMs() const { return lastDecodeMs_.load(); }

private:
    void Run();
    bool Decode(void* tj, JpegStripDecoder& bands, const RawFrame& in, YuvFrame& out);

    std::thread thread_;
    HANDLE wake_ = nullptr;
    HANDLE frameReady_ = nullptr;
    std::atomic<bool> stop_{false};
    LatestSlot<RawFrame> input_;
    YuvTripleBuffer output_;
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> corrupt_{0};
    std::atomic<double> lastDecodeMs_{0.0};
    int bandsLogged_ = -1;     // bands of the first decode of this stream (logged once)
    uint64_t oneGoFrames_ = 0; // later frames decoded in one go instead (damaged restart markers)
};

} // namespace pv
