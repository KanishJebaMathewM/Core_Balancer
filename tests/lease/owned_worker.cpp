#include "owned_worker.h"
#include "priority_lease.h"
#include "../../src/execution/action_journal.h"
#include "../../src/execution/execution_controller.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace corebalancer::lease_test {
namespace {

using namespace std::chrono_literals;
constexpr DWORD worker_lifetime_ms = 9'000;
constexpr auto duration = 5s;
constexpr DWORD crash_after_apply = 73;
constexpr DWORD crash_without_apply = 74;
std::atomic<bool> interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free);

[[noreturn]] void windows_error(const char* operation, DWORD code = GetLastError())
{
    throw std::system_error(static_cast<int>(code), std::system_category(), operation);
}

class Handle {
public:
    explicit Handle(HANDLE value = nullptr) noexcept : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    explicit operator bool() const noexcept { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE get() const noexcept { return value_; }
    void reset() noexcept
    {
        if (*this) { CloseHandle(value_); }
        value_ = nullptr;
    }

private:
    HANDLE value_;
};

class LaunchAttributes {
public:
    explicit LaunchAttributes(DWORD count)
    {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
        if (bytes == 0) { windows_error("Size of process attribute list"); }
        storage_.resize((bytes + sizeof(std::uintptr_t) - 1) / sizeof(std::uintptr_t));
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!InitializeProcThreadAttributeList(list_, count, 0, &bytes)) { windows_error("InitializeProcThreadAttributeList"); }
    }
    ~LaunchAttributes() { DeleteProcThreadAttributeList(list_); }
    LaunchAttributes(const LaunchAttributes&) = delete;
    LaunchAttributes& operator=(const LaunchAttributes&) = delete;
    void add(DWORD_PTR kind, void* values, SIZE_T bytes)
    {
        if (!UpdateProcThreadAttribute(list_, 0, kind, values, bytes, nullptr, nullptr)) {
            windows_error("UpdateProcThreadAttribute");
        }
    }
    LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return list_; }

private:
    std::vector<std::uintptr_t> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
};

Handle test_job(DWORD maximum_processes)
{
    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) { windows_error("CreateJobObjectW"); }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    limits.BasicLimitInformation.ActiveProcessLimit = maximum_processes;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        windows_error("SetInformationJobObject for dedicated test job");
    }
    return job;
}

Handle inherited_event()
{
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle event(CreateEventW(&security, TRUE, FALSE, nullptr));
    if (!event) { windows_error("CreateEventW for worker handshake"); }
    return event;
}

Handle inherited_controller()
{
    HANDLE copy = nullptr;
    const auto self = GetCurrentProcess();
    if (!DuplicateHandle(self, self, self, &copy, SYNCHRONIZE, TRUE, 0)) {
        windows_error("Duplicate controller synchronization handle");
    }
    return Handle(copy);
}

enum class TestChild { worker, loss_controller };
struct Child { Handle process; DWORD pid; };

Child launch(TestChild role, HANDLE job, HANDLE* inherited, std::size_t inherited_count)
{
    std::array<wchar_t, 32768> module{};
    const auto length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    if (length == 0 || length >= module.size()) { windows_error("Get the test executable path"); }
    const std::wstring path(module.data(), length);
    std::wstring command = L"\"" + path + L"\" ";
    command += role == TestChild::worker ? L"--internal-worker" : L"--internal-loss-controller";

    LaunchAttributes attributes(inherited ? 2u : 1u);
    attributes.add(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job));
    if (inherited) {
        attributes.add(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, inherited_count * sizeof(HANDLE));
        for (std::size_t i = 0; i < inherited_count; ++i) {
            command += L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(inherited[i]));
        }
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes.get();
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, inherited ? TRUE : FALSE,
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS,
                        nullptr, nullptr, &startup.StartupInfo, &info)) {
        windows_error("CreateProcessW with atomic test-job membership");
    }
    const Handle thread(info.hThread);
    return {Handle(info.hProcess), info.dwProcessId};
}

