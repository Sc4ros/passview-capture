#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "pipeline/LatencyStats.h"

namespace pv {

// A list of values (milliseconds) and its summary; keeps the newest `capacity` values.
class SampleStats {
public:
    explicit SampleStats(size_t capacity = 20000) : capacity_(capacity) {}
    void Add(double v);
    void Reset();
    size_t Count() const { return total_; }
    StatSummary Summary() const;

private:
    size_t capacity_;
    std::vector<float> values_;
    size_t next_ = 0, total_ = 0;
};

// What really reached the screen, from DXGI's frame statistics: how many screen refreshes each
// video picture stayed on (one per refresh is smooth; a picture shown for two refreshes while the
// next was due is a repeat, felt as a stutter) and when real pictures appeared.
class DisplayTracker {
public:
    // After each Present: its DXGI id, whether it showed video, the arrival time of the real
    // picture it showed (0 for a computed or held picture, or none) and when Present returned.
    void Presented(uint32_t presentId, bool video, int64_t tArrival, int64_t tPresented);
    // Newest present that reached the screen (frame statistics): at which refresh, and when.
    void Displayed(uint32_t presentId, uint32_t refresh, int64_t qpc);
    void Reset();

    uint64_t Pictures() const { return pictures_; } // video pictures measured
    uint64_t Repeats() const { return repeats_; }   // extra refreshes where the next picture was late
    uint64_t Skipped() const { return skipped_; }   // pictures replaced before a refresh showed them
    StatSummary ArrivalToScreen() const { return toScreen_.Summary(); }
    // Every arrival -> screen delay measured since Reset(): their sum and count (averages over a while).
    double ScreenSumMs() const { return screenSumMs_; }
    uint64_t ScreenCount() const { return screenCount_; }

private:
    struct Sent {
        uint32_t id = 0;
        bool valid = false, video = false;
        int64_t tArrival = 0, tPresented = 0;
    };
    const Sent* Find(uint32_t id) const;

    std::array<Sent, 64> sent_{};
    bool haveLast_ = false;
    uint32_t lastId_ = 0, lastRefresh_ = 0;
    uint64_t pictures_ = 0, repeats_ = 0, skipped_ = 0;
    SampleStats toScreen_;
    double screenSumMs_ = 0;
    uint64_t screenCount_ = 0;
};

} // namespace pv
