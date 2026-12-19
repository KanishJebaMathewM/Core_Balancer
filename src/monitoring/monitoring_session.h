#pragma once

#include "process_sampler.h"
#include "system_sampler.h"

namespace corebalancer {

class MonitoringSession {
public:
    explicit MonitoringSession(bool include_processes);
    void initialize();
    void close();
    const SystemSample& collect();
    const ProcessSnapshot* processes() const noexcept;

private:
    SystemSampler system_;
    std::optional<ProcessSampler> processes_;
};

} // namespace corebalancer
