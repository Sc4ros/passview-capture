#include "pipeline/LatencyStats.h"

#include <algorithm>
#include <cstdio>
#include <format>

#include "util/Time.h"

namespace pv {

void LatencyStats::Add(const FrameTiming& t)
{
    ring_[head_] = t;
    if (t.gpuMs < 0)
        for (EarlyGpu& e : early_)
            if (e.ms >= 0 && e.seq == t.seq) {
                ring_[head_].gpuMs = e.ms;
                e = EarlyGpu{};
                break;
            }
    head_ = (head_ + 1) % kCapacity;
    count_ = std::min(count_ + 1, kCapacity);
}

void LatencyStats::SetGpuTime(uint64_t seq, float ms)
{
    // GPU results arrive a few frames late: search the recent records only.
    for (size_t k = 0; k < std::min<size_t>(count_, 16); ++k) {
        FrameTiming& f = ring_[(head_ + kCapacity - 1 - k) % kCapacity];
        if (f.seq == seq) {
            f.gpuMs = ms;
            return;
        }
    }
    early_[earlyNext_] = EarlyGpu{seq, ms}; // its record comes later
    earlyNext_ = (earlyNext_ + 1) % early_.size();
}

void LatencyStats::Reset()
{
    head_ = 0;
    count_ = 0;
    early_ = {};
    earlyNext_ = 0;
}

template <class F> StatSummary LatencyStats::Summarize(size_t window, F metric) const
{
    thread_local std::vector<double> values;
    values.clear();
    const size_t n = std::min(window, count_);
    for (size_t i = count_ - n; i < count_; ++i) {
        const double v = metric(At(i), i);
        if (v >= 0.0) values.push_back(v);
    }
    StatSummary s;
    if (values.empty()) return s;
    double sum = 0;
    for (double v : values) sum += v;
    s.avg = sum / static_cast<double>(values.size());
    std::sort(values.begin(), values.end());
    s.max = values.back();
    s.p99 = values[std::min(values.size() - 1, static_cast<size_t>(static_cast<double>(values.size()) * 0.99))];
    return s;
}

StatSummary LatencyStats::ArrivalToPresent(size_t w) const
{
    return Summarize(w, [](const FrameTiming& f, size_t) { return time::ToMs(f.tPresented - f.tArrival); });
}

StatSummary LatencyStats::ArrivalToDecoded(size_t w) const
{
    return Summarize(w, [](const FrameTiming& f, size_t) {
        return f.tDecoded ? time::ToMs(f.tDecoded - f.tArrival) : -1.0;
    });
}

StatSummary LatencyStats::DecodedToPresent(size_t w) const
{
    return Summarize(w, [](const FrameTiming& f, size_t) {
        return time::ToMs(f.tPresented - (f.tDecoded ? f.tDecoded : f.tArrival));
    });
}

StatSummary LatencyStats::DeviceToArrival(size_t w) const
{
    return Summarize(w, [](const FrameTiming& f, size_t) {
        return f.tDevice ? time::ToMs(f.tArrival - f.tDevice) : -1.0;
    });
}

StatSummary LatencyStats::Gpu(size_t w) const
{
    return Summarize(w, [](const FrameTiming& f, size_t) { return static_cast<double>(f.gpuMs); });
}

StatSummary LatencyStats::PresentInterval(size_t w) const
{
    return Summarize(w, [this](const FrameTiming& f, size_t i) {
        return i == 0 ? -1.0 : time::ToMs(f.tPresented - At(i - 1).tPresented);
    });
}

void LatencyStats::History(size_t n, std::vector<float>& latencyMs, std::vector<float>& intervalMs) const
{
    latencyMs.clear();
    intervalMs.clear();
    n = std::min(n, count_);
    for (size_t i = count_ - n; i < count_; ++i) {
        const FrameTiming& f = At(i);
        latencyMs.push_back(static_cast<float>(time::ToMs(f.tPresented - f.tArrival)));
        intervalMs.push_back(i == 0 ? 0.0f : static_cast<float>(time::ToMs(f.tPresented - At(i - 1).tPresented)));
    }
}

bool LatencyStats::ExportCsv(const std::filesystem::path& file) const
{
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    FILE* fp = _wfopen(file.c_str(), L"wb");
    if (!fp) return false;
    fputs("seq,arrival_ms,driver_to_arrival_ms,arrival_to_decoded_ms,arrival_to_uploaded_ms,arrival_to_present_ms,"
          "gpu_ms,present_interval_ms\n",
        fp);
    const int64_t t0 = count_ ? At(0).tArrival : 0;
    for (size_t i = 0; i < count_; ++i) {
        const FrameTiming& f = At(i);
        const std::string line = std::format("{},{:.3f},{},{},{:.3f},{:.3f},{},{}\n", f.seq, time::ToMs(f.tArrival - t0),
            f.tDevice ? std::format("{:.3f}", time::ToMs(f.tArrival - f.tDevice)) : std::string(),
            f.tDecoded ? std::format("{:.3f}", time::ToMs(f.tDecoded - f.tArrival)) : std::string(),
            time::ToMs(f.tUploaded - f.tArrival), time::ToMs(f.tPresented - f.tArrival),
            f.gpuMs >= 0 ? std::format("{:.3f}", f.gpuMs) : std::string(),
            i ? std::format("{:.3f}", time::ToMs(f.tPresented - At(i - 1).tPresented)) : std::string());
        fputs(line.c_str(), fp);
    }
    fclose(fp);
    return true;
}

} // namespace pv
