#include "priority_lease.h"

namespace corebalancer::lease_test {

StopCause PriorityLease::safety_failure(LeaseClock::time_point now, SafetyContext safety) const noexcept
{
    if (!safety.monitoring) { return StopCause::monitoring_off; }
    if (!safety.measured_at || *safety.measured_at > now ||
        (now >= LeaseClock::time_point::min() + maximum_foreground_age && *safety.measured_at <= now - maximum_foreground_age) ||
        safety.foreground == ForegroundCheck::unknown) { return StopCause::stale_foreground; }
    if (safety.foreground == ForegroundCheck::protected_process) { return StopCause::foreground_changed; }
    return StopCause::none;
}

std::optional<Priority> PriorityLease::inspect_owned() noexcept
{
    const auto seen = backend_.inspect();
    if (seen.error != 0) { result_.error = seen.error; }
    if (seen.status == ProbeStatus::exited) {
        result_.state = LeaseState::invalidated;
        result_.failure = Failure::worker_exited;
        return std::nullopt;
    }
    if (seen.status == ProbeStatus::query_failed) {
        result_.state = LeaseState::failed;
        result_.failure = Failure::query;
        return std::nullopt;
    }
    if (seen.status == ProbeStatus::identity_mismatch || !(seen.identity == expected_) ||
        expected_.pid == 0 || expected_.creation == 0) {
        result_.state = LeaseState::invalidated;
        result_.failure = Failure::identity;
        return std::nullopt;
    }
    result_.last_observed = seen.priority;
    return seen.priority;
}

bool PriorityLease::start(LeaseClock::time_point now, LeaseClock::duration duration, SafetyContext safety) noexcept
{
    if (result_.state != LeaseState::idle) { return false; }
    result_.state = LeaseState::validating;
    if (duration <= LeaseClock::duration::zero() || duration > maximum_duration ||
        now > LeaseClock::time_point::max() - duration) {
        result_.state = LeaseState::invalidated;
        result_.failure = Failure::duration;
        return false;
    }
    if (const auto cause = safety_failure(now, safety); cause != StopCause::none) {
        result_.state = LeaseState::invalidated;
        result_.stop = cause;
        result_.failure = Failure::unsafe_context;
        return false;
    }
    result_.original = inspect_owned();
    if (!result_.original) { return false; }
    if (result_.original != Priority::normal) {
        result_.state = LeaseState::invalidated;
        result_.failure = Failure::unexpected_original;
        return false;
    }

    result_.state = LeaseState::applying;
    const auto write = backend_.write_if(Priority::normal, Priority::below_normal);
    if (!write.accepted) {
        result_.state = LeaseState::failed;
        result_.failure = Failure::apply_write;
        result_.error = write.error;
        return false;
    }
    result_.application_accepted = true;
    const auto applied = inspect_owned();
    if (!applied) {
        // A successful write with a failed verification can be contained by one fresh guarded rollback.
        if (result_.failure == Failure::query) {
            result_.failure = Failure::apply_verification;
            restore(StopCause::unverified_application);
        }
        return false;
    }
    if (*applied != Priority::below_normal) {
        result_.state = LeaseState::invalidated;
        result_.failure = Failure::apply_verification;
        return false;
    }
    result_.applied = applied;
    last_tick_ = now;
    expires_ = now + duration;
    result_.state = LeaseState::active;
    return true;
}

void PriorityLease::tick(LeaseClock::time_point now, SafetyContext safety) noexcept
{
    if (result_.state != LeaseState::active) { return; }
    if (now < last_tick_ || (now >= LeaseClock::time_point::min() + maximum_observation_gap &&
        last_tick_ < now - maximum_observation_gap)) {
        restore(StopCause::observation_gap);
    } else if (now >= expires_) {
        restore(StopCause::expired);
    } else if (const auto cause = safety_failure(now, safety); cause != StopCause::none) {
        restore(cause);
    } else {
        last_tick_ = now;
        const auto current = inspect_owned();
        if (current && *current != Priority::below_normal) {
            result_.state = LeaseState::invalidated;
            result_.failure = Failure::external_change;
        } else if (!current) {
            result_.stop = StopCause::inspection_failed;
            if (result_.failure == Failure::query) { restore(StopCause::inspection_failed); }
        }
    }
}

void PriorityLease::cancel(StopCause stop) noexcept
{
    if (result_.state == LeaseState::active) { restore(stop); }
}

void PriorityLease::restore(StopCause stop) noexcept
{
    result_.state = LeaseState::restoring;
    result_.stop = stop;
    const auto current = inspect_owned();
    if (!current) { return; }
    if (*current != Priority::below_normal) {
        result_.state = LeaseState::invalidated;
        result_.failure = Failure::external_change;
        return;
    }
    const auto write = backend_.write_if(Priority::below_normal, Priority::normal);
    if (!write.accepted) {
        result_.state = LeaseState::failed;
        result_.failure = Failure::restore_write;
        result_.error = write.error;
        return;
    }
    const auto restored = inspect_owned();
    if (!restored) {
        if (result_.failure == Failure::query) { result_.failure = Failure::restore_verification; }
        return;
    }
    if (*restored != Priority::normal) {
        result_.state = LeaseState::failed;
        result_.failure = Failure::restore_verification;
        return;
    }
    result_.restored = restored;
    result_.state = LeaseState::restored;
}

} // namespace corebalancer::lease_test
