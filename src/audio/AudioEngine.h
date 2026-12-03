#pragma once

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace pv {

struct AudioConfig {
    bool enabled = true;
    std::wstring inputId;  // empty = the capture card's own audio input (automatic)
    std::wstring outputId; // empty = Windows default output (follows changes)
    std::wstring videoLink, videoName; // active video card, for the automatic input
};

enum class AudioState { Off, Searching, Running, Error };

struct AudioStatus {
    AudioState state = AudioState::Off;
    std::wstring inputName, outputName;
    std::string message;   // plain language, shown in the UI
    float level = 0.0f;    // recent peak 0..1 (sound meter)
    double bufferedMs = 0; // audio queued between capture and speakers
};

// Card audio -> speakers/headset, WASAPI shared mode, low latency.
//
// One thread: wakes on the capture event, copies packets into a small queue and feeds the
// render client. The queue is kept under ~40 ms (plus the picture delay, see SetDelay): if the
// two clocks drift apart, excess samples are dropped so the sound never lags behind the picture. Any failure (device
// unplugged, default output changed, format change) restarts the stream after a short
// pause. Volume and mute use the session volume (also visible in the Windows mixer).
class AudioEngine {
public:
    AudioEngine() = default;
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;
    ~AudioEngine() { Stop(); }

    void Start(const AudioConfig& config);
    void Stop();
    void Configure(const AudioConfig& config); // restarts the stream only if something changed
    void Restart();                            // reopen the devices (after sleep/resume)
    void SetVolume(float volume, bool muted);
    // Extra delay so the sound stays with a delayed picture (generated frames hold it back 17 or
    // 33 ms). Changes are eased in: the sound plays 2% slower or faster until it matches, rather
    // than skipping or stopping.
    void SetDelay(double ms) { delayMs_ = std::clamp(ms, 0.0, 200.0); }
    AudioStatus Status() const;

private:
    void ThreadMain();
    // Runs one stream until it fails, the config changes or Stop(). Returns false on error.
    bool RunStream(const AudioConfig& cfg, uint64_t generation);
    void SetStatus(AudioState s, std::string message = {});
    bool ShouldRestart(uint64_t generation) const { return quit_ || generation_ != generation; }

    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::atomic<uint64_t> generation_{0};
    std::mutex wakeMutex_;
    std::condition_variable wake_;

    mutable std::mutex mutex_;
    AudioConfig config_;
    AudioStatus status_;

    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::atomic<uint32_t> volumeSerial_{0};
    std::atomic<float> level_{0.0f};
    std::atomic<double> bufferedMs_{0.0};
    std::atomic<double> delayMs_{0.0};
};

} // namespace pv
