#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <variant>

namespace corebalancer {

using PressureTime = std::chrono::time_point<std::chrono::steady_clock,
                                             std::chrono::duration<double>>;

enum class Resource { cpu, physical_memory, commit, paging, storage, count };
enum class Metric {
    cpu, available_percent, available_mib, physical_total_mib, commit_percent,
    committed_mib, commit_limit_mib, pages_in, pages_out, page_reads, page_writes,
    paging_rate, disk_queue, disk_read, disk_write, count
};
enum class Window { short_term, medium, long_term, count };
enum class State { unknown, warming_up, normal, elevated, high, recovering };
enum class Severity { none, elevated, high };
enum class Confidence { insufficient, low, medium, high };
enum class Reason {
    missing, collecting, within_thresholds, sustained_elevated, sustained_high,
    recovering, recovery_interrupted, retained_severity, stepped_down, recovered, contention_unconfirmed
};
enum class InputStatus { accepted, duplicate, invalid_time, backward_time, observation_gap };
enum class StorageActivity { insufficient, quiet, observed };
enum class MonitoringHealth { healthy, degraded, stale, recovering };
enum class ContributorMetric { cpu, working_set, private_commit, read, write, count };

template <typename Enum>
constexpr std::size_t index(Enum value) noexcept { return static_cast<std::size_t>(value); }

struct WindowStats {
    std::optional<double> average;
    std::optional<double> peak;
    double valid_seconds = 0;
    double coverage = 0;
};

struct MetricStats {
    std::optional<double> current;
    std::optional<double> latest_valid;
    std::optional<double> latest_valid_age;
    std::optional<double> short_minus_medium;
    std::array<WindowStats, index(Window::count)> windows{};
};

struct ThresholdSeconds {
    double elevated = 0;
    double high = 0;
    double below_elevated_exit = 0;
    double below_high_exit = 0;
};

struct Assessment {
    State state = State::unknown;
    Severity severity = Severity::none; // Retained during recovery or a short outage.
    Confidence confidence = Confidence::insufficient;
    Reason reason = Reason::missing;
    double continuous_seconds = 0;
    double recovery_seconds = 0;
    bool current_meets_elevated = false;
    bool current_meets_high = false;
    ThresholdSeconds continuous_thresholds;
    std::array<ThresholdSeconds, index(Window::count)> threshold_seconds{};
};

constexpr Severity pending_severity(const Assessment& assessment) noexcept
{
    if (assessment.state == State::normal || assessment.state == State::warming_up ||
        assessment.state == State::elevated) {
        if (assessment.current_meets_high) { return Severity::high; }
        if (assessment.current_meets_elevated && assessment.state != State::elevated) {
            return Severity::elevated;
        }
    }
    return Severity::none;
}

struct DiagnosticReading { double value; PressureTime time; };
struct ObservationGap { PressureTime before; PressureTime after; };

struct PressureDiagnostics {
    static constexpr std::size_t gap_capacity = 8;
    static constexpr double reading_retention_seconds = 300;
    MonitoringHealth health = MonitoringHealth::recovering;
    std::array<std::optional<DiagnosticReading>, index(Resource::count)> last_valid{};
    std::array<std::optional<DiagnosticReading>, index(Resource::count)> before_last_gap{};
    std::array<std::optional<ObservationGap>, gap_capacity> gaps{};
    std::size_t next_gap = 0;
    std::uint64_t gap_count = 0;
};

struct ProcessIdentity {
    std::uint32_t pid;
    std::uint64_t creation_100ns;
    bool operator==(const ProcessIdentity& other) const noexcept
    {
        return pid == other.pid && creation_100ns == other.creation_100ns;
    }
};

struct Contributor {
    ProcessIdentity identity;
    std::variant<double, std::uint64_t> value;
    std::size_t consecutive_observations = 1;
    double observed_span_seconds = 0;
    std::size_t rows_with_metric = 0;
};

using Contributors = std::array<std::optional<Contributor>, index(ContributorMetric::count)>;

struct ProcessEvidence {
    std::size_t observed = 0;
    std::size_t unverified = 0;
    std::size_t denied = 0;
    bool incomplete_snapshot = false;
    Contributors leaders{};
};

struct PressureResult {
    InputStatus input_status = InputStatus::accepted;
    std::optional<PressureTime> time;
    std::array<double, index(Window::count)> window_seconds{};
    std::array<Assessment, index(Resource::count)> resources{};
    std::array<MetricStats, index(Metric::count)> metrics{};
    StorageActivity storage_activity = StorageActivity::insufficient;
    bool cpu_dominant_utilization = false;
    bool low_ram_with_page_ins = false;
    bool commit_with_adequate_ram = false;
    std::optional<ProcessEvidence> processes;
    PressureDiagnostics diagnostics;
};

} // namespace corebalancer
