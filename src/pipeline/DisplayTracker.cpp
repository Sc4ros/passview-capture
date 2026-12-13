#include "pipeline/DisplayTracker.h"

#include <algorithm>

#include "util/Time.h"

namespace pv {

void SampleStats::Add(double v)
{
    if (values_.size() < capacity_) {
        values_.push_back(static_cast<float>(v));
    } else {
        values_[next_] = static_cast<float>(v);
        next_ = (next_ + 1) % capacity_;
    }
    ++total_;
}

void SampleStats::Reset()
{
    values_.clear();
    next_ = total_ = 0;
}

StatSummary SampleStats::Summary() const
{
    StatSummary s;
    if (values_.empty()) return s;
    std::vector<float> v = values_;
    double sum = 0;
    for (float x : v) sum += x;
    s.avg = sum / static_cast<double>(v.size());
    std::sort(v.begin(), v.end());
    s.max = v.back();
    s.p99 = v[std::min(v.size() - 1, static_cast<size_t>(static_cast<double>(v.size()) * 0.99))];
    return s;
}

void DisplayTracker::Presented(uint32_t presentId, bool video, int64_t tArrival, int64_t tPresented)
{
    Sent& s = sent_[presentId % sent_.size()];
    s = {presentId, true, video, tArrival, tPresented};
}

const DisplayTracker::Sent* DisplayTracker::Find(uint32_t id) const
{
    const Sent& s = sent_[id % sent_.size()];
    return s.valid && s.id == id ? &s : nullptr;
}

void DisplayTracker::Displayed(uint32_t presentId, uint32_t refresh, int64_t qpc)
{
    const Sent* now = Find(presentId);
    // Without VSync DXGI may give the time of an earlier refresh (the picture tore into it): only
    // times after the Present itself make sense.
    if (now && now->video && now->tArrival && qpc >= now->tPresented) {
        const double ms = time::ToMs(qpc - now->tArrival);
        toScreen_.Add(ms);
        screenSumMs_ += ms;
        ++screenCount_;
    }

    // Between the last observed present and this one: k pictures took r refreshes. Only counted
    // when every present in between showed video (UI-only redraws would blur the picture).
    if (haveLast_ && presentId != lastId_) {
        const uint32_t k = presentId - lastId_;
        const uint32_t r = refresh - lastRefresh_;
        bool allVideo = k <= sent_.size() / 2;
        for (uint32_t id = lastId_; allVideo && id != presentId; ++id) {
            const Sent* s = Find(id);
            allVideo = s && s->video;
        }
        if (allVideo && r < 600) {
            pictures_ += k;
            if (r > k) repeats_ += r - k;
            else skipped_ += k - r;
        }
    }
    haveLast_ = true;
    lastId_ = presentId;
    lastRefresh_ = refresh;
}

void DisplayTracker::Reset()
{
    sent_ = {};
    haveLast_ = false;
    pictures_ = repeats_ = skipped_ = 0;
    toScreen_.Reset();
    screenSumMs_ = 0;
    screenCount_ = 0;
}

} // namespace pv
