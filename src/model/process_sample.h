#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace corebalancer {

enum class ProcessAccess { queried, denied, unavailable, unverified };
enum class ProcessSort { cpu, working_set, private_commit, read, write };

struct ProcessSample {
    std::uint32_t pid = 0;
    std::array<wchar_t, 260> basename{};
    std::uint32_t threads = 0;
    ProcessAccess access = ProcessAccess::unavailable;
    std::optional<std::uint64_t> creation_100ns;
    std::optional<std::uint64_t> working_set_bytes;
    std::optional<std::uint64_t> private_commit_bytes;
    std::optional<double> cpu_percent;
    std::optional<double> read_bytes_per_second;
    std::optional<double> write_bytes_per_second;
    std::optional<std::uint32_t> handles;
    std::optional<double> cpu_interval_seconds;
    std::optional<double> io_interval_seconds;
};

struct ProcessSnapshot {
    std::vector<ProcessSample> rows;
    std::uint32_t enumeration_error = 0;
    std::size_t denied = 0;
    std::size_t rejected_cpu_deltas = 0;
};

} // namespace corebalancer
