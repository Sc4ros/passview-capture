#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "capture/MfCapture.h"

namespace pv {

// Synthetic capture card for testing without a console (--test-source).
//
// Sends 60 frames per second exactly like a UVC card would (NV12, or MJPEG through the real
// decoder), showing a "game" that runs at the rate given by a repeat pattern:
//   "2"      every picture twice  = 30 images/s game
//   "1"      60 images/s game
//   "2,3"    pictures shown 2 then 3 times = 24 images/s
//   "3"      20 images/s,  "2,1" = 40 images/s,  "1,1,2" = 45 images/s
//   "fixe"   a still picture (menu, pause)
// Segments separated by '/' play one after the other, each for segmentSeconds, then loop:
// "2/1/fixe/2,3" tests every transition in one run.
//
// The picture: a textured background panning under a static HUD, a large disc and a small fast
// ball moving across it, and a scene cut every 3 seconds of game time.
class TestSource {
public:
    struct Options {
        std::wstring pattern = L"2";
        uint32_t width = 1920, height = 1080;
        bool mjpeg = false;
        bool mjpegNoisy = false; // re-encode every copy with a different quality (imperfect card encoder)
        double segmentSeconds = 6.0;
        double fps = 60.0; // frames per second actually sent (the mode still says 60)
        // Not empty: sends these JPEG files (sorted by name, one per game picture, in a loop) instead of
        // drawing pictures: a card's real MJPEG, restart markers and all. Width and height come from them.
        std::wstring jpegDir;
    };

    // Returns false (and logs why) if the pattern cannot be parsed.
    static bool ParsePattern(const std::wstring& pattern, std::string* error = nullptr);

    TestSource() = default;
    ~TestSource() { Stop(); }
    TestSource(const TestSource&) = delete;
    TestSource& operator=(const TestSource&) = delete;

    bool Start(const Options& options, ICaptureSink* sink);
    void Stop();

private:
    struct Segment {
        std::vector<int> repeats; // empty = still picture
        std::string label;
    };
    struct Plane {
        std::vector<uint8_t> y, uv; // NV12 planes of the (larger) background
        uint32_t w = 0, h = 0;
    };

    static bool Parse(const std::wstring& pattern, std::vector<Segment>& out, std::string* error);
    void Run();
    void BuildBackground(Plane& bg, uint32_t seed);
    void RenderGameFrame(uint64_t g, std::vector<uint8_t>& nv12);
    void Emit(const std::vector<uint8_t>& nv12, int quality, void* tj, int64_t tArrival, uint64_t seq);
    void EmitBytes(const uint8_t* bytes, size_t size, int64_t tArrival, uint64_t seq);
    bool LoadJpegs();

    Options opt_;
    ICaptureSink* sink_ = nullptr;
    std::vector<Segment> segments_;
    std::vector<std::vector<uint8_t>> jpegs_; // --test-jpeg-dir
    Plane bg_[2];
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

} // namespace pv
