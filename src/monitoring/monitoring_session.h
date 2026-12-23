#pragma once

#include "../analysis/pressure_analyzer.h"
#include "../decision/decision_engine.h"
#include "process_sampler.h"
#include "system_sampler.h"

#include <memory>

namespace corebalancer {

class MonitoringSession {
public:
    explicit MonitoringSession(bool include_processes, bool analyze = false, bool recommend = false);
    void initialize();
    void close();
    const SystemSample& collect(CycleTiming* timing = nullptr);
    const ProcessSnapshot* processes() const noexcept;
    const PressureResult* pressure() const noexcept;
    const DecisionResult* decision() const noexcept;
    double decision_core_microseconds() const noexcept { return decision_core_microseconds_; }

private:
    const SystemSample& collect_samples(CycleTiming* timing = nullptr);
    SystemSampler system_;
    std::optional<ProcessSampler> processes_;
    std::unique_ptr<PressureAnalyzer> analyzer_;
    std::unique_ptr<DecisionEngine> decision_engine_;
    double decision_core_microseconds_ = 0;
};

} // namespace corebalancer
