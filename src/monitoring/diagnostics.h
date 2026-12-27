#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>

namespace corebalancer {

enum class TimingStage {
    interval, wake, system, pdh, process_collection, enumeration, process_queries,
    process_handle_open, process_metadata, process_io, process_memory, process_handles, process_thread_cpu,
    foreground, decision_metadata, pressure, decision, formatting, output, cycle, count
};
inline constexpr auto timing_stages = static_cast<std::size_t>(TimingStage::count);

struct CycleTiming {
    std::array<std::optional<double>, timing_stages> milliseconds{};
    void add(TimingStage stage, double value) noexcept;
};

class StageTimer {
public:
    StageTimer(CycleTiming* result, TimingStage stage) noexcept : result_(result), stage_(stage)
    {
        if (result_) { start_ = std::chrono::steady_clock::now(); }
    }
    ~StageTimer()
    {
        if (result_) {
            result_->add(stage_, std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start_).count());
        }
    }
    StageTimer(const StageTimer&) = delete;
    StageTimer& operator=(const StageTimer&) = delete;

private:
    CycleTiming* result_;
    TimingStage stage_;
    std::chrono::steady_clock::time_point start_{};
};

struct TimingSummary {
    std::uint64_t measured = 0;
    std::size_t retained = 0;
    double median = 0;
    double p95 = 0;
    double p99 = 0;
    double maximum = 0;
};

class MonitoringDiagnostics {
public:
    static constexpr std::size_t capacity = 128;
    void observe(const CycleTiming& timing, std::uint64_t skipped, bool late_over_period) noexcept;
    TimingSummary summary(TimingStage stage) const;
    std::uint64_t cycles() const noexcept { return cycles_; }
    std::uint64_t missed() const noexcept { return missed_; }
    std::uint64_t late_wakes() const noexcept { return late_wakes_; }
    double schedule_coverage() const noexcept;
    const CycleTiming& peak_process_queries() const noexcept { return peak_process_queries_; }

private:
    struct Series {
        std::array<double, capacity> last{};
        std::uint64_t measured = 0;
        std::size_t next = 0;
        double maximum = 0;
    };

    std::array<Series, timing_stages> values_{};
    CycleTiming peak_process_queries_;
    std::uint64_t cycles_ = 0;
    std::uint64_t missed_ = 0;
    std::uint64_t late_wakes_ = 0;
};

void print_diagnostics(std::ostream& out, const MonitoringDiagnostics& diagnostics);

} // namespace corebalancer
