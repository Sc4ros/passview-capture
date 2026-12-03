#include "audio/AudioEngine.h"

#include <audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "audio/AudioDevices.h"
#include "util/HResult.h"
#include "util/Log.h"
#include "util/Strings.h"
#include "util/Threading.h"
#include "util/Time.h"

using Microsoft::WRL::ComPtr;

namespace pv {
namespace {

constexpr REFERENCE_TIME kCaptureBufferHns = 100000; // 10 ms
constexpr REFERENCE_TIME kRenderBufferHns = 400000;  // 40 ms of room on the output
constexpr double kPrefillMs = 10.0;                  // silence written at start: no instant underrun
constexpr double kMaxQueuedMs = 40.0;                // above this, drop samples (clock drift)
constexpr double kTargetQueuedMs = 20.0;             // ...down to this
// A new picture delay is reached by playing the sound this much slower or faster (2%: about
// 1.7 s to add or remove 33 ms, a pitch change too small to notice), never by a gap or a skip.
constexpr double kEaseRate = 0.02;

// n output frames from `in` (frames 0..inFrames-1 consumed, `available` readable), linear interpolation.
void Stretch(const float* in, size_t inFrames, size_t available, float* out, size_t n, size_t channels)
{
    const double step = static_cast<double>(inFrames) / static_cast<double>(n);
    for (size_t k = 0; k < n; ++k) {
        const double pos = k * step;
        const size_t i = std::min(static_cast<size_t>(pos), available - 1);
        const size_t j = std::min(i + 1, available - 1);
        const float f = static_cast<float>(pos - static_cast<double>(i));
        for (size_t c = 0; c < channels; ++c)
            out[k * channels + c] = in[i * channels + c] * (1.0f - f) + in[j * channels + c] * f;
    }
}

bool IsFloat(const WAVEFORMATEX* f)
{
    if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return f->wBitsPerSample == 32;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* x = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
        return x->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT && f->wBitsPerSample == 32;
    }
    return false;
}

bool SameConfig(const AudioConfig& a, const AudioConfig& b)
{
    return a.enabled == b.enabled && a.inputId == b.inputId && a.outputId == b.outputId && a.videoLink == b.videoLink &&
           a.videoName == b.videoName;
}

std::string Describe(HRESULT hr)
{
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) return "Périphérique audio débranché ou désactivé.";
    if (hr == AUDCLNT_E_DEVICE_IN_USE) return "Le périphérique audio est utilisé en mode exclusif par une autre application.";
    if (hr == E_ACCESSDENIED)
        return "Windows bloque l'accès au son de la carte : Paramètres > Confidentialité > Microphone > autoriser les "
               "applications de bureau.";
    return HrToString(hr);
}

} // namespace

void AudioEngine::Start(const AudioConfig& config)
{
    {
        std::lock_guard lock(mutex_);
        config_ = config;
    }
    if (thread_.joinable()) return;
    quit_ = false;
    thread_ = std::thread([this] { ThreadMain(); });
}

void AudioEngine::Stop()
{
    if (!thread_.joinable()) return;
    quit_ = true;
    wake_.notify_all();
    thread_.join();
}

void AudioEngine::Configure(const AudioConfig& config)
{
    {
        std::lock_guard lock(mutex_);
        if (SameConfig(config, config_)) return;
        config_ = config;
    }
    ++generation_;
    wake_.notify_all();
}

void AudioEngine::Restart()
{
    ++generation_;
    wake_.notify_all();
}

void AudioEngine::SetVolume(float volume, bool muted)
{
    volume_ = std::clamp(volume, 0.0f, 1.0f);
    muted_ = muted;
    ++volumeSerial_;
}

AudioStatus AudioEngine::Status() const
{
    std::lock_guard lock(mutex_);
    AudioStatus s = status_;
    s.level = level_;
    s.bufferedMs = bufferedMs_;
    return s;
}

void AudioEngine::SetStatus(AudioState st, std::string message)
{
    std::lock_guard lock(mutex_);
    if (status_.state != st || status_.message != message) {
        if (st == AudioState::Error) log::Warn("Audio: {}", message);
    }
    status_.state = st;
    status_.message = std::move(message);
    if (st != AudioState::Running) {
        level_ = 0.0f;
        bufferedMs_ = 0.0;
    }
}

