#pragma once

#include <windows.h>

#include <atomic>
#include <string>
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
    // GPU decoding (the renderer must be able to): frames that allow it leave the CPU as a JpegGpuJob.
    void SetGpuDecode(bool on) { gpuDecode_ = on; }
    // Tests: the card's first kDumpFrames JPEG frames are written into this folder as they arrive.
    void SetDump(std::wstring dir) { dumpDir_ = std::move(dir); }
    static constexpr int kDumpFrames = 1200;
    // GPU-decoded frames then carry a fingerprint (FrameSignature) made from a 1/8 size decode.
    void SetSignatureWanted(bool on) { wantSignature_ = on; }
    bool GpuDecoding() const { return gpuUsed_.load(); } // the last frame was left to the GPU

private:
    void Run();
    bool Decode(void* tj, JpegStripDecoder& bands, const RawFrame& in, YuvFrame& out);
    void MakeSignature(JpegStripDecoder& bands, YuvFrame& out); // out.signature from out.gpu

    std::thread thread_;
    HANDLE wake_ = nullptr;
    HANDLE frameReady_ = nullptr;
    std::atomic<bool> stop_{false};
    LatestSlot<RawFrame> input_;
    YuvTripleBuffer output_;
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> corrupt_{0};
    std::atomic<double> lastDecodeMs_{0.0};
    std::atomic<bool> gpuDecode_{false}, wantSignature_{false}, gpuUsed_{false};
    std::vector<uint8_t> means_; // luma block means for the fingerprint
    int bandsLogged_ = -1;     // bands of the first decode of this stream (logged once)
    std::wstring dumpDir_;
    int dumped_ = 0;
    uint64_t gpuFrames_ = 0;   // frames left to the GPU (every kVerifyEvery-th is also decoded here)
    uint64_t oneGoFrames_ = 0; // later frames decoded in one go instead (damaged restart markers)
};

} // namespace pv
