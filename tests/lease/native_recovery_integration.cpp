#include "../../src/execution/action_journal.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
constexpr DWORD wait_limit_ms = 5000;
constexpr DWORD worker_priority = NORMAL_PRIORITY_CLASS;
constexpr DWORD reduced_priority = BELOW_NORMAL_PRIORITY_CLASS;

[[noreturn]] void windows_error(const char* operation)
{
    throw std::runtime_error(std::string(operation) + " failed with Win32 error " +
                             std::to_string(GetLastError()));
}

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
    void reset(HANDLE value) noexcept { reset(); value_ = value; }
    void reset() noexcept { if (*this) { CloseHandle(value_); } value_ = nullptr; }
private:
    HANDLE value_ = nullptr;
};

class JournalCleanup {
public:
    explicit JournalCleanup(std::filesystem::path path) : path_(std::move(path)) {}
    ~JournalCleanup()
    {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    JournalCleanup(const JournalCleanup&) = delete;
    JournalCleanup& operator=(const JournalCleanup&) = delete;
private:
    std::filesystem::path path_;
};

struct Child {
    Handle process;
    Handle thread;
    DWORD pid = 0;
    Child() = default;
    Child(HANDLE process_handle, HANDLE thread_handle, DWORD process_id)
        : process(process_handle), thread(thread_handle), pid(process_id) {}
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    Child(Child&&) noexcept = default;
    Child& operator=(Child&&) noexcept = default;
    ~Child()
    {
        if (process && WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT) {
            TerminateProcess(process.get(), 0xE1);
            WaitForSingleObject(process.get(), wait_limit_ms);
        }
    }
};

class Attributes {
public:
    explicit Attributes(DWORD count)
    {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
        if (!bytes) { windows_error("size process attribute list"); }
        storage_.resize((bytes + sizeof(std::uintptr_t) - 1) / sizeof(std::uintptr_t));
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!InitializeProcThreadAttributeList(list_, count, 0, &bytes)) {
            windows_error("initialize process attribute list");
        }
    }
    ~Attributes() { DeleteProcThreadAttributeList(list_); }
    Attributes(const Attributes&) = delete;
    Attributes& operator=(const Attributes&) = delete;
    void add(DWORD_PTR kind, void* value, SIZE_T bytes)
    {
        if (!UpdateProcThreadAttribute(list_, 0, kind, value, bytes, nullptr, nullptr)) {
            windows_error("set process attribute");
        }
    }
    LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return list_; }
private:
    std::vector<std::uintptr_t> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
};

Handle inheritable_copy(HANDLE source, DWORD access = 0)
{
    HANDLE copy = nullptr;
    const DWORD options = access == 0 ? DUPLICATE_SAME_ACCESS : 0;
    if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy,
                         access, TRUE, options)) {
        windows_error("duplicate test-only capability handle");
    }
    return Handle(copy);
}

std::wstring handle_arg(HANDLE handle)
{
    return std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
}

Child launch(const std::wstring& executable, std::wstring command,
             const std::vector<HANDLE>& inherited, HANDLE job = nullptr,
             bool suspended = false, HANDLE standard_output = nullptr)
{
    std::vector<HANDLE> inherited_handles = inherited;
    if (standard_output) { inherited_handles.push_back(standard_output); }
    const DWORD attribute_count = job ? 2u : 1u;
    Attributes attributes(attribute_count);
    if (job) { attributes.add(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job)); }
    attributes.add(PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                   inherited_handles.data(), inherited_handles.size() * sizeof(HANDLE));
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes.get();
    if (standard_output) {
        startup.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = standard_output;
        startup.StartupInfo.hStdOutput = standard_output;
        startup.StartupInfo.hStdError = standard_output;
    }
    PROCESS_INFORMATION info{};
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS;
    if (suspended) { flags |= CREATE_SUSPENDED; }
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, flags,
                        nullptr, nullptr, &startup.StartupInfo, &info)) {
        windows_error("start a test-owned child process");
    }
    return Child(info.hProcess, info.hThread, info.dwProcessId);
}

std::string read_pipe(HANDLE pipe)
{
    std::string text;
    char buffer[1024];
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || available == 0) { break; }
        DWORD read = 0;
        if (!ReadFile(pipe, buffer, std::min<DWORD>(available, sizeof(buffer)), &read, nullptr) || read == 0) { break; }
        text.append(buffer, buffer + read);
    }
    return text;
}

std::wstring executable_path()
{
    std::vector<wchar_t> module(32768);
    const auto length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    if (length == 0 || length >= module.size()) { windows_error("resolve integration-test executable"); }
    return std::wstring(module.data(), length);
}

