#pragma once

#include "action_journal.h"
#include "execution_controller.h"

#include <cstdint>

namespace corebalancer {

enum class RecoveryWatchdogState {
    healthy,
    controller_lost,
    watchdog_failed,
    reconciled,
    unresolved,
    duplicate_prevented
};

struct RecoveryWatchdogResult {
    RecoveryWatchdogState state = RecoveryWatchdogState::healthy;
    std::uint64_t reconciled_actions = 0;
    std::uint64_t unresolved_actions = 0;
    std::uint64_t duplicate_actions = 0;
};

class RecoveryWatchdog {
public:
    RecoveryWatchdog(std::uint64_t watchdog_id,
                    std::uint64_t controller_id) noexcept;

    RecoveryWatchdogResult reconcile(ActionJournal& journal,
                                     ExecutionBackend& backend,
                                     bool controller_alive) noexcept;
    void emergency_off() noexcept { emergency_off_ = true; }
    bool emergency_off_latched() const noexcept { return emergency_off_; }

private:
    std::uint64_t watchdog_id_;
    std::uint64_t controller_id_;
    bool emergency_off_ = false;
};

} // namespace corebalancer
