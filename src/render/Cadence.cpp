#include "render/Cadence.h"

#include <algorithm>
#include <bit>

namespace pv {
namespace {

// Among the last 16 frames (30 images/s = 8 copies + 8 new pictures, 24 = ~10 copies,
// 20 = ~11, 40 = ~5): generation starts with at least 7 copies and 4 new pictures, so games
// at 40 images/s and more are left alone (a midpoint picture would not make them smoother).
// It stops when copies get rare (game back to 40-60 images/s) or new pictures do (still image,
// menu, pause: nothing to interpolate, so no reason to delay anything).
constexpr int kEnterDups = 7;
constexpr int kEnterNew = 4;
constexpr int kLeaveDups = 5; // 40 images/s gives 5-6 copies: stop (and 7 are needed to start again)
constexpr int kLeaveNew = 1;
// Copies must be spread out, not bunched: "new, copy" must alternate at least this often in the
// 16-frame window. A 60 images/s game turning into a still image (9 new then 7 copies) is not a
// 30 images/s game.
constexpr int kEnterRhythm = 6; // 30 images/s = 8, 24 = 6-7, 40 = 5 at most (20 = 5: fast start)
// Fast start: the last 8 frames already show a clean "new, copy, new, copy" rhythm (never two
// new pictures in a row): no need to wait for a full 16-frame window of it. But the window must hold
// a few new pictures: a still image where something small blinks is not a game at 30 images/s.
constexpr int kFastWindow = 8;
constexpr int kFastMin = 3;
constexpr int kFastFresh = 5;

// Stopping (at 60 frames per second).
// Too fast for 2 s. Shorter moments do not count: a game at 30 images/s often runs faster for half a
// second or a second (a player's log: 74 pauses in 2 h, 60 of them over within 2 s), and each stop and
// restart is a jolt and a 33 ms jump of the sound. Meanwhile copies still get their in-between and new
// pictures go on screen one frame later, so the faster moment stays smooth.
constexpr int kFastFrames = 120;
constexpr int kStillFrames = 300; // still for 5 s: a moment without motion in a game does not count
// Starting again after a stop: at once if the 30 images/s rhythm had lasted, otherwise after 1 s, then
// 2, 4, 8 s as long as it keeps stopping early (a game that swings between 30 and 60 images/s); but
// 1.5 s of clean rhythm always starts it.
constexpr int kGoodRun = 180;
constexpr int kHoldFirst = 60;
constexpr int kHoldMax = 480;
constexpr int kSettled = 90;
// Right after the game ran faster than 30 images/s for a while (a 60 images/s game dipping now and then,
// a fluid menu), a short moment at 30 images/s is not enough: the rhythm must last 0.5 s. "For a while":
// over the last ~5 s (kRecentFrames), more than kRecentFast frames whose window showed over 30 images/s.
constexpr float kRecentFrames = 300.0f;
constexpr float kRecentFast = 60.0f;
constexpr int kSettledAfterFast = 30;

// A frame is a copy when it differs from the newest picture by less than this share of what that
// picture itself changed: with slow motion the pictures differ little, so copies must differ less.
constexpr float kCopyShare = 0.4f;

} // namespace

void Cadence::Reset()
{
    const float minLimit = minLimit_;
    *this = Cadence{};
    minLimit_ = minLimit;
}

float Cadence::CopyNoise() const
{
    const size_t n = static_cast<size_t>(std::min<uint64_t>(seen_, changes_.size()));
    if (n < changes_.size()) return kMaxLimit; // not known yet
    return *std::min_element(changes_.begin(), changes_.end());
}

float Cadence::CopyLimit() const
{
    // A compressed source: the lowest limit follows how much its copies differ. 1.3.9 to 1.3.11 always
    // kept 10 levels with the card's JPEG, though most cards' encoders give the very same bytes for the
    // same picture: slow motion was taken for copies, and a player's game held hundreds of pictures one
    // frame more each minute ("copies up to 10.0" in the log). Exact copies give the NV12 limit back.
    // Raised above the NV12 limit only when the last 16 frames really split into two kinds: copies that
    // differ by about the noise, and new pictures well above it. All alike (a 60 images/s game in slow
    // motion, a still picture): nothing to raise it for.
    if (seen_ >= changes_.size() &&
        std::count_if(changes_.begin(), changes_.end(), [](float c) { return c < kExactCopy; }) >= kExactMin) {
        // Exact copies: no need to guess from how much the last picture moved. After fast motion the scaled
        // limit reached 10 levels, and a slow picture right after (2-10 levels on a player's card) was
        // taken for a copy and held one more frame.
        return kExactLimit;
    }
    // Before 16 frames are known, the NV12 limit: starting high would take a slow 60 images/s game's
    // pictures for copies, and the changes measured from then on would keep it that way.
    float lo = minLimit_;
    if (minLimit_ > kMinLimitRaw) {
        lo = kMinLimitRaw;
        if (seen_ < changes_.size()) return std::clamp(kCopyShare * lastChange_, lo, kMaxLimit);
        const float raised = std::clamp(2.0f * CopyNoise() + 2.0f, kMinLimitRaw, minLimit_);
        const auto above = std::count_if(changes_.begin(), changes_.end(), [&](float c) { return c > raised; });
        const auto n = static_cast<std::ptrdiff_t>(changes_.size());
        if (above >= 4 && n - above >= 4) lo = raised;
    }
    return std::clamp(kCopyShare * lastChange_, lo, kMaxLimit);
}

std::string Cadence::History() const
{
    std::string bits;
    for (int i = static_cast<int>(std::min<uint64_t>(seen_, 16)) - 1; i >= 0; --i) bits += (history_ >> i) & 1u ? 'c' : 'N';
    return bits;
}

Cadence::Event Cadence::Add(bool copy, float change)
{
    if (!copy) lastChange_ = change;
    history_ = (history_ << 1) | (copy ? 1u : 0u);
    changes_[seen_ % changes_.size()] = change;
    ++seen_;

    const int window = static_cast<int>(std::min<uint64_t>(seen_, 16));
    const uint32_t dup16 = history_ & 0xFFFFu, fresh16 = ~history_ & 0xFFFFu;
    const int dups = std::popcount(dup16);
    const int fresh = window - dups;
    const int rhythm = std::popcount((fresh16 >> 1) & dup16); // a new picture, then its copy
    const uint32_t freshBits = ~history_ & 0xFFu;             // last 8 frames, 1 = new picture
    const int fastDups = std::popcount(history_ & 0xFFu);
    const bool full = window >= 16;
    const bool fastRhythm = seen_ >= kFastWindow && fastDups >= kFastMin && kFastWindow - fastDups >= kFastMin &&
                            (freshBits & (freshBits >> 1)) == 0;
    const bool rhythmic = full && dups >= kEnterDups && fresh >= kEnterNew && rhythm >= kEnterRhythm;
    settled_ = rhythmic ? settled_ + 1 : 0;
    if (holdOff_ > 0) --holdOff_;
    recentFast_ += ((full && dups <= kLeaveDups ? 1.0f : 0.0f) - recentFast_) / kRecentFrames;

    if (!active_) {
        const bool start = rhythmic || (fastRhythm && (!full || fresh >= kFastFresh));
        if (!start || (holdOff_ > 0 && settled_ < kSettled)) return Event::None;
        if (recentFast_ * kRecentFrames > kRecentFast && settled_ < kSettledAfterFast) return Event::None;
        active_ = true;
        rhythmic_ = fastFor_ = stillFor_ = 0;
        return Event::Started;
    }
    if (rhythmic || fastRhythm) ++rhythmic_;
    // Judged on a full window, and never while the last 8 frames still show the 30 images/s
    // rhythm (right after a fast start, the window still holds the frames before it).
    fastFor_ = full && !fastRhythm && dups <= kLeaveDups ? fastFor_ + 1 : 0;
    stillFor_ = full && fresh <= kLeaveNew ? stillFor_ + 1 : 0;
    if (fastFor_ >= kFastFrames) {
        active_ = false;
        penalty_ = rhythmic_ >= kGoodRun ? 0 : std::clamp(penalty_ * 2, kHoldFirst, kHoldMax);
        holdOff_ = penalty_;
        return Event::TooFast;
    }
    if (stillFor_ >= kStillFrames) {
        active_ = false;
        return Event::Still;
    }
    return Event::None;
}

} // namespace pv
