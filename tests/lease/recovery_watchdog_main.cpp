#include "../../src/execution/action_journal.h"
#include "../../src/execution/recovery_watchdog.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>

namespace {

using Clock = std::chrono::steady_clock;
constexpr DWORD max_watch_ms = 30000;
constexpr DWORD max_lock_wait_ms = 1000;

class Handle {
public:
    explicit Handle(HANDLE value = nullptr) noexcept : value_(value) {}
    ~Handle() { if (value_) { CloseHandle(value_); } }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept
    {
        if (this != &other) {
            if (value_) { CloseHandle(value_); }
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    HANDLE get() const noexcept { return value_; }
    explicit operator bool() const noexcept { return value_ && value_ != INVALID_HANDLE_VALUE; }
private:
    HANDLE value_;
};

[[noreturn]] void fail(const char* message, DWORD error = GetLastError())
{
    std::cerr << "watchdog failure: " << message << " | win32=" << error << '\n' << std::flush;
    ExitProcess(2);
}

std::uint64_t number(const wchar_t* text)
{
    wchar_t* end = nullptr;
    if (!text) { fail("invalid numeric capability argument", ERROR_INVALID_PARAMETER); }
    const auto value = _wcstoui64(text, &end, 10);
    if (end == text || *end != L'\0') { fail("invalid numeric capability argument", ERROR_INVALID_PARAMETER); }
    return value;
}

std::uint64_t process_creation(HANDLE process, DWORD expected_pid)
{
    if (GetProcessId(process) != expected_pid || WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
        fail("worker handle is not the expected living process", ERROR_INVALID_HANDLE);
    }
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) { fail("query worker creation time"); }
    return (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

std::uint64_t unix_ms()
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

std::uint64_t journal_hash(const std::filesystem::path& path)
{
    std::uint64_t hash = 14695981039346656037ull;
    for (const wchar_t ch : path.wstring()) { hash = (hash ^ static_cast<std::uint64_t>(ch)) * 1099511628211ull; }
    return hash;
}

class OwnedWorkerBackend final : public corebalancer::ExecutionBackend {
public:
    OwnedWorkerBackend(HANDLE worker, HANDLE job, DWORD pid, std::uint64_t creation) noexcept
        : worker_(worker), job_(job), pid_(pid), creation_(creation)
    {}

    corebalancer::ExecutionPreflight preflight(
        const corebalancer::StableProcessIdentity& expected) noexcept override
    {
        if (expected.pid != pid_ || expected.creation_100ns != creation_) {
            return {false, false, false, 0};
        }
        BOOL in_job = FALSE;
        if (WaitForSingleObject(worker_, 0) != WAIT_TIMEOUT ||
            !IsProcessInJob(worker_, job_, &in_job) || !in_job) {
            return {false, false, false, 0};
        }
        FILETIME created{}, exited{}, kernel{}, user{};
        if (GetProcessId(worker_) != pid_ ||
            !GetProcessTimes(worker_, &created, &exited, &kernel, &user)) {
            return {false, false, false, 0};
        }
        const auto actual_creation =
            (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
        if (actual_creation != creation_) { return {true, false, false, 0}; }
        const DWORD priority = GetPriorityClass(worker_);
        if (priority == 0) { return {false, true, false, 0}; }
        return {true, true,
                priority == NORMAL_PRIORITY_CLASS || priority == BELOW_NORMAL_PRIORITY_CLASS,
                priority};
    }

    corebalancer::ExecutionBackendResult apply(std::uint32_t, std::uint32_t) noexcept override
    {
        return {false, 0, ERROR_ACCESS_DENIED};
    }

    corebalancer::ExecutionBackendResult readback() noexcept override
    {
        const auto check = preflight({pid_, creation_});
        if (!check.available || !check.identity_match) { return {false, 0, ERROR_INVALID_HANDLE}; }
        return {true, check.observed_priority, 0};
    }

    corebalancer::ExecutionBackendResult restore(std::uint32_t intended,
                                                 std::uint32_t original) noexcept override
    {
        const auto before = preflight({pid_, creation_});
        if (!before.available || !before.identity_match) {
            return {false, before.observed_priority, ERROR_INVALID_HANDLE};
        }
        if (before.observed_priority != intended) {
            return {false, before.observed_priority, ERROR_INVALID_STATE};
        }
        if (!SetPriorityClass(worker_, original)) {
            return {false, GetPriorityClass(worker_), GetLastError()};
        }
        const auto verified = readback();
        if (verified.accepted && verified.observed_priority == original) {
            restore_tick_ms_ = GetTickCount64();
        }
        return verified;
    }

    ULONGLONG restore_tick_ms() const noexcept { return restore_tick_ms_; }

private:
    HANDLE worker_;
    HANDLE job_;
    DWORD pid_;
    std::uint64_t creation_;
    ULONGLONG restore_tick_ms_ = 0;
};

Handle recovery_lock(const std::filesystem::path& path)
{
    wchar_t name[96]{};
    swprintf_s(name, L"Local\\CoreBalancer.TestRecovery.%016llx",
               static_cast<unsigned long long>(journal_hash(path)));
    Handle mutex(CreateMutexW(nullptr, FALSE, name));
    if (!mutex) { fail("create recovery ownership mutex"); }
    const auto wait = WaitForSingleObject(mutex.get(), max_lock_wait_ms);
    if (wait == WAIT_TIMEOUT) {
        std::cout << "RECOVERY_OWNER duplicate-prevented\n" << std::flush;
        ExitProcess(3);
    }
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) { fail("acquire bounded recovery ownership"); }
    return mutex;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc != 9 || wcscmp(argv[1], L"--owned-test") != 0) {
        std::cerr << "test-only watchdog: invalid invocation\n";
        return 2;
    }

    const HANDLE ready = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(number(argv[2])));
    const HANDLE controller = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(number(argv[3])));
    const HANDLE worker = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(number(argv[4])));
    const HANDLE job = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(number(argv[5])));
    const auto pid64 = number(argv[6]);
    const auto creation = number(argv[7]);
    if (!ready || !controller || !worker || !job || pid64 == 0 || pid64 > MAXDWORD || creation == 0 ||
        ready == controller || ready == worker || ready == job ||
        controller == worker || controller == job || worker == job) {
        fail("invalid inherited capability set", ERROR_INVALID_PARAMETER);
    }
    DWORD flags = 0;
    if (!GetHandleInformation(ready, &flags) || !GetHandleInformation(controller, &flags) ||
        !GetHandleInformation(worker, &flags) ||
        !GetHandleInformation(job, &flags)) {
        fail("watchdog did not receive all inherited handles", ERROR_INVALID_HANDLE);
    }

    BOOL in_job = FALSE;
    if (!IsProcessInJob(worker, job, &in_job) || !in_job) { fail("worker is not in its dedicated test job"); }
    if (process_creation(worker, static_cast<DWORD>(pid64)) != creation) {
        fail("worker PID/creation-time identity mismatch", ERROR_INVALID_HANDLE);
    }
    const auto controller_id = static_cast<std::uint64_t>(GetProcessId(controller));
    if (controller_id == 0 || WaitForSingleObject(controller, 0) == WAIT_FAILED) {
        fail("controller synchronization handle is invalid", ERROR_INVALID_HANDLE);
    }

    const std::filesystem::path journal_path(argv[8]);
    corebalancer::ActionJournal journal(journal_path);
    const auto started = Clock::now();
    bool controller_lost = false;
    std::uint64_t lease_expiry = 0;
    ULONGLONG last_liveness_poll_tick = GetTickCount64();
    ULONGLONG controller_detected_tick = 0;
    ULONGLONG detection_latency_ms = 0;

    if (!SetEvent(ready)) { fail("signal watchdog readiness"); }
    std::cout << "WATCHDOG_READY pid=" << GetCurrentProcessId()
              << " worker_pid=" << pid64 << " identity=verified job=verified\n" << std::flush;

    while (Clock::now() - started < std::chrono::milliseconds(max_watch_ms)) {
        const auto snapshot = journal.reconcile();
        bool found = false;
        for (const auto& record : snapshot.records) {
            if (record.controller_id == controller_id && record.pid == pid64 &&
                record.creation_100ns == creation) {
                found = true;
                lease_expiry = record.expires_unix_ms;
            }
        }
        const auto controller_state = WaitForSingleObject(controller, 0);
        if (controller_state == WAIT_OBJECT_0) {
            controller_lost = true;
            controller_detected_tick = GetTickCount64();
            detection_latency_ms = controller_detected_tick - last_liveness_poll_tick;
            break;
        }
        if (controller_state != WAIT_TIMEOUT) { fail("controller liveness query failed"); }
        if (found && lease_expiry != 0 && unix_ms() >= lease_expiry) { break; }
        const DWORD wait_ms = found && lease_expiry > unix_ms()
            ? static_cast<DWORD>(std::min<std::uint64_t>(100, lease_expiry - unix_ms()))
            : 50;
        const auto wait = WaitForSingleObject(controller, std::max<DWORD>(1, wait_ms));
        if (wait == WAIT_OBJECT_0) {
            controller_lost = true;
            controller_detected_tick = GetTickCount64();
            detection_latency_ms = controller_detected_tick - last_liveness_poll_tick;
            break;
        }
        if (wait != WAIT_TIMEOUT) { fail("bounded controller wait failed"); }
        last_liveness_poll_tick = GetTickCount64();
    }
    if (!controller_lost && (lease_expiry == 0 || unix_ms() < lease_expiry)) {
        fail("controller did not exit and the lease did not expire before watchdog timeout", WAIT_TIMEOUT);
    }
    if (!controller_lost) { controller_detected_tick = GetTickCount64(); }
    std::cout << "CONTROLLER_LIVENESS " << (controller_lost ? "lost" : "lease-expired")
              << " detection_latency_ms=" << detection_latency_ms
              << " tick_ms=" << controller_detected_tick << '\n' << std::flush;

    auto owner = recovery_lock(journal_path);
    const auto recovery_started_tick = GetTickCount64();
    auto recovered = journal.reconcile();
    const auto find_latest = [&recovered, controller_id, pid64, creation]() {
        const corebalancer::ActionJournalRecord* found = nullptr;
        for (const auto& record : recovered.records) {
            if (record.controller_id == controller_id && record.pid == pid64 &&
                record.creation_100ns == creation && (!found || record.sequence > found->sequence)) {
                found = &record;
            }
        }
        return found;
    };
    const corebalancer::ActionJournalRecord* latest = find_latest();
    if (!latest) {
        std::cout << "JOURNAL unresolved: no matching durable action intent\n" << std::flush;
        return 4;
    }
    if (latest->state == corebalancer::ActionJournalState::restored_verified ||
        latest->state == corebalancer::ActionJournalState::cancelled) {
        std::cout << "JOURNAL terminal=" << static_cast<int>(latest->state) << " unchanged\n" << std::flush;
        return 0;
    }
    if (latest->state == corebalancer::ActionJournalState::invalidated ||
        latest->state == corebalancer::ActionJournalState::unresolved ||
        latest->state == corebalancer::ActionJournalState::terminal_failure ||
        latest->state == corebalancer::ActionJournalState::rejected) {
        std::cout << "JOURNAL terminal=" << static_cast<int>(latest->state) << " no-mutation\n" << std::flush;
        return 5;
    }

    if (latest->state == corebalancer::ActionJournalState::prepared) {
        const DWORD current = GetPriorityClass(worker);
        if (current == 0 || WaitForSingleObject(worker, 0) != WAIT_TIMEOUT ||
            process_creation(worker, static_cast<DWORD>(pid64)) != creation) {
            auto unresolved = *latest;
            unresolved.sequence = recovered.next_sequence;
            unresolved.updated_unix_ms = unix_ms();
            unresolved.observed_priority = current;
            unresolved.state = corebalancer::ActionJournalState::unresolved;
            if (!journal.append(unresolved)) { fail("persist unresolved pre-mutation exit"); }
            std::cout << "JOURNAL unresolved: worker exited with unconfirmed intent\n" << std::flush;
            return 6;
        }
        auto prepared = *latest;
        prepared.sequence = recovered.next_sequence;
        prepared.updated_unix_ms = unix_ms();
        prepared.observed_priority = current;
        if (current == prepared.original_priority) {
            prepared.state = corebalancer::ActionJournalState::cancelled;
            if (!journal.append(prepared)) { fail("persist pre-mutation cancellation"); }
            std::cout << "JOURNAL terminal=cancelled priority=unchanged\n" << std::flush;
            return 0;
        }
        if (current != prepared.intended_priority) {
            prepared.state = corebalancer::ActionJournalState::invalidated;
            if (!journal.append(prepared)) { fail("persist ambiguous external priority change"); }
            std::cout << "JOURNAL terminal=invalidated priority=" << current << " no-mutation\n" << std::flush;
            return 7;
        }
        prepared.state = corebalancer::ActionJournalState::ambiguous_application;
        if (!journal.append(prepared)) { fail("persist ambiguous application state"); }
        recovered = journal.reconcile();
        latest = find_latest();
        if (!latest) { fail("re-read ambiguous action record", ERROR_INVALID_DATA); }
    }

    const DWORD priority_before_recovery = GetPriorityClass(worker);
    OwnedWorkerBackend backend(worker, job, static_cast<DWORD>(pid64), creation);
    corebalancer::RecoveryWatchdog recovery_watchdog(
        static_cast<std::uint64_t>(GetCurrentProcessId()), controller_id);
    const auto recovery_result = recovery_watchdog.reconcile(journal, backend, false);
    recovered = journal.reconcile();
    latest = find_latest();
    if (!latest) { fail("read watchdog terminal journal state", ERROR_INVALID_DATA); }
    const auto terminal_tick = GetTickCount64();
    if (WaitForSingleObject(worker, 0) == WAIT_OBJECT_0) {
        std::cout << "JOURNAL terminal=" << static_cast<int>(latest->state)
                  << " worker-exited unresolved=" << recovery_result.unresolved_actions + 1 << '\n'
                  << std::flush;
        return 6;
    }
    const DWORD priority_after_recovery = GetPriorityClass(worker);
    const auto priority_restore_tick = backend.restore_tick_ms();
    if (controller_detected_tick != 0 && priority_restore_tick != 0) {
        std::cout << "RECOVERY_TIMING detection_ms=" << detection_latency_ms
                  << " initiation_ms=" << recovery_started_tick - controller_detected_tick
                  << " priority_restoration_ms=" << priority_restore_tick - controller_detected_tick
                  << " journal_terminal_ms=" << terminal_tick - controller_detected_tick
                  << " terminal_after_priority_ms=" << terminal_tick - priority_restore_tick
                  << " end_to_end_ms=" << terminal_tick - controller_detected_tick << '\n';
    }
    std::cout << "PRIORITY before=" << priority_before_recovery
              << " after=" << priority_after_recovery
              << "\nJOURNAL terminal=" << static_cast<int>(latest->state) << '\n'
              << "RECOVERY " << (latest->state == corebalancer::ActionJournalState::restored_verified
                                      ? "restored-verified"
                                      : latest->state == corebalancer::ActionJournalState::invalidated
                                          ? "invalidated-no-mutation" : "unresolved") << '\n' << std::flush;
    if (latest->state == corebalancer::ActionJournalState::restored_verified ||
        latest->state == corebalancer::ActionJournalState::cancelled) { return 0; }
    if (latest->state == corebalancer::ActionJournalState::invalidated) { return 7; }
    return 10;
}
