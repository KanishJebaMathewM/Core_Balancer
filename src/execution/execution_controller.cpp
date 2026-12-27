#include "execution_controller.h"

#include <chrono>

namespace corebalancer {
namespace {

std::uint64_t journal_time_ms()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

} // namespace

LeaseExecutionController::LeaseExecutionController(std::uint64_t controller_id,
                                                   ActionJournal* journal) noexcept
    : controller_id_(controller_id), journal_(journal)
{}

bool LeaseExecutionController::append(ActionJournalState state, std::uint64_t updated_ms,
                                     std::uint32_t observed_priority) noexcept
{
    if (!journal_) { return true; }
    const auto recovery = journal_->reconcile();
    ActionJournalRecord record;
    record.sequence = recovery.next_sequence;
    record.action_id = result_.action_id;
    record.controller_id = controller_id_;
    record.lease_id = result_.lease_id;
    record.created_unix_ms = updated_ms;
    record.updated_unix_ms = updated_ms;
    record.expires_unix_ms = record.created_unix_ms + static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(request_.lease_duration).count());
    record.pid = request_.identity.pid;
    record.creation_100ns = request_.identity.creation_100ns;
    record.original_priority = request_.original_priority;
    record.intended_priority = request_.intended_priority;
    record.observed_priority = observed_priority;
    record.state = state;
    return journal_->append(record);
}

bool LeaseExecutionController::execute(const ExecutionRequest& request,
                                       ExecutionBackend& backend,
                                       std::chrono::steady_clock::time_point now) noexcept
{
    if (emergency_off_ || result_.state != ExecutionActionState::idle) { return false; }
    if (request.identity.pid == 0 || request.identity.creation_100ns == 0 ||
        request.lease_duration <= std::chrono::steady_clock::duration::zero() ||
        request.original_priority == 0 || request.intended_priority == 0) {
        result_.state = ExecutionActionState::terminal_failure;
        result_.stop = ExecutionStopCause::preflight_failed;
        return false;
    }
    request_ = request;
    result_.action_id = static_cast<std::uint64_t>(now.time_since_epoch().count()) ^ controller_id_;
    result_.lease_id = result_.action_id ^ request_.identity.creation_100ns;
    const auto ms = journal_time_ms();
    result_.state = ExecutionActionState::prepared;
    if (!append(ActionJournalState::prepared, ms, request.original_priority)) {
        result_.state = ExecutionActionState::terminal_failure;
        result_.stop = ExecutionStopCause::write_failed;
        return false;
    }

    const auto preflight = backend.preflight(request.identity);
    if (!preflight.available || !preflight.identity_match || !preflight.eligible) {
        result_.state = ExecutionActionState::invalidated;
        result_.stop = ExecutionStopCause::preflight_failed;
        append(ActionJournalState::invalidated, ms, preflight.observed_priority);
        return false;
    }
    if (preflight.observed_priority != request.original_priority) {
        result_.state = ExecutionActionState::invalidated;
        result_.stop = ExecutionStopCause::external_change;
        append(ActionJournalState::invalidated, ms, preflight.observed_priority);
        return false;
    }

    result_.state = ExecutionActionState::applying;
    const auto applied = backend.apply(request.original_priority, request.intended_priority);
    if (!applied.accepted) {
        result_.state = ExecutionActionState::terminal_failure;
        result_.stop = ExecutionStopCause::write_failed;
        append(ActionJournalState::terminal_failure, ms, applied.observed_priority);
        return false;
    }
    const auto verified = backend.readback();
    if (!verified.accepted || verified.observed_priority != request.intended_priority) {
        result_.state = ExecutionActionState::ambiguous_application;
        result_.stop = ExecutionStopCause::verification_failed;
        append(ActionJournalState::ambiguous_application, ms, verified.observed_priority);
        return false;
    }
    expires_ = now + request.lease_duration;
    result_.observed_priority = verified.observed_priority;
    result_.state = ExecutionActionState::applied_verified;
    append(ActionJournalState::applied_verified, ms, verified.observed_priority);
    return true;
}