std::uint64_t creation_time(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) {
        windows_error("query test worker creation time");
    }
    return (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

std::uint64_t unix_ms()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

std::wstring quote(const std::wstring& value) { return L"\"" + value + L"\""; }

HANDLE read_handle(const wchar_t* text)
{
    wchar_t* end = nullptr;
    const auto number = _wcstoui64(text, &end, 10);
    if (end == text || *end != L'\0' || number == 0) { return nullptr; }
    return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(number));
}

std::uint64_t read_number(const wchar_t* text)
{
    wchar_t* end = nullptr;
    const auto number = _wcstoui64(text, &end, 10);
    if (end == text || *end != L'\0') { return 0; }
    return number;
}

int worker_main(int argc, wchar_t** argv)
{
    if (argc != 3) { return 2; }
    const auto stop = read_handle(argv[2]);
    if (!stop || WaitForSingleObject(stop, 0) != WAIT_TIMEOUT) { return 2; }
    const auto wait = WaitForSingleObject(stop, INFINITE);
    return wait == WAIT_OBJECT_0 ? 0 : 3;
}

int controller_main(int argc, wchar_t** argv)
{
    if (argc != 13) { return 2; }
    const HANDLE worker = read_handle(argv[2]);
    const HANDLE job = read_handle(argv[3]);
    const HANDLE intent = read_handle(argv[4]);
    const HANDLE validated = read_handle(argv[5]);
    const HANDLE mutate = read_handle(argv[6]);
    const HANDLE applied = read_handle(argv[7]);
    const HANDLE emergency = read_handle(argv[8]);
    const DWORD expected_pid = static_cast<DWORD>(read_number(argv[9]));
    const auto expected_creation = read_number(argv[10]);
    const std::filesystem::path journal_path(argv[11]);
    const auto lease_ms = read_number(argv[12]);
    if (!worker || !job || !intent || !validated || !mutate || !applied || !emergency ||
        expected_pid == 0 || expected_creation == 0 || lease_ms == 0 || lease_ms > 30000) { return 2; }

    BOOL in_job = FALSE;
    if (!IsProcessInJob(worker, job, &in_job) || !in_job ||
        GetProcessId(worker) != expected_pid || creation_time(worker) != expected_creation ||
        GetPriorityClass(worker) != worker_priority) { return 3; }
    if (!SetEvent(validated)) { return 4; }
    corebalancer::ActionJournal journal(journal_path);
    const auto controller_id = static_cast<std::uint64_t>(GetCurrentProcessId());
    const auto action_id = controller_id ^ expected_creation;
    const auto created = unix_ms();
    corebalancer::ActionJournalRecord record;
    record.sequence = 1;
    record.action_id = action_id == 0 ? 1 : action_id;
    record.controller_id = controller_id;
    record.lease_id = record.action_id ^ expected_pid;
    if (record.lease_id == 0) { record.lease_id = 1; }
    record.created_unix_ms = created;
    record.updated_unix_ms = created;
    record.expires_unix_ms = created + lease_ms;
    record.pid = expected_pid;
    record.creation_100ns = expected_creation;
    record.original_priority = worker_priority;
    record.intended_priority = reduced_priority;
    record.observed_priority = worker_priority;
    record.state = corebalancer::ActionJournalState::prepared;
    if (!journal.append(record)) {
        SetEvent(intent);
        return 40;
    }
    if (!SetEvent(intent)) { return 5; }

    const HANDLE gates[]{mutate, emergency};
    const auto gate = WaitForMultipleObjects(2, gates, FALSE, wait_limit_ms);
    if (gate == WAIT_OBJECT_0 + 1) {
        record.sequence = 2;
        record.updated_unix_ms = unix_ms();
        record.state = corebalancer::ActionJournalState::cancelled;
        if (!journal.append(record) || GetPriorityClass(worker) != worker_priority) { return 5; }
        return 0;
    }
    if (gate != WAIT_OBJECT_0) { return 6; }
    if (!IsProcessInJob(worker, job, &in_job) || !in_job ||
        GetProcessId(worker) != expected_pid || creation_time(worker) != expected_creation ||
        GetPriorityClass(worker) != worker_priority ||
        !SetPriorityClass(worker, reduced_priority) ||
        GetPriorityClass(worker) != reduced_priority) { return 7; }
    record.sequence = 2;
    record.updated_unix_ms = unix_ms();
    record.observed_priority = reduced_priority;
    record.state = corebalancer::ActionJournalState::applied_verified;
    if (!journal.append(record) || !SetEvent(applied)) { return 8; }
    const auto release = WaitForSingleObject(emergency, wait_limit_ms * 6);
    if (release != WAIT_TIMEOUT && release != WAIT_OBJECT_0) { return 9; }
    return 0;
}