struct Focus {
    HWND window;
    DWORD thread;
    DWORD pid;
    LeaseClock::time_point time;

    bool same(const Focus& other) const noexcept
    {
        return window == other.window && thread == other.thread && pid == other.pid;
    }
};

struct WorkerReceipt {
    std::uintptr_t creation_handle;
    std::uint64_t creation;
    std::uint32_t pid;
    std::uint32_t reserved = 0;
};

std::optional<Focus> focus() noexcept
{
    const auto sampled = LeaseClock::now();
    const auto window = GetForegroundWindow();
    if (!window) { return std::nullopt; }
    DWORD pid = 0;
    DWORD current_pid = 0;
    const auto thread = GetWindowThreadProcessId(window, &pid);
    const auto current_thread = GetWindowThreadProcessId(window, &current_pid);
    if (!thread || !pid || window != GetForegroundWindow() || pid != current_pid || thread != current_thread) {
        return std::nullopt;
    }
    return Focus{window, thread, pid, sampled};
}

enum class Finish { stopped, already_exited, job_contained, unverified };

class OwnedWorker final : public PriorityBackend, public ExecutionBackend {
public:
    static std::unique_ptr<OwnedWorker> create()
    {
        auto job = test_job(1);
        const auto controller = inherited_controller();
        const auto ready = inherited_event();
        auto stop = inherited_event();
        std::array<HANDLE, 3> handles{controller.get(), ready.get(), stop.get()};
        auto child = launch(TestChild::worker, job.get(), handles.data(), handles.size());
        // The job already contains the worker even if this controller exits before the handshake.
        const std::array<HANDLE, 2> waits{child.process.get(), ready.get()};
        const auto state = WaitForMultipleObjects(static_cast<DWORD>(waits.size()), waits.data(), FALSE, 3000);
        if (state != WAIT_OBJECT_0 + 1) { throw std::runtime_error("Dedicated worker readiness was not verified"); }

        auto worker = std::unique_ptr<OwnedWorker>(new OwnedWorker(std::move(job), std::move(child), std::move(stop)));
        const auto identity = worker->read_identity();
        if (identity.status != ProbeStatus::available || identity.identity.pid != worker->created_pid_) {
            throw std::runtime_error("Dedicated worker identity or job membership could not be verified");
        }
        worker->identity_ = identity.identity;
        return worker;
    }

    ~OwnedWorker() override { finish(); }
    Identity identity() const noexcept { return identity_; }

    bool publish_observer_receipt(HANDLE pipe) const noexcept
    {
        const WorkerReceipt receipt{reinterpret_cast<std::uintptr_t>(process_.get()), identity_.creation, identity_.pid};
        DWORD bytes = 0;
        return WriteFile(pipe, &receipt, sizeof(receipt), &bytes, nullptr) && bytes == sizeof(receipt);
    }

    ExecutionPreflight preflight(const StableProcessIdentity& identity) noexcept override
    {
        const auto reading = inspect();
        if (reading.status != ProbeStatus::available ||
            reading.identity.pid != identity.pid ||
            reading.identity.creation != identity.creation_100ns) {
            return {reading.status == ProbeStatus::available,
                    reading.status == ProbeStatus::available &&
                    reading.identity.pid == identity.pid &&
                    reading.identity.creation == identity.creation_100ns,
                    false, static_cast<std::uint32_t>(
                        reading.priority == Priority::normal ? NORMAL_PRIORITY_CLASS :
                        reading.priority == Priority::below_normal ? BELOW_NORMAL_PRIORITY_CLASS : 0)};
        }
        return {true, true, reading.priority == Priority::normal ||
                reading.priority == Priority::below_normal,
                static_cast<std::uint32_t>(
                    reading.priority == Priority::normal ? NORMAL_PRIORITY_CLASS :
                    reading.priority == Priority::below_normal ? BELOW_NORMAL_PRIORITY_CLASS : 0)};
    }

