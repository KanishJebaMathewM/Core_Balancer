#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace corebalancer {

struct LogicalProcessorSample {
    unsigned group;
    unsigned index;
    std::optional<double> percent;
};

struct SystemSample {
    std::chrono::system_clock::time_point timestamp;
    double interval_seconds = 0.0;

    std::optional<std::uint64_t> physical_total_bytes;
    std::optional<std::uint64_t> physical_available_bytes;
    std::optional<std::uint64_t> physical_used_bytes;
    std::optional<double> physical_used_percent;
    std::optional<std::uint64_t> committed_bytes;
    std::optional<std::uint64_t> commit_limit_bytes;
    std::optional<double> commit_percent;

    std::optional<double> cpu_percent;
    std::vector<LogicalProcessorSample> logical_processors;
    std::optional<double> pages_input_per_second;
    std::optional<double> pages_output_per_second;
    std::optional<double> page_reads_per_second;
    std::optional<double> page_writes_per_second;
    std::optional<double> disk_queue_length;
    std::optional<double> disk_read_bytes_per_second;
    std::optional<double> disk_write_bytes_per_second;

    std::optional<std::uint64_t> self_working_set_bytes;
    std::optional<std::uint64_t> self_private_commit_bytes;
    std::optional<double> self_cpu_percent;
    std::chrono::steady_clock::time_point monotonic_timestamp;
};

} // namespace corebalancer
