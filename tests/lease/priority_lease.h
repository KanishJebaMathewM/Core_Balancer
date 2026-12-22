#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace corebalancer::lease_test {

using LeaseClock = std::chrono::steady_clock;

struct Identity {
    std::uint32_t pid = 0;
    std::uint64_t creation = 0;
    bool operator==(Identity other) const noexcept { return pid == other.pid && creation == other.creation; }
};

enum class Priority { normal, below_normal, other };
enum class ProbeStatus { available, exited, query_failed, identity_mismatch };
enum class ForegroundCheck { unknown, excluded, protected_process };
enum class LeaseState { idle, validating, applying, active, restoring, restored, invalidated, failed };
enum class StopCause {
    none, expired, cancelled, monitoring_off, controller_shutdown, observation_gap,
    stale_foreground, foreground_changed, inspection_failed, unverified_application
};
enum class Failure {
    none, duration, unsafe_context, worker_exited, identity, query, unexpected_original,
    apply_write, apply_verification, external_change, restore_write, restore_verification
};

struct Probe {
    ProbeStatus status = ProbeStatus::query_failed;
    Identity identity;
    Priority priority = Priority::other;
    std::uint32_t error = 0;
};

struct WriteResult { bool accepted; std::uint32_t error; };

class PriorityBackend {
public:
    virtual ~PriorityBackend() = default;
    virtual Probe inspect() noexcept = 0;
    virtual WriteResult write_if(Priority expected, Priority replacement) noexcept = 0;
};

struct SafetyContext {
    bool monitoring = false;
    std::optional<LeaseClock::time_point> measured_at;
    ForegroundCheck foreground = ForegroundCheck::unknown;
};

struct LeaseResult {
    LeaseState state = LeaseState::idle;
    StopCause stop = StopCause::none;
    Failure failure = Failure::none;
    std::uint32_t error = 0;
    std::optional<Priority> original;
    std::optional<Priority> applied;
    std::optional<Priority> restored;
    std::optional<Priority> last_observed;
    bool application_accepted = false;
};

class PriorityLease {
public:
    static constexpr auto maximum_duration = std::chrono::seconds(10);
    static constexpr auto maximum_observation_gap = std::chrono::seconds(1);
    static constexpr auto maximum_foreground_age = std::chrono::milliseconds(500);

    PriorityLease(PriorityBackend& backend, Identity expected) noexcept : backend_(backend), expected_(expected) {}
    ~PriorityLease() { cancel(StopCause::controller_shutdown); }
    PriorityLease(const PriorityLease&) = delete;
    PriorityLease& operator=(const PriorityLease&) = delete;

    bool start(LeaseClock::time_point now, LeaseClock::duration duration, SafetyContext safety) noexcept;
    void tick(LeaseClock::time_point now, SafetyContext safety) noexcept;
    void cancel(StopCause stop) noexcept;
    const LeaseResult& result() const noexcept { return result_; }

private:
    StopCause safety_failure(LeaseClock::time_point now, SafetyContext safety) const noexcept;
    std::optional<Priority> inspect_owned() noexcept;
    void restore(StopCause stop) noexcept;

    PriorityBackend& backend_;
    const Identity expected_;
    LeaseResult result_;
    LeaseClock::time_point last_tick_{};
    LeaseClock::time_point expires_{};
};

} // namespace corebalancer::lease_test
