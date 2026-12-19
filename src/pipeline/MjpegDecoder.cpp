#include "pipeline/MjpegDecoder.h"

#include <avrt.h>
#include <mfobjects.h>
#include <turbojpeg.h>

#include <algorithm>
#include <cstdio>

#include "util/Log.h"
#include "util/Threading.h"
#include "util/Time.h"

namespace pv {

void MjpegDecoder::Start(HANDLE frameReady)
{
    Stop();
    frameReady_ = frameReady;
    stop_ = false;
    dropped_ = 0;
    corrupt_ = 0;
    bandsLogged_ = -1;
    oneGoFrames_ = 0;
    input_.Clear();
    output_.Reset();
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    thread_ = std::thread([this] { Run(); });
}

void MjpegDecoder::Stop()
{
    if (!thread_.joinable()) return;
    stop_ = true;
    SetEvent(wake_);
    thread_.join();
    CloseHandle(wake_);
    wake_ = nullptr;
    input_.Clear();
}

bool MjpegDecoder::Submit(RawFrame&& frame)
{
    const bool dropped = input_.Put(std::move(frame));
    if (dropped) ++dropped_;
    SetEvent(wake_);
    return dropped;
}

void MjpegDecoder::Run()
{
    SetCurrentThreadName(L"PassView MJPEG decoder");
    MmcssScope mmcss(L"Capture", AVRT_PRIORITY_HIGH);

    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) {
        log::Error("libjpeg-turbo: tj3Init a échoué");
        return;
    }
    // One band per fast core, up to 6: 1080p comes in 1 to 2 ms instead of 3 to 5 (i5-14400F).
    const unsigned cores = std::max(2u, std::thread::hardware_concurrency()) / 2;
    JpegStripDecoder bands(static_cast<int>(std::min(6u, cores)));

    while (!stop_) {
        WaitForSingleObject(wake_, INFINITE);
        if (stop_) break;
        std::optional<RawFrame> in = input_.Take();
        if (!in) continue;

        YuvFrame& out = output_.BeginWrite();
        if (!Decode(tj, bands, *in, out)) {
            ++corrupt_;
            continue; // the buffer stays unpublished, nothing is shown for a corrupt frame
        }
        in.reset(); // give the sample back to Media Foundation as early as possible
        if (output_.EndWrite()) ++dropped_;
        SetEvent(frameReady_);
    }
    tj3Destroy(tj);
}

void MjpegDecoder::MakeSignature(JpegStripDecoder& bands, YuvFrame& out)
{
    // Each 8x8 luma block's mean, read from its DC coefficient (LumaBlockMeans: what libjpeg-turbo's 1/8
    // size decode gives, for a fraction of the work), on the band threads: what ComputeSignature
    // estimates from 16 of the block's pixels.
    const JpegGpuJob& job = out.gpu;
    const size_t count = size_t(job.blocksW[0]) * size_t(job.blocksH[0]);
    if (means_.size() < count) means_.resize(count);
    const uint32_t intervals = static_cast<uint32_t>(job.intervals.size() / 2);
    bands.RunOnAll([&](int part, int parts) {
        LumaBlockMeans(job, intervals * uint32_t(part) / uint32_t(parts), intervals * uint32_t(part + 1) / uint32_t(parts),
            means_.data());
    });
    FrameSignature& s = out.signature;
    s.cols = out.width / 8;
    s.rows = out.height / 8;
    s.sums.resize(size_t(s.cols) * s.rows);
    for (uint32_t r = 0; r < s.rows; ++r) {
        const uint8_t* src = means_.data() + size_t(r) * size_t(job.blocksW[0]);
        uint16_t* dst = &s.sums[size_t(r) * s.cols];
        for (uint32_t c = 0; c < s.cols; ++c) dst[c] = static_cast<uint16_t>(src[c] * 16u);
    }
}

