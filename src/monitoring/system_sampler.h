#pragma once

#include "../model/sample.h"
#include "diagnostics.h"
#include "pdh_session.h"

namespace corebalancer {

class SystemSampler {
public:
    SystemSampler();
    const SystemSample& collect(CycleTiming* timing = nullptr);
    PDH_STATUS close() noexcept { return pdh_.close(); }

private:
    using Clock = std::chrono::steady_clock;

    struct CpuReading {
        Clock::time_point time;
        std::uint64_t ticks_100ns;
    };

    void collect_memory();
    void collect_self();

    PdhSession pdh_;
    SystemSample sample_;
    std::vector<PdhSession::Counter> logical_cpu_counters_;
    PdhSession::Counter total_cpu_;
    PdhSession::Counter pages_input_;
    PdhSession::Counter pages_output_;
    PdhSession::Counter page_reads_;
    PdhSession::Counter page_writes_;
    PdhSession::Counter disk_queue_;
    PdhSession::Counter disk_read_;
    PdhSession::Counter disk_write_;
    std::optional<Clock::time_point> previous_sample_;
    std::optional<CpuReading> previous_self_;
};

} // namespace corebalancer
