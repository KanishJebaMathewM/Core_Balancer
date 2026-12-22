#pragma once

#include "../analysis/pressure_types.h"

namespace corebalancer {

inline constexpr std::size_t decision_cohort_size = 40;
inline constexpr std::size_t decision_history_samples = 32;
inline constexpr std::size_t recent_foreground_capacity = 32;
inline constexpr std::size_t recommendations_per_resource = 3;
inline constexpr std::size_t recommendation_capacity = recommendations_per_resource * 4;
inline constexpr std::size_t retirement_capacity = recommendation_capacity * 5;
inline constexpr double decision_bytes_per_mib = 1'048'576;

enum class Workload { low_activity, interactive, cpu_intensive, memory_pressure, paging_intensive,
                      io_intensive_activity, mixed_pressure, recovering, insufficient_data, count };
enum class ForegroundStatus { disabled, no_window, unverified, verified };
enum class Ownership { unknown, other_user_or_session, same_user_session };
enum class ProcessRole { unknown, protected_role, ordinary_background };
enum class Association { unknown, related, independent };
enum class SchedulingClass { unknown, lower, normal, elevated };
enum class Protection { protected_process, recent_foreground, ineligible, unknown, review_only, simulation_eligible };
enum class Eligibility { system_review, diagnostic_only, hypothetical };
enum class Risk { none, low, moderate };
enum class DecisionKind { no_action, continue_observing, protect_foreground, review_background_cpu,
                         consider_below_normal_priority, review_memory_consumers, review_commit_consumers,
                         review_background_io, investigate_paging_cause, insufficient_evidence,
                         recovery_in_progress };
enum class DecisionReason { within_policy, warming_up, unavailable, recovering, pressure_agrees,
                            pressure_disagrees, storage_activity_only, paging_cause_unknown,
                            paging_with_low_ram, verified_foreground, sustained_contribution,
                            simulated_scheduling_review, pending_pressure };
enum class Rejection { current_foreground, recent_foreground, self_or_protected, unknown_identity,
                      unknown_ownership, different_owner_or_session, unknown_critical_status,
                      association_or_role_unknown, foreground_unsettled, insufficient_process_evidence,
                      existing_priority, mixed_or_recovery, permission_missing, cooldown, count };
enum class HistoryStatus { continuous, invalid_clock, gap, stale_frame };

struct ForegroundObservation {
    ForegroundStatus status = ForegroundStatus::disabled;
    std::optional<ProcessIdentity> identity;
};

struct ProcessDecisionObservation {
    ProcessIdentity identity{};
    bool verified = false;
    bool self = false;
    std::optional<bool> critical;
    Ownership ownership = Ownership::unknown;
    ProcessRole role = ProcessRole::unknown;
    Association association = Association::unknown;
    SchedulingClass priority = SchedulingClass::unknown;
    // Only an affirmative policy input can set this. The live adapter leaves it false.
    bool simulation_opt_in = false;
    std::optional<double> cpu_percent;
    std::optional<double> cpu_seconds;
    std::optional<std::uint64_t> working_bytes;
    std::optional<std::uint64_t> private_bytes;
    std::optional<double> read_bytes_per_second;
    std::optional<double> write_bytes_per_second;
    std::optional<double> io_seconds;
};

struct DecisionProcessFrame {
    ForegroundObservation foreground;
    bool complete = false;
    std::size_t observed = 0;
    std::size_t unverified = 0;
    std::size_t denied = 0;
    std::array<ProcessDecisionObservation, decision_cohort_size> rows{};
    std::size_t size = 0;
};

struct ProtectionAssessment {
    Protection status = Protection::unknown;
    std::optional<Rejection> reason;
    bool diagnostic_eligible = false;
};

struct ProcessAssessment {
    ProcessIdentity identity{};
    ProtectionAssessment protection;
};

struct ResourceDecision {
    DecisionKind kind = DecisionKind::insufficient_evidence;
    DecisionReason reason = DecisionReason::unavailable;
    Confidence measurement = Confidence::insufficient;
    State state = State::unknown;
    Severity pending = Severity::none;
    std::optional<double> current;
    double coverage = 0;
    double evidence_seconds = 0;
};

struct ProcessEvidenceSummary {
    double average = 0; // Resource-specific units, as described by the recommendation category.
    double seconds = 0;
    double coverage = 0;
    std::size_t observations = 0;
    std::optional<double> cpu_busy_share;
    std::optional<double> working_mib;
    std::optional<double> private_mib;
    std::optional<double> working_change_mib;
    std::optional<double> read_bytes_per_second;
    std::optional<double> write_bytes_per_second;
};

struct Recommendation {
    std::uint64_t id = 0;
    Resource resource = Resource::cpu;
    DecisionKind kind = DecisionKind::no_action;
    DecisionReason rationale = DecisionReason::sustained_contribution;
    ProcessIdentity identity{};
    Protection protection = Protection::unknown;
    SchedulingClass priority = SchedulingClass::unknown;
    Eligibility eligibility = Eligibility::diagnostic_only;
    Risk risk = Risk::low;
    Confidence measurement = Confidence::insufficient;
    Confidence attribution = Confidence::insufficient;
    Confidence suitability = Confidence::insufficient;
    ProcessEvidenceSummary evidence;
    std::optional<Rejection> against_intervention;
    PressureTime expires;
    bool owner_approval = false;
};

struct DecisionResult {
    std::optional<PressureTime> time;
    HistoryStatus history_status = HistoryStatus::continuous;
    std::array<bool, index(Workload::count)> workload{};
    std::array<ResourceDecision, index(Resource::count)> resources{};
    ForegroundObservation foreground;
    DecisionKind foreground_decision = DecisionKind::continue_observing;
    double foreground_seconds = 0;
    double foreground_grace_seconds = 0;
    bool foreground_settled = false;
    bool processes_enabled = false;
    bool complete_process_snapshot = false;
    std::size_t processes_observed = 0;
    std::size_t denied = 0;
    std::array<ProcessAssessment, decision_cohort_size> process_assessments{};
    std::size_t assessed = 0;
    std::array<std::size_t, index(Rejection::count)> rejections{};
    std::array<Recommendation, recommendation_capacity> recommendations{};
    std::size_t recommendation_count = 0;
    std::size_t invalidated = 0;
    std::optional<double> available_ram_mib;
    std::optional<double> commit_headroom_mib;
    std::optional<double> pages_in;
    std::optional<double> pages_out;
    StorageActivity storage = StorageActivity::insufficient;
};

} // namespace corebalancer
