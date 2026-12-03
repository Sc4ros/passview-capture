#include "capture/MfCapture.h"

#include <mfapi.h>
#include <mferror.h>

#include <cstdlib>

#include "capture/DeviceEnum.h"
#include "util/HResult.h"
#include "util/Time.h"

using Microsoft::WRL::ComPtr;

namespace pv {

ComPtr<MfCapture> MfCapture::Create()
{
    ComPtr<MfCapture> c;
    c.Attach(new MfCapture()); // refcount starts at 1
    return c;
}

MfCapture::MfCapture() { flushed_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); }

MfCapture::~MfCapture()
{
    if (flushed_) CloseHandle(flushed_);
}

STDMETHODIMP MfCapture::QueryInterface(REFIID iid, void** ppv)
{
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReaderCallback)) {
        *ppv = static_cast<IMFSourceReaderCallback*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) MfCapture::AddRef() { return ++refs_; }

STDMETHODIMP_(ULONG) MfCapture::Release()
{
    const ULONG r = --refs_;
    if (r == 0) delete this;
    return r;
}

HRESULT MfCapture::SelectNativeType(IMFMediaSource* source, const VideoMode& mode)
{
    ComPtr<IMFPresentationDescriptor> pd;
    ComPtr<IMFStreamDescriptor> sd;
    ComPtr<IMFMediaTypeHandler> handler;
    BOOL selected = FALSE;
    DWORD count = 0;
    PV_CHECK(source->CreatePresentationDescriptor(&pd));
    PV_CHECK(pd->GetStreamDescriptorByIndex(0, &selected, &sd));
    PV_CHECK(sd->GetMediaTypeHandler(&handler));
    PV_CHECK(handler->GetMediaTypeCount(&count));

    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IMFMediaType> type;
        if (FAILED(handler->GetMediaTypeByIndex(i, &type))) continue;
        VideoMode m;
        UINT32 num = 0, den = 1;
        if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &m.subtype))) continue;
        if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &m.width, &m.height))) continue;
        if (SUCCEEDED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den))) {
            m.fpsNum = num;
            m.fpsDen = den ? den : 1;
        }
        if (m.SameAs(mode)) {
            PV_CHECK(handler->SetCurrentMediaType(type.Get()));
            return S_OK;
        }
    }
    log::Error("Le mode {} n'est plus proposé par la carte", mode.Describe());
    return MF_E_INVALIDMEDIATYPE;
}

HRESULT MfCapture::Open(const OpenOptions& options, ICaptureSink* sink)
{
    sink_ = sink;
    closing_ = false;
    errorReported_ = false;
    seq_ = 0;
    tsMode_ = TsMode::Unknown;
    tsProbeCount_ = 0;

    ComPtr<IMFMediaSource> source;
    HRESULT hr = CreateVideoSource(options.symbolicLink, &source);
    if (FAILED(hr)) return hr; // busy / unplugged: caller decides what to show

    // Shut the device down if anything below fails, otherwise it stays locked.
    struct SourceGuard {
        IMFMediaSource* s;
        bool armed = true;
        ~SourceGuard()
        {
            if (armed && s) s->Shutdown();
        }
    } guard{source.Get()};

    // Pick the exact native mode on the device itself (not a "close enough" one).
    PV_CHECK(SelectNativeType(source.Get(), options.mode));

    const bool mfDecode = options.decodeMjpegWithMediaFoundation && options.mode.format == PixelFormat::MJPEG;

    ComPtr<IMFAttributes> attrs;
    PV_CHECK(MFCreateAttributes(&attrs, 4));
    PV_CHECK(attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, static_cast<IMFSourceReaderCallback*>(this)));
    // Tells every component in the chain to favour latency over smoothness/throughput.
    PV_CHECK(attrs->SetUINT32(MF_LOW_LATENCY, TRUE));
    if (mfDecode) PV_CHECK(attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE));

    PV_CHECK(MFCreateSourceReaderFromMediaSource(source.Get(), attrs.Get(), &reader_));
    guard.armed = false; // the reader owns the source now and shuts it down on release

    PV_CHECK(reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE));
    PV_CHECK(reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE));

    if (mfDecode) {
        ComPtr<IMFMediaType> out;
        PV_CHECK(MFCreateMediaType(&out));
        PV_CHECK(out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        PV_CHECK(out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_YUY2));
        PV_CHECK(reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, out.Get()));
    }

    PV_CHECK(ReadOutputType());
    log::Info("Capture ouverte: {} -> sortie {} {}x{}, {} {} (décodage MJPEG par MF: {})", options.mode.Describe(),
        ToString(outFormat_), outWidth_, outHeight_, outBt709_ ? "BT.709" : "BT.601",
        outFullRange_ ? "0-255" : "16-235", mfDecode ? "oui" : "non");

    PV_CHECK(RequestNext());
    return S_OK;
}

