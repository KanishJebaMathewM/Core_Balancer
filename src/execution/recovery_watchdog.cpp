#include "recovery_watchdog.h"

#include <chrono>

namespace corebalancer {

RecoveryWatchdog::RecoveryWatchdog(std::uint64_t watchdog_id,
                                   std::uint64_t controller_id) noexcept
    : watchdog_id_(watchdog_id), controller_id_(controller_id)
{}

RecoveryWatchdogResult RecoveryWatchdog::reconcile(ActionJournal& journal,
                                                   ExecutionBackend& backend,
                                                   bool controller_alive) noexcept
{
    RecoveryWatchdogResult result;
    if (emergency_off_) { result.state = RecoveryWatchdogState::unresolved; }
    else if (!controller_alive) { result.state = RecoveryWatchdogState::controller_lost; }

    const auto recovery = journal.reconcile();
    result.unresolved_actions = recovery.unresolved_action_ids.size();
    result.reconciled_actions = recovery.rollback_action_ids.size();
    const auto ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());

    for (const auto& action_id : recovery.rollback_action_ids) {
        const ActionJournalRecord* latest = nullptr;
        for (const auto& record : recovery.records) {
            if (record.action_id == action_id) { latest = &record; }
        }
        if (!latest || latest->controller_id != controller_id_) {
            ++result.duplicate_actions;
            continue;
        }
        if (emergency_off_ || !controller_alive) {
            ActionJournalRecord restore;
            restore.sequence = journal.reconcile().next_sequence;
            restore.action_id = action_id;
            restore.controller_id = controller_id_;
            restore.lease_id = latest->lease_id;
            restore.created_unix_ms = latest->created_unix_ms;
            restore.updated_unix_ms = ms;
            restore.expires_unix_ms = latest->expires_unix_ms;
            restore.pid = latest->pid;
            restore.creation_100ns = latest->creation_100ns;
            restore.original_priority = latest->original_priority;
            restore.intended_priority = latest->intended_priority;
            restore.observed_priority = latest->observed_priority;
            restore.state = ActionJournalState::restore_pending;
            if (!journal.append(restore)) {
                ++result.duplicate_actions;
                continue;
            }

            StableProcessIdentity identity{latest->pid, latest->creation_100ns};
            const auto preflight = backend.preflight(identity);
            if (!preflight.available || !preflight.identity_match) {
                restore.sequence = journal.reconcile().next_sequence;
                restore.state = ActionJournalState::unresolved;
                restore.updated_unix_ms = ms;
                journal.append(restore);
                continue;
            }
            const auto current = backend.readback();
            if (!current.accepted || current.observed_priority != latest->intended_priority) {
                restore.sequence = journal.reconcile().next_sequence;
                restore.state = ActionJournalState::invalidated;
                restore.updated_unix_ms = ms;
                restore.observed_priority = current.observed_priority;
                journal.append(restore);
                continue;
            }
            const auto restored = backend.restore(latest->intended_priority,
                                                   latest->original_priority);
            if (!restored.accepted) {
                restore.sequence = journal.reconcile().next_sequence;
                restore.state = ActionJournalState::terminal_failure;
                restore.updated_unix_ms = ms;
                restore.observed_priority = restored.observed_priority;
                journal.append(restore);
                continue;
            }
            const auto verified = backend.readback();
            restore.sequence = journal.reconcile().next_sequence;
            restore.updated_unix_ms = ms;
            restore.observed_priority = verified.observed_priority;
            restore.state = verified.accepted &&
                                   verified.observed_priority == latest->original_priority
                               ? ActionJournalState::restored_verified
                               : ActionJournalState::unresolved;
            journal.append(restore);
        }
    }

    if (result.duplicate_actions != 0) {
        result.state = RecoveryWatchdogState::duplicate_prevented;
    } else if (result.unresolved_actions != 0) {
        result.state = RecoveryWatchdogState::unresolved;
    } else if (result.reconciled_actions != 0) {
        result.state = RecoveryWatchdogState::reconciled;
    }
    return result;
}

} // namespace corebalancer
