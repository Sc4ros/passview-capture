#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace pv {

// Finds out, from the captured frames, at which pace the game really sends new pictures, and decides
// when generated frames are worth showing (a game at 30 images/s or less on a 60 Hz signal). CPU only,
// a few operations per frame.
//
// Each switch on or off moves the picture by 33 ms (the delay of generated frames), which the player
// sees as a hitch. So it starts fast, but it does not stop for a moment without motion or for a short
// burst of 60 images/s, and a game that keeps going back and forth has to settle first.
class Cadence {
public:
    enum class Event { None, Started, TooFast, Still }; // the last two: stopped, and why

    void Reset(); // new source, option toggled: everything is forgotten

    // Is a frame a copy of the newest picture? change: PictureChange() between the two.
    bool IsCopy(float change) const { return change <= CopyLimit(); }
    // Counts one captured frame: a copy, or a new picture (and how much it changed).
    Event Add(bool copy, float change);

    bool Active() const { return active_; }
    float CopyLimit() const;
    std::string History() const; // last 16 frames, oldest first: N = new picture, c = copy

    // Smallest limit between a copy and a new picture, in brightness levels. Cards that send the
    // picture uncompressed give copies with (almost) no difference at all: a low limit sees slow
    // motion. Compressed pictures (MJPEG) may differ a little from one copy to the next: up to kMaxLimit,
    // following how much its copies really differ (CopyNoise()).
    void SetMinLimit(float levels) { minLimit_ = levels; }
    // The smallest change among the last 16 frames: in a game at 30 images/s, how much two copies differ.
    float CopyNoise() const;

    static constexpr float kMaxLimit = 10.0f;
    static constexpr float kMinLimitRaw = 2.0f;
    // A source whose copies are exact (a digital console through a card whose encoder, or Windows'
    // decoder, gives the same output for the same picture): at least kExactMin of the last 16 frames
    // changed by less than kExactCopy, and then anything above kExactLimit is a new picture.
    static constexpr float kExactCopy = 0.5f;
    static constexpr float kExactLimit = 1.0f;
    static constexpr int kExactMin = 4;

private:
    float minLimit_ = kMaxLimit;
    float lastChange_ = kMaxLimit * 10; // how much the last new picture changed
    std::array<float, 16> changes_{};   // the last 16 frames' changes (ring, newest at seen_ % 16)
    uint32_t history_ = 0;              // 1 bit per frame, newest in bit 0, 1 = copy
    uint64_t seen_ = 0;                 // frames since Reset()
    bool active_ = false;
    int settled_ = 0;   // frames in a row with a clean 30 images/s rhythm
    int rhythmic_ = 0;  // while active: frames that showed that rhythm
    int fastFor_ = 0;   // while active: frames in a row that call for stopping (game too fast)...
    int stillFor_ = 0;  // ...(nothing moves)
    int holdOff_ = 0;   // frames to wait before starting again
    int penalty_ = 0;   // last hold off given
    float recentFast_ = 0; // share of the last ~5 s spent above 30 images/s
};

} // namespace pv
