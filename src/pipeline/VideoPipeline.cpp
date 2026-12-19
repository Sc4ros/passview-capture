#include "pipeline/VideoPipeline.h"

#include <mfapi.h>
#include <mferror.h>
#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "capture/DeviceEnum.h"
#include "util/HResult.h"
#include "util/Strings.h"
#include "util/Threading.h"
#include "util/Time.h"

namespace pv {
namespace {

constexpr double kNoSignalAfterMs = 1500.0;
constexpr DWORD kRetryDelayMs = 1000;
// A card closed this recently is not reopened yet: its driver and Windows' camera service get time to let
// go of the old stream. A setting switched off and on again within 6 s reopened the card twice while the
// old stream was being torn down, and the PC froze seconds later (GPU timeout, 2026-12-16): the cause is
// not proven, the pause costs nothing.
constexpr double kSettleMs = 1500.0;

std::string ExplainOpenError(HRESULT hr)
{
    switch (hr) {
    case E_ACCESSDENIED:
        return "Windows bloque l'accès à la carte. Ouvre Paramètres > Confidentialité et sécurité > Caméra "
               "et autorise les applications de bureau à utiliser la caméra.";
    case MF_E_VIDEO_DEVICE_LOCKED:
    case MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED:
    case MF_E_HW_MFT_FAILED_START_STREAMING:
    case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION):
        return "La carte est déjà utilisée par une autre application (OBS, Discord, l'appli Caméra…). "
               "Ferme-la ou retire la source de la carte dans OBS : PassView réessaie tout seul.";
    case MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED:
        return "La carte a été débranchée. Rebranche-la : PassView la retrouvera tout seul.";
    default:
        return "Impossible d'ouvrir la carte (" + HrToString(hr) + "). PassView réessaie tout seul.";
    }
}

bool IsBusyError(HRESULT hr)
{
    return hr == E_ACCESSDENIED || hr == MF_E_VIDEO_DEVICE_LOCKED || hr == MF_E_VIDEO_RECORDING_DEVICE_PREEMPTED || hr == MF_E_HW_MFT_FAILED_START_STREAMING ||
           hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
}

} // namespace

const char* ToString(PipelineState s)
{
    switch (s) {
    case PipelineState::Searching: return "Recherche";
    case PipelineState::Opening: return "Ouverture";
    case PipelineState::Streaming: return "Flux actif";
    case PipelineState::NoSignal: return "Pas de signal";
    case PipelineState::DeviceBusy: return "Carte occupée";
    case PipelineState::Error: return "Erreur";
    }
    return "?";
}

