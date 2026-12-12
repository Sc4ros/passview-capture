#pragma once

#include <windows.h>

namespace pv {

// Registers the calling thread with the Multimedia Class Scheduler Service
// ("Games", "Capture", "Pro Audio"...). The thread gets scheduled ahead of normal
// work and is protected from priority starvation. Unregisters in the destructor.
class MmcssScope {
public:
    MmcssScope(const wchar_t* task, int avrtPriority /* AVRT_PRIORITY */);
    ~MmcssScope();
    MmcssScope(const MmcssScope&) = delete;
    MmcssScope& operator=(const MmcssScope&) = delete;
    bool Active() const { return handle_ != nullptr; }

private:
    HANDLE handle_ = nullptr;
};

// Windows 11 may move background processes to efficiency cores (EcoQoS) — e.g. when
// OBS has the focus. PassView opts out: latency must not depend on window focus.
// Also asks for 1 ms timer precision (timed waits otherwise round up to 15.6 ms).
void DisablePowerThrottling();

void SetCurrentThreadName(const wchar_t* name);

} // namespace pv