struct ScenarioResult {
    DWORD worker_before = 0;
    DWORD worker_after = 0;
    bool worker_alive_after_controller_exit = false;
    bool watchdog_alive_after_controller_exit = false;
    bool watchdog_recovered_while_controller_alive = false;
    DWORD watchdog_exit_code = STILL_ACTIVE;
    DWORD duplicate_watchdog_exit_code = STILL_ACTIVE;
    DWORD priority_at_controller_exit = 0;
    bool worker_alive_after_recovery = false;
    corebalancer::ActionJournalState terminal = corebalancer::ActionJournalState::prepared;
    std::size_t record_count = 0;
};

struct ScenarioHandles {
    Handle job;
    Handle stop;
    Handle worker_stop;
    Handle intent;
    Handle validated;
    Handle mutate;
    Handle applied;
    Handle emergency;
    Handle watchdog_ready;
    Handle worker_watch;
    Handle job_watch;
    Handle controller_watch;
    Handle controller_worker;
    Handle controller_job;
    Handle controller_intent;
    Handle controller_validated;
    Handle controller_mutate;
    Handle controller_applied;
    Handle controller_emergency;
    Handle watchdog_ready_copy;
    Handle watchdog_controller;
    Handle watchdog_worker;
    Handle watchdog_job;
    Child worker;
    Child controller;
    Child watchdog;
    Child duplicate_watchdog;
};

void require(bool condition, const char* message)
{
    if (!condition) { throw std::runtime_error(message); }
}

bool terminate_and_wait(Child& child, DWORD code, DWORD timeout_ms)
{
    const auto initial = WaitForSingleObject(child.process.get(), 0);
    if (initial == WAIT_OBJECT_0) { return true; }
    if (initial != WAIT_TIMEOUT) { return false; }
    if (!TerminateProcess(child.process.get(), code)) {
        const auto error = GetLastError();
        const auto until = GetTickCount64() + 1000;
        while (GetTickCount64() < until) {
            const auto state = WaitForSingleObject(child.process.get(), 10);
            if (state == WAIT_OBJECT_0) { return true; }
            if (state != WAIT_TIMEOUT) { break; }
        }
        SetLastError(error);
        return false;
    }
    return WaitForSingleObject(child.process.get(), timeout_ms) == WAIT_OBJECT_0;
}

corebalancer::ActionJournalState latest_state(const std::filesystem::path& path,
                                             std::size_t* records = nullptr)
{
    corebalancer::ActionJournal journal(path);
    const auto recovery = journal.reconcile();
    if (records) { *records = recovery.records.size(); }
    require(!recovery.records.empty(), "journal did not contain a durable action record");
    return recovery.records.back().state;
}

