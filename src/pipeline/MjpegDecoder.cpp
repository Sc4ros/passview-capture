#include "pipeline/MjpegDecoder.h"

#include <avrt.h>
#include <mfobjects.h>
#include <turbojpeg.h>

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

    while (!stop_) {
        WaitForSingleObject(wake_, INFINITE);
        if (stop_) break;
        std::optional<RawFrame> in = input_.Take();
        if (!in) continue;

        YuvFrame& out = output_.BeginWrite();
        if (!Decode(tj, *in, out)) {
            ++corrupt_;
            continue; // the buffer stays unpublished, nothing is shown for a corrupt frame
        }
        in.reset(); // give the sample back to Media Foundation as early as possible
        if (output_.EndWrite()) ++dropped_;
        SetEvent(frameReady_);
    }
    tj3Destroy(tj);
}

bool MjpegDecoder::Decode(void* tjv, const RawFrame& in, YuvFrame& out)
{
    tjhandle tj = static_cast<tjhandle>(tjv);
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
    if (FAILED(in.sample->ConvertToContiguousBuffer(&buffer))) return false;

    BYTE* data = nullptr;
    DWORD length = 0;
    if (FAILED(buffer->Lock(&data, nullptr, &length))) return false;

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
            const int rc = tj3DecompressToYUVPlanes8(tj, data, length, planes, strides);
            // A warning (e.g. truncated data while the signal changes) still yields a usable image.
            ok = rc == 0 || tj3GetErrorCode(tj) == TJERR_WARNING;
        }
    }
    if (!ok) {
        const uint64_t n = corrupt_.load();
        if (n < 5 || n % 600 == 0) log::Warn("MJPEG illisible (#{}): {}", n + 1, tj3GetErrorStr(tj));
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
