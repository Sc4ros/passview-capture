// camtest: developer tool that reads a DirectShow webcam exactly like OBS does, to check
// the PassView virtual camera without a GUI.
//
//   camtest --list                         list DirectShow video capture devices
//   camtest "PassView" [seconds] [out.bmp] [count]  read frames, report fps, save the last frame
//                                                   (or the last <count> consecutive frames)

#include <baseclasses/streams.h>

#include <cstdio>
#include <string>
#include <deque>
#include <vector>

// The base classes expect these from a filter DLL; this exe registers nothing.
CFactoryTemplate g_Templates[1] = {};
int g_cTemplates = 0;

namespace {

class SinkFilter;

// Minimal input pin (Softcam's trimmed base classes have no CBaseInputPin).
class SinkPin : public CBasePin, public IMemInputPin {
public:
    SinkPin(CBaseFilter* f, CCritSec* lock, HRESULT* hr) : CBasePin(NAME("camtest pin"), f, lock, hr, L"In", PINDIR_INPUT) {}
    ~SinkPin() override
    {
        if (allocator_) allocator_->Release();
    }

    DECLARE_IUNKNOWN
    STDMETHODIMP NonDelegatingQueryInterface(REFIID riid, void** ppv) override
    {
        if (riid == IID_IMemInputPin) return GetInterface(static_cast<IMemInputPin*>(this), ppv);
        return CBasePin::NonDelegatingQueryInterface(riid, ppv);
    }

    HRESULT CheckMediaType(const CMediaType* mt) override
    {
        return (mt->majortype == MEDIATYPE_Video && mt->subtype == MEDIASUBTYPE_RGB24 && mt->formattype == FORMAT_VideoInfo)
                   ? S_OK
                   : S_FALSE;
    }
    STDMETHODIMP BeginFlush() override { return S_OK; }
    STDMETHODIMP EndFlush() override { return S_OK; }

    // IMemInputPin
    STDMETHODIMP GetAllocator(IMemAllocator** out) override
    {
        if (!allocator_) {
            HRESULT hr = S_OK;
            auto* a = new CMemAllocator(NAME("camtest allocator"), nullptr, &hr);
            a->AddRef();
            allocator_ = a;
        }
        allocator_->AddRef();
        *out = allocator_;
        return S_OK;
    }
    STDMETHODIMP NotifyAllocator(IMemAllocator* a, BOOL) override
    {
        if (a) a->AddRef();
        if (allocator_) allocator_->Release();
        allocator_ = a;
        return S_OK;
    }
    STDMETHODIMP GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override { return E_NOTIMPL; }
    STDMETHODIMP ReceiveMultiple(IMediaSample** s, long n, long* done) override
    {
        *done = 0;
        for (long i = 0; i < n; ++i, ++*done) Receive(s[i]);
        return S_OK;
    }
    STDMETHODIMP ReceiveCanBlock() override { return S_FALSE; }

    STDMETHODIMP Receive(IMediaSample* s) override
    {
        BYTE* p = nullptr;
        s->GetPointer(&p);
        const long n = s->GetActualDataLength();
        CAutoLock lock(&dataLock);
        last.assign(p, p + n);
        if (keep > 1) {
            history.push_back(last);
            while (history.size() > keep) history.pop_front();
        }
        ++frames;
        return S_OK;
    }

    const CMediaType& Mt() const { return m_mt; }
    CCritSec dataLock;
    std::vector<BYTE> last;
    std::deque<std::vector<BYTE>> history; // the last `keep` frames, oldest first
    size_t keep = 1;
    long frames = 0;

private:
    IMemAllocator* allocator_ = nullptr;
};

class SinkFilter : public CBaseFilter {
public:
    explicit SinkFilter(HRESULT* hr) : CBaseFilter(NAME("camtest"), nullptr, &lock_, GUID_NULL)
    {
        pin = new SinkPin(this, &lock_, hr);
    }
    ~SinkFilter() override { delete pin; }
    int GetPinCount() override { return 1; }
    CBasePin* GetPin(int n) override { return n == 0 ? pin : nullptr; }

