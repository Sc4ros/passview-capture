#pragma once

#include <windows.h>

#include <string>

#include "util/Log.h"

namespace pv {

// "0x80070005 Accès refusé." — uses system and Media Foundation message tables.
std::string HrToString(HRESULT hr);

} // namespace pv

// Every Windows/COM call goes through one of these: failures are logged with the
// failing expression and location, then propagated, never ignored.
#define PV_CHECK(expr)                                                                                         \
    do {                                                                                                       \
        const HRESULT pv_hr_ = (expr);                                                                         \
        if (FAILED(pv_hr_)) {                                                                                  \
            ::pv::log::Error("{} -> {} ({}:{})", #expr, ::pv::HrToString(pv_hr_), __FILE__, __LINE__);        \
            return pv_hr_;                                                                                     \
        }                                                                                                      \
    } while (0)

// Same, but only logs (for best-effort calls whose failure is not fatal).
#define PV_LOG_IF_FAILED(expr)                                                                                 \
    [&]() -> HRESULT {                                                                                         \
        const HRESULT pv_hr_ = (expr);                                                                         \
        if (FAILED(pv_hr_)) ::pv::log::Warn("{} -> {} ({}:{})", #expr, ::pv::HrToString(pv_hr_), __FILE__, __LINE__); \
        return pv_hr_;                                                                                         \
    }()