void AudioEngine::ThreadMain()
{
    SetCurrentThreadName(L"PassView audio");
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MmcssScope mmcss(L"Pro Audio", AVRT_PRIORITY_HIGH);

    while (!quit_) {
        const uint64_t gen = generation_;
        AudioConfig cfg;
        {
            std::lock_guard lock(mutex_);
            cfg = config_;
        }
        bool ok = true;
        if (!cfg.enabled) {
            SetStatus(AudioState::Off);
        } else {
            ok = RunStream(cfg, gen);
        }
        if (quit_) break;
        // Wait for a config change, or retry after a pause (device back, card plugged...).
        std::unique_lock lk(wakeMutex_);
        wake_.wait_for(lk, std::chrono::milliseconds(cfg.enabled ? (ok ? 300 : 1500) : 60000),
            [&] { return quit_ || generation_ != gen; });
    }
    SetStatus(AudioState::Off);
    if (SUCCEEDED(co)) CoUninitialize();
}

bool AudioEngine::RunStream(const AudioConfig& cfg, uint64_t generation)
{
    ComPtr<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) {
        SetStatus(AudioState::Error, "Service audio de Windows indisponible : " + HrToString(hr));
        return false;
    }

    // ---- Input: chosen device, else the active capture card's own audio input.
    const std::vector<AudioDeviceInfo> inputs = EnumerateAudioDevices(true);
    const AudioDeviceInfo* input = nullptr;
    if (!cfg.inputId.empty()) {
        for (const auto& d : inputs)
            if (d.id == cfg.inputId) input = &d;
        if (!input) {
            SetStatus(AudioState::Searching, "L'entrée audio choisie n'est pas branchée.");
            return false;
        }
    } else {
        input = FindCardAudioInput(inputs, cfg.videoLink, cfg.videoName);
        if (!input) {
            SetStatus(AudioState::Searching, cfg.videoLink.empty() ? "En attente de la carte de capture…"
                                                                   : "Cette carte n'a pas d'entrée audio détectée : choisis-la dans les réglages.");
            return false;
        }
    }
    ComPtr<IMMDevice> inDev;
    hr = en->GetDevice(input->id.c_str(), &inDev);

    // ---- Output: chosen device, else Windows default (we watch for changes below).
    ComPtr<IMMDevice> outDev;
    std::wstring outName, outId;
    if (SUCCEEDED(hr)) {
        if (!cfg.outputId.empty() && SUCCEEDED(en->GetDevice(cfg.outputId.c_str(), &outDev))) {
            outId = cfg.outputId;
        } else {
            hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &outDev);
        }
    }
    if (FAILED(hr) || !outDev) {
        SetStatus(AudioState::Error, "Aucune sortie audio disponible (" + HrToString(hr) + ").");
        return false;
    }
    if (outId.empty()) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(outDev->GetId(&id))) outId = id;
        CoTaskMemFree(id);
    }
    for (const auto& d : EnumerateAudioDevices(false))
        if (d.id == outId) outName = d.name;

    // ---- Clients
    ComPtr<IAudioClient> capture, render;
    hr = inDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(capture.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = outDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(render.GetAddressOf()));
    WAVEFORMATEX* fmt = nullptr;
    if (SUCCEEDED(hr)) hr = capture->GetMixFormat(&fmt);
    if (SUCCEEDED(hr)) hr = capture->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, kCaptureBufferHns, 0, fmt, nullptr);
    // The output converts the card's format (rate, channels) itself.
    if (SUCCEEDED(hr))
        hr = render->Initialize(AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, kRenderBufferHns, 0, fmt, nullptr);
    if (FAILED(hr)) {
        CoTaskMemFree(fmt);
        SetStatus(AudioState::Error, Describe(hr));
        return false;
    }
    const UINT32 rate = fmt->nSamplesPerSec;
    const UINT32 frameBytes = fmt->nBlockAlign;
    const bool isFloat = IsFloat(fmt);
    const UINT16 channels = fmt->nChannels;
    log::Info("Audio: {} -> {} ({} Hz, {} canaux, {})", Utf8(input->name), Utf8(outName), rate, channels,
        isFloat ? "float" : "PCM");
    CoTaskMemFree(fmt);

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ComPtr<IAudioCaptureClient> cap;
    ComPtr<IAudioRenderClient> ren;
    ComPtr<ISimpleAudioVolume> vol;
    UINT32 renderFrames = 0;
    hr = capture->SetEventHandle(event);
    if (SUCCEEDED(hr)) hr = capture->GetService(IID_PPV_ARGS(&cap));
    if (SUCCEEDED(hr)) hr = render->GetService(IID_PPV_ARGS(&ren));
    if (SUCCEEDED(hr)) hr = render->GetService(IID_PPV_ARGS(&vol));
    if (SUCCEEDED(hr)) hr = render->GetBufferSize(&renderFrames);
    // Prefill a little silence so the first packets don't underrun.
    if (SUCCEEDED(hr)) {
        const UINT32 pre = std::min(renderFrames, static_cast<UINT32>(rate * kPrefillMs / 1000.0));
        BYTE* p = nullptr;
        if (SUCCEEDED(ren->GetBuffer(pre, &p))) ren->ReleaseBuffer(pre, AUDCLNT_BUFFERFLAGS_SILENT);
    }
    if (SUCCEEDED(hr)) hr = render->Start();
    if (SUCCEEDED(hr)) hr = capture->Start();
    if (FAILED(hr)) {
        CloseHandle(event);
        SetStatus(AudioState::Error, Describe(hr));
        return false;
    }
    {
        std::lock_guard lock(mutex_);
        status_.inputName = input->name;
        status_.outputName = outName;
    }
    SetStatus(AudioState::Running);

    std::vector<BYTE> queue; // captured, not yet written to the output
    size_t queueHead = 0;
    uint32_t appliedVolume = ~0u;
    int64_t lastDefaultCheck = time::Now();
    float peak = 0.0f;
    int64_t peakT0 = time::Now();
    const size_t maxQueued = static_cast<size_t>(rate * kMaxQueuedMs / 1000.0);
    const size_t targetQueued = static_cast<size_t>(rate * kTargetQueuedMs / 1000.0);
    size_t hold = 0; // frames kept back in the queue so the sound waits for the delayed picture
    size_t settledHold = 0;            // last delay reached (logged once per change)
    int64_t holdChangedAt = time::Now(); // when the delay asked for last changed
    size_t lastHoldTarget = 0;
    bool ok = true;

    while (!ShouldRestart(generation)) {
        WaitForSingleObject(event, 50);

        if (const uint32_t serial = volumeSerial_; serial != appliedVolume) {
            vol->SetMasterVolume(volume_, nullptr);
            vol->SetMute(muted_ ? TRUE : FALSE, nullptr);
            appliedVolume = serial;
        }

        // 1. Drain the capture client.
        UINT32 packet = 0;
        while (SUCCEEDED(hr = cap->GetNextPacketSize(&packet)) && packet > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;
            const size_t bytes = static_cast<size_t>(frames) * frameBytes;
            const size_t at = queue.size();
            queue.resize(at + bytes);
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) std::memset(queue.data() + at, 0, bytes);
            else std::memcpy(queue.data() + at, data, bytes);
            if (isFloat && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                const float* f = reinterpret_cast<const float*>(data);
                for (size_t i = 0, n = static_cast<size_t>(frames) * channels; i < n; ++i) peak = std::max(peak, std::fabs(f[i]));
            }
            cap->ReleaseBuffer(frames);
        }
        if (FAILED(hr)) break;

        // 2. Keep latency bounded: drop the oldest samples if too much is queued (beyond the part
        // held back on purpose for the picture delay).
        UINT32 padding = 0;
        if (FAILED(hr = render->GetCurrentPadding(&padding))) break;
        size_t queuedFrames = (queue.size() - queueHead) / frameBytes;
        const size_t holdTarget = static_cast<size_t>(delayMs_.load() * rate / 1000.0);
        if (holdTarget != lastHoldTarget) {
            lastHoldTarget = holdTarget;
            holdChangedAt = time::Now();
        }
        if (!isFloat && hold != holdTarget) {
            // Integer samples (rare in shared mode): no easing, a short silence or skip instead.
            if (holdTarget < hold) {
                const size_t drop = std::min(queuedFrames, hold - holdTarget);
                queueHead += drop * frameBytes;
                queuedFrames -= drop;
            }
            hold = holdTarget;
        }
        if (padding + queuedFrames > maxQueued + hold) {
            const size_t drop = std::min(queuedFrames, padding + queuedFrames - (targetQueued + hold));
            queueHead += drop * frameBytes;
            queuedFrames -= drop;
        }

        // 3. Feed the output with everything beyond the held-back part.
        const UINT32 space = renderFrames - padding;
        const UINT32 n = static_cast<UINT32>(std::min<size_t>(space, queuedFrames > hold ? queuedFrames - hold : 0));
        UINT32 written = 0;
        if (n > 0) {
            BYTE* out = nullptr;
            if (FAILED(hr = ren->GetBuffer(n, &out))) break;
            size_t consumed = n;
            const size_t ease = std::min<size_t>(holdTarget > hold ? holdTarget - hold : hold - holdTarget,
                static_cast<size_t>(n * kEaseRate));
            if (ease > 0) {
                // Easing toward a new delay: n frames out of fewer (delay grows) or more (delay shrinks).
                consumed = holdTarget > hold ? n - ease : std::min<size_t>(n + ease, queuedFrames);
                hold = holdTarget > hold ? hold + ease : hold - (consumed - n);
                Stretch(reinterpret_cast<const float*>(queue.data() + queueHead), consumed, queuedFrames,
                    reinterpret_cast<float*>(out), n, channels);
            } else {
                std::memcpy(out, queue.data() + queueHead, static_cast<size_t>(n) * frameBytes);
            }
            if (FAILED(hr = ren->ReleaseBuffer(n, 0))) break;
            queueHead += consumed * frameBytes;
            queuedFrames -= consumed;
            written = n;
        }
        if (queueHead > 0 && queueHead == queue.size()) {
            queue.clear();
            queueHead = 0;
        } else if (queueHead > 64 * 1024) {
            queue.erase(queue.begin(), queue.begin() + static_cast<ptrdiff_t>(queueHead));
            queueHead = 0;
        }
        bufferedMs_ = (padding + written + queuedFrames) * 1000.0 / rate;
        if (hold == holdTarget && hold != settledHold) {
            settledHold = hold;
            const double inS = time::ToMs(time::Now() - holdChangedAt) / 1000.0;
            if (hold) log::Info("Audio: son retardé de {:.1f} ms pour suivre l'image (atteint en {:.1f} s, {:.0f} ms en file)",
                          hold * 1000.0 / rate, inS, bufferedMs_.load());
            else log::Info("Audio: son de nouveau sans retard (atteint en {:.1f} s, {:.0f} ms en file)", inS, bufferedMs_.load());
        }

        const int64_t now = time::Now();
        if (time::ToMs(now - peakT0) > 50.0) {
            level_ = isFloat ? std::min(1.0f, peak) : -1.0f;
            peak = 0.0f;
            peakT0 = now;
        }
        // 4. Follow the Windows default output when no specific output was chosen.
        if (cfg.outputId.empty() && time::ToMs(now - lastDefaultCheck) > 2000.0) {
            lastDefaultCheck = now;
            ComPtr<IMMDevice> def;
            LPWSTR id = nullptr;
            if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && SUCCEEDED(def->GetId(&id))) {
                const bool changed = outId != id;
                CoTaskMemFree(id);
                if (changed) {
                    log::Info("Audio: sortie par défaut de Windows modifiée, on suit");
                    break;
                }
            }
        }
    }
    if (FAILED(hr)) {
        ok = false;
        SetStatus(AudioState::Error, Describe(hr));
    }
    capture->Stop();
    render->Stop();
    CloseHandle(event);
    if (ok && !quit_) SetStatus(AudioState::Searching);
    return ok;
}

} // namespace pv
