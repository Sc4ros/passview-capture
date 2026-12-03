#pragma once

#include <windows.h>

#include <cstdint>

// All PassView timestamps are raw QueryPerformanceCounter ticks: the same clock
// Media Foundation, DXGI and PresentMon use, so measurements line up exactly.
namespace pv::time {

inline int64_t Frequency()
{
    static const int64_t f = [] {
        LARGE_INTEGER v;
        QueryPerformanceFrequency(&v);
        return v.QuadPart;
    }();
    return f;
}

inline int64_t Now()
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}

inline double ToMs(int64_t ticks) { return static_cast<double>(ticks) * 1000.0 / static_cast<double>(Frequency()); }

inline int64_t FromMs(double ms) { return static_cast<int64_t>(ms * static_cast<double>(Frequency()) / 1000.0); }

// Converts a QPC value expressed in 100 ns units (as Media Foundation does) to QPC ticks.
inline int64_t FromHns(int64_t hns)
{
    return static_cast<int64_t>(static_cast<double>(hns) * static_cast<double>(Frequency()) / 1e7);
}

} // namespace pv::time