HRESULT MfCapture::ReadOutputType()
{
    ComPtr<IMFMediaType> type;
    PV_CHECK(reader_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &type));
    GUID subtype{};
    PV_CHECK(type->GetGUID(MF_MT_SUBTYPE, &subtype));
    UINT32 w = 0, h = 0;
    PV_CHECK(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h));

    if (subtype == MFVideoFormat_NV12) outFormat_ = PixelFormat::NV12;
    else if (subtype == MFVideoFormat_YUY2) outFormat_ = PixelFormat::YUY2;
    else if (subtype == MFVideoFormat_MJPG) outFormat_ = PixelFormat::MJPEG;
    else outFormat_ = PixelFormat::Unknown;

    outWidth_ = w;
    outHeight_ = h;
    UINT32 stride = 0;
    if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) {
        outStride_ = static_cast<int32_t>(stride);
    } else {
        outStride_ = outFormat_ == PixelFormat::YUY2 ? static_cast<int32_t>(w * 2) : static_cast<int32_t>(w);
    }

    // Honour the colorimetry the driver declares; otherwise use the usual defaults
    // (BT.709 for HD, BT.601 for SD, studio range 16-235).
    const UINT32 matrix = MFGetAttributeUINT32(type.Get(), MF_MT_YUV_MATRIX, MFVideoTransferMatrix_Unknown);
    outBt709_ = matrix == MFVideoTransferMatrix_BT709 ? true
              : matrix == MFVideoTransferMatrix_BT601 ? false
                                                      : h >= 720;
    const UINT32 range = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Unknown);
    outFullRange_ = range == MFNominalRange_0_255;
    return outFormat_ == PixelFormat::Unknown ? MF_E_INVALIDMEDIATYPE : S_OK;
}

HRESULT MfCapture::RequestNext()
{
    if (closing_ || !reader_) return S_OK;
    return reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, nullptr, nullptr,
        nullptr);
}

void MfCapture::ReportError(HRESULT hr)
{
    if (closing_ || errorReported_.exchange(true)) return;
    log::Warn("Capture interrompue: {}", HrToString(hr));
    if (sink_) sink_->OnCaptureError(hr);
}

STDMETHODIMP MfCapture::OnReadSample(HRESULT hrStatus, DWORD /*streamIndex*/, DWORD flags, LONGLONG timestamp,
    IMFSample* sample)
{
    const int64_t now = time::Now(); // first thing: arrival time
    if (closing_) return S_OK;

    if (FAILED(hrStatus)) {
        ReportError(hrStatus);
        return S_OK;
    }
    if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) {
        ReportError(flags & MF_SOURCE_READERF_ERROR ? E_FAIL : MF_E_END_OF_STREAM);
        return S_OK;
    }
    if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
        if (FAILED(ReadOutputType())) {
            ReportError(MF_E_INVALIDMEDIATYPE);
            return S_OK;
        }
        log::Info("La carte a changé de format: {} {}x{}", ToString(outFormat_), outWidth_, outHeight_);
    }

    if (sample) {
        RawFrame f;
        f.sample = sample;
        f.format = outFormat_;
        f.width = outWidth_;
        f.height = outHeight_;
        f.defaultStride = outStride_;
        f.bt709 = outBt709_;
        f.fullRange = outFullRange_;
        f.seq = ++seq_;
        f.tArrival = now;

        // Driver timestamp → QPC, when the driver provides absolute QPC-based times.
        const int64_t tsTicks = time::FromHns(timestamp);
        if (tsMode_ == TsMode::Unknown && tsProbeCount_++ < 8) {
            const double offsetMs = time::ToMs(now - tsTicks);
            log::Info("Horodatage pilote: échantillon {} -> arrivée - horodatage = {:.3f} ms", f.seq, offsetMs);
            if (tsProbeCount_ >= 3) tsMode_ = (offsetMs >= 0.0 && offsetMs < 250.0) ? TsMode::Absolute : TsMode::Relative;
        }
        if (tsMode_ == TsMode::Absolute) f.tDevice = tsTicks;

        if (sink_) sink_->OnFrame(std::move(f));
    }

    const HRESULT hr = RequestNext();
    if (FAILED(hr)) ReportError(hr);
    return S_OK;
}

STDMETHODIMP MfCapture::OnFlush(DWORD /*streamIndex*/)
{
    SetEvent(flushed_);
    return S_OK;
}

STDMETHODIMP MfCapture::OnEvent(DWORD /*streamIndex*/, IMFMediaEvent* event)
{
    MediaEventType type = MEUnknown;
    if (event && SUCCEEDED(event->GetType(&type))) {
        HRESULT status = S_OK;
        event->GetStatus(&status);
        if (type == MEVideoCaptureDeviceRemoved) ReportError(MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED);
        else if (type == MEError || FAILED(status)) ReportError(FAILED(status) ? status : E_FAIL);
    }
    return S_OK;
}

void MfCapture::Close()
{
    if (!reader_) return;
    closing_ = true;
    // Flush cancels the outstanding ReadSample; wait (bounded) so no callback runs after we return.
    ResetEvent(flushed_);
    if (SUCCEEDED(reader_->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS)))) {
        if (WaitForSingleObject(flushed_, 2000) != WAIT_OBJECT_0) log::Warn("Capture: le flush n'a pas répondu en 2 s");
    }
    reader_.Reset(); // releases the source reader, which shuts the device down
    sink_ = nullptr;
}

} // namespace pv
