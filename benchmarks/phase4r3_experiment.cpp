#include "../src/analysis/intervention_evaluation.h"
#include "../src/analysis/pressure_config.h"
#include "../src/decision/adaptive_cpu_policy.h"
#include "../src/execution/action_journal.h"
#include "../src/execution/execution_controller.h"
#include "../src/monitoring/responsiveness_probe.h"
#include "../src/monitoring/pdh_session.h"

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t sample_capacity = 100000;
constexpr DWORD normal_priority = NORMAL_PRIORITY_CLASS;
constexpr DWORD reduced_priority = BELOW_NORMAL_PRIORITY_CLASS;
constexpr DWORD maximum_phase_ms = 20000;
// Keep the release grid longer than the measured equal-priority wake-up tails.
constexpr auto release_period = std::chrono::milliseconds(80);
constexpr double deadline_ms = 5.0;
constexpr double minimum_coverage = 0.90;
constexpr DWORD high_resolution_timer = 0x00000002;

double milliseconds(Clock::duration duration)
{
    return std::chrono::duration<double, std::milli>(duration).count();
}
volatile LONG emergency_off_requested = 0;

BOOL WINAPI console_control(DWORD event)
{
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) { return FALSE; }
    InterlockedExchange(&emergency_off_requested, 1);
    return TRUE;
}

bool emergency_off()
{
    return InterlockedCompareExchange(&emergency_off_requested, 0, 0) != 0;
}

bool foreground_clear(DWORD pid)
{
    const auto window = GetForegroundWindow();
    if (!window) { return false; }
    DWORD foreground_pid = 0;
    return GetWindowThreadProcessId(window, &foreground_pid) != 0 &&
        foreground_pid != 0 && foreground_pid != pid;
}

[[noreturn]] void win_error(const char* operation);

struct Sample {
    Clock::time_point release;
    Clock::time_point woke;
    Clock::time_point completion;
};

struct SharedState {
    volatile LONG sample_count;
    Clock::time_point epoch;
    GROUP_AFFINITY latency_affinity;
    GROUP_AFFINITY background_affinity;
    BOOL precise_timer;
    DWORD timer_resolution_100ns;
    volatile LONG64 background_units;
    Sample samples[sample_capacity];
};

class Handle {
public:
    explicit Handle(HANDLE value = nullptr) noexcept : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept
    {
        if (this != &other) { reset(); value_ = std::exchange(other.value_, nullptr); }
        return *this;
    }
    HANDLE get() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ && value_ != INVALID_HANDLE_VALUE; }
    void reset(HANDLE value) noexcept
    {
        reset();
        value_ = value;
    }
    void reset() noexcept
    {
        if (*this) { CloseHandle(value_); }
        value_ = nullptr;
    }
private:
    HANDLE value_ = nullptr;
};

class Attributes {
public:
    explicit Attributes(DWORD count)
    {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
        if (bytes == 0) { win_error("size process attribute list"); }
        storage_.resize((bytes + sizeof(std::uintptr_t) - 1) / sizeof(std::uintptr_t));
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!InitializeProcThreadAttributeList(list_, count, 0, &bytes)) {
            win_error("initialize process attribute list");
        }
    }
    ~Attributes() { DeleteProcThreadAttributeList(list_); }
    Attributes(const Attributes&) = delete;
    Attributes& operator=(const Attributes&) = delete;
    void add(DWORD_PTR kind, void* value, SIZE_T bytes)
    {
        if (!UpdateProcThreadAttribute(list_, 0, kind, value, bytes, nullptr, nullptr)) {
            win_error("set process attribute");
        }
    }
    LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return list_; }
private:
    std::vector<std::uintptr_t> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
};

struct Child {
    Handle process;
    DWORD pid = 0;
};

[[noreturn]] void win_error(const char* operation)
{
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
}

void require(bool condition, const char* message)
{
    if (!condition) { throw std::runtime_error(message); }
}

std::wstring quote(const std::wstring& value) { return L"\"" + value + L"\""; }

std::wstring handle_arg(HANDLE handle)
{
    return std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
}

HANDLE inherited_copy(HANDLE source, DWORD access = 0)
{
    HANDLE copy = nullptr;
    const DWORD options = access == 0 ? DUPLICATE_SAME_ACCESS : 0;
    if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy,
                         access, TRUE, options)) {
        win_error("duplicate inherited worker capability");
    }
    return copy;
}

HANDLE inherited_event()
{
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE event = CreateEventW(&security, TRUE, FALSE, nullptr);
    if (!event) { win_error("create worker event"); }
    return event;
}

std::uint64_t number(const wchar_t* text)
{
    wchar_t* end = nullptr;
    const auto value = _wcstoui64(text, &end, 10);
    if (end == text || *end != L'\0') { throw std::invalid_argument("invalid numeric argument"); }
    return value;
}

HANDLE numeric_handle(const wchar_t* text)
{
    const auto value = number(text);
    if (value == 0) { throw std::invalid_argument("invalid inherited handle"); }
    const auto handle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value));
    DWORD flags = 0;
    if (!GetHandleInformation(handle, &flags)) { win_error("validate inherited handle"); }
    return handle;
}

std::wstring executable_path()
{
    std::array<wchar_t, 32768> path{};
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) { win_error("resolve benchmark executable path"); }
    return std::wstring(path.data(), length);
}

Child launch(const std::wstring& executable, std::wstring command,
             const std::vector<HANDLE>& inherited, HANDLE job = nullptr)
{
    Attributes attributes(job ? 2u : 1u);
    if (job) { attributes.add(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job)); }
    attributes.add(PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                   const_cast<HANDLE*>(inherited.data()), inherited.size() * sizeof(HANDLE));
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes.get();
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS, nullptr, nullptr,
                        &startup.StartupInfo, &info)) {
        win_error("launch owned benchmark worker");
    }
    CloseHandle(info.hThread);
    return {Handle(info.hProcess), info.dwProcessId};
}

void set_affinity(HANDLE thread, std::uint64_t mask)
{
    if (mask == 0 || SetThreadAffinityMask(thread, static_cast<DWORD_PTR>(mask)) == 0) {
        win_error("pin owned worker to the same processor");
    }
}

int latency_worker(int argc, wchar_t** argv)
{
    if (argc != 8) { return 2; }
    auto* shared = static_cast<SharedState*>(MapViewOfFile(
        numeric_handle(argv[2]), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState)));
    if (!shared) { return 3; }
    const auto start = numeric_handle(argv[3]);
    const auto stop = numeric_handle(argv[4]);
    const auto ready = numeric_handle(argv[5]);
    const auto affinity = number(argv[6]);
    set_affinity(GetCurrentThread(), affinity);
    if (!GetThreadGroupAffinity(GetCurrentThread(), &shared->latency_affinity)) {
        win_error("verify latency worker affinity");
    }
    Handle timer(CreateWaitableTimerExW(nullptr, nullptr, high_resolution_timer, TIMER_ALL_ACCESS));
    shared->precise_timer = static_cast<BOOL>(static_cast<bool>(timer));
    if (!timer) { timer.reset(CreateWaitableTimerW(nullptr, FALSE, nullptr)); }
    if (!timer) { win_error("create release timer"); }
    using QueryTimerResolution = LONG (NTAPI*)(ULONG*, ULONG*, ULONG*);
    const auto address = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryTimerResolution");
    QueryTimerResolution query_timer_resolution = nullptr;
    static_assert(sizeof(query_timer_resolution) == sizeof(address));
    std::memcpy(&query_timer_resolution, &address, sizeof(address));
    if (query_timer_resolution) {
        ULONG minimum = 0, maximum = 0, current = 0;
        if (query_timer_resolution(&minimum, &maximum, &current) >= 0) {
            shared->timer_resolution_100ns = current;
        }
    }
    if (!SetEvent(ready) || WaitForSingleObject(start, INFINITE) != WAIT_OBJECT_0) {
        UnmapViewOfFile(shared);
        return 4;
    }
    const auto work_iterations = number(argv[7]);
    auto scheduled = shared->epoch + release_period;
    const std::array wait_handles{stop, timer.get()};
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        auto woke = Clock::now();
        while (woke < scheduled) {
            using TimerTick = std::chrono::duration<LONGLONG, std::ratio<1, 10000000>>;
            LARGE_INTEGER due{};
            due.QuadPart = -std::chrono::ceil<TimerTick>(scheduled - woke).count();
            if (!SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE)) {
                win_error("arm absolute-cadence release timer");
            }
            const auto waited = WaitForMultipleObjects(static_cast<DWORD>(wait_handles.size()),
                                                       wait_handles.data(), FALSE, INFINITE);
            if (waited == WAIT_OBJECT_0) { UnmapViewOfFile(shared); return 0; }
            if (waited != WAIT_OBJECT_0 + 1) { win_error("wait for release timer"); }
            woke = Clock::now();
        }
        volatile std::uint64_t result = 0x9E3779B97F4A7C15ull;
        for (std::uint64_t i = 0; i < work_iterations; ++i) {
            result = (result ^ (result >> 13)) * 0xBF58476D1CE4E5B9ull + i;
        }
        const auto completed = Clock::now();
        const LONG index = InterlockedCompareExchange(&shared->sample_count, 0, 0);
        if (index < 0 || static_cast<std::size_t>(index) >= sample_capacity) {
            UnmapViewOfFile(shared);
            return 5;
        }
        shared->samples[index] = {scheduled, woke, completed};
        InterlockedIncrement(&shared->sample_count);
        (void)result;
        scheduled += (1 + (completed - scheduled) / release_period) * release_period;
    }
    UnmapViewOfFile(shared);
    return 0;
}