    SinkPin* pin = nullptr;

private:
    CCritSec lock_;
};

IPin* FirstPin(IBaseFilter* f, PIN_DIRECTION dir)
{
    IEnumPins* e = nullptr;
    if (FAILED(f->EnumPins(&e))) return nullptr;
    IPin* p = nullptr;
    while (e->Next(1, &p, nullptr) == S_OK) {
        PIN_DIRECTION d;
        p->QueryDirection(&d);
        if (d == dir) break;
        p->Release();
        p = nullptr;
    }
    e->Release();
    return p;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool list = argc < 2 || std::wstring(argv[1]) == L"--list";
    const std::wstring want = list ? L"" : argv[1];
    const double seconds = argc > 2 ? _wtof(argv[2]) : 3.0;
    const std::wstring outPath = argc > 3 ? argv[3] : L"camtest.bmp";
    const size_t keep = argc > 4 ? static_cast<size_t>((std::max)(1, _wtoi(argv[4]))) : 1; // consecutive frames to save

    ICreateDevEnum* devEnum = nullptr;
    CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER, IID_ICreateDevEnum, reinterpret_cast<void**>(&devEnum));
    IEnumMoniker* monikers = nullptr;
    if (!devEnum || devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &monikers, 0) != S_OK) {
        wprintf(L"Aucune caméra DirectShow.\n");
        return 3;
    }
    IBaseFilter* source = nullptr;
    std::wstring found;
    IMoniker* m = nullptr;
    while (monikers->Next(1, &m, nullptr) == S_OK) {
        IPropertyBag* bag = nullptr;
        VARIANT v;
        VariantInit(&v);
        if (SUCCEEDED(m->BindToStorage(nullptr, nullptr, IID_IPropertyBag, reinterpret_cast<void**>(&bag))) &&
            SUCCEEDED(bag->Read(L"FriendlyName", &v, nullptr))) {
            const std::wstring name = v.bstrVal;
            wprintf(L"  - %s\n", name.c_str());
            if (!list && !source && name.find(want) != std::wstring::npos) {
                if (SUCCEEDED(m->BindToObject(nullptr, nullptr, IID_IBaseFilter, reinterpret_cast<void**>(&source)))) found = name;
            }
        }
        VariantClear(&v);
        if (bag) bag->Release();
        m->Release();
    }
    if (list) return 0;
    if (!source) {
        wprintf(L"Caméra contenant « %s » introuvable.\n", want.c_str());
        return 4;
    }
    wprintf(L"Ouverte : %s\n", found.c_str());

    IGraphBuilder* graph = nullptr;
    CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_IGraphBuilder, reinterpret_cast<void**>(&graph));
    HRESULT hr = S_OK;
    auto* sink = new SinkFilter(&hr);
    sink->AddRef();
    sink->pin->keep = keep;
    graph->AddFilter(source, L"source");
    graph->AddFilter(sink, L"sink");
    IPin* out = FirstPin(source, PINDIR_OUTPUT);
    hr = graph->ConnectDirect(out, sink->pin, nullptr);
    if (FAILED(hr)) {
        wprintf(L"Connexion impossible : 0x%08lX\n", hr);
        return 5;
    }
    const VIDEOINFOHEADER vih = *reinterpret_cast<const VIDEOINFOHEADER*>(sink->pin->Mt().Format());
    wprintf(L"Format : %ld x %ld, %u bits, %.2f fps annoncés\n", vih.bmiHeader.biWidth, vih.bmiHeader.biHeight,
        vih.bmiHeader.biBitCount, vih.AvgTimePerFrame ? 1e7 / static_cast<double>(vih.AvgTimePerFrame) : 0.0);

    IMediaFilter* mf = nullptr;
    graph->QueryInterface(IID_IMediaFilter, reinterpret_cast<void**>(&mf));
    if (mf) mf->SetSyncSource(nullptr); // no clock: take frames as they come
    IMediaControl* control = nullptr;
    graph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&control));
    const DWORD t0 = GetTickCount();
    control->Run();
    Sleep(static_cast<DWORD>(seconds * 1000));
    long frames = 0;
    std::vector<BYTE> last;
    std::deque<std::vector<BYTE>> history;
    {
        CAutoLock lock(&sink->pin->dataLock);
        frames = sink->pin->frames;
        last = sink->pin->last;
        history = sink->pin->history;
    }
    control->Stop();
    const double elapsed = (GetTickCount() - t0) / 1000.0;
    wprintf(L"Images reçues : %ld en %.1f s (%.1f fps)\n", frames, elapsed, frames / elapsed);

    // With a count: the last N consecutive frames as <out>_000.bmp, _001.bmp... (oldest first).
    for (size_t i = 0; keep > 1 && i < history.size(); ++i) {
        std::wstring path = outPath;
        const size_t dot = path.rfind(L'.');
        wchar_t suffix[16];
        swprintf_s(suffix, L"_%03zu", i);
        path.insert(dot == std::wstring::npos ? path.size() : dot, suffix);
        BITMAPFILEHEADER fh{};
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER);
        fh.bfSize = fh.bfOffBits + static_cast<DWORD>(history[i].size());
        if (FILE* f = _wfopen(path.c_str(), L"wb")) {
            fwrite(&fh, sizeof fh, 1, f);
            fwrite(&vih.bmiHeader, sizeof(BITMAPINFOHEADER), 1, f);
            fwrite(history[i].data(), 1, history[i].size(), f);
            fclose(f);
        }
    }
    if (keep > 1) wprintf(L"%zu images consécutives enregistrées\n", history.size());
    if (!last.empty()) {
        BITMAPFILEHEADER fh{};
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER);
        fh.bfSize = fh.bfOffBits + static_cast<DWORD>(last.size());
        if (FILE* f = _wfopen(outPath.c_str(), L"wb")) {
            fwrite(&fh, sizeof fh, 1, f);
            fwrite(&vih.bmiHeader, sizeof(BITMAPINFOHEADER), 1, f);
            fwrite(last.data(), 1, last.size(), f);
            fclose(f);
            wprintf(L"Dernière image : %s\n", outPath.c_str());
        }
    }
    out->Release();
    control->Release();
    if (mf) mf->Release();
    graph->Release();
    sink->Release();
    source->Release();
    monikers->Release();
    devEnum->Release();
    CoUninitialize();
    return frames > 0 ? 0 : 6;
}