    ExecutionBackendResult apply(std::uint32_t, std::uint32_t) noexcept override
    {
        const auto result = write_if(Priority::normal, Priority::below_normal);
        const auto reading = inspect();
        return {result.accepted, reading.priority == Priority::below_normal ?
                static_cast<std::uint32_t>(BELOW_NORMAL_PRIORITY_CLASS) :
                static_cast<std::uint32_t>(NORMAL_PRIORITY_CLASS), result.error};
    }

    ExecutionBackendResult readback() noexcept override
    {
        const auto reading = inspect();
        if (reading.status != ProbeStatus::available) {
            return {false, 0, reading.error};
        }
        return {true, reading.priority == Priority::below_normal ?
                static_cast<std::uint32_t>(BELOW_NORMAL_PRIORITY_CLASS) :
                reading.priority == Priority::normal ?
                static_cast<std::uint32_t>(NORMAL_PRIORITY_CLASS) : 0, 0};
    }

    ExecutionBackendResult restore(std::uint32_t, std::uint32_t) noexcept override
    {
        const auto result = write_if(Priority::below_normal, Priority::normal);
        const auto reading = inspect();
        return {result.accepted, reading.priority == Priority::normal ?
                static_cast<std::uint32_t>(NORMAL_PRIORITY_CLASS) :
                static_cast<std::uint32_t>(BELOW_NORMAL_PRIORITY_CLASS), result.error};
    }

    SafetyContext prepare_application() noexcept
    {
        initial_focus_ = focus();
        return safety(initial_focus_);
    }

    SafetyContext safety() const noexcept { return safety(focus()); }

    Probe inspect() noexcept override
    {
        auto reading = read_identity();
        if (reading.status != ProbeStatus::available) { return reading; }
        if (!(reading.identity == identity_)) { return {ProbeStatus::identity_mismatch, reading.identity, Priority::other, 0}; }
        const auto value = GetPriorityClass(process_.get());
        if (value == 0) { return {ProbeStatus::query_failed, identity_, Priority::other, GetLastError()}; }
        reading.priority = value == NORMAL_PRIORITY_CLASS ? Priority::normal :
                           value == BELOW_NORMAL_PRIORITY_CLASS ? Priority::below_normal : Priority::other;
        return reading;
    }