int background_worker(int argc, wchar_t** argv)
{
    if (argc != 8) { return 2; }
    auto* shared = static_cast<SharedState*>(MapViewOfFile(
        numeric_handle(argv[2]), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState)));
    if (!shared) { return 3; }
    const auto start = numeric_handle(argv[3]);
    const auto stop = numeric_handle(argv[4]);
    const auto ready = numeric_handle(argv[5]);
    const std::wstring profile(argv[6]);
    const auto affinity = number(argv[7]);
    set_affinity(GetCurrentThread(), affinity);
    if (!GetThreadGroupAffinity(GetCurrentThread(), &shared->background_affinity)) {
        win_error("verify background worker affinity");
    }
    if (!SetEvent(ready) || WaitForSingleObject(start, INFINITE) != WAIT_OBJECT_0) {
        UnmapViewOfFile(shared);
        return 4;
    }
    const auto epoch = shared->epoch;
    std::uint64_t state = 0xD1B54A32D192ED03ull;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        const auto now = Clock::now();
        bool busy = true;
        if (profile == L"low") {
            const auto cycle = std::chrono::duration_cast<std::chrono::milliseconds>(now - epoch).count() % 100;
            busy = cycle == 0;
        } else if (profile == L"bursty") {
            const auto cycle = std::chrono::duration_cast<std::chrono::milliseconds>(now - epoch).count() % 2000;
            busy = cycle < 1000;
        }
        if (!busy) {
            Sleep(1);
            continue;
        }
        for (unsigned i = 0; i < 4096; ++i) {
            state ^= state << 7;
            state ^= state >> 9;
            state *= 0x9E3779B185EBCA87ull;
        }
        InterlockedIncrement64(&shared->background_units);
    }
    volatile std::uint64_t sink = state;
    (void)sink;
    UnmapViewOfFile(shared);
    return 0;
}

std::uint64_t creation_time(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) {
        win_error("read worker creation time");
    }
    return (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

double process_cpu_ms(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) {
        win_error("read process CPU time");
    }
    const auto kernel_ticks = (static_cast<std::uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    const auto user_ticks = (static_cast<std::uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
    return static_cast<double>(kernel_ticks + user_ticks) / 10000.0;
}

struct ProcessStats {
    double cpu_ms = 0;
    std::optional<std::uint64_t> working_bytes;
    std::optional<std::uint64_t> private_bytes;
    DWORD memory_error = ERROR_SUCCESS;
    DWORD handles = 0;
    DWORD threads = 0;
};

ProcessStats process_stats(HANDLE process, DWORD pid)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    ProcessStats result;
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user) ||
        !GetProcessHandleCount(process, &result.handles)) {
        win_error("read worker resource measurements");
    }
    const auto kernel_ticks = (static_cast<std::uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    const auto user_ticks = (static_cast<std::uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
    result.cpu_ms = static_cast<double>(kernel_ticks + user_ticks) / 10000.0;
    if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
        if (memory.WorkingSetSize != 0 && memory.PrivateUsage != 0) {
            result.working_bytes = memory.WorkingSetSize;
            result.private_bytes = memory.PrivateUsage;
        } else {
            result.memory_error = ERROR_NO_DATA;
        }
    } else {
        result.memory_error = GetLastError();
    }
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
    if (!snapshot) { win_error("snapshot benchmark worker threads"); }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (Thread32First(snapshot.get(), &entry)) {
        do {
            if (entry.th32OwnerProcessID == pid) { ++result.threads; }
            entry.dwSize = sizeof(entry);
        } while (Thread32Next(snapshot.get(), &entry));
    }
    return result;
}

std::uint64_t unix_ms()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

class BackgroundBackend final : public corebalancer::ExecutionBackend {
public:
    BackgroundBackend(HANDLE process, HANDLE job, DWORD pid, std::uint64_t creation,
                      bool protect_foreground) noexcept
        : process_(process), job_(job), pid_(pid), creation_(creation),
          protect_foreground_(protect_foreground) {}

    corebalancer::ExecutionPreflight preflight(
        const corebalancer::StableProcessIdentity& identity) noexcept override
    {
        BOOL in_job = FALSE;
        const bool available = WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
        FILETIME created{}, exited{}, kernel{}, user{};
        const bool creation_match = available &&
            GetProcessTimes(process_, &created, &exited, &kernel, &user) != FALSE &&
            ((static_cast<std::uint64_t>(created.dwHighDateTime) << 32) |
             created.dwLowDateTime) == creation_;
        const bool identity_match = available && GetProcessId(process_) == pid_ &&
            identity.pid == pid_ && identity.creation_100ns == creation_ && creation_match;
        const bool job_match = IsProcessInJob(process_, job_, &in_job) && in_job;
        const DWORD priority = available ? GetPriorityClass(process_) : 0;
        return {available, identity_match, job_match &&
            (priority == normal_priority || priority == reduced_priority), priority};
    }

    corebalancer::ExecutionBackendResult apply(std::uint32_t original,
                                                std::uint32_t intended) noexcept override
    {
        if (emergency_off() || (protect_foreground_ && !foreground_clear(pid_)) ||
            GetPriorityClass(process_) != original ||
            !SetPriorityClass(process_, intended)) {
            return {false, GetPriorityClass(process_), GetLastError()};
        }
        return {true, GetPriorityClass(process_), 0};
    }

    corebalancer::ExecutionBackendResult readback() noexcept override
    {
        const auto priority = GetPriorityClass(process_);
        return {priority != 0, priority, priority == 0 ? GetLastError() : 0};
    }

    corebalancer::ExecutionBackendResult restore(std::uint32_t intended,
                                                  std::uint32_t original) noexcept override
    {
        if (GetPriorityClass(process_) != intended || !SetPriorityClass(process_, original)) {
            return {false, GetPriorityClass(process_), GetLastError()};
        }
        return {true, GetPriorityClass(process_), 0};
    }

private:
    HANDLE process_;
    HANDLE job_;
    DWORD pid_;
    std::uint64_t creation_;
    bool protect_foreground_;
};

struct Watchdog {
    Handle ready;
    Handle process;
    DWORD pid = 0;
    Watchdog() = default;
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;
    Watchdog(Watchdog&&) noexcept = default;
    Watchdog& operator=(Watchdog&&) noexcept = default;
    ~Watchdog()
    {
        if (process && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT) {
            const auto wait = WaitForSingleObject(process.get(), 31000);
            if (wait != WAIT_OBJECT_0) {
                std::cerr << "CLEANUP_FAILURE watchdog_wait=" << wait
                          << " pid=" << pid << "; terminating only the test watchdog\n" << std::flush;
                if (!TerminateProcess(process.get(), 0xE5) ||
                    WaitForSingleObject(process.get(), 5000) != WAIT_OBJECT_0) {
                    std::cerr << "CLEANUP_FAILURE test watchdog termination could not be verified\n" << std::flush;
                }
            }
        }
    }
};

