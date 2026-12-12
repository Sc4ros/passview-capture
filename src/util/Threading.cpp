#include "util/Threading.h"

#include <avrt.h>
#include <timeapi.h>

#include "util/Log.h"
#include "util/Strings.h"

namespace pv {

MmcssScope::MmcssScope(const wchar_t* task, int avrtPriority)
{
    DWORD taskIndex = 0;
    handle_ = AvSetMmThreadCharacteristicsW(task, &taskIndex);
    if (!handle_) {
        log::Warn("MMCSS: impossible d'enregistrer le thread en tâche « {} », erreur {}", Utf8(task), GetLastError());
        return;
    }
    if (!AvSetMmThreadPriority(handle_, static_cast<AVRT_PRIORITY>(avrtPriority))) {
        log::Warn("MMCSS: AvSetMmThreadPriority a échoué, erreur {}", GetLastError());
    }
}

MmcssScope::~MmcssScope()
{
    if (handle_) AvRevertMmThreadCharacteristics(handle_);
}

void DisablePowerThrottling()
{
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
#ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
    state.ControlMask |= PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
#endif
    state.StateMask = 0; // 0 = throttling OFF for every bit in ControlMask
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state))) {
        log::Warn("SetProcessInformation(PowerThrottling) a échoué, erreur {}", GetLastError());
    }
    // Timed waits (an in-between waiting for RIFE, for instance) last what they say, not up to the
    // next 15.6 ms tick of Windows' default timer: a 6 ms wait could otherwise take 15.6 ms and
    // make the next captured frame wait, or be dropped.
    if (timeBeginPeriod(1) != TIMERR_NOERROR) log::Warn("timeBeginPeriod(1) a échoué");
    if (!SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS)) {
        log::Warn("SetPriorityClass a échoué, erreur {}", GetLastError());
    }
}

void SetCurrentThreadName(const wchar_t* name) { SetThreadDescription(GetCurrentThread(), name); }

} // namespace pv
