#include "executor_policy.h"

#include <algorithm>

namespace corebalancer {

ExecutorPolicy::ExecutorPolicy(ExecutorPolicyConfig config) noexcept : config_(config)
{
    config_.allowlist_size = std::min(config_.allowlist_size, config_.allowlist.size());
}

bool ExecutorPolicy::allowlisted(std::uint32_t pid, std::uint64_t creation_100ns) const noexcept
{
    for (std::size_t i = 0; i < config_.allowlist_size; ++i) {
        if (config_.allowlist[i].pid == pid &&
            config_.allowlist[i].creation_100ns == creation_100ns) {
            return true;
        }
    }
    return false;
}

ExecutorPolicyResult ExecutorPolicy::evaluate(const DecisionResult& decision,
                                               const ProcessDecisionObservation* process,
                                               PressureTime now) noexcept
{
    state_.last_observation = now;
    ExecutorPolicyResult result;
    if (config_.mode != ExecutionMode::active_authorized) {
        result.decision = ExecutionDecision::skip;
        result.rejection = ExecutionRejection::active_execution_not_authorized;
        return result;
    }
    if (!process) {
        result.decision = ExecutionDecision::reject;
        result.rejection = ExecutionRejection::process_not_verified;
        return result;
    }
    if (!process->verified) {
        result.decision = ExecutionDecision::reject;
        result.rejection = ExecutionRejection::process_not_verified;
        return result;
    }
    if (!allowlisted(process->identity.pid, process->identity.creation_100ns)) {
        result.decision = ExecutionDecision::reject;
        result.rejection = ExecutionRejection::process_not_allowlisted;
        return result;
    }
    if (decision.history_status != HistoryStatus::continuous) {
        result.decision = ExecutionDecision::reject;
        result.rejection = ExecutionRejection::stale_evidence;
        return result;
    }
    if (process->self || process->critical.value_or(true) ||
        process->ownership != Ownership::same_user_session ||
        process->role != ProcessRole::ordinary_background ||
        process->association != Association::independent ||
        process->priority != SchedulingClass::normal) {
        result.decision = ExecutionDecision::reject;
        result.rejection = ExecutionRejection::foreground_or_role_protected;
        return result;
    }

    bool eligible = false;
    double evidence_seconds = 0;
    double coverage = 0;
    for (std::size_t i = 0; i < index(Resource::count); ++i) {
        const auto& resource = decision.resources[i];
        if (resource.measurement >= config_.minimum_confidence &&
            resource.evidence_seconds >= config_.minimum_continuous_seconds &&
            resource.coverage >= config_.minimum_coverage &&
            (resource.kind == DecisionKind::review_background_cpu ||
             resource.kind == DecisionKind::review_memory_consumers ||
             resource.kind == DecisionKind::review_commit_consumers ||
             resource.kind == DecisionKind::review_background_io)) {
            eligible = true;
            evidence_seconds = std::max(evidence_seconds, resource.evidence_seconds);
            coverage = std::max(coverage, resource.coverage);
        }
    }
    if (!eligible) {
        result.decision = ExecutionDecision::reject;
        result.rejection = ExecutionRejection::missing_pressure;
        return result;
    }
    if (state_.completed_actions >= config_.max_actions) {
        result.decision = ExecutionDecision::reject;
        result.rejection = ExecutionRejection::action_limit_reached;
        return result;
    }
    if (state_.last_action) {
        const double elapsed = std::chrono::duration<double>(now - *state_.last_action).count();
        if (elapsed < std::chrono::duration<double>(config_.cooldown_duration).count()) {
            result.decision = ExecutionDecision::reject;
            result.rejection = ExecutionRejection::cooldown;
            return result;
        }
    }
    result.decision = ExecutionDecision::allow;
    result.rejection = ExecutionRejection::none;
    result.identity = process->identity;
    result.lease_duration = config_.lease_duration;
    return result;
}

void ExecutorPolicy::record_action(PressureTime now) noexcept
{
    ++state_.completed_actions;
    state_.last_action = now;
}

const ExecutorPolicyState& ExecutorPolicy::state() const noexcept
{
    return state_;
}

} // namespace corebalancer