    WriteResult write_if(Priority expected, Priority replacement) noexcept override
    {
        const bool applying = expected == Priority::normal && replacement == Priority::below_normal;
        const bool restoring = expected == Priority::below_normal && replacement == Priority::normal;
        if (!applying && !restoring) { return {false, ERROR_INVALID_PARAMETER}; }
        const auto current = inspect();
        if (current.status != ProbeStatus::available || current.priority != expected) {
            return {false, current.error != 0 ? current.error : ERROR_INVALID_STATE};
        }
        if (applying) {
            const auto fresh = focus();
            if (!initial_focus_ || !fresh || !initial_focus_->same(*fresh) || fresh->pid == identity_.pid ||
                LeaseClock::now() - initial_focus_->time >= PriorityLease::maximum_foreground_age ||
                interrupted.load(std::memory_order_relaxed)) {
                return {false, ERROR_CANCELLED};
            }
        }
        // This handle was returned with our dedicated worker from launch(). Windows has no priority CAS.
        const auto desired = static_cast<DWORD>(applying ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
        if (!SetPriorityClass(process_.get(), desired)) { return {false, GetLastError()}; }
        return {true, 0};
    }

    bool exited(DWORD wait_ms) const noexcept { return WaitForSingleObject(process_.get(), wait_ms) == WAIT_OBJECT_0; }

    Finish finish() noexcept
    {
        if (!process_) { return Finish::already_exited; }
        auto result = Finish::already_exited;
        if (!exited(0)) {
            if (SetEvent(stop_.get()) && exited(1000)) {
                result = Finish::stopped;
            } else {
                job_.reset();
                result = exited(1500) ? Finish::job_contained : Finish::unverified;
            }
        }
        process_.reset();
        job_.reset();
        return result;
    }

private:
    OwnedWorker(Handle job, Child child, Handle stop) noexcept :
        job_(std::move(job)), process_(std::move(child.process)), stop_(std::move(stop)), created_pid_(child.pid) {}

    SafetyContext safety(const std::optional<Focus>& current) const noexcept
    {
        if (!initial_focus_ || !current) { return {true, std::nullopt, ForegroundCheck::unknown}; }
        return {true, current->time, current->pid != identity_.pid && initial_focus_->same(*current)
            ? ForegroundCheck::excluded : ForegroundCheck::protected_process};
    }

    Probe read_identity() const noexcept
    {
        const auto wait = WaitForSingleObject(process_.get(), 0);
        if (wait == WAIT_OBJECT_0) { return {ProbeStatus::exited, {}, Priority::other, 0}; }
        if (wait != WAIT_TIMEOUT) { return {ProbeStatus::query_failed, {}, Priority::other, GetLastError()}; }
        BOOL in_job = FALSE;
        if (!IsProcessInJob(process_.get(), job_.get(), &in_job)) {
            return {ProbeStatus::query_failed, {}, Priority::other, GetLastError()};
        }
        if (!in_job) { return {ProbeStatus::identity_mismatch, {}, Priority::other, 0}; }
        const auto pid = GetProcessId(process_.get());
        FILETIME created{}, ended{}, kernel{}, user{};
        if (!pid || !GetProcessTimes(process_.get(), &created, &ended, &kernel, &user)) {
            return {ProbeStatus::query_failed, {}, Priority::other, GetLastError()};
        }
        const auto ticks = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
        if (!ticks) { return {ProbeStatus::identity_mismatch, {}, Priority::other, 0}; }
        return {ProbeStatus::available, {pid, ticks}, Priority::other, 0};
    }

    Handle job_;
    Handle process_;
    Handle stop_;
    const DWORD created_pid_;
    Identity identity_;
    std::optional<Focus> initial_focus_;
};

static_assert(!std::is_constructible_v<OwnedWorker, HANDLE>);
static_assert(!std::is_constructible_v<OwnedWorker, DWORD>);

BOOL WINAPI interrupt_handler(DWORD signal)
{
    if (signal != CTRL_C_EVENT && signal != CTRL_BREAK_EVENT) { return FALSE; }
    interrupted.store(true, std::memory_order_relaxed);
    return TRUE;
}

class InterruptRegistration {
public:
    InterruptRegistration()
    {
        interrupted.store(false, std::memory_order_relaxed);
        if (!SetConsoleCtrlHandler(interrupt_handler, TRUE)) { windows_error("SetConsoleCtrlHandler for owned-worker test"); }
    }
    ~InterruptRegistration() { SetConsoleCtrlHandler(interrupt_handler, FALSE); }
};

bool standard_user()
{
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) { windows_error("Read the test controller token"); }
    const Handle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD bytes = 0;
    if (!GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &bytes)) {
        windows_error("Verify the test controller is unelevated");
    }
    return elevation.TokenIsElevated == 0;
}

void require_standard_user()
{
    if (!standard_user()) { throw std::runtime_error("Use a standard non-elevated PowerShell session"); }
}

HANDLE child_handle(std::string_view argument) noexcept
{
    std::uintptr_t value = 0;
    const auto end = argument.data() + argument.size();
    const auto parsed = std::from_chars(argument.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0) { return nullptr; }
    const auto handle = reinterpret_cast<HANDLE>(value);
    DWORD flags = 0;
    return GetHandleInformation(handle, &flags) && (flags & HANDLE_FLAG_INHERIT) != 0 ? handle : nullptr;
}

WorkerReceipt read_receipt(HANDLE pipe, HANDLE controller)
{
    const auto until = LeaseClock::now() + 4s;
    do {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) { windows_error("Read worker capability receipt"); }
        if (available >= sizeof(WorkerReceipt)) {
            WorkerReceipt receipt{};
            DWORD bytes = 0;
            if (!ReadFile(pipe, &receipt, sizeof(receipt), &bytes, nullptr) || bytes != sizeof(receipt)) {
                throw std::runtime_error("Incomplete worker observer receipt");
            }
            return receipt;
        }
        if (WaitForSingleObject(controller, 15) == WAIT_OBJECT_0) { break; }
    } while (LeaseClock::now() < until);
    throw std::runtime_error("Dedicated crash controller did not publish a worker receipt");
}

