#include "monitoring_session.h"
#include "foreground_sampler.h"

#include <stdexcept>
#include <string>

namespace corebalancer {

MonitoringSession::MonitoringSession(bool include_processes, bool analyze, bool recommend)
{
    if (recommend && !analyze) {
        throw std::invalid_argument("Decision evaluation requires pressure analysis");
    }
    if (include_processes) {
        processes_.emplace();
    }
    if (analyze) {
        analyzer_ = std::make_unique<PressureAnalyzer>();
    }
    if (recommend) {
        decision_engine_ = std::make_unique<DecisionEngine>();
    }
}

void MonitoringSession::initialize()
{
    const auto& sample = collect_samples();
    if (!sample.physical_total_bytes && !sample.committed_bytes &&
        !sample.self_working_set_bytes && !sample.disk_queue_length) {
        throw std::runtime_error("Windows returned no usable system metrics at initialization");
    }
}

void MonitoringSession::close()
{
    decision_engine_.reset();
    analyzer_.reset();
    processes_.reset();
    const auto status = system_.close();
    if (status != ERROR_SUCCESS) {
        throw std::runtime_error("PdhCloseQuery failed with status " +
                                 std::to_string(static_cast<std::uint32_t>(status)));
    }
}

const SystemSample& MonitoringSession::collect(CycleTiming* timing)
{
    const auto& sample = collect_samples(timing);
    if (analyzer_) {
        const auto* snapshot = processes();
        {
            const StageTimer timer(timing, TimingStage::pressure);
            analyzer_->observe(sample.monotonic_timestamp, sample, snapshot);
        }
        if (decision_engine_) {
            std::optional<DecisionProcessFrame> frame;
            if (snapshot) { frame = collect_decision_processes(*snapshot, timing); }
            const auto started = std::chrono::steady_clock::now();
            decision_engine_->observe(analyzer_->latest(), frame ? &*frame : nullptr, started);
            decision_core_microseconds_ = std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - started).count();
            if (timing) { timing->add(TimingStage::decision, decision_core_microseconds_ / 1000); }
        }
    }
    return sample;
}

const SystemSample& MonitoringSession::collect_samples(CycleTiming* timing)
{
    const auto& sample = system_.collect(timing);
    if (processes_) {
        processes_->collect(timing);
    }
    return sample;
}

const ProcessSnapshot* MonitoringSession::processes() const noexcept
{
    return processes_ ? &processes_->latest() : nullptr;
}

const PressureResult* MonitoringSession::pressure() const noexcept
{
    return analyzer_ ? &analyzer_->latest() : nullptr;
}

const DecisionResult* MonitoringSession::decision() const noexcept
{
    return decision_engine_ ? &decision_engine_->latest() : nullptr;
}

} // namespace corebalancer