Watchdog start_watchdog(const std::wstring& executable, HANDLE controller, HANDLE worker,
                        HANDLE job, DWORD worker_pid, std::uint64_t creation,
                        const std::filesystem::path& journal)
{
    Watchdog result;
    result.ready.reset(inherited_event());
    Handle ready_copy(inherited_copy(result.ready.get()));
    Handle controller_copy(inherited_copy(controller, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION));
    Handle worker_copy(inherited_copy(worker, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION));
    Handle job_copy(inherited_copy(job, JOB_OBJECT_QUERY));
    const std::array<HANDLE, 4> handles{
        ready_copy.get(), controller_copy.get(), worker_copy.get(), job_copy.get()
    };
    std::wstring command = quote(executable) + L" --owned-test " +
        handle_arg(handles[0]) + L" " + handle_arg(handles[1]) + L" " +
        handle_arg(handles[2]) + L" " + handle_arg(handles[3]) + L" " +
        std::to_wstring(worker_pid) + L" " + std::to_wstring(creation) + L" " +
        quote(journal.wstring());
    auto child = launch(executable, command,
                        std::vector<HANDLE>(handles.begin(), handles.end()));
    result.process = std::move(child.process);
    result.pid = child.pid;
    const auto wait = WaitForSingleObject(result.ready.get(), 5000);
    if (wait != WAIT_OBJECT_0) {
        throw std::runtime_error("independent watchdog readiness exceeded 5000 ms");
    }
    return result;
}

struct PhaseMetrics {
    std::vector<double> wake;
    std::vector<double> completion;
    std::vector<double> execution;
    corebalancer::ResponsivenessProbe wake_probe{sample_capacity, deadline_ms};
    corebalancer::ResponsivenessProbe completion_probe{sample_capacity, deadline_ms};
    corebalancer::ResponsivenessProbe execution_probe{sample_capacity, deadline_ms};
    std::size_t expected = 0;

    double coverage() const
    {
        return expected ? static_cast<double>(completion.size()) / static_cast<double>(expected) : 0;
    }
    double throughput = 0;
    double elapsed_ms = 0;

    double deadline_rate(const corebalancer::ResponsivenessProbeSummary& summary) const
    {
        const auto observed = static_cast<double>(summary.samples);
        return expected ? 1 - (1 - summary.deadline_miss_rate) * observed / static_cast<double>(expected) : 0;
    }

    corebalancer::InterventionMeasurement measurement() const
    {
        const auto sample = completion_probe.summary();
        return {sample.p50_ms, sample.p95_ms, sample.p99_ms, deadline_rate(sample) * 100.0,
                throughput, cpu_percent};
    }
    double cpu_percent = 0;
    double worker_cpu_percent = 0;
    double coordinator_cpu_delta_ms = 0;
    double monitor_cpu_delta_ms = 0;
    double watchdog_cpu_delta_ms = 0;
    std::uint64_t units = 0;
    ProcessStats latency;
    ProcessStats background;
    ProcessStats monitor;
    ProcessStats watchdog;
    bool watchdog_present = false;
};

void measure_releases(PhaseMetrics& metrics, SharedState& shared,
                      Clock::time_point begin, Clock::time_point end)
{
    using ReleaseTicks = std::chrono::duration<std::int64_t, std::ratio<2, 25>>;
    static_assert(ReleaseTicks{1} == release_period);
    const auto first = std::max(std::int64_t{1}, std::chrono::ceil<ReleaseTicks>(begin - shared.epoch).count());
    const auto past = std::max(std::int64_t{1}, std::chrono::ceil<ReleaseTicks>(end - shared.epoch).count());
    metrics.expected = static_cast<std::size_t>(past - first);
    const auto count = InterlockedCompareExchange(&shared.sample_count, 0, 0);
    for (LONG i = 0; i < count; ++i) {
        const auto& sample = shared.samples[i];
        if (sample.release < begin || sample.release >= end || sample.completion >= end) { continue; }
        const double wake = milliseconds(sample.woke - sample.release);
        const double completion = milliseconds(sample.completion - sample.release);
        const double execution = milliseconds(sample.completion - sample.woke);
        metrics.wake.push_back(wake);
        metrics.completion.push_back(completion);
        metrics.execution.push_back(execution);
        metrics.wake_probe.record(wake);
        metrics.completion_probe.record(completion);
        metrics.execution_probe.record(execution);
    }
}

struct ProcessorCapacity {
    DWORD logical_processors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    WORD groups = GetActiveProcessorGroupCount();
    unsigned smt_width = 0;
    std::optional<unsigned> efficiency_class;
};

ProcessorCapacity processor_capacity(const GROUP_AFFINITY& permitted)
{
    ProcessorCapacity capacity;
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    if (bytes == 0) { return capacity; }
    std::vector<std::uint64_t> storage((bytes + 7) / 8);
    auto* data = reinterpret_cast<unsigned char*>(storage.data());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data), &bytes)) {
        return capacity;
    }
    for (DWORD offset = 0; offset < bytes;) {
        const auto& entry = *reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data + offset);
        if (entry.Size == 0 || entry.Size > bytes - offset) { break; }
        const auto& core = entry.Processor;
        for (WORD group = 0; group < core.GroupCount; ++group) {
            const auto& mask = core.GroupMask[group];
            if (mask.Group == permitted.Group && (mask.Mask & permitted.Mask) != 0) {
                capacity.smt_width = static_cast<unsigned>(std::bitset<sizeof(KAFFINITY) * 8>(mask.Mask).count());
                capacity.efficiency_class = core.EfficiencyClass;
                return capacity;
            }
        }
        offset += entry.Size;
    }
    return capacity;
}

struct JournalTimings {
    double append_prepared_ms = 0;
    double append_terminal_ms = 0;
    double reconcile_ms = 0;
};

JournalTimings measure_journal_operations(const std::filesystem::path& directory,
                                          const std::wstring& nonce)
{
    const auto path = directory / (L"phase4r3-journal-probe-" + nonce + L".bin");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove(path, error);
            std::error_code exists_error;
            const bool remains = std::filesystem::exists(path, exists_error);
            if (error || exists_error || remains) {
                const auto message = error ? error.message() :
                    exists_error ? exists_error.message() : "file remains";
                std::cerr << "CLEANUP_FAILURE journal_probe=" << path.string()
                          << " error=" << message
                          << '\n' << std::flush;
            }
        }
    } cleanup{path};
    corebalancer::ActionJournal journal(path);
    const auto created = unix_ms();
    corebalancer::ActionJournalRecord record;
    record.sequence = 1;
    record.action_id = 1;
    record.controller_id = 1;
    record.lease_id = 1;
    record.created_unix_ms = created;
    record.updated_unix_ms = created;
    record.expires_unix_ms = created + 10000;
    record.pid = 1;
    record.creation_100ns = 1;
    record.original_priority = normal_priority;
    record.intended_priority = reduced_priority;
    record.observed_priority = normal_priority;
    record.state = corebalancer::ActionJournalState::prepared;
    const auto append_prepared_start = Clock::now();
    if (!journal.append(record)) { throw std::runtime_error("journal append probe could not persist prepared record"); }
    JournalTimings result;
    result.append_prepared_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - append_prepared_start).count();
    record.sequence = 2;
    record.updated_unix_ms = unix_ms();
    record.state = corebalancer::ActionJournalState::cancelled;
    const auto append_terminal_start = Clock::now();
    if (!journal.append(record)) { throw std::runtime_error("journal append probe could not persist terminal record"); }
    result.append_terminal_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - append_terminal_start).count();
    const auto reconcile_start = Clock::now();
    const auto recovery = journal.reconcile();
    result.reconcile_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - reconcile_start).count();
    if (recovery.records.size() != 2) { throw std::runtime_error("journal append probe failed reconciliation"); }
    return result;
}

std::string outcome_name(corebalancer::InterventionEvaluationOutcome outcome)
{
    using O = corebalancer::InterventionEvaluationOutcome;
    switch (outcome) {
    case O::beneficial: return "Beneficial";
    case O::neutral: return "Neutral";
    case O::harmful: return "Harmful";
    case O::inconclusive: return "Inconclusive";
    case O::insufficient_evidence: return "Insufficient evidence";
    }
    return "Inconclusive";
}

std::string compiler_name()
{
#if defined(__clang__)
    return "Clang " __clang_version__;
#elif defined(__GNUC__)
    return "GCC " __VERSION__;
#elif defined(_MSC_VER)
    return "MSVC " + std::to_string(_MSC_VER);
#else
    return "unknown";
#endif
}

Handle worker_job(DWORD process_limit)
{
    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) { win_error("create owned experiment job"); }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = process_limit;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        win_error("bound owned worker job");
    }
    return job;
}

