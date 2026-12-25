#include "../src/analysis/intervention_evaluation.h"
#include "../src/execution/action_journal.h"
#include "../src/execution/execution_controller.h"
#include "../src/monitoring/responsiveness_probe.h"

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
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

[[noreturn]] void win_error(const char* operation);

struct Sample {
    LONG phase;
    double wake_latency_ms;
    double completion_latency_ms;
};

struct SharedState {
    volatile LONG sample_count;
    volatile LONG phase;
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
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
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
    if (argc != 7) { return 2; }
    auto* shared = static_cast<SharedState*>(MapViewOfFile(
        numeric_handle(argv[2]), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState)));
    if (!shared) { return 3; }
    const auto start = numeric_handle(argv[3]);
    const auto stop = numeric_handle(argv[4]);
    const auto ready = numeric_handle(argv[5]);
    const auto affinity = number(argv[6]);
    set_affinity(GetCurrentThread(), affinity);
    if (!SetEvent(ready) || WaitForSingleObject(start, INFINITE) != WAIT_OBJECT_0) {
        UnmapViewOfFile(shared);
        return 4;
    }
    constexpr auto period = std::chrono::milliseconds(10);
    auto scheduled = Clock::now();
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        scheduled += period;
        std::this_thread::sleep_until(scheduled);
        const auto woke = Clock::now();
        volatile std::uint64_t result = 0x9E3779B97F4A7C15ull;
        for (std::uint64_t i = 0; i < 128; ++i) {
            result = (result ^ (result >> 13)) * 0xBF58476D1CE4E5B9ull + i;
        }
        const auto completed = Clock::now();
        const double wake_ms = std::max(
            0.0, std::chrono::duration<double, std::milli>(woke - scheduled).count());
        const double completion_ms = std::max(
            0.0, std::chrono::duration<double, std::milli>(completed - scheduled).count());
        const LONG index = InterlockedIncrement(&shared->sample_count) - 1;
        if (index >= 0 && static_cast<std::size_t>(index) < sample_capacity) {
            shared->samples[index] = {
                InterlockedCompareExchange(&shared->phase, 0, 0),
                wake_ms, completion_ms
            };
        } else {
            UnmapViewOfFile(shared);
            return 5;
        }
        (void)result;
        if (woke - scheduled >= period) { scheduled = woke; }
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
    if (!SetEvent(ready) || WaitForSingleObject(start, INFINITE) != WAIT_OBJECT_0) {
        UnmapViewOfFile(shared);
        return 4;
    }
    const auto epoch = Clock::now();
    std::uint64_t state = 0xD1B54A32D192ED03ull;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        const auto now = Clock::now();
        bool busy = true;
        if (profile == L"low") {
            const auto cycle = std::chrono::duration_cast<std::chrono::microseconds>(now - epoch).count() % 10000;
            busy = cycle < 1000;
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
    std::uint64_t working_bytes = 0;
    std::uint64_t private_bytes = 0;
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
        !GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)) ||
        !GetProcessHandleCount(process, &result.handles)) {
        win_error("read worker resource measurements");
    }
    const auto kernel_ticks = (static_cast<std::uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    const auto user_ticks = (static_cast<std::uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
    result.cpu_ms = static_cast<double>(kernel_ticks + user_ticks) / 10000.0;
    result.working_bytes = memory.WorkingSetSize;
    result.private_bytes = memory.PrivateUsage;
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
    BackgroundBackend(HANDLE process, HANDLE job, DWORD pid, std::uint64_t creation) noexcept
        : process_(process), job_(job), pid_(pid), creation_(creation) {}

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
        if (GetPriorityClass(process_) != original ||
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
    corebalancer::ResponsivenessProbe wake_probe{sample_capacity, 10.0};
    corebalancer::ResponsivenessProbe completion_probe{sample_capacity, 10.0};
    double throughput = 0;
    double cpu_percent = 0;
    double worker_cpu_percent = 0;
    double monitor_cpu_delta_ms = 0;
    double watchdog_cpu_delta_ms = 0;
    std::uint64_t units = 0;
    ProcessStats latency;
    ProcessStats background;
    ProcessStats monitor;
    ProcessStats watchdog;
};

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

int run_experiment(const std::wstring& configuration, const std::wstring& contention,
                   const std::filesystem::path& output, const std::wstring& watchdog_path,
                   DWORD warmup_ms, DWORD phase_ms, DWORD cooldown_ms, DWORD monitor_pid)
{
    require(configuration == L"A" || configuration == L"B" || configuration == L"C",
            "configuration must be A, B, or C");
    require(contention == L"low" || contention == L"sustained" || contention == L"bursty",
            "contention must be low, sustained, or bursty");
    require(warmup_ms <= 5000 && phase_ms >= 500 && phase_ms <= 20000 && cooldown_ms <= 5000,
            "duration outside bounded benchmark limits");

    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE,
        0, static_cast<DWORD>(sizeof(SharedState)), nullptr));
    if (!mapping) { win_error("create shared worker measurements"); }
    auto* shared = static_cast<SharedState*>(MapViewOfFile(
        mapping.get(), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState)));
    if (!shared) { win_error("map shared worker measurements"); }
    ZeroMemory(shared, sizeof(SharedState));

    Handle start(inherited_event());
    Handle stop(inherited_event());
    Handle latency_ready(inherited_event());
    Handle background_ready(inherited_event());
    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) { win_error("create owned experiment job"); }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 2;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        win_error("bound owned worker job");
    }
    DWORD_PTR process_affinity = 0, system_affinity = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process_affinity, &system_affinity) ||
        process_affinity == 0) { win_error("select an allowed shared test processor"); }
    const auto affinity = static_cast<std::uint64_t>(process_affinity & (~process_affinity + 1));
    const auto exe = executable_path();
    const std::vector<HANDLE> latency_handles{mapping.get(), start.get(), stop.get(), latency_ready.get()};
    const std::vector<HANDLE> background_handles{mapping.get(), start.get(), stop.get(), background_ready.get()};
    const auto latency = launch(exe, quote(exe) + L" --latency-worker " +
        handle_arg(mapping.get()) + L" " + handle_arg(start.get()) + L" " +
        handle_arg(stop.get()) + L" " + handle_arg(latency_ready.get()) + L" " +
        std::to_wstring(affinity), latency_handles, job.get());
    const auto background = launch(exe, quote(exe) + L" --background-worker " +
        handle_arg(mapping.get()) + L" " + handle_arg(start.get()) + L" " +
        handle_arg(stop.get()) + L" " + handle_arg(background_ready.get()) + L" " +
        contention + L" " + std::to_wstring(affinity), background_handles, job.get());
    require(WaitForSingleObject(latency_ready.get(), 5000) == WAIT_OBJECT_0 &&
            WaitForSingleObject(background_ready.get(), 5000) == WAIT_OBJECT_0,
            "owned workers did not complete readiness within 5000 ms");
    const auto background_creation = creation_time(background.process.get());
    Handle monitor_process;
    if (monitor_pid != 0) {
        monitor_process.reset(OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ,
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
    BackgroundBackend backend(background.process.get(), job.get(), background.pid, background_creation);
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

    const auto run_started = Clock::now();
    if (!SetEvent(start.get())) { win_error("release worker start gate"); }
    const auto set_phase = [&](LONG value, DWORD duration) {
        InterlockedExchange(&shared->phase, value);
        Sleep(duration);
    };
    set_phase(0, warmup_ms);

    const auto collect_phase = [&](LONG phase, DWORD duration) {
        PhaseMetrics metrics;
        InterlockedExchange(&shared->phase, phase);
        const auto parent_cpu_before = process_cpu_ms(GetCurrentProcess());
        const auto monitor_before = monitor_process &&
            WaitForSingleObject(monitor_process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(monitor_process.get(), monitor_pid) : ProcessStats{};
        const auto watchdog_before = watchdog &&
            WaitForSingleObject(watchdog->process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(watchdog->process.get(), watchdog->pid) : ProcessStats{};
        const auto latency_cpu_before = process_cpu_ms(latency.process.get());
        const auto background_cpu_before = process_cpu_ms(background.process.get());
        const auto monitor_cpu_before = monitor_process ? process_cpu_ms(monitor_process.get()) : 0.0;
        const auto watchdog_cpu_before = watchdog ? process_cpu_ms(watchdog->process.get()) : 0.0;
        const auto units_before = InterlockedCompareExchange64(&shared->background_units, 0, 0);
        const auto begin = Clock::now();
        Sleep(duration);
        const auto latency_cpu_after = process_cpu_ms(latency.process.get());
        const auto background_cpu_after = process_cpu_ms(background.process.get());
        const auto monitor_cpu_after = monitor_process ? process_cpu_ms(monitor_process.get()) : 0.0;
        const auto watchdog_cpu_after = watchdog ? process_cpu_ms(watchdog->process.get()) : 0.0;
        const auto parent_cpu_after = process_cpu_ms(GetCurrentProcess());
        const auto end = Clock::now();
        const auto elapsed = std::chrono::duration<double>(end - begin).count();
        const auto units_after = InterlockedCompareExchange64(&shared->background_units, 0, 0);
        const auto count = std::min<LONG>(InterlockedCompareExchange(&shared->sample_count, 0, 0),
                                         static_cast<LONG>(sample_capacity));
        for (LONG i = 0; i < count; ++i) {
            const auto& sample = shared->samples[i];
            if (sample.phase != phase) { continue; }
            metrics.wake.push_back(sample.wake_latency_ms);
            metrics.completion.push_back(sample.completion_latency_ms);
            metrics.wake_probe.record(sample.wake_latency_ms);
            metrics.completion_probe.record(sample.completion_latency_ms);
        }
        metrics.units = static_cast<std::uint64_t>(units_after - units_before);
        metrics.throughput = static_cast<double>(metrics.units) / elapsed;
        metrics.latency = process_stats(latency.process.get(), latency.pid);
        metrics.background = process_stats(background.process.get(), background.pid);
        metrics.monitor = monitor_process &&
            WaitForSingleObject(monitor_process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(monitor_process.get(), monitor_pid) : monitor_before;
        metrics.watchdog = watchdog &&
            WaitForSingleObject(watchdog->process.get(), 0) == WAIT_TIMEOUT
            ? process_stats(watchdog->process.get(), watchdog->pid) : watchdog_before;
        const auto worker_cpu_delta = latency_cpu_after - latency_cpu_before +
            background_cpu_after - background_cpu_before;
        metrics.worker_cpu_percent = worker_cpu_delta / (elapsed * 1000.0) * 100.0;
        metrics.monitor_cpu_delta_ms = monitor_cpu_after - monitor_cpu_before;
        metrics.watchdog_cpu_delta_ms = watchdog_cpu_after - watchdog_cpu_before;
        metrics.cpu_percent = (parent_cpu_after - parent_cpu_before +
            metrics.monitor_cpu_delta_ms + metrics.watchdog_cpu_delta_ms) /
            (elapsed * 1000.0) * 100.0;
        return metrics;
    };

    const auto baseline = collect_phase(1, phase_ms);
    double journal_operation_ms = 0.0;
    if (configuration == L"C") {
        authorized = true;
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
        const auto apply_start = Clock::now();
        applied = controller.execute(request, backend, Clock::now());
        journal_operation_ms = std::chrono::duration<double, std::milli>(Clock::now() - apply_start).count();
        if (!applied) {
            throw std::runtime_error("controlled owned-worker priority lease was not applied: state=" +
                std::to_string(static_cast<int>(controller.result().state)) +
                " stop=" + std::to_string(static_cast<int>(controller.result().stop)));
        }
    }

    const auto intervention = collect_phase(2, phase_ms);
    if (applied) {
        const auto restore_start = Clock::now();
        controller.emergency_off(backend);
        journal_operation_ms += std::chrono::duration<double, std::milli>(Clock::now() - restore_start).count();
        if (controller.result().state != corebalancer::ExecutionActionState::restored_verified ||
            GetPriorityClass(background.process.get()) != normal_priority) {
            throw std::runtime_error("owned background worker priority restoration was not verified");
        }
    }
    const auto post_restore = collect_phase(3, phase_ms);
    InterlockedExchange(&shared->phase, 0);
    Sleep(cooldown_ms);
    const auto evaluation_input = corebalancer::InterventionEvaluationInput{
        {baseline.completion_probe.summary().p50_ms, baseline.completion_probe.summary().p95_ms,
         baseline.completion_probe.summary().p99_ms, baseline.completion_probe.summary().deadline_miss_rate,
         baseline.throughput, baseline.cpu_percent},
        {intervention.completion_probe.summary().p50_ms, intervention.completion_probe.summary().p95_ms,
         intervention.completion_probe.summary().p99_ms, intervention.completion_probe.summary().deadline_miss_rate,
         intervention.throughput, intervention.cpu_percent},
        {post_restore.completion_probe.summary().p50_ms, post_restore.completion_probe.summary().p95_ms,
         post_restore.completion_probe.summary().p99_ms, post_restore.completion_probe.summary().deadline_miss_rate,
         post_restore.throughput, post_restore.cpu_percent},
        baseline.completion_probe.summary().samples,
        intervention.completion_probe.summary().samples,
        post_restore.completion_probe.summary().samples,
        20
    };
    const auto evaluation = applied
        ? corebalancer::evaluate_intervention(evaluation_input)
        : corebalancer::InterventionEvaluationResult{};
    const auto evaluation_outcome = applied
        ? outcome_name(evaluation.outcome) : "Not applicable (control; no priority lease)";

    if (!SetEvent(stop.get())) { win_error("stop owned workers"); }
    const auto latency_exit = WaitForSingleObject(latency.process.get(), 5000);
    const auto background_exit = WaitForSingleObject(background.process.get(), 5000);
    require(latency_exit == WAIT_OBJECT_0 && background_exit == WAIT_OBJECT_0,
            "owned worker shutdown exceeded 5000 ms");

    if (watchdog) {
        const auto watchdog_exit = WaitForSingleObject(watchdog->process.get(), 30000);
        require(watchdog_exit == WAIT_OBJECT_0, "independent watchdog did not finish within its 30000 ms bound");
        DWORD watchdog_code = STILL_ACTIVE;
        if (!GetExitCodeProcess(watchdog->process.get(), &watchdog_code) || watchdog_code != 0) {
            throw std::runtime_error("independent watchdog reported failure code " +
                                     std::to_string(watchdog_code));
        }
    }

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
           "background_throughput_cost_percent,evaluation_confidence,elapsed_ms,build_type,compiler\n";
    const std::array<std::pair<const char*, const PhaseMetrics*>, 3> phases{{
        {"baseline", &baseline}, {"intervention", &intervention}, {"post_restore", &post_restore}
    }};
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
            for (std::size_t column = 7; column < 42; ++column) { csv << ','; }
            csv << '\n';
        }
        const auto wake = metrics->wake_probe.summary();
        const auto completion = metrics->completion_probe.summary();
        csv << "summary," << std::string(configuration.begin(), configuration.end()) << ','
            << std::string(contention.begin(), contention.end()) << ',' << entry.first << ','
            << completion.samples << ',' << wake.p95_ms << ',' << completion.p95_ms << ','
            << wake.p50_ms << ',' << wake.p95_ms << ',' << wake.p99_ms << ',' << wake.maximum_ms << ','
            << wake.deadline_miss_rate << ',' << completion.p50_ms << ',' << completion.p95_ms << ','
            << completion.p99_ms << ',' << completion.maximum_ms << ',' << completion.deadline_miss_rate << ','
            << metrics->units << ',' << metrics->throughput << ',' << metrics->cpu_percent << ','
            << metrics->worker_cpu_percent << ','
            << (metrics->latency.working_bytes + metrics->background.working_bytes +
                metrics->monitor.working_bytes + metrics->watchdog.working_bytes) << ','
            << (metrics->latency.private_bytes + metrics->background.private_bytes +
                metrics->monitor.private_bytes + metrics->watchdog.private_bytes) << ','
            << (metrics->latency.handles + metrics->background.handles +
                metrics->monitor.handles + metrics->watchdog.handles) << ','
            << (metrics->latency.threads + metrics->background.threads +
                metrics->monitor.threads + metrics->watchdog.threads) << ','
            << metrics->monitor_cpu_delta_ms << ','
            << metrics->watchdog_cpu_delta_ms << ',' << journal_operation_ms << ','
            << journal_timings.append_prepared_ms << ',' << journal_timings.append_terminal_ms << ','
            << journal_timings.reconcile_ms
            << ',' << (configuration == L"A" ? "not-run" : "see-monitor-log") << ','
            << (authorized ? "yes" : "no") << ',' << (applied ? "yes" : "no") << ','
            << ((configuration != L"C" || controller.result().state == corebalancer::ExecutionActionState::restored_verified)
                ? "yes" : "no") << ',' << evaluation_outcome << ','
            << evaluation.estimated_latency_benefit_percent << ','
            << evaluation.background_throughput_cost_percent << ',' << evaluation.confidence << ','
            << std::chrono::duration<double, std::milli>(Clock::now() - run_started).count()
            << ",\"" << COREBALANCER_BUILD_TYPE << "\",\"" << compiler_name() << "\"\n";
    }
    csv.flush();
    if (!csv) { throw std::runtime_error("failed writing raw benchmark CSV"); }
    UnmapViewOfFile(shared);
    std::cout << "RESULT configuration=" << std::string(configuration.begin(), configuration.end())
              << " contention=" << std::string(contention.begin(), contention.end())
              << " recommendation_source=" << (configuration == L"A" ? "not-run" : "external-live-monitor")
              << " forced_authorized=" << (authorized ? "yes" : "no")
              << " applied=" << (applied ? "yes" : "no")
              << " restored=" << ((configuration != L"C" || controller.result().state ==
                    corebalancer::ExecutionActionState::restored_verified) ? "yes" : "no")
              << " outcome=" << evaluation_outcome
              << " samples=" << evaluation_input.intervention_samples
              << " raw=" << output.string() << '\n' << std::flush;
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
        if ((argc != 9 && argc != 10) || std::wstring_view(argv[1]) != L"--run") {
            std::wcerr << L"Usage: corebalancer_phase4r3_experiment --run <A|B|C> "
                          L"<low|sustained|bursty> <raw.csv> <watchdog.exe> "
                          L"<warmup-ms> <phase-ms> <cooldown-ms> [monitor-pid]\n";
            return 2;
        }
        const auto warmup = number(argv[6]);
        const auto phase = number(argv[7]);
        const auto cooldown = number(argv[8]);
        const auto monitor_pid = argc == 10 ? number(argv[9]) : 0;
        if (warmup > MAXDWORD || phase > MAXDWORD || cooldown > MAXDWORD || monitor_pid > MAXDWORD) {
            throw std::invalid_argument("duration exceeds Win32 bounds");
        }
        return run_experiment(argv[2], argv[3], argv[4], argv[5],
            static_cast<DWORD>(warmup), static_cast<DWORD>(phase), static_cast<DWORD>(cooldown),
            static_cast<DWORD>(monitor_pid));
    } catch (const std::exception& error) {
        std::cerr << "EXPERIMENT_FAILURE " << error.what() << '\n' << std::flush;
        return 1;
    }
}
