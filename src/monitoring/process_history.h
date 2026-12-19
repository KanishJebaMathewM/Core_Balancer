#pragma once

#include "../model/process_sample.h"

#include <chrono>

namespace corebalancer {

using ProcessClock = std::chrono::steady_clock;

struct ProcessIoReading {
    ProcessClock::time_point time;
    std::uint64_t read_bytes;
    std::uint64_t write_bytes;
};

struct ProcessReading {
    std::uint32_t pid;
    std::uint64_t creation_100ns;
    ProcessClock::time_point cpu_time;
    std::uint64_t kernel_100ns;
    std::uint64_t user_100ns;
    std::optional<ProcessIoReading> io;
};

class ProcessHistory {
public:
    explicit ProcessHistory(unsigned logical_processors);

    // Returns true when a CPU delta was rejected for a verified identity match.
    bool observe(ProcessSample& row, const ProcessReading& reading);
    void finish_snapshot();

private:
    unsigned logical_processors_;
    std::vector<ProcessReading> previous_;
    std::vector<ProcessReading> next_;
};

} // namespace corebalancer