bool MjpegDecoder::Decode(void* tjv, JpegStripDecoder& bands, const RawFrame& in, YuvFrame& out)
{
    tjhandle tj = static_cast<tjhandle>(tjv);
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(in.sample->ConvertToContiguousBuffer(&buffer))) return false;

    BYTE* data = nullptr;
    DWORD length = 0;
    if (FAILED(buffer->Lock(&data, nullptr, &length))) return false;
    if (!dumpDir_.empty() && dumped_ < kDumpFrames) {
        wchar_t name[32];
        swprintf_s(name, L"\\f%05d.jpg", dumped_++);
        if (FILE* f = _wfopen((dumpDir_ + name).c_str(), L"wb")) {
            std::fwrite(data, 1, length, f);
            std::fclose(f);
        }
        if (dumped_ == kDumpFrames) log::Info("Test: {} images JPEG de la carte enregistrées", kDumpFrames);
    }

    bool ok = false;
    if (tj3DecompressHeader(tj, data, length) == 0) {
        const int w = tj3Get(tj, TJPARAM_JPEGWIDTH);
        const int h = tj3Get(tj, TJPARAM_JPEGHEIGHT);
        const int subsamp = tj3Get(tj, TJPARAM_SUBSAMP);
        if (w > 0 && h > 0 && subsamp >= 0) {
            out.width = static_cast<uint32_t>(w);
            out.height = static_cast<uint32_t>(h);
            out.planeCount = subsamp == TJSAMP_GRAY ? 1 : 3;
            unsigned char* planes[3]{};
            int strides[3]{};
            for (int p = 0; p < out.planeCount; ++p) {
                out.planeWidth[p] = tj3YUVPlaneWidth(p, w, subsamp);
                out.planeHeight[p] = tj3YUVPlaneHeight(p, h, subsamp);
                const size_t size = static_cast<size_t>(out.planeWidth[p]) * out.planeHeight[p];
                if (out.plane[p].size() != size) out.plane[p].resize(size); // only on mode change
                planes[p] = out.plane[p].data();
                strides[p] = out.planeWidth[p];
            }
            JpegInfo info;
            const bool parsed = ParseJpegInfo(data, length, info);
            out.gpuDecode = gpuDecode_ && parsed && PrepareJpegGpu(data, length, info, out.gpu);
            out.signature.Clear();
            out.verify = false;
            if (out.gpuDecode) {
                ok = true;
                if (wantSignature_) MakeSignature(bands, out);
                // The first GPU frame, then one every ~5 s: libjpeg-turbo decodes it too (1-2 ms more for that
                // frame only), and the renderer compares. A difference falls back to the CPU and keeps the JPEG.
                constexpr uint64_t kVerifyEvery = 300;
                if (gpuFrames_++ % kVerifyEvery == 0 && bands.Decode(data, length, info, subsamp, planes, strides) >= 0) {
                    out.verify = true;
                    out.jpeg.assign(data, data + length);
                }
            } else {
                // A warning (e.g. truncated data while the signal changes) still yields a usable image.
                ok = bands.Decode(data, length, info, subsamp, planes, strides) >= 0;
            }
            gpuUsed_ = out.gpuDecode;
            out.hasQuant = parsed && out.planeCount == info.components;
            for (int p = 0; p < out.planeCount && out.hasQuant; ++p) out.hasQuant = info.QuantOf(p, out.quant[p]);
            // GPU decoding switched off (setting, or a check found a difference): the bands are logged anew,
            // and later frames are not taken for damaged ones.
            if (!gpuDecode_ && bandsLogged_ == 0) bandsLogged_ = -1;
            if (ok && out.gpuDecode && bandsLogged_ < 0) {
                bandsLogged_ = 0;
                log::Info("MJPEG {}x{}: décodé sur la carte graphique ({} intervalles de reprise)", w, h,
                    out.gpu.intervals.size() / 2);
            } else if (ok && !out.gpuDecode && bandsLogged_ < 0) {
                bandsLogged_ = bands.LastStrips();
                log::Info("MJPEG {}x{}: décodé en {} bande(s){}", w, h, bandsLogged_,
                    bandsLogged_ > 1 ? " en parallèle" : (info.restartInterval ? "" : " (pas de marqueurs de reprise)"));
            } else if (ok && !out.gpuDecode && bandsLogged_ == 0) {
                // GPU decoding, but this frame's restart markers are damaged (USB error, signal change).
                const uint64_t n = ++oneGoFrames_;
                if (n <= 3 || n % 600 == 0) log::Info("MJPEG: image décodée sur le processeur ({} fois), ses données sont abîmées", n);
            } else if (ok && !out.gpuDecode && bandsLogged_ > 0 && bands.LastStrips() < bandsLogged_) {
                // A damaged frame (USB error, signal change): decoded in one go, same picture. Logged sparingly.
                const uint64_t n = ++oneGoFrames_;
                if (n <= 3 || n % 600 == 0) log::Info("MJPEG: image décodée d'un seul bloc ({} fois), ses données sont abîmées", n);
            }
        }
    }
    if (!ok) {
        const uint64_t n = corrupt_.load();
        if (n < 5 || n % 600 == 0) log::Warn("MJPEG illisible (#{}): {}", n + 1, *bands.LastError() ? bands.LastError() : tj3GetErrorStr(tj));
    }
    buffer->Unlock();

    if (ok) {
        out.seq = in.seq;
        out.tArrival = in.tArrival;
        out.tDevice = in.tDevice;
        out.tDecoded = time::Now();
        lastDecodeMs_ = time::ToMs(out.tDecoded - in.tArrival);
    }
    return ok;
}

} // namespace pv
