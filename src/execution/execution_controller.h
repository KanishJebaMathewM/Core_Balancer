#pragma once

#include "action_journal.h"
#include "process_identity.h"
#include "analysis/intervention_evaluation.h"
#include "decision/adaptive_cpu_policy.h"

#include <chrono>
#include <cstdint>
#include <optional>

namespace corebalancer {

enum class ExecutionActionState {
    idle,
    prepared,
    applying,
    applied_verified,
    restore_pending,
    restored_verified,
    ambiguous_application,
    invalidated,
    unresolved,
    terminal_failure
};

enum class ExecutionStopCause {
    none,
    emergency_off,
    lease_expired,
    monitoring_off,
    stale_evidence,
    identity_mismatch,
    external_change,
    process_exited,
    preflight_failed,
    write_failed,
    verification_failed,
    evaluation_complete
};

struct ExecutionRequest {
    StableProcessIdentity identity{};
    std::uint32_t original_priority = 0;
    std::uint32_t intended_priority = 0;
    std::chrono::steady_clock::duration lease_duration{};
};

struct ExecutionBackendResult {
    bool accepted = false;
    std::uint32_t observed_priority = 0;
    std::uint32_t windows_error = 0;
};

struct ExecutionPreflight {
    bool available = false;
    bool identity_match = false;
    bool eligible = false;
    std::uint32_t observed_priority = 0;
};

class ExecutionBackend {
public:
    virtual ~ExecutionBackend() = default;
    virtual ExecutionPreflight preflight(const StableProcessIdentity& identity) noexcept = 0;
    virtual ExecutionBackendResult apply(std::uint32_t original,
                                         std::uint32_t intended) noexcept = 0;
    virtual ExecutionBackendResult readback() noexcept = 0;
    virtual ExecutionBackendResult restore(std::uint32_t intended,
                                           std::uint32_t original) noexcept = 0;
};

struct ExecutionActionResult {
    ExecutionActionState state = ExecutionActionState::idle;
    ExecutionStopCause stop = ExecutionStopCause::none;
    std::uint64_t action_id = 0;
    std::uint64_t lease_id = 0;
    std::uint32_t observed_priority = 0;
};

class LeaseExecutionController {
public:
    LeaseExecutionController(std::uint64_t controller_id,
                             ActionJournal* journal) noexcept;

    bool execute(const ExecutionRequest& request,
                 ExecutionBackend& backend,
                 std::chrono::steady_clock::time_point now) noexcept;
    void tick(std::chrono::steady_clock::time_point now,
              ExecutionBackend& backend,
              bool monitoring,
              bool evidence_fresh) noexcept;
    void finish(ExecutionBackend& backend) noexcept;
    void emergency_off(ExecutionBackend& backend) noexcept;

    const ExecutionActionResult& result() const noexcept;
    bool emergency_off_latched() const noexcept;

private:
    bool append(ActionJournalState state, std::uint64_t updated_ms,
                std::uint32_t observed_priority) noexcept;
    void restore(ExecutionStopCause stop, ExecutionBackend& backend) noexcept;

    std::uint64_t controller_id_;
    ActionJournal* journal_;
    ExecutionActionResult result_;
    ExecutionRequest request_;
    std::chrono::steady_clock::time_point expires_;
    bool emergency_off_ = false;
};

// Session-level limits for the experimental owned-worker controller. One attempt
// per session prevents priority oscillation, including after an inconclusive result.
class AdaptiveLeaseFeedback {
public:
    bool authorize(CpuEligibility eligibility, CpuClock::time_point now,
                   CpuClock::duration duration) noexcept;
    bool continue_lease(const InterventionEvaluationResult& evaluation,
                        CpuClock::time_point now) noexcept;
    void emergency_off() noexcept { disabled_ = true; }
    bool cooling_down(CpuClock::time_point now) const noexcept { return now < cooldown_until_; }

private:
    bool attempted_ = false;
    bool disabled_ = false;
    CpuClock::time_point expiry_{};
    CpuClock::time_point cooldown_until_ = CpuClock::time_point::min();
};

} // namespace corebalancer