Handle duplicate_for_observation(HANDLE controller, WorkerReceipt receipt)
{
    HANDLE copy = nullptr;
    if (!receipt.creation_handle || !receipt.creation || !receipt.pid || receipt.reserved != 0 ||
        !DuplicateHandle(controller, reinterpret_cast<HANDLE>(receipt.creation_handle), GetCurrentProcess(), &copy,
                         SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0)) {
        throw std::runtime_error("Could not duplicate the owned worker's creation handle for observation");
    }
    Handle observed(copy);
    FILETIME created{}, ended{}, kernel{}, user{};
    if (GetProcessId(observed.get()) != receipt.pid || WaitForSingleObject(observed.get(), 0) != WAIT_TIMEOUT ||
        !GetProcessTimes(observed.get(), &created, &ended, &kernel, &user)) {
        throw std::runtime_error("Worker observer capability did not refer to the living owned process");
    }
    const auto ticks = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    if (ticks != receipt.creation) { throw std::runtime_error("Worker observer capability had a different creation time"); }
    return observed;
}

} // namespace

int run_worker_child(int argc, char* argv[])
{
    if (argc != 5) { return 2; }
    const auto controller = child_handle(argv[2]);
    const auto ready = child_handle(argv[3]);
    const auto stop = child_handle(argv[4]);
    if (!controller || !ready || !stop || controller == ready || controller == stop || ready == stop ||
        WaitForSingleObject(controller, 0) != WAIT_TIMEOUT || WaitForSingleObject(stop, 0) != WAIT_TIMEOUT ||
        GetConsoleWindow() || !SetEvent(ready)) { return 2; }
    const std::array<HANDLE, 2> handles{controller, stop};
    const auto result = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, worker_lifetime_ms);
    return result == WAIT_OBJECT_0 + 1 ? 0 : result == WAIT_OBJECT_0 ? 21 : result == WAIT_TIMEOUT ? 22 : 2;
}

int run_owned_worker_test()
{
    if (!standard_user()) {
        std::cout << "SKIP: owned-worker controller requires a standard non-elevated session\n";
        return 77;
    }
    const InterruptRegistration console;
    auto worker = OwnedWorker::create();
    const auto journal_path = std::filesystem::temp_directory_path() /
                              "corebalancer-owned-worker-phase4h.bin";
    std::error_code ignored;
    std::filesystem::remove(journal_path, ignored);
    ActionJournal journal(journal_path);
    LeaseExecutionController controller(1001, &journal);
    const auto now = std::chrono::steady_clock::now();
    worker->prepare_application();
    ExecutionRequest request;
    request.identity = {worker->identity().pid, worker->identity().creation};
    request.original_priority = static_cast<std::uint32_t>(NORMAL_PRIORITY_CLASS);
    request.intended_priority = static_cast<std::uint32_t>(BELOW_NORMAL_PRIORITY_CLASS);
    request.lease_duration = duration;
    const bool started = controller.execute(request, *worker, now);
    if (started) { controller.emergency_off(*worker); }
    const auto& result = controller.result();
    const auto finish = worker->finish();
    const auto stopped = finish == Finish::stopped || finish == Finish::already_exited;
    const char* original = started ? "NORMAL" : "UNVERIFIED";
    const char* applied = result.state == ExecutionActionState::restored_verified ||
                          result.state == ExecutionActionState::applied_verified
                          ? "BELOW_NORMAL" : "UNVERIFIED";
    const char* restored = result.state == ExecutionActionState::restored_verified ? "NORMAL" : "UNVERIFIED";
    std::cout << "COREBALANCER OWNED WORKER TEST\n  Ownership VERIFIED\n  Original priority "
              << original
              << "\n  Verified applied priority " << applied
              << "\n  Application write accepted " << (started ? "YES" : "NO")
              << "\n  Configured lease duration " << duration.count() << " seconds\n  Lease end state "
              << static_cast<int>(result.stop)
              << "\n  Verified restored priority " << restored
              << "\n  Controller state " << static_cast<int>(result.state)
              << "\n  Journal recovery records " << journal.reconcile().records.size();
    if (result.observed_priority != 0) { std::cout << " | observed priority " << result.observed_priority; }
    std::cout << "\n  Worker shutdown " << (stopped ? "exited" : finish == Finish::job_contained ? "contained by job" : "unverified")
              << "\n  External processes modified 0\n" << std::flush;
    const bool success = started &&
                         result.state == ExecutionActionState::restored_verified &&
                         result.stop == ExecutionStopCause::emergency_off &&
                         stopped;
    std::filesystem::remove(journal_path, ignored);
    return success ? 0 : 1;
}