VideoPipeline::VideoPipeline()
{
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    frameReady_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

VideoPipeline::~VideoPipeline()
{
    Stop();
    CloseHandle(wake_);
    CloseHandle(frameReady_);
}

void VideoPipeline::Start(const PipelineConfig& config)
{
    Stop();
    config_ = config;
    stop_ = false;
    thread_ = std::thread([this] { Run(); });
}

void VideoPipeline::Stop()
{
    if (!thread_.joinable()) return;
    stop_ = true;
    SetEvent(wake_);
    thread_.join();
}

PipelineStatus VideoPipeline::Status() const
{
    std::lock_guard lock(statusMutex_);
    PipelineStatus s = status_;
    if (s.decoder == "libjpeg-turbo" && decoder_.GpuDecoding()) s.decoder = "carte graphique";
    return s;
}

void VideoPipeline::SetState(PipelineState s, std::string message)
{
    std::lock_guard lock(statusMutex_);
    // "Opening" is transient and retried every second while the card is busy: not worth a log line.
    if ((status_.state != s || status_.message != message) && s != PipelineState::Opening) {
        log::Info("État: {}{}{}", ToString(s), message.empty() ? "" : " — ", message);
    }
    status_.state = s;
    status_.message = std::move(message);
}

void VideoPipeline::OnFrame(RawFrame&& frame)
{
    ++captured_;
    lastFrameQpc_ = frame.tArrival;
    if (useDecoder_) {
        decoder_.Submit(std::move(frame)); // decoder signals frameReady_ once decoded
    } else {
        if (raw_.Put(std::move(frame))) ++droppedRaw_;
        SetEvent(frameReady_);
    }
}

void VideoPipeline::OnCaptureError(HRESULT hr)
{
    captureError_ = hr;
    captureFailed_ = true;
    SetEvent(wake_);
}

void VideoPipeline::Reconfigure(const PipelineConfig& config)
{
    {
        std::lock_guard lock(configMutex_);
        pendingConfig_ = config;
    }
    reconfigure_ = true;
    SetEvent(wake_);
}

void VideoPipeline::RequestDeviceRefresh()
{
    refreshDevices_ = true;
    SetEvent(wake_);
}

void VideoPipeline::RequestReopen()
{
    reopen_ = true;
    SetEvent(wake_);
}

std::vector<DeviceEntry> VideoPipeline::Devices() const
{
    std::lock_guard lock(statusMutex_);
    return devices_;
}

void VideoPipeline::PublishDevices(const std::vector<CaptureDeviceInfo>& found, bool probeAll)
{
    // Keep already-known mode lists (the open device cannot always be probed twice).
    std::vector<DeviceEntry> old;
    {
        std::lock_guard lock(statusMutex_);
        old = devices_;
    }
    std::vector<DeviceEntry> list;
    for (const auto& d : found) {
        DeviceEntry e;
        e.info = d;
        e.isVirtual = LooksLikeVirtualCamera(d);
        for (const auto& o : old) {
            if (o.info.symbolicLink == d.symbolicLink) e.modes = o.modes;
        }
        if (e.modes.empty() && (probeAll || !e.isVirtual)) EnumerateModes(d.symbolicLink, e.modes);
        list.push_back(std::move(e));
    }
    std::lock_guard lock(statusMutex_);
    devices_ = std::move(list);
}

bool VideoPipeline::OpenTestSource()
{
    TestSource::Options o;
    o.pattern = config_.testPattern;
    if (config_.mode && config_.mode->width && config_.mode->height) {
        o.width = config_.mode->width;
        o.height = config_.mode->height;
    }
    o.mjpeg = config_.testMjpeg || config_.testMjpegNoisy || !config_.testJpegDir.empty();
    o.mjpegNoisy = config_.testMjpegNoisy;
    o.jpegDir = config_.testJpegDir;
    o.fps = config_.testFps;
    VideoMode mode;
    mode.width = o.width & ~1u;
    mode.height = o.height & ~1u;
    mode.fpsNum = 60;
    mode.fpsDen = 1;
    if (o.fps < 40.0) { // a card at 30 images/s says so (a card's "60" stays 60 even when it sends 59.93)
        mode.fpsNum = static_cast<uint32_t>(std::lround(o.fps * 1000.0));
        mode.fpsDen = 1000;
    }
    mode.format = o.mjpeg ? PixelFormat::MJPEG : PixelFormat::NV12;
    {
        std::lock_guard lock(statusMutex_);
        status_.deviceName = L"Source de test";
        status_.deviceLink.clear();
        status_.mode = mode;
        status_.bestMode = mode;
        status_.deliveredFormat = mode.format;
        status_.decoder = o.mjpeg ? "libjpeg-turbo" : "aucun";
        status_.usb = UsbSpeed::Unknown;
    }
    lastOpenQpc_ = time::Now();
    useDecoder_ = o.mjpeg;
    raw_.Clear();
    if (o.mjpeg) decoder_.Start(frameReady_);
    lastFrameQpc_ = time::Now();
    test_ = std::make_unique<TestSource>();
    if (!test_->Start(o, this)) {
        CloseCapture();
        SetState(PipelineState::Error, "Motif de source de test invalide (voir le journal).");
        return false;
    }
    log::Info("Source de test démarrée: motif « {} »", Utf8(config_.testPattern));
    capturedAtOpen_ = captured_.load();
    return true;
}

bool VideoPipeline::TryOpen()
{
    if (!config_.testPattern.empty()) return OpenTestSource();
    std::vector<CaptureDeviceInfo> found;
    if (FAILED(EnumerateVideoDevices(found)) || found.empty()) {
        PublishDevices({}, false);
        SetState(PipelineState::Searching, "Aucune carte de capture détectée. Branche ta carte en USB.");
        return false;
    }
    PublishDevices(found, false);
    std::vector<DeviceEntry> devices = Devices();

    // 1. the exact device chosen by the user, 2. same name (replugged on another port),
    // 3. automatic: real capture cards that do 1080p50+ first.
    const DeviceEntry* chosen = nullptr;
    for (const auto& d : devices)
        if (!config_.deviceLink.empty() && d.info.symbolicLink == config_.deviceLink) chosen = &d;
    if (!chosen && !config_.deviceName.empty()) {
        for (const auto& d : devices)
            if (ContainsI(d.info.name, config_.deviceName)) {
                chosen = &d;
                break;
            }
    }
    if (chosen && chosen->modes.empty()) {
        // A virtual camera picked by hand: probe it now.
        for (auto& d : devices)
            if (&d == chosen) EnumerateModes(d.info.symbolicLink, d.modes);
        std::lock_guard lock(statusMutex_);
        for (auto& d : devices_)
            if (d.info.symbolicLink == chosen->info.symbolicLink) d.modes = chosen->modes;
    }
    const bool explicitChoice = !config_.deviceLink.empty() || !config_.deviceName.empty();
    if (!chosen) {
        if (explicitChoice) log::Warn("La carte choisie « {} » est absente : choix automatique", Utf8(config_.deviceName));
        auto score = [](const DeviceEntry& d) {
            int s = d.modes.empty() ? -1 : 0;
            for (const auto& m : d.modes)
                if (m.Supported() && m.height >= 1080 && m.Fps() >= 49.0) s = 1;
            return s;
        };
        for (const auto& d : devices) {
            if (d.isVirtual || d.modes.empty()) continue;
            if (!chosen || score(d) > score(*chosen)) chosen = &d;
        }
    }
    if (!chosen || chosen->modes.empty()) {
        SetState(PipelineState::Searching, "Aucune carte de capture détectée. Branche ta carte en USB.");
        return false;
    }
    const DeviceEntry& device = *chosen;
    const std::vector<VideoMode>& modes = device.modes;

    // A USB 2.0 card cannot send 1080p60 uncompressed: it sends JPEG, and the NV12 it seems to offer is
    // Windows decoding that JPEG. With "Nettoyer la compression", PassView takes the JPEG itself.
    const UsbSpeed usb = QueryUsbSpeed(device.info.symbolicLink);
    const bool cardJpegFirst = config_.cardJpeg && CompressesOverUsb(usb);
    const std::optional<size_t> best = PickBestMode(modes, cardJpegFirst);
    if (usb != UsbSpeed::Unknown) {
        const std::optional<size_t> plain = cardJpegFirst ? PickBestMode(modes) : best;
        if (best && plain && !modes[*best].SameAs(modes[*plain]))
            log::Info("Carte en {} : son {} vient du JPEG de la carte, décodé par Windows. PassView prend le JPEG "
                      "lui-même ({}) pour en effacer les défauts.", ToString(usb), modes[*plain].Describe(),
                modes[*best].Describe());
        else
            log::Info("Carte en {}", ToString(usb));
    }
    std::optional<size_t> modeIndex = config_.mode ? PickRequestedMode(modes, *config_.mode) : best;
    if (!modeIndex) {
        if (config_.mode) log::Warn("Mode demandé introuvable, choix automatique");
        modeIndex = best;
    }
    if (!modeIndex) {
        SetState(PipelineState::Error, "La carte « " + Utf8(device.info.name) +
                                           " » ne propose aucun format compatible (NV12, YUY2 ou MJPEG).");
        return false;
    }
    const VideoMode mode = modes[*modeIndex];

    {
        std::lock_guard lock(statusMutex_);
        status_.deviceName = device.info.name;
        status_.deviceLink = device.info.symbolicLink;
        status_.mode = mode;
        status_.bestMode = best ? std::optional<VideoMode>(modes[*best]) : std::nullopt;
        status_.decoder.clear();
        status_.usb = usb;
    }
    if (!quietReopen_) SetState(PipelineState::Opening);
    lastOpenQpc_ = time::Now();

    capture_ = MfCapture::Create();
    captureFailed_ = false;
    MfCapture::OpenOptions opts;
    opts.symbolicLink = device.info.symbolicLink;
    opts.mode = mode;
    opts.decodeMjpegWithMediaFoundation = config_.decodeMjpegWithMediaFoundation;

    // Decoder must be running before the first frame can arrive.
    const bool turbo = mode.format == PixelFormat::MJPEG && !config_.decodeMjpegWithMediaFoundation;
    useDecoder_ = turbo;
    raw_.Clear();
    if (turbo) {
        decoder_.SetDump(config_.dumpJpegDir);
        decoder_.Start(frameReady_);
    }

    lastFrameQpc_ = time::Now(); // grace period before "no signal"
    const HRESULT hr = capture_->Open(opts, this);
    if (FAILED(hr)) {
        CloseCapture();
        SetState(IsBusyError(hr) ? PipelineState::DeviceBusy : PipelineState::Error, ExplainOpenError(hr));
        return false;
    }

    {
        std::lock_guard lock(statusMutex_);
        status_.deliveredFormat = capture_->OutputFormat();
        status_.decoder = turbo ? "libjpeg-turbo" : (mode.format == PixelFormat::MJPEG ? "Media Foundation" : "aucun");
    }
    log::Info("Carte « {} » ouverte en {}", Utf8(device.info.name), mode.Describe());
    capturedAtOpen_ = captured_.load(); // "Streaming" only once a frame really arrives
    return true;
}

void VideoPipeline::CloseCapture()
{
    if (capture_) {
        capture_->Close();
        capture_.Reset();
        lastCloseQpc_ = time::Now();
    }
    test_.reset();
    decoder_.Stop();
    useDecoder_ = false;
    raw_.Clear();
}

void VideoPipeline::Run()
{
    SetCurrentThreadName(L"PassView capture control");
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    bool open = false;
    while (!stop_) {
        if (reconfigure_.exchange(false)) {
            CloseCapture();
            open = false;
            std::lock_guard lock(configMutex_);
            config_ = pendingConfig_;
            log::Info("Nouvelle configuration vidéo demandée");
        }
        if (reopen_.exchange(false) && open) {
            log::Info("Réouverture de la carte demandée (sortie de veille)");
            CloseCapture();
            open = false;
        }
        if (refreshDevices_.exchange(false) && open) {
            std::vector<CaptureDeviceInfo> found;
            if (SUCCEEDED(EnumerateVideoDevices(found))) {
                PublishDevices(found, false);
                // The open card vanished (unplugged) but Media Foundation stayed quiet: reopen.
                const std::wstring link = Status().deviceLink;
                bool present = false;
                for (const auto& d : found) present |= d.symbolicLink == link;
                if (!present) {
                    log::Warn("La carte « {} » a été débranchée", Utf8(Status().deviceName));
                    CloseCapture();
                    open = false;
                    SetState(PipelineState::Searching, "Carte débranchée : rebranche-la, PassView la reprendra tout seul.");
                }
            }
        }
        if (!open) {
            if (lastCloseQpc_) {
                const double since = time::ToMs(time::Now() - lastCloseQpc_);
                if (since < kSettleMs) {
                    WaitForSingleObject(wake_, static_cast<DWORD>(kSettleMs - since) + 1);
                    continue; // another change may have come in meanwhile: take it first
                }
            }
            open = TryOpen();
            quietReopen_ = false;
            if (!open) {
                WaitForSingleObject(wake_, kRetryDelayMs);
                continue;
            }
        }

        WaitForSingleObject(wake_, 250);
        if (stop_) break;
        if (reconfigure_ || refreshDevices_) continue;

        if (captureFailed_) {
            const HRESULT hr = captureError_.load();
            CloseCapture();
            open = false;
            SetState(IsBusyError(hr) ? PipelineState::DeviceBusy : PipelineState::Searching, ExplainOpenError(hr));
            WaitForSingleObject(wake_, kRetryDelayMs);
            continue;
        }

        const double sinceLast = time::ToMs(time::Now() - lastFrameQpc_.load());
        const bool gotFrame = captured_.load() > capturedAtOpen_;
        if (!gotFrame && sinceLast <= kNoSignalAfterMs) {
            // still waiting for the first frame: stay in "Opening"
        } else if (sinceLast > kNoSignalAfterMs) {
            SetState(PipelineState::NoSignal,
                "Pas de signal : allume ta console. Si elle est allumée, vérifie le câble HDMI et désactive HDCP "
                "dans ses paramètres.");
            // Watchdog: some cards stop sending frames for good after a resolution switch or a
            // console restart. Reopen quietly, backing off from 4 s to 30 s.
            if (noSignalRetryMs_ <= 0) noSignalRetryMs_ = 4000.0;
            if (sinceLast > noSignalRetryMs_ && time::ToMs(time::Now() - lastOpenQpc_) > noSignalRetryMs_) {
                log::Info("Aucune image depuis {:.0f} s : réouverture de la carte", sinceLast / 1000.0);
                noSignalRetryMs_ = std::min(noSignalRetryMs_ * 2.0, 30000.0);
                CloseCapture();
                open = false;
                quietReopen_ = true;
            }
        } else {
            noSignalRetryMs_ = 0;
            SetState(PipelineState::Streaming);
        }
    }

    CloseCapture();
    if (SUCCEEDED(hrCom)) CoUninitialize();
}

} // namespace pv
