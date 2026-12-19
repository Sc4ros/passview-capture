#pragma once

#include <mfobjects.h>
#include <wrl/client.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "capture/CaptureTypes.h"
#include "pipeline/JpegGpu.h"
#include "render/FrameSignature.h"

namespace pv {

// A frame exactly as the driver delivered it. Holds a reference to the Media
// Foundation sample: zero copy until the GPU upload.
struct RawFrame {
    Microsoft::WRL::ComPtr<IMFSample> sample;
    PixelFormat format = PixelFormat::Unknown;
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t defaultStride = 0; // MF_MT_DEFAULT_STRIDE, used only if IMF2DBuffer is unavailable
    bool bt709 = true;         // YCbCr matrix (MF_MT_YUV_MATRIX, else guessed from height)
    bool fullRange = false;    // 0-255 instead of 16-235 (MF_MT_VIDEO_NOMINAL_RANGE)
    uint64_t seq = 0;
    int64_t tArrival = 0; // QPC when Media Foundation handed us the sample
    int64_t tDevice = 0;  // QPC of the driver timestamp, 0 if unknown
};

// MJPEG decoded to planar YCbCr (no color conversion on the CPU).
struct YuvFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    int planeCount = 0; // 1 = grayscale, 3 = Y + Cb + Cr
    std::vector<uint8_t> plane[3];
    int planeWidth[3]{};
    int planeHeight[3]{};
    // The JPEG's quantization steps of each plane, natural order ("Nettoyer la compression").
    float quant[3][64]{};
    bool hasQuant = false;
    // Decoded on the GPU instead (see JpegGpu.h): the planes above stay empty, the renderer decodes gpu.
    bool gpuDecode = false;
    JpegGpuJob gpu;
    // Now and then a GPU frame is also decoded by libjpeg-turbo into plane[] (and its JPEG kept), so that
    // the renderer checks the GPU's planes against it on real pictures (Renderer::PollGpuCheck).
    bool verify = false;
    std::vector<uint8_t> jpeg;
    FrameSignature signature; // made from the JPEG's block means when the renderer wants one, else empty
    uint64_t seq = 0;
    int64_t tArrival = 0;
    int64_t tDevice = 0;
    int64_t tDecoded = 0;
};

// One-slot mailbox: Put() replaces whatever is there (the old frame is dropped),
// Take() empties it. The lock is held for a pointer swap only (well under 1 µs),
// so neither side can ever stall the other.
template <class T> class LatestSlot {
public:
    // Returns true if an unconsumed value was overwritten (= a dropped frame).
    bool Put(T&& v)
    {
        std::lock_guard lock(m_);
        const bool dropped = value_.has_value();
        value_ = std::move(v);
        return dropped;
    }
    std::optional<T> Take()
    {
        std::lock_guard lock(m_);
        std::optional<T> out = std::move(value_);
        value_.reset();
        return out;
    }
    void Clear()
    {
        std::lock_guard lock(m_);
        value_.reset();
    }

private:
    std::mutex m_;
    std::optional<T> value_;
};

// Classic triple buffer for decoded frames: the decoder writes into a free buffer
// while the renderer reads another; the newest finished one waits in the middle.
class YuvTripleBuffer {
public:
    YuvFrame& BeginWrite()
    {
        std::lock_guard lock(m_);
        for (int i = 0; i < 3; ++i) {
            if (i != front_ && i != middle_) {
                writing_ = i;
                break;
            }
        }
        return buf_[writing_];
    }
    // Returns true if the previous published frame was never read (dropped).
    bool EndWrite()
    {
        std::lock_guard lock(m_);
        const bool dropped = fresh_;
        middle_ = writing_;
        writing_ = -1;
        fresh_ = true;
        return dropped;
    }
    // Newest frame, or nullptr if nothing new since the last call. Valid until the next call.
    const YuvFrame* AcquireLatest()
    {
        std::lock_guard lock(m_);
        if (!fresh_) return nullptr;
        std::swap(front_, middle_);
        fresh_ = false;
        return &buf_[front_];
    }
    // A new stream (the card reopened). The renderer may still be reading the frame it took last: that
    // one stays out of the writer's way (front_ is kept). Setting front_ back to 0 here, as before, let the
    // decoder write into the very frame the renderer was uploading.
    void Reset()
    {
        std::lock_guard lock(m_);
        fresh_ = false;
        writing_ = -1;
        middle_ = (front_ + 1) % 3;
    }

private:
    std::mutex m_;
    YuvFrame buf_[3];
    int front_ = 0;
    int middle_ = 1;
    int writing_ = -1;
    bool fresh_ = false;
};

} // namespace pv
