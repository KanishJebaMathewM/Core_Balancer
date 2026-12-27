#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string_view>

namespace corebalancer {

using CpuClock = std::chrono::steady_clock;

enum class CpuWorkload { unknown, short_lived, idle, bursty, periodic, sustained };

struct CpuObservation {
    CpuClock::time_point end;
    CpuClock::duration duration;
    double background_cpu; // Fraction of one logical processor.
    double occupied_cpu;   // Fraction occupied by the measured workers.
    double latency_jobs_per_second;
    std::optional<double> permitted_cpu_fraction = std::nullopt; // Measured busy fraction of permitted slots.
};

class CpuWorkloadHistory {
public:
    void record(CpuObservation sample) noexcept;
    struct Summary {
        CpuWorkload background = CpuWorkload::unknown;
        CpuWorkload latency = CpuWorkload::unknown;
        double occupied_cpu = 0;
        double background_cpu = 0;
        double seconds = 0;
        CpuClock::time_point end{};
        double continuous_seconds = 0;
        std::optional<double> permitted_cpu_fraction;
    };
    Summary summarize() const noexcept;

private:
    std::array<CpuObservation, 60> observations_{};
    std::size_t next_ = 0;
    std::size_t count_ = 0;
    CpuClock::duration continuous_{};
};

struct AdaptiveCpuEvidence {
    CpuWorkloadHistory::Summary workload;
    std::size_t available_processors = 0;
    bool exact_owned_identity = false;
    bool foreground_verified_clear = false;
    bool baseline_comparable = false;
    bool lease_active = false;
    double estimated_background_cost = 1;
    bool pressure_history_complete = false;
};

enum class CpuEligibility {
    recommend, insufficient_evidence, stale_evidence, unsafe_identity, foreground,
    active_lease, unknown_capacity, low_pressure, unsuitable_background,
    latency_inactive, excessive_cost, incomplete_pressure_history, unmeasured_pressure, count
};

using CpuEligibilityChecks = std::array<bool, static_cast<std::size_t>(CpuEligibility::count)>;
CpuEligibilityChecks failed_cpu_gates(const AdaptiveCpuEvidence& evidence, CpuClock::time_point now) noexcept;
CpuEligibility recommend_cpu(const AdaptiveCpuEvidence& evidence, CpuClock::time_point now) noexcept;
std::string_view eligibility_reason(CpuEligibility decision) noexcept;

} // namespace corebalancer
