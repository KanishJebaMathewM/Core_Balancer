#include "diagnostics.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <ostream>

namespace corebalancer {
namespace {

void saturate(std::uint64_t& value, std::uint64_t increment) noexcept
{
    value += std::min(increment, std::numeric_limits<std::uint64_t>::max() - value);
}

constexpr std::array labels{
    "Observed interval", "Scheduled wake lateness", "System collection", "PDH collection",
    "Process collection", "Process enumeration", "Process handle and metadata queries",
    "Process handle opening", "Process metadata queries", "Process I/O counters",
    "Process memory counters", "Process handle counts", "Process collection thread CPU",
    "Foreground detection", "Decision candidate metadata", "Pressure analysis", "Decision evaluation",
    "CLI formatting", "Output and flush", "Total observation cycle"
};
static_assert(labels.size() == timing_stages);

} // namespace

void CycleTiming::add(TimingStage stage, double value) noexcept
{
    if (std::isfinite(value) && value >= 0) {
        auto& slot = milliseconds[static_cast<std::size_t>(stage)];
        slot = slot.value_or(0) + value;
    }
}

void MonitoringDiagnostics::observe(const CycleTiming& timing, std::uint64_t skipped, bool late_over_period) noexcept
{
    saturate(cycles_, 1);
    saturate(missed_, skipped);
    if (late_over_period) { saturate(late_wakes_, 1); }
    constexpr auto queries = static_cast<std::size_t>(TimingStage::process_queries);
    const auto current_queries = timing.milliseconds[queries];
    if (current_queries && std::isfinite(*current_queries) && *current_queries >= 0 &&
        *current_queries > peak_process_queries_.milliseconds[queries].value_or(-1)) {
        peak_process_queries_ = timing;
    }
    for (std::size_t i = 0; i < values_.size(); ++i) {
        const auto value = timing.milliseconds[i];
        if (!value || !std::isfinite(*value) || *value < 0) { continue; }
        auto& series = values_[i];
        series.last[series.next] = *value;
        series.next = (series.next + 1) % capacity;
        saturate(series.measured, 1);
        series.maximum = std::max(series.maximum, *value);
    }
}

TimingSummary MonitoringDiagnostics::summary(TimingStage stage) const
{
    const auto& series = values_[static_cast<std::size_t>(stage)];
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(series.measured, capacity));
    TimingSummary result{series.measured, count, 0, 0, 0, series.maximum};
    if (count == 0) { return result; }
    auto ordered = series.last;
    std::sort(ordered.begin(), ordered.begin() + static_cast<std::ptrdiff_t>(count));
    result.median = ordered[(count - 1) / 2] / 2 + ordered[count / 2] / 2;
    result.p95 = ordered[(count * 95 + 99) / 100 - 1];
    result.p99 = ordered[(count * 99 + 99) / 100 - 1];
    return result;
}

double MonitoringDiagnostics::schedule_coverage() const noexcept
{
    const double total = static_cast<double>(cycles_) + static_cast<double>(missed_);
    return total > 0 ? static_cast<double>(cycles_) / total : 0;
}

void print_diagnostics(std::ostream& out, const MonitoringDiagnostics& diagnostics)
{
    const auto flags = out.flags();
    const auto precision = out.precision();
    out << std::fixed << std::setprecision(3) << "MONITORING DIAGNOSTICS\n"
        << "  Completed cycles " << diagnostics.cycles() << " | missed deadlines " << diagnostics.missed()
        << " | wakes at least one period late " << diagnostics.late_wakes()
        << " | schedule coverage " << 100 * diagnostics.schedule_coverage() << "%\n";
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const auto stats = diagnostics.summary(static_cast<TimingStage>(i));
        if (stats.measured == 0) { continue; }
        const double coverage = 100 * static_cast<double>(stats.measured) / static_cast<double>(diagnostics.cycles());
        out << "  " << labels[i] << " | median " << stats.median << " ms | P95 " << stats.p95
            << " ms | P99 " << stats.p99 << " ms | max " << stats.maximum << " ms | measured " << stats.measured
            << " | retained " << stats.retained << " | coverage " << coverage << "%\n";
    }
    const auto& peak = diagnostics.peak_process_queries().milliseconds;
    if (peak[static_cast<std::size_t>(TimingStage::process_queries)]) {
        out << "  Peak process-query cycle";
        for (const auto stage : {TimingStage::process_collection, TimingStage::enumeration,
                TimingStage::process_queries, TimingStage::process_handle_open, TimingStage::process_metadata,
                TimingStage::process_io, TimingStage::process_memory, TimingStage::process_handles,
                TimingStage::process_thread_cpu}) {
            const auto index = static_cast<std::size_t>(stage);
            if (peak[index]) { out << " | " << labels[index] << ' ' << *peak[index] << " ms"; }
        }
        out << '\n';
    }
    out.flags(flags);
    out.precision(precision);
    out << '\n' << std::flush;

}

} // namespace corebalancer
