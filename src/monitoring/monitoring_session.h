#pragma once

#include "../analysis/pressure_analyzer.h"
#include "process_sampler.h"
#include "system_sampler.h"

#include <memory>

namespace corebalancer {

class MonitoringSession {
public:
    explicit MonitoringSession(bool include_processes, bool analyze = false);
    void initialize();
    void close();
    const SystemSample& collect();
    const ProcessSnapshot* processes() const noexcept;
    const PressureResult* pressure() const noexcept;

private:
    const SystemSample& collect_samples();
    SystemSampler system_;
    std::optional<ProcessSampler> processes_;
    std::unique_ptr<PressureAnalyzer> analyzer_;
};

} // namespace corebalancer