int run_experiment(const std::wstring& configuration, const std::wstring& contention,
                   const std::filesystem::path& output, const std::wstring& watchdog_path,
                   DWORD warmup_ms, DWORD phase_ms, DWORD cooldown_ms, DWORD monitor_pid,
                   std::optional<unsigned> logical_processor)
{
    require(configuration == L"A" || configuration == L"B" || configuration == L"C" || configuration == L"D",
            "configuration must be A, B, C, or D");
    require(contention == L"low" || contention == L"sustained" || contention == L"bursty" ||
            contention == L"mixed", "contention must be low, sustained, bursty, or mixed");
    require(warmup_ms <= 90000 && phase_ms >= 500 && phase_ms <= maximum_phase_ms && cooldown_ms <= 5000,
            "duration outside bounded benchmark limits");

    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE,
        0, static_cast<DWORD>(sizeof(SharedState)), nullptr));
    if (!mapping) { win_error("create shared worker measurements"); }
    auto* shared = static_cast<SharedState*>(MapViewOfFile(
        mapping.get(), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState)));
    if (!shared) { win_error("map shared worker measurements"); }
    ZeroMemory(shared, sizeof(SharedState));

    require(SetConsoleCtrlHandler(console_control, TRUE) != FALSE, "could not enable emergency OFF");
    Handle start(inherited_event());
    Handle stop(inherited_event());
    Handle latency_ready(inherited_event());
    Handle background_ready(inherited_event());
    auto job = worker_job(2);
    DWORD_PTR process_affinity = 0, system_affinity = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process_affinity, &system_affinity) ||
        process_affinity == 0) { win_error("select an allowed shared test processor"); }
    const auto default_slot = process_affinity & (~process_affinity + 1);
    require(!logical_processor || *logical_processor < sizeof(DWORD_PTR) * 8,
            "processor index exceeds the current group's affinity mask");
    const auto selected_slot = logical_processor ? DWORD_PTR{1} << *logical_processor : default_slot;
    require((selected_slot & process_affinity) != 0, "processor is outside the permitted group affinity");
    const auto affinity = static_cast<std::uint64_t>(selected_slot);
    const auto setup_started = Clock::now();
    const auto exe = executable_path();
    const std::vector<HANDLE> latency_handles{mapping.get(), start.get(), stop.get(), latency_ready.get()};
    const std::vector<HANDLE> background_handles{mapping.get(), start.get(), stop.get(), background_ready.get()};
    const auto latency = launch(exe, quote(exe) + L" --latency-worker " +
        handle_arg(mapping.get()) + L" " + handle_arg(start.get()) + L" " +
        handle_arg(stop.get()) + L" " + handle_arg(latency_ready.get()) + L" " +
        std::to_wstring(affinity) + L" " +
        (contention == L"mixed" ? L"200000" : L"10000"), latency_handles, job.get());
    const auto background = launch(exe, quote(exe) + L" --background-worker " +
        handle_arg(mapping.get()) + L" " + handle_arg(start.get()) + L" " +
        handle_arg(stop.get()) + L" " + handle_arg(background_ready.get()) + L" " +
        contention + L" " + std::to_wstring(affinity), background_handles, job.get());
    require(WaitForSingleObject(latency_ready.get(), 5000) == WAIT_OBJECT_0 &&
            WaitForSingleObject(background_ready.get(), 5000) == WAIT_OBJECT_0,
            "owned workers did not complete readiness within 5000 ms");
    const auto workers_ready = Clock::now();
    const auto& permitted = shared->background_affinity;
    const bool same_slot = shared->latency_affinity.Group == permitted.Group &&
        shared->latency_affinity.Mask == permitted.Mask && std::bitset<sizeof(KAFFINITY) * 8>(permitted.Mask).count() == 1;
    const auto capacity = processor_capacity(permitted);
    unsigned slot = 0;
    for (auto mask = permitted.Mask; mask != 0 && (mask & 1) == 0; mask >>= 1) { ++slot; }
    const auto processor_instance = std::to_wstring(permitted.Group) + L"," + std::to_wstring(slot);
    corebalancer::PdhSession cpu_counters;
    const auto host_counter = cpu_counters.add(L"\\Processor Information(_Total)\\% Processor Time");
    const auto local_counter = cpu_counters.add(
        (L"\\Processor Information(" + processor_instance + L")\\% Processor Time").c_str());
    const auto background_creation = creation_time(background.process.get());
    Handle monitor_process;
    if (monitor_pid != 0) {
        monitor_process.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
                                          FALSE, monitor_pid));
        if (!monitor_process) { win_error("open the live CoreBalancer monitor process"); }
    }

    const auto output_directory = output.parent_path().empty()
        ? std::filesystem::current_path() : output.parent_path();
    std::filesystem::create_directories(output_directory);
    const auto run_nonce = std::to_wstring(GetCurrentProcessId()) + L"-" +
                           std::to_wstring(unix_ms());
    const auto journal_path = output_directory / (L"phase4r3-journal-" + run_nonce + L".bin");
    struct JournalCleanup {
        std::filesystem::path path;
        ~JournalCleanup()
        {
            std::error_code error;
            std::filesystem::remove(path, error);
            std::error_code exists_error;
            const bool remains = std::filesystem::exists(path, exists_error);
            if (error || exists_error || remains) {
                const auto message = error ? error.message() :
                    exists_error ? exists_error.message() : "file remains";
                std::cerr << "CLEANUP_FAILURE journal=" << path.string()
                          << " error=" << message
                          << '\n' << std::flush;
            }
        }
    } journal_cleanup{journal_path};
    corebalancer::ActionJournal journal(journal_path);
    const auto journal_timings = measure_journal_operations(output_directory, run_nonce);
    BackgroundBackend backend(background.process.get(), job.get(), background.pid, background_creation,
                              configuration == L"D");
    corebalancer::LeaseExecutionController controller(GetCurrentProcessId(), &journal);
    std::optional<Watchdog> watchdog;
    bool authorized = false;
    bool applied = false;
    struct RestoreOnExit {
        corebalancer::LeaseExecutionController& controller;
        BackgroundBackend& backend;
        bool& applied;
        ~RestoreOnExit()
        {
            if (applied && controller.result().state ==
                corebalancer::ExecutionActionState::applied_verified) {
                controller.emergency_off(backend);
            }
        }
    } restore_on_exit{controller, backend, applied};

    cpu_counters.collect();
    const auto run_started = Clock::now();
    shared->epoch = run_started;
    if (!SetEvent(start.get())) { win_error("release worker start gate"); }
    double pressure_seconds = 0;
    corebalancer::CpuWorkloadHistory history;
    struct Observation {
        Clock::time_point time;
        double latency_cpu;
        double background_cpu;
        LONG jobs;
    };
    const auto observe = [&] {
        return Observation{Clock::now(), process_cpu_ms(latency.process.get()),
            process_cpu_ms(background.process.get()),
            InterlockedCompareExchange(&shared->sample_count, 0, 0)};
    };
    auto last = observe();
    std::vector<corebalancer::CpuObservation> raw_evidence;
    raw_evidence.reserve(240);
    std::vector<std::optional<double>> host_evidence;
    std::vector<LONG> evidence_phases;
    const auto record_observation = [&](const Observation& current, LONG phase) {
        const double ms = std::chrono::duration<double, std::milli>(current.time - last.time).count();
        if (ms < 400) { return; }
        const auto background_fraction = (current.background_cpu - last.background_cpu) / ms;
        cpu_counters.collect();
        const auto host = cpu_counters.rate(host_counter);
        const auto local = cpu_counters.rate(local_counter);
        const corebalancer::CpuObservation sample{current.time, current.time - last.time, background_fraction,
            background_fraction + (current.latency_cpu - last.latency_cpu) / ms,
            1000.0 * static_cast<double>(current.jobs - last.jobs) / ms,
            same_slot && local && *local <= 105 ? std::optional<double>{std::min(*local, 100.0) / 100.0} : std::nullopt};
        history.record(sample);
        raw_evidence.push_back(sample);
        host_evidence.push_back(host);
        evidence_phases.push_back(phase);
        pressure_seconds = host && sample.permitted_cpu_fraction && ms <= 750
            ? pressure_seconds + ms / 1000 : 0;
        last = current;
    };
    const auto accumulate = [&](DWORD duration) {
        const auto end = Clock::now() + std::chrono::milliseconds(duration);
        while (Clock::now() < end && !emergency_off()) {
            const auto deadline = std::min(end, last.time + std::chrono::milliseconds(500));
            std::this_thread::sleep_until(deadline);
            record_observation(observe(), 0);
            if (Clock::now() >= end) { break; }
        }
    };
    accumulate(warmup_ms);

    std::optional<corebalancer::InterventionEvaluationResult> live_evaluation;
    LONG last_live_jobs = 0;
    double last_live_background_cpu = 0;
    corebalancer::AdaptiveLeaseFeedback feedback;
    std::optional<corebalancer::InterventionMeasurement> early_baseline;
    std::uint64_t early_baseline_samples = 0;
    double early_baseline_coverage = 0;
    double early_baseline_elapsed_ms = 0;
    double live_checkpoint_ms = 0;
    double lease_duration_ms = 0;
    double journal_operation_ms = 0;
    const auto finish_lease = [&] {
        if (controller.result().state != corebalancer::ExecutionActionState::applied_verified) { return; }
        const auto begin = Clock::now();
        controller.finish(backend);
        journal_operation_ms += std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    };
    auto lease_started = Clock::time_point{};
    auto last_live_evidence = Clock::time_point{};
    const auto record_lease_duration = [&] {
        if (applied && lease_duration_ms == 0) {
            lease_duration_ms = std::chrono::duration<double, std::milli>(Clock::now() - lease_started).count();
        }
    };
    const auto collect_phase = [&](LONG phase, DWORD duration) {
        PhaseMetrics metrics;
        const auto monitor_before = monitor_process &&
            WaitForSingleObject(monitor_process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(monitor_process.get(), monitor_pid) : ProcessStats{};
        const auto watchdog_before = watchdog &&
            WaitForSingleObject(watchdog->process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(watchdog->process.get(), watchdog->pid) : ProcessStats{};
        const auto parent_cpu_before = process_cpu_ms(GetCurrentProcess());
        const auto latency_cpu_before = process_cpu_ms(latency.process.get());
        const auto background_cpu_before = process_cpu_ms(background.process.get());
        const auto monitor_cpu_before = monitor_process ? process_cpu_ms(monitor_process.get()) : 0.0;
        const auto watchdog_cpu_before = watchdog ? process_cpu_ms(watchdog->process.get()) : 0.0;
        const auto units_before = InterlockedCompareExchange64(&shared->background_units, 0, 0);
        const auto begin = Clock::now();
        const auto phase_end = begin + std::chrono::milliseconds(duration);
        const auto checkpoint = begin + std::chrono::milliseconds(duration / 2);
        bool checkpoint_taken = false;
        auto next_observation = last.time + std::chrono::milliseconds(500);
        while (Clock::now() < phase_end && !emergency_off()) {
            auto next = std::min(phase_end, Clock::now() + std::chrono::milliseconds(250));
            next = std::min(next, next_observation);
            std::this_thread::sleep_until(next);
            const auto now = Clock::now();
            if (now >= next_observation) {
                record_observation(observe(), phase);
                next_observation = last.time + std::chrono::milliseconds(500);
            }
            if (applied && controller.result().state == corebalancer::ExecutionActionState::applied_verified) {
                const auto newest = InterlockedCompareExchange(&shared->sample_count, 0, 0);
                const auto background_cpu = process_cpu_ms(background.process.get());
                if (newest > last_live_jobs && background_cpu >= last_live_background_cpu) {
                    last_live_evidence = now;
                }
                last_live_jobs = newest;
                last_live_background_cpu = background_cpu;
                controller.tick(now, backend, configuration != L"D" || foreground_clear(background.pid),
                    configuration != L"D" || now - last_live_evidence <= std::chrono::seconds(2));
                if (controller.result().state != corebalancer::ExecutionActionState::applied_verified) {
                    record_lease_duration();
                }
            }
            if (checkpoint_taken || now < checkpoint || phase > 2) { continue; }
            checkpoint_taken = true;
            if (phase == 2 && (configuration != L"D" || !applied ||
                controller.result().state != corebalancer::ExecutionActionState::applied_verified)) { continue; }
            PhaseMetrics early;
            measure_releases(early, *shared, begin, now);
            early.elapsed_ms = milliseconds(now - begin);
            const auto current_units = InterlockedCompareExchange64(&shared->background_units, 0, 0);
            early.throughput = static_cast<double>(current_units - units_before) * 1000 / early.elapsed_ms;
            early.cpu_percent = (process_cpu_ms(GetCurrentProcess()) - parent_cpu_before +
                (monitor_process ? process_cpu_ms(monitor_process.get()) - monitor_cpu_before : 0) +
                (watchdog ? process_cpu_ms(watchdog->process.get()) - watchdog_cpu_before : 0)) * 100 / early.elapsed_ms;
            const auto early_samples = early.completion_probe.summary().samples;
            if (phase == 1) {
                early_baseline = early.measurement();
                early_baseline_samples = early_samples;
                early_baseline_coverage = early.coverage();
                early_baseline_elapsed_ms = early.elapsed_ms;
            } else if (early_baseline) {
                const auto input = corebalancer::InterventionEvaluationInput{
                    *early_baseline, early.measurement(), {}, early_baseline_samples, early_samples, 0, 30};
                live_checkpoint_ms = early.elapsed_ms;
                const bool comparable = early.coverage() >= minimum_coverage &&
                    std::abs(early.elapsed_ms / early_baseline_elapsed_ms - 1) <= 0.05;
                live_evaluation = comparable ? corebalancer::evaluate_live_intervention(input) :
                    corebalancer::InterventionEvaluationResult{};
                if (!feedback.continue_lease(*live_evaluation, now)) {
                    finish_lease();
                    record_lease_duration();
                }
            }
        }
        if (emergency_off()) {
            feedback.emergency_off();
            controller.emergency_off(backend);
            record_lease_duration();
        }
        const auto latency_cpu_after = process_cpu_ms(latency.process.get());
        const auto background_cpu_after = process_cpu_ms(background.process.get());
        const auto monitor_cpu_after = monitor_process ? process_cpu_ms(monitor_process.get()) : 0.0;
        const auto watchdog_cpu_after = watchdog ? process_cpu_ms(watchdog->process.get()) : 0.0;
        const auto parent_cpu_after = process_cpu_ms(GetCurrentProcess());
        const auto end = Clock::now();
        const auto units_after = InterlockedCompareExchange64(&shared->background_units, 0, 0);
        if (phase == 2 && applied) {
            finish_lease();
            record_lease_duration();
        }
        const auto elapsed = std::chrono::duration<double>(end - begin).count();
        measure_releases(metrics, *shared, begin, end);
        metrics.elapsed_ms = elapsed * 1000.0;
        metrics.units = static_cast<std::uint64_t>(units_after - units_before);
        metrics.throughput = static_cast<double>(metrics.units) / elapsed;
        metrics.latency = process_stats(latency.process.get(), latency.pid);
        metrics.background = process_stats(background.process.get(), background.pid);
        metrics.monitor = monitor_process &&
            WaitForSingleObject(monitor_process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(monitor_process.get(), monitor_pid) : monitor_before;
        metrics.watchdog_present = watchdog.has_value();
        metrics.watchdog = watchdog &&
            WaitForSingleObject(watchdog->process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(watchdog->process.get(), watchdog->pid) : watchdog_before;
        const auto worker_cpu_delta = latency_cpu_after - latency_cpu_before +
            background_cpu_after - background_cpu_before;
        metrics.worker_cpu_percent = worker_cpu_delta / (elapsed * 1000.0) * 100.0;
        metrics.coordinator_cpu_delta_ms = parent_cpu_after - parent_cpu_before;
        metrics.monitor_cpu_delta_ms = monitor_cpu_after - monitor_cpu_before;
        metrics.watchdog_cpu_delta_ms = watchdog_cpu_after - watchdog_cpu_before;
        metrics.cpu_percent = (metrics.coordinator_cpu_delta_ms +
            metrics.monitor_cpu_delta_ms + metrics.watchdog_cpu_delta_ms) /
            (elapsed * 1000.0) * 100.0;
        return metrics;
    };

    const auto baseline = collect_phase(1, phase_ms);
    const auto baseline_observed = baseline.completion_probe.summary();
    const auto owned = backend.preflight({background.pid, background_creation});
    const auto workload = history.summarize();
    // Background cost proxy: upper bound on the observed periodic worker's CPU share
    // plus unaccounted local capacity. Unknown or unmeasured competition fails closed.
    const auto estimated_cost = std::max(0.0, 1.0 - workload.background_cpu);
    const bool baseline_comparable = early_baseline && early_baseline_samples >= 30 &&
        baseline_observed.samples >= 60 && baseline.throughput > 0 &&
        early_baseline_coverage >= minimum_coverage && baseline.coverage() >= minimum_coverage &&
        std::abs(early_baseline->background_throughput / baseline.throughput - 1) <= 0.15 &&
        baseline.deadline_rate(baseline_observed) >= 0.05;
    const auto pressure_at_decision = pressure_seconds;
    const auto required_pressure_seconds = corebalancer::PressureConfig{}.window_seconds.back();
    corebalancer::AdaptiveCpuEvidence evidence{workload, same_slot && capacity.efficiency_class ? 1u : 0u,
        owned.available && owned.identity_match && owned.eligible && owned.observed_priority == normal_priority,
        foreground_clear(background.pid), baseline_comparable,
        false, estimated_cost, pressure_at_decision >= required_pressure_seconds};
    auto decision_time = Clock::now();
    auto recommendation = corebalancer::recommend_cpu(evidence, decision_time);
    if (!emergency_off() && (configuration == L"C" ||
        (configuration == L"D" && recommendation == corebalancer::CpuEligibility::recommend))) {
        auto worker_copy = Handle(inherited_copy(background.process.get(),
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION));
        auto job_copy = Handle(inherited_copy(job.get(), JOB_OBJECT_QUERY));
        Handle controller_copy(inherited_copy(GetCurrentProcess(), SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION));
        watchdog.emplace(start_watchdog(watchdog_path, controller_copy.get(), worker_copy.get(),
                                        job_copy.get(), background.pid, background_creation, journal_path));
        corebalancer::ExecutionRequest request;
        request.identity = {background.pid, background_creation};
        request.original_priority = normal_priority;
        request.intended_priority = reduced_priority;
        request.lease_duration = std::chrono::milliseconds(phase_ms + 3000);
        evidence.foreground_verified_clear = foreground_clear(background.pid);
        decision_time = Clock::now();
        recommendation = corebalancer::recommend_cpu(evidence, decision_time);
        authorized = !emergency_off() && (configuration == L"C" ||
            feedback.authorize(recommendation, Clock::now(), request.lease_duration));
        const auto apply_start = Clock::now();
        if (!authorized) {
            // No controller request or journal intent exists. Retire the idle test watchdog.
            if (!TerminateProcess(watchdog->process.get(), 0) ||
                WaitForSingleObject(watchdog->process.get(), 5000) != WAIT_OBJECT_0) {
                throw std::runtime_error("unused test watchdog did not exit");
            }
            watchdog.reset();
        } else {
            lease_started = apply_start;
            last_live_evidence = apply_start;
            last_live_jobs = InterlockedCompareExchange(&shared->sample_count, 0, 0);
            last_live_background_cpu = process_cpu_ms(background.process.get());
            applied = controller.execute(request, backend, apply_start);
        }
        journal_operation_ms = std::chrono::duration<double, std::milli>(Clock::now() - apply_start).count();
        if (authorized && !applied) {
            throw std::runtime_error("controlled owned-worker priority lease was not applied: state=" +
                std::to_string(static_cast<int>(controller.result().state)) +
                " stop=" + std::to_string(static_cast<int>(controller.result().stop)));
        }
    }

    const auto intervention = collect_phase(2, phase_ms);
    if (applied) {
        if (controller.result().state != corebalancer::ExecutionActionState::restored_verified ||
            GetPriorityClass(background.process.get()) != normal_priority) {
            throw std::runtime_error("owned background worker priority restoration was not verified");
        }
    }
    const auto post_restore = collect_phase(3, phase_ms);
    if (!emergency_off()) { Sleep(cooldown_ms); }
    const auto evaluation_input = corebalancer::InterventionEvaluationInput{
        baseline.measurement(), intervention.measurement(), post_restore.measurement(),
        baseline.completion_probe.summary().samples, intervention.completion_probe.summary().samples,
        post_restore.completion_probe.summary().samples, 60
    };
    const bool comparable_windows = baseline.coverage() >= minimum_coverage &&
        intervention.coverage() >= minimum_coverage && post_restore.coverage() >= minimum_coverage &&
        std::abs(intervention.elapsed_ms / baseline.elapsed_ms - 1) <= 0.05 &&
        std::abs(post_restore.elapsed_ms / baseline.elapsed_ms - 1) <= 0.05;
    const auto evaluation = live_evaluation && live_evaluation->outcome != corebalancer::InterventionEvaluationOutcome::beneficial
        ? *live_evaluation : applied && comparable_windows ? corebalancer::evaluate_intervention(evaluation_input)
        : corebalancer::InterventionEvaluationResult{};
    const auto evaluation_outcome = applied
        ? outcome_name(evaluation.outcome) : configuration == L"D" ? "No action" : "Not applicable (control; no priority lease)";

    if (!SetEvent(stop.get())) { win_error("stop owned workers"); }
    const auto latency_exit = WaitForSingleObject(latency.process.get(), 5000);
    const auto background_exit = WaitForSingleObject(background.process.get(), 5000);
    require(latency_exit == WAIT_OBJECT_0 && background_exit == WAIT_OBJECT_0,
            "owned worker shutdown exceeded 5000 ms");

    DWORD latency_code = STILL_ACTIVE, background_code = STILL_ACTIVE;
    require(GetExitCodeProcess(latency.process.get(), &latency_code) && latency_code == 0 &&
            GetExitCodeProcess(background.process.get(), &background_code) && background_code == 0,
            "owned worker reported an error");

    std::optional<DWORD> watchdog_failure;
    if (watchdog) {
        const auto watchdog_exit = WaitForSingleObject(watchdog->process.get(), 30000);
        DWORD watchdog_code = STILL_ACTIVE;
        if (watchdog_exit != WAIT_OBJECT_0 ||
            !GetExitCodeProcess(watchdog->process.get(), &watchdog_code) || watchdog_code != 0) {
            watchdog_failure = watchdog_code;
        }
    }

    corebalancer::ActionJournalRecovery recovered;
    if (applied) {
        recovered = journal.reconcile();
        using State = corebalancer::ActionJournalState;
        require(!recovered.records.empty() && recovered.records.front().state == State::prepared &&
                recovered.records.back().state == State::restored_verified &&
                recovered.records.back().observed_priority == normal_priority &&
                recovered.unresolved_action_ids.empty() && recovered.rollback_action_ids.empty() &&
                recovered.corrupted_tail_records == 0,
                "durable journal did not verify the complete native lease");
    }
    const auto optional_text = [](auto value) { return value ? std::to_string(*value) : std::string{}; };
    const auto total_bytes = [&](const PhaseMetrics& m, auto member) -> std::optional<std::uint64_t> {
        auto total = std::uint64_t{};
        const std::array participants{&m.latency, &m.background,
            monitor_process ? &m.monitor : nullptr, m.watchdog_present ? &m.watchdog : nullptr};
        for (const auto* process : participants) {
            if (!process) { continue; }
            if (!(process->*member)) { return std::nullopt; }
            total += *(process->*member);
        }
        return total;
    };
    std::ofstream csv(output, std::ios::binary | std::ios::trunc);
    if (!csv) { throw std::runtime_error("could not create raw benchmark CSV"); }
    csv << "record_type,configuration,contention,phase,sample,wake_latency_ms,completion_latency_ms,"
           "wake_p50_ms,wake_p95_ms,wake_p99_ms,wake_max_ms,wake_deadline_miss_rate,"
           "completion_p50_ms,completion_p95_ms,completion_p99_ms,completion_max_ms,"
           "completion_deadline_miss_rate,"
           "background_units,throughput_units_per_second,cpu_overhead_percent,worker_cpu_percent,"
           "working_set_bytes,private_bytes,handles,threads,monitor_cpu_ms,watchdog_cpu_ms,"
           "lease_transition_ms,journal_append_prepared_ms,journal_append_terminal_ms,"
           "journal_reconcile_ms,priority_recommended,priority_authorized,"
           "priority_applied,priority_restored,evaluation,estimated_latency_benefit_percent,"
            "background_throughput_cost_percent,evaluation_confidence,elapsed_ms,build_type,compiler,"
           "phase_elapsed_ms,lease_duration_ms,early_evaluation,background_duty_cpu,"
           "local_occupied_cpu,evidence_seconds,estimated_background_cost,lease_stop,"
           "coordinator_cpu_ms,monitor_working_set_bytes,monitor_private_bytes,"
           "watchdog_working_set_bytes,watchdog_private_bytes,"
           "execution_latency_ms,execution_p95_ms,expected_releases,sample_coverage,"
           "release_period_ms,deadline_ms,high_resolution_timer,timer_resolution_100ns,worker_ready_ms,start_gate_wait_ms,"
           "host_logical_processors,processor_groups,processor_group,logical_processor,smt_width,efficiency_class,"
           "permitted_logical_processors,measured_local_cpu_fraction,pressure_history_seconds,adaptive_continuous_seconds,"
           "baseline_comparable,evidence_age_ms,failed_gates,live_checkpoint_ms,journal_records,monitor_memory_error,"
           "watchdog_memory_error,comparable_windows\n";
    const std::array<std::pair<const char*, const PhaseMetrics*>, 3> phases{{
        {"baseline", &baseline}, {"intervention", &intervention}, {"post_restore", &post_restore}
    }};
    std::string failures;
    const auto failed = corebalancer::failed_cpu_gates(evidence, decision_time);
    for (std::size_t gate = 1; gate < failed.size(); ++gate) {
        if (!failed[gate]) { continue; }
        if (!failures.empty()) { failures += '|'; }
        failures += corebalancer::eligibility_reason(static_cast<corebalancer::CpuEligibility>(gate));
    }
    const auto phase_id = [](const char* name) { return std::string(name); };
    for (const auto& entry : phases) {
        const auto* metrics = entry.second;
        const auto count = std::max(metrics->wake.size(), metrics->completion.size());
        for (std::size_t i = 0; i < count; ++i) {
            csv << "sample," << std::string(configuration.begin(), configuration.end()) << ','
                << std::string(contention.begin(), contention.end()) << ',' << phase_id(entry.first)
                << ',' << i << ','
                << (i < metrics->wake.size() ? metrics->wake[i] : 0.0) << ','
                << (i < metrics->completion.size() ? metrics->completion[i] : 0.0);
            for (std::size_t column = 7; column < 55; ++column) { csv << ','; }
            csv << ',' << metrics->execution[i];
            for (std::size_t column = 56; column < 83; ++column) { csv << ','; }
            csv << '\n';
        }
        const auto wake = metrics->wake_probe.summary();
        const auto completion = metrics->completion_probe.summary();
        csv << "summary," << std::string(configuration.begin(), configuration.end()) << ','
            << std::string(contention.begin(), contention.end()) << ',' << entry.first << ','
            << completion.samples << ',' << wake.p95_ms << ',' << completion.p95_ms << ','
            << wake.p50_ms << ',' << wake.p95_ms << ',' << wake.p99_ms << ',' << wake.maximum_ms << ','
            << metrics->deadline_rate(wake) << ',' << completion.p50_ms << ',' << completion.p95_ms << ','
            << completion.p99_ms << ',' << completion.maximum_ms << ',' << metrics->deadline_rate(completion) << ','
            << metrics->units << ',' << metrics->throughput << ',' << metrics->cpu_percent << ','
            << metrics->worker_cpu_percent << ','
            << optional_text(total_bytes(*metrics, &ProcessStats::working_bytes)) << ','
            << optional_text(total_bytes(*metrics, &ProcessStats::private_bytes)) << ','
            << (metrics->latency.handles + metrics->background.handles +
                metrics->monitor.handles + metrics->watchdog.handles) << ','
            << (metrics->latency.threads + metrics->background.threads +
                metrics->monitor.threads + metrics->watchdog.threads) << ','
            << metrics->monitor_cpu_delta_ms << ','
            << metrics->watchdog_cpu_delta_ms << ',' << journal_operation_ms << ','
            << journal_timings.append_prepared_ms << ',' << journal_timings.append_terminal_ms << ','
            << journal_timings.reconcile_ms
            << ',' << (configuration == L"D" ? corebalancer::eligibility_reason(recommendation) :
                configuration == L"A" ? "not-run" : "see-monitor-log") << ','
            << (authorized ? "yes" : "no") << ',' << (applied ? "yes" : "no") << ','
            << (!applied ? "not-applicable" : controller.result().state ==
                corebalancer::ExecutionActionState::restored_verified ? "yes" : "no") << ',' << evaluation_outcome << ','
            << evaluation.estimated_latency_benefit_percent << ','
            << evaluation.background_throughput_cost_percent << ',' << evaluation.confidence << ','
            << std::chrono::duration<double, std::milli>(Clock::now() - run_started).count()
            << ",\"" << COREBALANCER_BUILD_TYPE << "\",\"" << compiler_name() << "\","
            << metrics->elapsed_ms << ',' << lease_duration_ms << ','
            << (live_evaluation ? outcome_name(live_evaluation->outcome) : "not-applicable") << ','
            << workload.background_cpu << ',' << workload.occupied_cpu << ',' << workload.seconds << ','
            << estimated_cost << ',' << static_cast<int>(controller.result().stop) << ','
            << metrics->coordinator_cpu_delta_ms << ',' << optional_text(metrics->monitor.working_bytes) << ','
            << optional_text(metrics->monitor.private_bytes) << ',' << optional_text(metrics->watchdog.working_bytes) << ','
            << optional_text(metrics->watchdog.private_bytes) << ",," << metrics->execution_probe.summary().p95_ms << ','
            << metrics->expected << ',' << metrics->coverage() << ','
            << release_period.count() << ',' << deadline_ms << ',' << shared->precise_timer << ','
            << optional_text(shared->timer_resolution_100ns ? std::optional<DWORD>{shared->timer_resolution_100ns} : std::nullopt) << ','
            << milliseconds(workers_ready - setup_started) << ',' << milliseconds(run_started - workers_ready) << ','
            << capacity.logical_processors << ',' << capacity.groups << ',' << permitted.Group << ',' << slot << ','
            << capacity.smt_width << ',' << optional_text(capacity.efficiency_class) << ','
            << evidence.available_processors << ',' << optional_text(workload.permitted_cpu_fraction) << ','
            << pressure_at_decision << ',' << workload.continuous_seconds << ',' << baseline_comparable << ','
            << (workload.seconds > 0 ? optional_text(std::optional{milliseconds(decision_time - workload.end)}) : "") << ','
            << failures << ',' << live_checkpoint_ms << ',' << recovered.records.size() << ','
            << metrics->monitor.memory_error << ',' << metrics->watchdog.memory_error << ',' << comparable_windows << '\n';
    }
    csv.flush();
    if (!csv) { throw std::runtime_error("failed writing raw benchmark CSV"); }
    auto evidence_path = output;
    evidence_path.replace_extension(L".evidence.csv");
    std::ofstream evidence_csv(evidence_path, std::ios::binary | std::ios::trunc);
    evidence_csv << "elapsed_ms,interval_ms,background_cpu_fraction,occupied_cpu_fraction,latency_jobs_per_second,"
                    "host_cpu_percent,local_cpu_fraction,ambient_residual_fraction,phase_at_end\n";
    for (std::size_t i = 0; i < raw_evidence.size(); ++i) {
        const auto& sample = raw_evidence[i];
        const auto ambient = sample.permitted_cpu_fraction
            ? std::optional<double>{*sample.permitted_cpu_fraction - sample.occupied_cpu} : std::nullopt;
        evidence_csv << std::chrono::duration<double, std::milli>(sample.end - run_started).count() << ','
                     << std::chrono::duration<double, std::milli>(sample.duration).count() << ','
                     << sample.background_cpu << ',' << sample.occupied_cpu << ','
                     << sample.latency_jobs_per_second << ',' << optional_text(host_evidence[i]) << ','
                     << optional_text(sample.permitted_cpu_fraction) << ',' << optional_text(ambient) << ','
                     << evidence_phases[i] << '\n';
    }
    evidence_csv.flush();
    if (!evidence_csv) { throw std::runtime_error("failed writing raw eligibility evidence"); }
    auto releases_path = output;
    releases_path.replace_extension(L".releases.csv");
    std::ofstream releases(releases_path, std::ios::binary | std::ios::trunc);
    releases << "release_ms,wake_ms,completion_ms\n";
    const auto count = InterlockedCompareExchange(&shared->sample_count, 0, 0);
    for (LONG i = 0; i < count; ++i) {
        const auto& sample = shared->samples[i];
        releases << milliseconds(sample.release - run_started) << ',' << milliseconds(sample.woke - run_started)
                 << ',' << milliseconds(sample.completion - run_started) << '\n';
    }
    releases.flush();
    if (!releases) { throw std::runtime_error("failed writing release trace"); }
    UnmapViewOfFile(shared);
    if (watchdog_failure) {
        throw std::runtime_error("independent watchdog completion failed with code " +
                                 std::to_string(*watchdog_failure));
    }
    if (emergency_off()) { throw std::runtime_error("experiment stopped by Emergency OFF"); }
    std::cout << "RESULT configuration=" << std::string(configuration.begin(), configuration.end())
              << " contention=" << std::string(contention.begin(), contention.end())
              << " recommendation_source=" << (configuration == L"D" ? "adaptive-owned-worker" :
                  configuration == L"A" ? "not-run" : "external-live-monitor")
              << " authorized=" << (authorized ? "yes" : "no")
              << " applied=" << (applied ? "yes" : "no")
              << " restored=" << (!applied ? "not-applicable" : controller.result().state ==
                    corebalancer::ExecutionActionState::restored_verified ? "yes" : "no")
              << " outcome=" << evaluation_outcome
              << " samples=" << evaluation_input.intervention_samples
              << " raw=" << output.string() << '\n' << std::flush;
    return 0;
}

// The workload and outcome inputs in this test are simulated. Priority readback,
// exact worker identity, journal durability and watchdog exit are native.
int test_adaptive_native(const std::wstring& watchdog_path)
{
    using namespace std::chrono_literals;
    using namespace corebalancer;

    const auto exe = executable_path();
    for (const bool harmful : {false, true}) {
        SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
        Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE,
            0, static_cast<DWORD>(sizeof(SharedState)), nullptr));
        require(static_cast<bool>(mapping), "create integration worker mapping");
        Handle start(inherited_event()), stop(inherited_event()), ready(inherited_event());
        auto job = worker_job(1);
        DWORD_PTR permitted = 0, system = 0;
        require(GetProcessAffinityMask(GetCurrentProcess(), &permitted, &system) && permitted,
                "find permitted integration processor");
        const auto affinity = permitted & (~permitted + 1);
        const auto worker = launch(exe, quote(exe) + L" --background-worker " +
            handle_arg(mapping.get()) + L" " + handle_arg(start.get()) + L" " +
            handle_arg(stop.get()) + L" " + handle_arg(ready.get()) + L" low " +
            std::to_wstring(affinity), {mapping.get(), start.get(), stop.get(), ready.get()}, job.get());
        require(WaitForSingleObject(ready.get(), 5000) == WAIT_OBJECT_0, "integration worker not ready");
        // Headless runners cannot supply this live production authorization requirement.
        if (!foreground_clear(worker.pid)) {
            std::cout << "SKIP: interactive foreground identity unavailable\n";
            return 77;
        }

        const auto path = std::filesystem::temp_directory_path() /
            (L"phase5a1-native-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
             std::to_wstring(unix_ms()) + L".bin");
        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
        } cleanup{path};
        ActionJournal journal(path);
        const auto created = creation_time(worker.process.get());
        BackgroundBackend backend(worker.process.get(), job.get(), worker.pid, created, true);
        const StableProcessIdentity identity{worker.pid, created};
        const auto preflight = backend.preflight(identity);
        auto now = Clock::now();
        CpuWorkloadHistory history;
        for (int age = 119; age >= 0; --age) {
            history.record({now - age * 500ms, 500ms, 0.94, 0.97, 50, 0.98});
        }
        AdaptiveCpuEvidence evidence{history.summarize(), 1,
            preflight.available && preflight.identity_match && preflight.eligible &&
                preflight.observed_priority == normal_priority,
            foreground_clear(worker.pid), true, false, 0.06, history.summarize().continuous_seconds >= 60};
        const auto recommendation = recommend_cpu(evidence, now);
        if (recommendation != CpuEligibility::recommend) {
            throw std::runtime_error("test evidence failed adaptive policy: " +
                                     std::string(eligibility_reason(recommendation)));
        }

        Handle worker_copy(inherited_copy(worker.process.get(),
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION));
        Handle job_copy(inherited_copy(job.get(), JOB_OBJECT_QUERY));
        Handle controller_copy(inherited_copy(GetCurrentProcess(), SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION));
        auto watchdog = start_watchdog(watchdog_path, controller_copy.get(), worker_copy.get(),
                                       job_copy.get(), worker.pid, created, path);
        now = Clock::now();
        evidence.foreground_verified_clear = foreground_clear(worker.pid);
        AdaptiveLeaseFeedback feedback;
        const ExecutionRequest request{identity, normal_priority, reduced_priority, 5s};
        require(feedback.authorize(recommend_cpu(evidence, now), now, request.lease_duration),
                "test adaptive policy could not authorize");
        LeaseExecutionController controller(GetCurrentProcessId(), &journal);
        require(controller.execute(request, backend, now) &&
                GetPriorityClass(worker.process.get()) == reduced_priority,
                "native priority write was not verified");
        const auto active = journal.reconcile().records;
        require(active.size() >= 2 && active.front().state == ActionJournalState::prepared &&
                active.back().state == ActionJournalState::applied_verified, "missing durable native action intent");
        const InterventionEvaluationInput checkpoint{
            {5, 20, 30, 10, 100, 1}, {4, 12, 20, 5, harmful ? 80.0 : 100.0, 1}, {},
            150, 150, 0, 30};
        const auto result = evaluate_live_intervention(checkpoint);
        const bool continued = feedback.continue_lease(result, Clock::now());
        require(continued != harmful && result.outcome == (harmful ? InterventionEvaluationOutcome::harmful :
            InterventionEvaluationOutcome::beneficial), "unexpected simulated checkpoint outcome");
        if (continued) {
            require(GetPriorityClass(worker.process.get()) == reduced_priority,
                    "beneficial checkpoint ended the native lease");
            controller.tick(now + 5s, backend, true, true);
        } else {
            controller.finish(backend);
        }
        const auto terminal = journal.reconcile();
        require(controller.result().state == ExecutionActionState::restored_verified &&
            terminal.records.back().state == ActionJournalState::restored_verified &&
            terminal.records.back().observed_priority == normal_priority &&
            terminal.unresolved_action_ids.empty() && GetPriorityClass(worker.process.get()) == normal_priority,
            "adaptive restoration was not durably verified");

        // Let the idle child shut down through its ordinary worker loop.
        auto* shared = static_cast<SharedState*>(MapViewOfFile(mapping.get(), FILE_MAP_ALL_ACCESS, 0, 0,
                                                              sizeof(SharedState)));
        require(shared != nullptr, "map integration worker synchronization");
        shared->epoch = Clock::now();
        UnmapViewOfFile(shared);
        require(SetEvent(stop.get()) && SetEvent(start.get()) &&
            WaitForSingleObject(worker.process.get(), 5000) == WAIT_OBJECT_0, "adaptive worker leaked");
        DWORD exit_code = STILL_ACTIVE;
        require(WaitForSingleObject(watchdog.process.get(), 7000) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(watchdog.process.get(), &exit_code) && exit_code == 0, "adaptive watchdog leaked or failed");
        require(std::filesystem::remove(path), "adaptive journal cleanup failed");
        std::cout << "NATIVE_ADAPTIVE simulated_checkpoint=" << (harmful ? "harmful" : "beneficial")
                  << " continued=" << (continued ? "yes" : "no")
                  << " restored=verified journal_records=" << terminal.records.size() << '\n';
    }
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        if (argc > 1 && std::wstring_view(argv[1]) == L"--latency-worker") {
            return latency_worker(argc, argv);
        }
        if (argc > 1 && std::wstring_view(argv[1]) == L"--background-worker") {
            return background_worker(argc, argv);
        }
        if (argc == 3 && std::wstring_view(argv[1]) == L"--test-adaptive-native") {
            return test_adaptive_native(argv[2]);
        }
        if (argc < 9 || argc > 11 || std::wstring_view(argv[1]) != L"--run") {
            std::wcerr << L"Usage: corebalancer_phase4r3_experiment --run <A|B|C|D> "
                          L"<low|sustained|bursty|mixed> <raw.csv> <watchdog.exe> "
                          L"<warmup-ms> <phase-ms> <cooldown-ms> [monitor-pid [logical-processor]]\n";
            return 2;
        }
        const auto warmup = number(argv[6]);
        const auto phase = number(argv[7]);
        const auto cooldown = number(argv[8]);
        const auto monitor_pid = argc >= 10 ? number(argv[9]) : 0;
        const auto logical_processor = argc == 11 ? number(argv[10]) : 0;
        if (warmup > MAXDWORD || phase > MAXDWORD || cooldown > MAXDWORD ||
            monitor_pid > MAXDWORD || logical_processor > MAXDWORD) {
            throw std::invalid_argument("duration exceeds Win32 bounds");
        }
        return run_experiment(argv[2], argv[3], argv[4], argv[5],
            static_cast<DWORD>(warmup), static_cast<DWORD>(phase), static_cast<DWORD>(cooldown),
            static_cast<DWORD>(monitor_pid),
            argc == 11 ? std::optional<unsigned>{static_cast<unsigned>(logical_processor)} : std::nullopt);
    } catch (const std::exception& error) {
        std::cerr << "EXPERIMENT_FAILURE " << error.what() << '\n' << std::flush;
        return 1;
    }
}
