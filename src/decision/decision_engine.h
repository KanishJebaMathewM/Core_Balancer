#pragma once

#include "decision_types.h"

#include <unordered_map>

namespace corebalancer {

struct DecisionConfig {
    double evidence_window_seconds = 30;
    double minimum_contribution_seconds = 20;
    double minimum_pressure_seconds = 20;
    double minimum_high_cpu_seconds = 30;
    double minimum_paging_seconds = 15;
    double minimum_coverage = 0.8;
    std::size_t minimum_observations = 4;
    double max_gap_seconds = 8;
    double foreground_grace_seconds = 30;
    double recommendation_ttl_seconds = 6;
    double cooldown_seconds = 12;
    double minimum_cpu_percent = 10;
    double minimum_cpu_share = 0.15;
    double quiet_cpu_percent = 25;
    double minimum_memory_mib = 128;
    double minimum_memory_share = 0.03;
    double minimum_transfer_bytes_per_second = decision_bytes_per_mib;

    void validate() const;
};

class DecisionEngine {
public:
    explicit DecisionEngine(DecisionConfig config = {});
    const DecisionResult& observe(const PressureResult& pressure, const DecisionProcessFrame* processes = nullptr,
                                  std::optional<PressureTime> evaluated_at = std::nullopt);
    const DecisionResult& latest() const noexcept { return result_; }
    std::size_t tracked_count() const noexcept { return tracks_.size(); }
    std::size_t retired_count() const noexcept { return retired_size_; }

private:
    struct IdentityHash {
        std::size_t operator()(ProcessIdentity identity) const noexcept;
    };

    struct Point {
        PressureTime time;
        std::optional<double> cpu;
        std::optional<double> system_cpu;
        std::optional<double> cpu_seconds;
        std::optional<double> working;
        std::optional<double> priv;
        std::optional<double> read;
        std::optional<double> write;
        std::optional<double> io_seconds;
    };

    struct Track {
        std::array<Point, decision_history_samples> points{};
        std::size_t head = 0;
        std::size_t size = 0;
        ProtectionAssessment protection;
        SchedulingClass priority = SchedulingClass::unknown;
        void push(Point point, double horizon) noexcept;
        const Point& at(std::size_t offset) const noexcept;
    };

    struct RecentForeground {
        ProcessIdentity identity{};
        PressureTime last_seen;
    };

    struct Retired {
        ProcessIdentity identity{};
        Resource resource = Resource::cpu;
        PressureTime time;
    };

    void update_foreground(const DecisionProcessFrame* frame, const ForegroundObservation& previous, PressureTime now);
    ProtectionAssessment protect(const ProcessDecisionObservation& row, bool identity_ok) const;
    ProcessEvidenceSummary evaluate(const Track& track, Resource resource, const PressureResult& pressure) const;
    void evaluate_processes(const DecisionProcessFrame& frame, const PressureResult& pressure);
    void update_recommendations(const DecisionResult& previous);
    void reset_history(bool keep_recent_foreground = false) noexcept;

    const DecisionConfig config_;
    std::unordered_map<ProcessIdentity, Track, IdentityHash> tracks_;
    std::array<RecentForeground, recent_foreground_capacity> recent_{};
    std::size_t recent_size_ = 0;
    std::optional<PressureTime> foreground_since_;
    std::optional<PressureTime> foreground_overflow_;
    std::array<Retired, retirement_capacity> retired_{};
    std::size_t retired_head_ = 0;
    std::size_t retired_size_ = 0;
    std::optional<PressureTime> cooldown_overflow_;
    std::optional<PressureTime> scheduling_cooldown_;
    std::uint64_t next_id_ = 1;
    DecisionResult result_;
};

} // namespace corebalancer