void LeaseExecutionController::restore(ExecutionStopCause stop,
                                       ExecutionBackend& backend) noexcept
{
    if (result_.state != ExecutionActionState::applied_verified &&
        result_.state != ExecutionActionState::ambiguous_application) {
        return;
    }
    result_.stop = stop;
    result_.state = ExecutionActionState::restore_pending;
    const auto ms = journal_time_ms();
    append(ActionJournalState::restore_pending, ms, result_.observed_priority);

    const auto preflight = backend.preflight(request_.identity);
    if (!preflight.available || !preflight.identity_match) {
        result_.state = ExecutionActionState::unresolved;
        append(ActionJournalState::unresolved, ms, preflight.observed_priority);
        return;
    }
    const auto current = backend.readback();
    if (!current.accepted) {
        result_.state = ExecutionActionState::unresolved;
        append(ActionJournalState::unresolved, ms, current.observed_priority);
        return;
    }
    if (current.observed_priority != request_.intended_priority) {
        result_.state = ExecutionActionState::invalidated;
        append(ActionJournalState::invalidated, ms, current.observed_priority);
        result_.stop = ExecutionStopCause::external_change;
        return;
    }
    const auto restored = backend.restore(request_.intended_priority, request_.original_priority);
    if (!restored.accepted) {
        result_.state = ExecutionActionState::terminal_failure;
        append(ActionJournalState::terminal_failure, ms, restored.observed_priority);
        result_.stop = ExecutionStopCause::write_failed;
        return;
    }
    const auto verified = backend.readback();
    if (!verified.accepted || verified.observed_priority != request_.original_priority) {
        result_.state = ExecutionActionState::unresolved;
        append(ActionJournalState::unresolved, ms, verified.observed_priority);
        result_.stop = ExecutionStopCause::verification_failed;
        return;
    }
    result_.observed_priority = verified.observed_priority;
    result_.state = ExecutionActionState::restored_verified;
    append(ActionJournalState::restored_verified, ms, verified.observed_priority);
}

void LeaseExecutionController::tick(std::chrono::steady_clock::time_point now,
                                    ExecutionBackend& backend,
                                    bool monitoring,
                                    bool evidence_fresh) noexcept
{
    if (result_.state != ExecutionActionState::applied_verified) { return; }
    if (emergency_off_) {
        restore(ExecutionStopCause::emergency_off, backend);
    } else if (!monitoring) {
        restore(ExecutionStopCause::monitoring_off, backend);
    } else if (!evidence_fresh) {
        restore(ExecutionStopCause::stale_evidence, backend);
    } else if (now >= expires_) {
        restore(ExecutionStopCause::lease_expired, backend);
    } else {
        const auto preflight = backend.preflight(request_.identity);
        if (!preflight.available) {
            result_.state = ExecutionActionState::unresolved;
            result_.stop = ExecutionStopCause::process_exited;
            append(ActionJournalState::unresolved, journal_time_ms(), preflight.observed_priority);
            return;
        }
        if (!preflight.identity_match) {
            result_.state = ExecutionActionState::invalidated;
            result_.stop = ExecutionStopCause::identity_mismatch;
            append(ActionJournalState::invalidated, journal_time_ms(), preflight.observed_priority);
            return;
        }
        const auto current = backend.readback();
        if (!current.accepted) {
            result_.state = ExecutionActionState::unresolved;
            result_.stop = ExecutionStopCause::verification_failed;
            append(ActionJournalState::unresolved, journal_time_ms(), current.observed_priority);
            return;
        }
        if (current.observed_priority != request_.intended_priority) {
            result_.state = ExecutionActionState::invalidated;
            result_.stop = ExecutionStopCause::external_change;
            append(ActionJournalState::invalidated, journal_time_ms(), current.observed_priority);
        }
    }
}

void LeaseExecutionController::finish(ExecutionBackend& backend) noexcept
{
    if (result_.state == ExecutionActionState::applied_verified) {
        restore(ExecutionStopCause::evaluation_complete, backend);
    }
}

void LeaseExecutionController::emergency_off(ExecutionBackend& backend) noexcept
{
    emergency_off_ = true;
    if (result_.state == ExecutionActionState::applied_verified ||
        result_.state == ExecutionActionState::ambiguous_application) {
        restore(ExecutionStopCause::emergency_off, backend);
    }
}

const ExecutionActionResult& LeaseExecutionController::result() const noexcept
{
    return result_;
}

bool LeaseExecutionController::emergency_off_latched() const noexcept
{
    return emergency_off_;
}

bool AdaptiveLeaseFeedback::authorize(CpuEligibility eligibility, CpuClock::time_point now,
                                      CpuClock::duration duration) noexcept
{
    if (disabled_ || attempted_ || cooling_down(now) || eligibility != CpuEligibility::recommend ||
        duration <= CpuClock::duration::zero() || duration > std::chrono::seconds(23)) {
        return false;
    }
    attempted_ = true;
    expiry_ = now + duration;
    return true;
}

bool AdaptiveLeaseFeedback::continue_lease(const InterventionEvaluationResult& evaluation,
                                           CpuClock::time_point now) noexcept
{
    if (!attempted_ || disabled_ || now >= expiry_ || cooling_down(now)) { return false; }
    if (evaluation.outcome == InterventionEvaluationOutcome::beneficial && evaluation.confidence >= 0.6) {
        return true;
    }
    disabled_ = true;
    if (evaluation.outcome == InterventionEvaluationOutcome::harmful) {
        cooldown_until_ = now + std::chrono::seconds(30);
    }
    return false;
}

} // namespace corebalancer
