#include "process_sampler.h"

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>

namespace corebalancer {
namespace {

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~ScopedHandle()
    {
        if (*this) {
            CloseHandle(handle_);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    explicit operator bool() const noexcept { return handle_ && handle_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_;
};

std::uint64_t filetime_ticks(const FILETIME& value)
{
    return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}

std::optional<std::uint64_t> thread_cpu_ticks()
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
        return std::nullopt;
    }
    return filetime_ticks(kernel) + filetime_ticks(user);
}

class CollectionThreadCpu {
public:
    explicit CollectionThreadCpu(CycleTiming* timing) : timing_(timing)
    {
        if (timing_) { start_ = thread_cpu_ticks(); }
    }
    ~CollectionThreadCpu()
    {
        if (!start_) { return; }
        const auto end = thread_cpu_ticks();
        if (end && *end >= *start_) {
            timing_->add(TimingStage::process_thread_cpu, static_cast<double>(*end - *start_) / 10000.0);
        }
    }

private:
    CycleTiming* timing_;
    std::optional<std::uint64_t> start_;
};

std::optional<ProcessReading> query_process(ProcessSample& row,
                                            std::uint64_t snapshot_started_100ns,
                                            CycleTiming* timing)
{
    if (row.pid == 0) {
        return std::nullopt;
    }
    const ScopedHandle process([&]() {
        const StageTimer timer(timing, TimingStage::process_handle_open);
        return OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, row.pid);
    }());
    if (!process) {
        row.access = GetLastError() == ERROR_ACCESS_DENIED ? ProcessAccess::denied
                                                          : ProcessAccess::unavailable;
        return std::nullopt;
    }

    FILETIME creation{}, exit{}, kernel{}, user{};
    BOOL got_times = FALSE;
    std::uint64_t created = 0;
    ProcessClock::time_point cpu_time{};
    {
        const StageTimer timer(timing, TimingStage::process_metadata);
        got_times = GetProcessTimes(process.get(), &creation, &exit, &kernel, &user);
        cpu_time = ProcessClock::now();
        created = filetime_ticks(creation);
    }
    // A newer process may have reused the PID after Toolhelp recorded its name.
    if (!got_times || created == 0 || created >= snapshot_started_100ns) {
        row.access = ProcessAccess::unverified;
        return std::nullopt;
    }

    row.access = ProcessAccess::queried;
    row.creation_100ns = created;
    ProcessReading reading{row.pid, created, cpu_time, filetime_ticks(kernel), filetime_ticks(user),
                           std::nullopt};

    IO_COUNTERS io{};
    if ([&] {
        const StageTimer timer(timing, TimingStage::process_io);
        return GetProcessIoCounters(process.get(), &io);
    }()) {
        reading.io = ProcessIoReading{ProcessClock::now(), io.ReadTransferCount, io.WriteTransferCount};
    }

    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    if ([&] {
        const StageTimer timer(timing, TimingStage::process_memory);
        return GetProcessMemoryInfo(process.get(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
    }()) {
        row.working_set_bytes = memory.WorkingSetSize;
        row.private_commit_bytes = memory.PrivateUsage;
    }

    DWORD handles = 0;
    if ([&] {
        const StageTimer timer(timing, TimingStage::process_handles);
        return GetProcessHandleCount(process.get(), &handles);
    }()) {
        row.handles = handles;
    }
    return reading;
}

} // namespace

ProcessSampler::ProcessSampler()
    : history_(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS))
{
}

void ProcessSampler::collect(CycleTiming* timing)
{
    const StageTimer collection_timer(timing, TimingStage::process_collection);
    const CollectionThreadCpu thread_cpu(timing);
    snapshot_.rows.clear();
    snapshot_.enumeration_error = 0;
    snapshot_.denied = 0;
    snapshot_.rejected_cpu_deltas = 0;

    FILETIME started{};
    GetSystemTimePreciseAsFileTime(&started);
    DWORD error = ERROR_SUCCESS;
    const auto get_snapshot = [&] {
        const StageTimer timer(timing, TimingStage::enumeration);
        const auto handle = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (handle == INVALID_HANDLE_VALUE) { error = GetLastError(); }
        return handle;
    };
    const ScopedHandle snapshot(get_snapshot());
    if (!snapshot) {
        snapshot_.enumeration_error = error;
        history_.finish_snapshot();
        return;
    }

    const auto snapshot_started = filetime_ticks(started);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    const auto step = [&](auto enumerate) {
        const StageTimer timer(timing, TimingStage::enumeration);
        const auto has_entry = enumerate(snapshot.get(), &entry);
        if (!has_entry) { error = GetLastError(); }
        return has_entry;
    };
    BOOL has_entry = step(Process32FirstW);
    while (has_entry) {
        auto& row = snapshot_.rows.emplace_back();
        row.pid = entry.th32ProcessID;
        row.threads = entry.cntThreads;
        static_assert(MAX_PATH == std::tuple_size<decltype(row.basename)>::value);
        std::copy_n(entry.szExeFile, row.basename.size() - 1, row.basename.begin());
        const auto read = [&] {
            const StageTimer timer(timing, TimingStage::process_queries);
            return query_process(row, snapshot_started, timing);
        };
        if (const auto reading = read()) {
            if (history_.observe(row, *reading)) {
                ++snapshot_.rejected_cpu_deltas;
            }
        }
        if (row.access == ProcessAccess::denied) {
            ++snapshot_.denied;
        }
        has_entry = step(Process32NextW);
    }

    if (error == ERROR_NO_MORE_FILES) {
        history_.finish_snapshot();
    } else {
        // An incomplete enumeration cannot establish a baseline for the next pass.
        snapshot_.enumeration_error = error;
        history_ = ProcessHistory(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    }
}

} // namespace corebalancer
