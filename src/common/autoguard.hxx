// SPDX-License-Identifier: MIT
// Pure integer C++17 AutoGuard policy helper for EpiCdsp.sys.
// Gates crash-loop lockout behind opt-in Parameters\EnableAutoGuard (default 0 = OFF)
// so unrelated reboots within 60s never permanently lock out CDSP on verified SoCs.
#pragma once

#include <stdint.h>

namespace epi::cdsp {

enum class AutoStartAction : uint8_t {
    Skip = 0,         // AutoConnect != 1: leave driver idle until demand open
    StartUnguarded,   // AutoConnect == 1, EnableAutoGuard != 1: start without reading/writing AutoGuard
    StartGuarded,     // AutoConnect == 1, EnableAutoGuard == 1, AutoGuard == 0: arm guard & start
    BlockedByGuard,   // AutoConnect == 1, EnableAutoGuard == 1, AutoGuard != 0: refuse auto-connect
};

// Evaluates AutoStart policy. `readAutoGuard` is invoked ONLY when both AutoConnect and
// EnableAutoGuard are enabled, ensuring AutoGuard is never read when disabled.
template <typename ReadGuardFn>
inline AutoStartAction DecideAutoStart(bool autoConnect, bool enableAutoGuard,
                                       ReadGuardFn&& readAutoGuard) noexcept {
    if (!autoConnect) {
        return AutoStartAction::Skip;
    }
    if (!enableAutoGuard) {
        return AutoStartAction::StartUnguarded;
    }
    return (readAutoGuard() != 0u) ? AutoStartAction::BlockedByGuard
                                   : AutoStartAction::StartGuarded;
}

inline bool ShouldWriteAutoGuard(bool automatic, bool guardPending) noexcept {
    return automatic && guardPending;
}

}  // namespace epi::cdsp