int run_loss_controller_child(int argc, char* argv[])
{
    if (argc != 4) { return 2; }
    const auto pipe = child_handle(argv[2]);
    const auto release = child_handle(argv[3]);
    if (!pipe || !release || pipe == release || GetFileType(pipe) != FILE_TYPE_PIPE) { return 2; }
    require_standard_user();
    auto worker = OwnedWorker::create();
    if (!worker->publish_observer_receipt(pipe) || WaitForSingleObject(release, 2000) != WAIT_OBJECT_0 || worker->exited(0)) {
        return 1;
    }
    PriorityLease lease(*worker, worker->identity());
    const auto evidence = worker->prepare_application();
    const bool active = lease.start(LeaseClock::now(), duration, evidence);
    const auto& result = lease.result();
    const auto last = worker->inspect();
    if (last.status != ProbeStatus::available) { return 1; }
    if (!active) {
        const bool foreground_blocked = result.stop == StopCause::stale_foreground ||
            result.stop == StopCause::foreground_changed ||
            (result.failure == Failure::apply_write && result.error == ERROR_CANCELLED);
        if (result.application_accepted || !foreground_blocked || last.priority != Priority::normal) {
            return 1;
        }
    } else if (last.priority != Priority::below_normal) {
        return 1;
    }
    // Exercise kernel containment by exiting this dedicated controller without running its destructors.
    ExitProcess(active ? crash_after_apply : crash_without_apply);
}

int run_controller_loss_test()
{
    require_standard_user();
    const auto outer = test_job(2);
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE source = nullptr;
    HANDLE sink = nullptr;
    if (!CreatePipe(&source, &sink, &security, 0)) { windows_error("CreatePipe for the owned-worker receipt"); }
    const Handle read(source);
    Handle write(sink);
    if (!SetHandleInformation(read.get(), HANDLE_FLAG_INHERIT, 0)) { windows_error("Keep the receipt reader in the supervisor"); }
    const auto release = inherited_event();
    std::array<HANDLE, 2> handles{write.get(), release.get()};
    const auto controller = launch(TestChild::loss_controller, outer.get(), handles.data(), handles.size());
    write.reset();
    const auto receipt = read_receipt(read.get(), controller.process.get());
    const auto observed = duplicate_for_observation(controller.process.get(), receipt);
    if (!SetEvent(release.get()) || WaitForSingleObject(controller.process.get(), 3000) != WAIT_OBJECT_0) {
        throw std::runtime_error("Dedicated crash controller did not finish within its bound");
    }
    DWORD code = 0;
    if (!GetExitCodeProcess(controller.process.get(), &code) || (code != crash_after_apply && code != crash_without_apply)) {
        throw std::runtime_error("Dedicated crash controller did not acknowledge a living owned worker");
    }
    if (WaitForSingleObject(observed.get(), 2000) != WAIT_OBJECT_0) {
        throw std::runtime_error("Worker exit after controller loss could not be verified within two seconds");
    }
    std::cout << "Controller-loss containment VERIFIED | controller and exact worker have exited\n"
              << "Verified active lease at loss " << (code == crash_after_apply ? "YES" : "NO")
              << "\nPriority restoration not verified by a controller exit\nExternal processes modified 0\n" << std::flush;
    return 0;
}

} // namespace corebalancer::lease_test
