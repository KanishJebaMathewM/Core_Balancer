#pragma once

#include "../analysis/pressure_types.h"
#include "../decision/decision_types.h"
#include "process_identity.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace corebalancer {

enum class ExecutionMode { dry_run, active_authorized };
enum class ExecutionDecision { allow, reject, block, skip };
enum class ExecutionRejection {
    none,
    active_execution_not_authorized,
    missing_pressure,
    insufficient_confidence,
    stale_evidence,
    process_not_verified,
    foreground_or_role_protected,
    process_not_allowlisted,
    action_limit_reached,
    cooldown,
    insufficient_lease_evidence
};

struct ExecutorPolicyConfig {
    ExecutionMode mode = ExecutionMode::dry_run;
    std::uint64_t max_actions = 0;
    std::chrono::seconds lease_duration{5};
    std::chrono::seconds cooldown_duration{30};
    Confidence minimum_confidence = Confidence::medium;
    double minimum_continuous_seconds = 30;
    double minimum_coverage = 0.8;
    std::array<StableProcessIdentity, 16> allowlist{};
    std::size_t allowlist_size = 0;
};

struct ExecutorPolicyState {
    std::uint64_t completed_actions = 0;
    std::optional<PressureTime> last_action;
    std::optional<PressureTime> last_observation;
};

struct ExecutorPolicyResult {
    ExecutionDecision decision = ExecutionDecision::reject;
    ExecutionRejection rejection = ExecutionRejection::none;
    ProcessIdentity identity{};
    std::chrono::seconds lease_duration{};
};

class ExecutorPolicy {
public:
    explicit ExecutorPolicy(ExecutorPolicyConfig config) noexcept;

    ExecutorPolicyResult evaluate(const DecisionResult& decision,
                                  const ProcessDecisionObservation* process,
                                  PressureTime now) noexcept;

    void record_action(PressureTime now) noexcept;
    const ExecutorPolicyState& state() const noexcept;

private:
    bool allowlisted(std::uint32_t pid, std::uint64_t creation_100ns) const noexcept;

    ExecutorPolicyConfig config_;
    ExecutorPolicyState state_;
};

} // namespace corebalancer
