#include "util/Threading.h"

#include <avrt.h>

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
    if (!SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS)) {
        log::Warn("SetPriorityClass a échoué, erreur {}", GetLastError());
    }
}

void SetCurrentThreadName(const wchar_t* name) { SetThreadDescription(GetCurrentThread(), name); }

} // namespace pv
