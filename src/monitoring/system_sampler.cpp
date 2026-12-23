#include "system_sampler.h"

#include <psapi.h>

#include <limits>
#include <string>

namespace corebalancer {
namespace {

std::optional<std::uint64_t> page_bytes(std::uint64_t pages, std::uint64_t page_size)
{
    if (page_size == 0 || pages > std::numeric_limits<std::uint64_t>::max() / page_size) {
        return std::nullopt;
    }
    return pages * page_size;
}

std::optional<double> percent_of(std::optional<std::uint64_t> part,
                                 std::optional<std::uint64_t> whole)
{
    if (!part || !whole || *whole == 0) {
        return std::nullopt;
    }
    return 100.0 * static_cast<double>(*part) / static_cast<double>(*whole);
}

std::optional<double> cpu_percent(std::optional<double> reading)
{
    if (reading && *reading > 100.0) {
        return std::nullopt;
    }
    return reading;
}

std::uint64_t filetime_ticks(const FILETIME& time)
{
    return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

} // namespace

SystemSampler::SystemSampler()
    : total_cpu_(pdh_.add(L"\\Processor Information(_Total)\\% Processor Time")),
      pages_input_(pdh_.add(L"\\Memory\\Pages Input/sec")),
      pages_output_(pdh_.add(L"\\Memory\\Pages Output/sec")),
      page_reads_(pdh_.add(L"\\Memory\\Page Reads/sec")),
      page_writes_(pdh_.add(L"\\Memory\\Page Writes/sec")),
      disk_queue_(pdh_.add(L"\\PhysicalDisk(_Total)\\Current Disk Queue Length")),
      disk_read_(pdh_.add(L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec")),
      disk_write_(pdh_.add(L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec"))
{
    const unsigned groups = GetActiveProcessorGroupCount();
    const auto processor_count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (processor_count == 0) {
        return;
    }
    sample_.logical_processors.reserve(processor_count);
    logical_cpu_counters_.reserve(processor_count);

    for (unsigned group = 0; group < groups; ++group) {
        const unsigned count = GetActiveProcessorCount(static_cast<WORD>(group));
        for (unsigned index = 0; index < count; ++index) {
            const auto path = L"\\Processor Information(" + std::to_wstring(group) +
                              L"," + std::to_wstring(index) + L")\\% Processor Time";
            sample_.logical_processors.push_back({group, index, std::nullopt});
            logical_cpu_counters_.push_back(pdh_.add(path.c_str()));
        }
    }
}

const SystemSample& SystemSampler::collect(CycleTiming* timing)
{
    const StageTimer system_timer(timing, TimingStage::system);
    {
        const StageTimer pdh_timer(timing, TimingStage::pdh);
        pdh_.collect();
    }
    const auto now = Clock::now();
    sample_.monotonic_timestamp = now;
    sample_.timestamp = std::chrono::system_clock::now();
    sample_.interval_seconds = previous_sample_
        ? std::chrono::duration<double>(now - *previous_sample_).count() : 0.0;
    previous_sample_ = now;

    sample_.cpu_percent = cpu_percent(pdh_.rate(total_cpu_));
    for (std::size_t i = 0; i < logical_cpu_counters_.size(); ++i) {
        sample_.logical_processors[i].percent = cpu_percent(pdh_.rate(logical_cpu_counters_[i]));
    }
    sample_.pages_input_per_second = pdh_.rate(pages_input_);
    sample_.pages_output_per_second = pdh_.rate(pages_output_);
    sample_.page_reads_per_second = pdh_.rate(page_reads_);
    sample_.page_writes_per_second = pdh_.rate(page_writes_);
    sample_.disk_queue_length = pdh_.gauge(disk_queue_);
    sample_.disk_read_bytes_per_second = pdh_.rate(disk_read_);
    sample_.disk_write_bytes_per_second = pdh_.rate(disk_write_);

    collect_memory();
    collect_self();
    return sample_;
}

void SystemSampler::collect_memory()
{
    sample_.physical_total_bytes.reset();
    sample_.physical_available_bytes.reset();
    sample_.physical_used_bytes.reset();
    sample_.physical_used_percent.reset();

    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (GlobalMemoryStatusEx(&memory) && memory.ullTotalPhys > 0 &&
        memory.ullAvailPhys <= memory.ullTotalPhys) {
        sample_.physical_total_bytes = memory.ullTotalPhys;
        sample_.physical_available_bytes = memory.ullAvailPhys;
        sample_.physical_used_bytes = memory.ullTotalPhys - memory.ullAvailPhys;
        sample_.physical_used_percent = percent_of(sample_.physical_used_bytes,
                                                   sample_.physical_total_bytes);
    }

    PERFORMANCE_INFORMATION performance{};
    if (GetPerformanceInfo(&performance, sizeof(performance))) {
        sample_.committed_bytes = page_bytes(performance.CommitTotal, performance.PageSize);
        sample_.commit_limit_bytes = page_bytes(performance.CommitLimit, performance.PageSize);
        sample_.commit_percent = percent_of(sample_.committed_bytes, sample_.commit_limit_bytes);
    } else {
        sample_.committed_bytes.reset();
        sample_.commit_limit_bytes.reset();
        sample_.commit_percent.reset();
    }
}

void SystemSampler::collect_self()
{
    const HANDLE process = GetCurrentProcess();
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                             sizeof(memory))) {
        sample_.self_working_set_bytes = memory.WorkingSetSize;
        sample_.self_private_commit_bytes = memory.PrivateUsage;
    } else {
        sample_.self_working_set_bytes.reset();
        sample_.self_private_commit_bytes.reset();
    }

    sample_.self_cpu_percent.reset();
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(process, &creation, &exit, &kernel, &user)) {
        previous_self_.reset();
        return;
    }

    const CpuReading current{Clock::now(), filetime_ticks(kernel) + filetime_ticks(user)};
    if (previous_self_ && current.ticks_100ns >= previous_self_->ticks_100ns &&
        !sample_.logical_processors.empty()) {
        const double elapsed = std::chrono::duration<double>(current.time - previous_self_->time).count();
        if (elapsed > 0.0) {
            const double cpu_seconds =
                static_cast<double>(current.ticks_100ns - previous_self_->ticks_100ns) * 1e-7;
            const double processors = static_cast<double>(sample_.logical_processors.size());
            sample_.self_cpu_percent = cpu_percent(100.0 * cpu_seconds / elapsed / processors);
        }
    }
    previous_self_ = current;
}

} // namespace corebalancer