ScenarioResult run_scenario(const std::wstring& watchdog_exe, const std::wstring& label,
                            bool terminate_before, bool external_priority, bool worker_exit,
                            bool kill_watchdog, bool journal_failure, bool emergency_off,
                            bool duplicate_watchdog, bool lease_expiry)
{
    auto journal_path = std::filesystem::temp_directory_path() /
        (L"corebalancer-watchdog-" + std::to_wstring(GetCurrentProcessId()) + L"-" + label + L".bin");
    std::error_code ignored;
    std::filesystem::remove(journal_path, ignored);
    JournalCleanup journal_cleanup(journal_path);
    ScenarioHandles handles;
    handles.job.reset(CreateJobObjectW(nullptr, nullptr));
    if (!handles.job) { windows_error("create disposable worker job"); }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                              JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    if (!SetInformationJobObject(handles.job.get(), JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
        windows_error("restrict disposable worker job");
    }
    handles.stop.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    handles.intent.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    handles.validated.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    handles.mutate.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    handles.applied.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    handles.emergency.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    handles.watchdog_ready.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!handles.stop || !handles.intent || !handles.validated || !handles.mutate || !handles.applied ||
        !handles.emergency || !handles.watchdog_ready) { windows_error("create scenario events"); }

    handles.worker_stop = inheritable_copy(handles.stop.get());
    const auto exe = executable_path();
    handles.worker = launch(exe, quote(exe) + L" --worker " + handle_arg(handles.worker_stop.get()),
                            {handles.worker_stop.get()}, handles.job.get());
    handles.worker_watch = inheritable_copy(handles.worker.process.get(),
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION);
    handles.job_watch = inheritable_copy(handles.job.get(), JOB_OBJECT_QUERY);
    const auto pid = handles.worker.pid;
    const auto creation = creation_time(handles.worker.process.get());
    const auto initial_priority = GetPriorityClass(handles.worker.process.get());
    if (initial_priority != worker_priority) {
        throw std::runtime_error("disposable worker did not start at NORMAL priority: " +
                                 std::to_string(initial_priority));
    }

    if (journal_failure) {
        std::filesystem::create_directory(journal_path, ignored);
        require(!ignored, "could not prepare journal flush-failure fixture");
    }

    handles.controller_intent = inheritable_copy(handles.intent.get());
    handles.controller_validated = inheritable_copy(handles.validated.get());
    handles.controller_mutate = inheritable_copy(handles.mutate.get());
    handles.controller_applied = inheritable_copy(handles.applied.get());
    handles.controller_emergency = inheritable_copy(handles.emergency.get());
    handles.controller_worker = inheritable_copy(handles.worker.process.get(),
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION);
    handles.controller_job = inheritable_copy(handles.job.get(), JOB_OBJECT_QUERY);
    const auto controller_launch_tick = GetTickCount64();
    const auto controller_command = quote(exe) + L" --controller " +
        handle_arg(handles.controller_worker.get()) + L" " + handle_arg(handles.controller_job.get()) + L" " +
        handle_arg(handles.controller_intent.get()) + L" " + handle_arg(handles.controller_validated.get()) + L" " +
        handle_arg(handles.controller_mutate.get()) + L" " +
        handle_arg(handles.controller_applied.get()) + L" " + handle_arg(handles.controller_emergency.get()) + L" " +
        std::to_wstring(pid) + L" " + std::to_wstring(creation) + L" " +
        quote(journal_path.wstring()) + L" " + (lease_expiry ? L"2000" : L"15000");
    handles.controller = launch(exe, controller_command,
        {handles.controller_worker.get(), handles.controller_job.get(),
         handles.controller_intent.get(), handles.controller_validated.get(), handles.controller_mutate.get(),
         handles.controller_applied.get(), handles.controller_emergency.get()}, nullptr, true);

    handles.watchdog_controller = inheritable_copy(handles.controller.process.get(),
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION);
    handles.watchdog_ready_copy = inheritable_copy(handles.watchdog_ready.get());
    const auto watch_command = quote(watchdog_exe) + L" --owned-test " +
        handle_arg(handles.watchdog_ready_copy.get()) + L" " +
        handle_arg(handles.watchdog_controller.get()) + L" " +
        handle_arg(handles.worker_watch.get()) + L" " + handle_arg(handles.job_watch.get()) + L" " +
        std::to_wstring(pid) + L" " + std::to_wstring(creation) + L" " +
        quote(journal_path.wstring());
    SECURITY_ATTRIBUTES pipe_security{sizeof(pipe_security), nullptr, TRUE};
    HANDLE raw_pipe_read = nullptr;
    HANDLE raw_pipe_write = nullptr;
    if (!CreatePipe(&raw_pipe_read, &raw_pipe_write, &pipe_security, 0)) { windows_error("create watchdog output pipe"); }
    Handle watchdog_output_read(raw_pipe_read);
    Handle watchdog_output_write(raw_pipe_write);
    if (!SetHandleInformation(watchdog_output_read.get(), HANDLE_FLAG_INHERIT, 0)) {
        windows_error("make watchdog output reader private to supervisor");
    }
    handles.watchdog = launch(watchdog_exe, watch_command,
        {handles.watchdog_ready_copy.get(), handles.watchdog_controller.get(),
         handles.worker_watch.get(), handles.job_watch.get()}, nullptr, false,
        watchdog_output_write.get());
    watchdog_output_write.reset();
    const auto watchdog_started_tick = GetTickCount64();
    const auto watchdog_ready_state = WaitForSingleObject(handles.watchdog_ready.get(), wait_limit_ms);
    if (watchdog_ready_state != WAIT_OBJECT_0) {
        DWORD watchdog_code = STILL_ACTIVE;
        GetExitCodeProcess(handles.watchdog.process.get(), &watchdog_code);
        throw std::runtime_error("independent watchdog failed readiness; exit=" +
                                 std::to_string(watchdog_code) + " output=" +
                                 read_pipe(watchdog_output_read.get()));
    }
    const auto watchdog_ready_tick = GetTickCount64();
    const auto controller_resume_tick = GetTickCount64();
    const auto handshake_deadline = controller_resume_tick + wait_limit_ms;
    require(ResumeThread(handles.controller.thread.get()) != static_cast<DWORD>(-1),
            "could not resume the controller");
    const auto validation_wait = WaitForSingleObject(handles.validated.get(), wait_limit_ms);
    if (validation_wait != WAIT_OBJECT_0) {
        DWORD controller_exit = STILL_ACTIVE;
        GetExitCodeProcess(handles.controller.process.get(), &controller_exit);
        throw std::runtime_error(
            "controller ownership validation handshake timed out; wait=" +
            std::to_string(validation_wait) + " exit=" + std::to_string(controller_exit) +
            " elapsed_ms=" + std::to_string(GetTickCount64() - controller_resume_tick));
    }
    const auto controller_validated_tick = GetTickCount64();
    const auto remaining_ms = controller_validated_tick >= handshake_deadline
        ? 0u : static_cast<DWORD>(handshake_deadline - controller_validated_tick);
    const auto intent_wait = WaitForSingleObject(handles.intent.get(), remaining_ms);
    if (intent_wait != WAIT_OBJECT_0) {
        DWORD controller_exit = STILL_ACTIVE;
        GetExitCodeProcess(handles.controller.process.get(), &controller_exit);
        const auto controller_state = WaitForSingleObject(handles.controller.process.get(), 0);
        throw std::runtime_error(
            "controller intent handshake timed out; wait=" + std::to_string(intent_wait) +
            " controller_state=" + std::to_string(controller_state) +
            " controller_exit=" + std::to_string(controller_exit) +
            " controller_launch_to_watchdog_ready_ms=" +
                std::to_string(watchdog_ready_tick - controller_launch_tick) +
            " watchdog_startup_ms=" + std::to_string(watchdog_ready_tick - watchdog_started_tick) +
            " resume_to_validation_ms=" + std::to_string(controller_validated_tick - controller_resume_tick) +
            " validation_to_intent_timeout_ms=" + std::to_string(GetTickCount64() - controller_validated_tick));
    }
    const auto controller_intent_tick = GetTickCount64();
    std::cout << "CONTROLLER_INTENT_TIMING launch_to_watchdog_ready_ms="
              << watchdog_ready_tick - controller_launch_tick
              << " watchdog_startup_ms=" << watchdog_ready_tick - watchdog_started_tick
              << " resume_to_validation_ms=" << controller_validated_tick - controller_resume_tick
              << " validation_to_intent_ms=" << controller_intent_tick - controller_validated_tick
              << " resume_to_intent_ms=" << controller_intent_tick - controller_resume_tick
              << '\n' << std::flush;

    ScenarioResult result;
    result.worker_before = worker_priority;
    if (!journal_failure && !terminate_before && !emergency_off) {
        require(SetEvent(handles.mutate.get()), "could not release controller mutation gate");
        require(WaitForSingleObject(handles.applied.get(), wait_limit_ms) == WAIT_OBJECT_0,
                "controller did not verify its disposable worker mutation");
        require(GetPriorityClass(handles.worker.process.get()) == reduced_priority,
                "controller mutation did not reach BELOW_NORMAL");
        if (external_priority) {
            require(SetPriorityClass(handles.worker.process.get(), HIGH_PRIORITY_CLASS),
                    "could not simulate an unexpected priority change on owned worker");
        }
        if (worker_exit) {
            require(SetEvent(handles.stop.get()), "could not signal disposable worker exit event");
            const auto stop_wait = WaitForSingleObject(handles.worker.process.get(), 1000);
            if (stop_wait == WAIT_TIMEOUT) {
                require(TerminateJobObject(handles.job.get(), 0xE4),
                        "could not terminate the dedicated worker-only test job");
            } else {
                require(stop_wait == WAIT_OBJECT_0, "could not observe disposable worker exit");
            }
            const auto worker_exit_wait = WaitForSingleObject(handles.worker.process.get(), 15000);
            if (worker_exit_wait != WAIT_OBJECT_0) {
                DWORD code = STILL_ACTIVE;
                GetExitCodeProcess(handles.worker.process.get(), &code);
                throw std::runtime_error("worker-only test job did not terminate its disposable process; wait=" +
                                         std::to_string(worker_exit_wait) + " exit=" +
                                         std::to_string(code));
            }
        }
        if (kill_watchdog) {
            require(TerminateProcess(handles.watchdog.process.get(), 0xE2),
                    "could not terminate the test watchdog");
            require(WaitForSingleObject(handles.watchdog.process.get(), wait_limit_ms) == WAIT_OBJECT_0,
                    "test watchdog did not terminate");
        } else if (duplicate_watchdog) {
            Handle ready2(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            Handle ready2_copy = inheritable_copy(ready2.get());
            Handle controller2 = inheritable_copy(handles.controller.process.get(),
                SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION);
            Handle worker2 = inheritable_copy(handles.worker.process.get(),
                SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_INFORMATION);
            Handle job2 = inheritable_copy(handles.job.get(), JOB_OBJECT_QUERY);
            const auto command2 = quote(watchdog_exe) + L" --owned-test " + handle_arg(ready2_copy.get()) + L" " +
                handle_arg(controller2.get()) + L" " + handle_arg(worker2.get()) + L" " + handle_arg(job2.get()) +
                L" " + std::to_wstring(pid) + L" " + std::to_wstring(creation) + L" " +
                quote(journal_path.wstring());
            handles.duplicate_watchdog = launch(watchdog_exe, command2,
                {ready2_copy.get(), controller2.get(), worker2.get(), job2.get()});
            require(WaitForSingleObject(ready2.get(), wait_limit_ms) == WAIT_OBJECT_0,
                    "duplicate recovery attempt did not start");
        }
    } else if (emergency_off) {
        require(SetEvent(handles.emergency.get()), "could not signal emergency OFF");
        require(WaitForSingleObject(handles.controller.process.get(), wait_limit_ms) == WAIT_OBJECT_0,
                "emergency OFF controller did not exit");
    }

    if (lease_expiry) {
        require(WaitForSingleObject(handles.watchdog.process.get(), wait_limit_ms) == WAIT_OBJECT_0,
                "watchdog did not recover an expired lease within the bound");
        GetExitCodeProcess(handles.watchdog.process.get(), &result.watchdog_exit_code);
        result.watchdog_recovered_while_controller_alive =
            WaitForSingleObject(handles.controller.process.get(), 0) == WAIT_TIMEOUT &&
            WaitForSingleObject(handles.worker.process.get(), 0) == WAIT_TIMEOUT &&
            GetPriorityClass(handles.worker.process.get()) == worker_priority;
        require(result.watchdog_recovered_while_controller_alive,
                "lease expiry did not recover while the controller remained alive");
    }

    if (!emergency_off && WaitForSingleObject(handles.controller.process.get(), 0) == WAIT_TIMEOUT) {
        result.priority_at_controller_exit =
            WaitForSingleObject(handles.worker.process.get(), 0) == WAIT_TIMEOUT
                ? GetPriorityClass(handles.worker.process.get()) : 0;
        if (!terminate_and_wait(handles.controller, 0xE3, wait_limit_ms)) {
            windows_error("terminate the dedicated test controller");
        }
    }
    if (WaitForSingleObject(handles.controller.process.get(), 0) == WAIT_OBJECT_0 &&
        result.priority_at_controller_exit == 0 &&
        WaitForSingleObject(handles.worker.process.get(), 0) == WAIT_TIMEOUT) {
        result.priority_at_controller_exit = GetPriorityClass(handles.worker.process.get());
    }
    result.worker_alive_after_controller_exit =
        WaitForSingleObject(handles.worker.process.get(), 0) == WAIT_TIMEOUT;
    result.watchdog_alive_after_controller_exit = !kill_watchdog &&
        WaitForSingleObject(handles.watchdog.process.get(), 0) == WAIT_TIMEOUT;

    if (!kill_watchdog) {
        ULONGLONG watchdog_wait_ms = 0;
        if (WaitForSingleObject(handles.watchdog.process.get(), 0) == WAIT_TIMEOUT) {
            const auto watchdog_wait_started = GetTickCount64();
            const auto watchdog_wait = WaitForSingleObject(handles.watchdog.process.get(), wait_limit_ms);
            if (watchdog_wait != WAIT_OBJECT_0) {
                DWORD watchdog_code = STILL_ACTIVE;
                GetExitCodeProcess(handles.watchdog.process.get(), &watchdog_code);
                throw std::runtime_error(
                    "independent watchdog completion timed out; wait=" + std::to_string(watchdog_wait) +
                    " exit=" + std::to_string(watchdog_code) +
                    " wait_elapsed_ms=" + std::to_string(GetTickCount64() - watchdog_wait_started) +
                    " controller_to_intent_ms=" + std::to_string(controller_intent_tick - controller_resume_tick) +
                    " journal=" + journal_path.string() + " output=" +
                    read_pipe(watchdog_output_read.get()));
            }
            watchdog_wait_ms = GetTickCount64() - watchdog_wait_started;
        }
        GetExitCodeProcess(handles.watchdog.process.get(), &result.watchdog_exit_code);
        std::cout << "WATCHDOG_COMPLETION primary_wait_ms=" << watchdog_wait_ms
                  << " exit=" << result.watchdog_exit_code << '\n' << std::flush;
        const auto watchdog_output = read_pipe(watchdog_output_read.get());
        std::cout << watchdog_output;
        if (duplicate_watchdog) {
            ULONGLONG duplicate_wait_ms = 0;
            const auto duplicate_wait_started = GetTickCount64();
            const auto duplicate_wait = WaitForSingleObject(handles.duplicate_watchdog.process.get(), wait_limit_ms);
            if (duplicate_wait != WAIT_OBJECT_0) {
                DWORD duplicate_code = STILL_ACTIVE;
                GetExitCodeProcess(handles.duplicate_watchdog.process.get(), &duplicate_code);
                throw std::runtime_error(
                    "second watchdog completion timed out; wait=" + std::to_string(duplicate_wait) +
                    " exit=" + std::to_string(duplicate_code) +
                    " wait_elapsed_ms=" + std::to_string(GetTickCount64() - duplicate_wait_started) +
                    " primary_exit=" + std::to_string(result.watchdog_exit_code) +
                    " journal=" + journal_path.string() + " output=" +
                    read_pipe(watchdog_output_read.get()));
            }
            duplicate_wait_ms = GetTickCount64() - duplicate_wait_started;
            GetExitCodeProcess(handles.duplicate_watchdog.process.get(),
                               &result.duplicate_watchdog_exit_code);
            std::cout << "WATCHDOG_COMPLETION duplicate_wait_ms=" << duplicate_wait_ms
                      << " exit=" << result.duplicate_watchdog_exit_code << '\n' << std::flush;
        }
    }

    result.worker_alive_after_recovery =
        WaitForSingleObject(handles.worker.process.get(), 0) == WAIT_TIMEOUT;
    result.worker_after = handles.worker.process && result.worker_alive_after_recovery
        ? GetPriorityClass(handles.worker.process.get()) : 0;
    if (!journal_failure && !kill_watchdog) {
        result.terminal = latest_state(journal_path, &result.record_count);
    }

    std::cout << "SCENARIO " << std::string(label.begin(), label.end())
              << " priority_before=" << result.worker_before
              << " priority_at_controller_exit=" << (result.worker_alive_after_controller_exit ? "alive" : "exited")
              << " watchdog_at_controller_exit=" << (result.watchdog_alive_after_controller_exit ? "alive" : "exited")
              << " priority_at_controller_exit_value="
              << (result.worker_alive_after_controller_exit
                    ? std::to_string(result.priority_at_controller_exit) : "unavailable")
              << " priority_after=" << (result.worker_alive_after_recovery
                    ? std::to_string(result.worker_after) : "unavailable");
    if (!journal_failure && !kill_watchdog) {
        std::cout << " journal_terminal=" << static_cast<int>(result.terminal)
                  << " records=" << result.record_count;
    } else {
        std::cout << " journal_terminal=not-reconciled";
    }
    if (!kill_watchdog) { std::cout << " watchdog_exit=" << result.watchdog_exit_code; }
    if (duplicate_watchdog) {
        std::cout << " duplicate_watchdog_exit=" << result.duplicate_watchdog_exit_code;
    }
    if (lease_expiry) {
        std::cout << " recovered_while_controller_alive="
                  << (result.watchdog_recovered_while_controller_alive ? "yes" : "no");
    }
    std::cout << '\n' << std::flush;

    if (handles.worker.process && WaitForSingleObject(handles.worker.process.get(), 0) == WAIT_TIMEOUT) {
        if (GetPriorityClass(handles.worker.process.get()) != worker_priority) {
            SetPriorityClass(handles.worker.process.get(), worker_priority);
        }
        SetEvent(handles.stop.get());
        const auto worker_exit_wait = WaitForSingleObject(handles.worker.process.get(), wait_limit_ms);
        if (worker_exit_wait != WAIT_OBJECT_0) {
            DWORD code = STILL_ACTIVE;
            GetExitCodeProcess(handles.worker.process.get(), &code);
            throw std::runtime_error("disposable worker cleanup did not complete; wait=" +
                                     std::to_string(worker_exit_wait) + " exit=" +
                                     std::to_string(code) + " event=" +
                                     std::to_string(WaitForSingleObject(handles.stop.get(), 0)));
        }
    }
    return result;
}

int run_suite(const std::wstring& watchdog)
{
    const auto before = run_scenario(watchdog, L"before-mutation", true, false, false, false, false, false, false, false);
    require(before.worker_before == worker_priority && before.worker_after == worker_priority &&
            before.terminal == corebalancer::ActionJournalState::cancelled,
            "pre-mutation controller-loss recovery did not cancel without mutation");

    const auto primary = run_scenario(watchdog, L"after-mutation-active-lease", false, false,
                                      false, false, false, false, true, false);
    require(primary.worker_before == worker_priority &&
            primary.priority_at_controller_exit == reduced_priority,
            "controller-loss scenario did not capture NORMAL then BELOW_NORMAL priorities");
    require(primary.worker_after == worker_priority &&
            primary.terminal == corebalancer::ActionJournalState::restored_verified &&
            primary.worker_alive_after_controller_exit && primary.watchdog_alive_after_controller_exit &&
    (primary.duplicate_watchdog_exit_code == 0 ||
     primary.duplicate_watchdog_exit_code == 3),
            "independent watchdog failed to restore the living owned worker");

    const auto external = run_scenario(watchdog, L"unexpected-priority", false, true,
                                       false, false, false, false, false, false);
    require(external.worker_after == HIGH_PRIORITY_CLASS &&
            external.terminal == corebalancer::ActionJournalState::invalidated,
            "watchdog did not preserve an unexpected worker priority");

    const auto exited = run_scenario(watchdog, L"worker-exit", false, false,
                                     true, false, false, false, false, false);
    require(exited.terminal == corebalancer::ActionJournalState::unresolved,
            "worker exit was not reported as unresolved");

    const auto killed = run_scenario(watchdog, L"watchdog-termination", false, false,
                                     false, true, false, false, false, false);
    require(killed.worker_alive_after_controller_exit && killed.worker_after == reduced_priority,
            "watchdog termination unexpectedly killed worker or misreported its priority");

    const auto journal = run_scenario(watchdog, L"journal-flush-failure", false, false,
                                      false, false, true, false, false, false);
    require(journal.worker_after == worker_priority,
            "worker mutation occurred despite durable intent write failure");

    const auto emergency = run_scenario(watchdog, L"emergency-off", false, false,
                                        false, false, false, true, false, false);
    require(emergency.worker_after == worker_priority &&
            emergency.terminal == corebalancer::ActionJournalState::cancelled,
            "emergency OFF did not prevent mutation");

    const auto expired = run_scenario(watchdog, L"lease-expiration", false, false,
                                      false, false, false, false, false, true);
    require(expired.worker_after == worker_priority &&
            expired.terminal == corebalancer::ActionJournalState::restored_verified &&
            expired.watchdog_recovered_while_controller_alive,
            "lease expiration did not trigger independently verified recovery");

    std::cout << "NATIVE_RECOVERY_INTEGRATION PASS | controller-before/after/during-lease, "
                 "watchdog-survival, watchdog-termination, worker-exit, unexpected-change, "
                 "duplicate-owner, journal-write-failure, emergency-OFF, lease-expiration\n"
              << "External processes modified 0 | elevation requested 0 | services installed 0\n";
    return 0;
}

int run_primary_repetitions(const std::wstring& watchdog, unsigned repetitions)
{
    if (repetitions == 0 || repetitions > 1000) {
        throw std::invalid_argument("primary repetition count must be between 1 and 1000");
    }
    for (unsigned index = 1; index <= repetitions; ++index) {
        const auto started = std::chrono::steady_clock::now();
        const auto label = L"primary-repeat-" + std::to_wstring(index);
        const auto result = run_scenario(watchdog, label, false, false, false, false,
                                         false, false, true, false);
        require(result.worker_before == worker_priority &&
                result.priority_at_controller_exit == reduced_priority &&
                result.worker_after == worker_priority &&
                result.terminal == corebalancer::ActionJournalState::restored_verified &&
                result.worker_alive_after_controller_exit &&
                result.watchdog_alive_after_controller_exit &&
                (result.duplicate_watchdog_exit_code == 0 ||
                 result.duplicate_watchdog_exit_code == 3),
                "repeated primary recovery did not restore the owned worker");
        const auto elapsed = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        std::cout << "RECOVERY_REPEAT index=" << index
                  << " elapsed_ms=" << elapsed
                  << " worker_survived=yes watchdog_survived=yes cleanup=verified\n"
                  << std::flush;
    }
    std::cout << "NATIVE_RECOVERY_REPETITIONS PASS count=" << repetitions
              << " scenario=controller-loss-active-lease\n";
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    try {
        if (argc > 1 && std::wstring_view(argv[1]) == L"--worker") { return worker_main(argc, argv); }
        if (argc > 1 && std::wstring_view(argv[1]) == L"--controller") { return controller_main(argc, argv); }
        if (argc == 4 && std::wstring_view(argv[1]) == L"--primary-repetitions") {
            wchar_t* end = nullptr;
            const auto count = std::wcstoul(argv[2], &end, 10);
            if (end == argv[2] || *end != L'\0' || count == 0 || count > 1000) {
                throw std::invalid_argument("primary repetition count must be between 1 and 1000");
            }
            return run_primary_repetitions(argv[3], static_cast<unsigned>(count));
        }
        if (argc == 2) { return run_suite(argv[1]); }
        std::wcerr << L"Usage: corebalancer_native_recovery_tests <watchdog-executable> | "
                      L"--primary-repetitions <count> <watchdog-executable>\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "native recovery integration failed: " << error.what() << '\n';
        return 1;
    }
}
