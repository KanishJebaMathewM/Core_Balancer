#include "../src/execution/action_journal.h"
#include "../src/execution/execution_controller.h"
#include "../src/execution/executor_policy.h"
#include "../src/execution/recovery_watchdog.h"
#include "../src/analysis/intervention_evaluation.h"
#include "../src/monitoring/responsiveness_probe.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
#include <windows.h>

namespace {

using namespace corebalancer;
using namespace std::chrono_literals;
std::uint64_t checks = 0;

void check(bool condition, const char* message)
{
    ++checks;
    if (!condition) { throw std::runtime_error(message); }
}

PressureTime time_at(std::int64_t seconds)
{
    return PressureTime{std::chrono::duration<double>{seconds}};
}

void journal_tests()
{
    const auto path = std::filesystem::temp_directory_path() /
                      "corebalancer-phase4-journal-test.bin";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    ActionJournal journal(path, 4);
    ActionJournalRecord record;
    record.sequence = 1;
    record.action_id = 100;
    record.controller_id = 200;
    record.lease_id = 300;
    record.created_unix_ms = 1000;
    record.expires_unix_ms = 6000;
    record.pid = 42;
    record.creation_100ns = 1234;
    record.original_priority = 32;
    record.intended_priority = 16384;
    record.state = ActionJournalState::prepared;
    check(journal.append(record), "Journal did not persist a prepared action");
    record.sequence = 2;
    record.state = ActionJournalState::applied_verified;
    check(journal.append(record), "Journal did not persist an applied transition");

    const auto recovered = journal.recover();
    check(recovered.records.size() == 2 && recovered.next_sequence == 3 &&
          recovered.records.back().state == ActionJournalState::applied_verified &&
          recovered.corrupted_tail_records == 0, "Journal recovery lost or misinterpreted records");
    const auto reconciled = journal.reconcile();
    check(reconciled.rollback_action_ids.size() == 1 &&
          reconciled.rollback_action_ids.front() == 100 &&
          reconciled.unresolved_action_ids.empty(),
          "Startup reconciliation did not identify an applied action for rollback");
    check(!journal.append(record),
          "Duplicate replay record was accepted");
    check(journal.compact(), "Journal compaction failed");
    check(journal.recover().records.size() == 2,
          "Compaction dropped valid recovered records");

    std::ofstream corrupt(path, std::ios::binary | std::ios::app);
    corrupt.write("partial", 7);
    corrupt.close();
    const auto partial = journal.recover();
    check(partial.records.size() == 2 && partial.corrupted_tail_records == 1,
          "Interrupted journal write was not reported as a corrupted tail");

    check(!journal.compact(), "Compaction accepted a corrupted journal tail");
    check(journal.recover().records.size() == 2,
          "Corrupted-tail detection dropped valid recovered prefix");
    std::filesystem::remove(path, ignored);

    const auto invalid_path = std::filesystem::temp_directory_path() /
                              "corebalancer-phase4-invalid-journal.bin";
    std::filesystem::remove(invalid_path, ignored);
    ActionJournal invalid(invalid_path, 16);
    ActionJournalRecord invalid_record;
    invalid_record.action_id = 501;
    invalid_record.controller_id = 502;
    invalid_record.lease_id = 503;
    invalid_record.sequence = 1;
    invalid_record.state = ActionJournalState::prepared;
    check(invalid.append(invalid_record),
          "Initial prepared state was rejected");
    invalid_record.sequence = 2;
    invalid_record.state = ActionJournalState::restored_verified;
    check(!invalid.append(invalid_record),
          "Invalid prepared-to-restored transition was accepted");
    invalid_record.state = ActionJournalState::applied_verified;
    check(invalid.append(invalid_record),
          "Valid prepared-to-applied transition was rejected");
    std::filesystem::remove(invalid_path, ignored);

    const auto concurrent_path = std::filesystem::temp_directory_path() /
                                 "corebalancer-phase4-concurrent-journal.bin";
    std::filesystem::remove(concurrent_path, ignored);
    ActionJournal concurrent(concurrent_path, 64);
    std::vector<std::thread> writers;
    std::vector<unsigned char> successes(8, 0);
    for (std::size_t i = 0; i < successes.size(); ++i) {
        writers.emplace_back([&, i] {
            for (int attempt = 0; attempt < 32; ++attempt) {
                ActionJournalRecord writer_record;
                writer_record.action_id = 1000 + static_cast<std::uint64_t>(i);
                writer_record.controller_id = 2000;
                writer_record.lease_id = 3000 + static_cast<std::uint64_t>(i);
                writer_record.sequence = concurrent.reconcile().next_sequence;
                writer_record.state = ActionJournalState::prepared;
                if (concurrent.append(writer_record)) {
                    successes[i] = true;
                    break;
                }
            }
        });
    }
    for (auto& writer : writers) { writer.join(); }
    check(concurrent.recover().records.size() == successes.size(),
          "Concurrent journal writers lost or duplicated records");
    for (const bool success : successes) {
        check(success, "A concurrent journal writer never obtained a unique sequence");
    }
    std::filesystem::remove(concurrent_path, ignored);
}

class FakeExecutionBackend final : public ExecutionBackend {
public:
    bool available = true;
    bool identity_match = true;
    bool eligible = true;
    bool fail_apply = false;
    bool fail_readback = false;
    bool fail_restore = false;
    bool external_change = false;
    std::uint32_t priority = 32;

    ExecutionPreflight preflight(const StableProcessIdentity&) noexcept override
    {
        return {available, identity_match && available, eligible && identity_match,
                priority};
    }

    ExecutionBackendResult apply(std::uint32_t, std::uint32_t intended) noexcept override
    {
        if (fail_apply) { return {false, priority, 91}; }
        priority = intended;
        return {true, priority, 0};
    }

    ExecutionBackendResult readback() noexcept override
    {
        if (fail_readback) { return {false, priority, 92}; }
        if (external_change) { priority = 99; return {true, 99, 0}; }
        return {true, priority, 0};
    }

    ExecutionBackendResult restore(std::uint32_t, std::uint32_t original) noexcept override
    {
        if (fail_restore) { return {false, priority, 93}; }
        priority = original;
        return {true, priority, 0};
    }
};

void execution_controller_tests()
{
    const auto now = std::chrono::steady_clock::time_point{};
    ExecutionRequest request;
    request.identity = {42, 1234};
    request.original_priority = 32;
    request.intended_priority = 16384;
    request.lease_duration = 5s;

    FakeExecutionBackend backend;
    LeaseExecutionController lease(77, nullptr);
    check(lease.execute(request, backend, now) &&
          lease.result().state == ExecutionActionState::applied_verified &&
          backend.priority == request.intended_priority,
          "Fake execution controller did not apply and verify a lease");
    lease.emergency_off(backend);
    check(lease.emergency_off_latched() &&
          lease.result().state == ExecutionActionState::restored_verified &&
          lease.result().stop == ExecutionStopCause::emergency_off &&
          backend.priority == request.original_priority,
          "Emergency OFF did not conditionally restore the fake lease");
    lease.emergency_off(backend);
    check(backend.priority == request.original_priority,
          "Repeated emergency OFF rewrote priority");

    FakeExecutionBackend external;
    LeaseExecutionController changed(78, nullptr);
    changed.execute(request, external, now);
    external.external_change = true;
    changed.tick(now + 1s, external, true, true);
    check(changed.result().state == ExecutionActionState::invalidated,
          "External priority change did not invalidate the lease");
    check(changed.result().stop == ExecutionStopCause::external_change,
          "External priority change had the wrong stop cause");
    check(external.priority == 99,
          "External priority change was not preserved");

    FakeExecutionBackend expired;
    LeaseExecutionController lease_expired(79, nullptr);
    lease_expired.execute(request, expired, now);
    lease_expired.tick(now + 6s, expired, true, true);
    check(lease_expired.result().state == ExecutionActionState::restored_verified &&
          lease_expired.result().stop == ExecutionStopCause::lease_expired,
          "Lease expiry did not restore fake priority");

    FakeExecutionBackend failed_restore;
    LeaseExecutionController unresolved(80, nullptr);
    unresolved.execute(request, failed_restore, now);
    failed_restore.fail_restore = true;
    unresolved.emergency_off(failed_restore);
    check(unresolved.result().state == ExecutionActionState::terminal_failure &&
          unresolved.result().stop == ExecutionStopCause::write_failed,
          "Failed fake rollback was not reported");

    FakeExecutionBackend ambiguous;
    LeaseExecutionController ambiguous_lease(81, nullptr);
    ambiguous.fail_readback = true;
    check(!ambiguous_lease.execute(request, ambiguous, now) &&
          ambiguous_lease.result().state == ExecutionActionState::ambiguous_application &&
          ambiguous_lease.result().stop == ExecutionStopCause::verification_failed,
          "Apply/readback failure was not classified as ambiguous");

    FakeExecutionBackend identity_loss;
    LeaseExecutionController identity_lease(82, nullptr);
    identity_lease.execute(request, identity_loss, now);
    identity_loss.identity_match = false;
    identity_loss.available = false;
    identity_lease.tick(now + 1s, identity_loss, true, true);
    check(identity_lease.result().state == ExecutionActionState::unresolved &&
          identity_lease.result().stop == ExecutionStopCause::process_exited,
          "Lost process identity was not classified unresolved");

    FakeExecutionBackend off_backend;
    LeaseExecutionController off_lease(83, nullptr);
    off_lease.execute(request, off_backend, now);
    off_lease.tick(now + 1s, off_backend, false, true);
    check(off_lease.result().state == ExecutionActionState::restored_verified &&
          off_lease.result().stop == ExecutionStopCause::monitoring_off,
          "Monitoring OFF did not restore the fake lease");

    FakeExecutionBackend stale_backend;
    LeaseExecutionController stale_lease(84, nullptr);
    stale_lease.execute(request, stale_backend, now);
    stale_lease.tick(now + 1s, stale_backend, true, false);
    check(stale_lease.result().state == ExecutionActionState::restored_verified &&
          stale_lease.result().stop == ExecutionStopCause::stale_evidence,
          "Stale evidence did not restore the fake lease");

    const auto path = std::filesystem::temp_directory_path() /
                      "corebalancer-controller-journal-clock-test.bin";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    ActionJournal journal(path);
    FakeExecutionBackend persisted_backend;
    LeaseExecutionController persisted(85, &journal);
    check(persisted.execute(request, persisted_backend, now),
          "Journal-backed execution failed before clock validation");
    const auto records = journal.reconcile().records;
    const auto wall_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    check(records.size() == 2 && records.front().created_unix_ms <= wall_ms &&
          records.front().expires_unix_ms >= wall_ms + 4000 &&
          records.front().expires_unix_ms <= wall_ms + 6000,
          "Persisted lease expiry did not use Unix wall-clock milliseconds");
    persisted.emergency_off(persisted_backend);
    std::filesystem::remove(path, ignored);
}

void recovery_watchdog_tests()
{
    const auto path = std::filesystem::temp_directory_path() /
                      "corebalancer-phase4-watchdog-test.bin";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    ActionJournal journal(path, 16);
    ActionJournalRecord prepared;
    prepared.sequence = 1;
    prepared.action_id = 900;
    prepared.controller_id = 901;
    prepared.lease_id = 902;
    prepared.created_unix_ms = 1000;
    prepared.updated_unix_ms = 1000;
    prepared.expires_unix_ms = 6000;
    prepared.pid = 42;
    prepared.creation_100ns = 1234;
    prepared.original_priority = 32;
    prepared.intended_priority = 16384;
    prepared.state = ActionJournalState::prepared;
    check(journal.append(prepared), "Watchdog test could not persist prepared intent");
    prepared.sequence = 2;
    prepared.updated_unix_ms = 2000;
    prepared.state = ActionJournalState::applied_verified;
    check(journal.append(prepared), "Watchdog test could not persist applied state");

    FakeExecutionBackend backend;
    backend.priority = 16384;
    RecoveryWatchdog watchdog(903, 901);
    const auto lost = watchdog.reconcile(journal, backend, false);
    check(lost.state == RecoveryWatchdogState::reconciled &&
          lost.reconciled_actions == 1 &&
          backend.priority == 32,
          "Controller-loss watchdog did not restore and reconcile the applied intent");

    const auto duplicate = watchdog.reconcile(journal, backend, false);
    check(duplicate.reconciled_actions == 0 &&
          backend.priority == 32,
          "Duplicate watchdog recovery rewrote a terminal action");

    RecoveryWatchdog emergency(904, 901);
    emergency.emergency_off();
    check(emergency.emergency_off_latched(),
          "Watchdog emergency OFF was not latched");
    std::filesystem::remove(path, ignored);
}

void actual_crash_transition_tests()
{
    std::array<wchar_t, 32768> module{};
    const auto length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    check(length != 0, "Crash-transition test could not resolve the test executable");
    const std::wstring executable(module.data(), length);

    for (int stage = 0; stage <= 7; ++stage) {
        const auto path = std::filesystem::temp_directory_path() /
            ("corebalancer-crash-stage-" + std::to_string(stage) + ".bin");
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::wstring command = L"\"" + executable + L"\" --internal-crash-stage " +
                               std::to_wstring(stage) + L" \"" + path.wstring() + L"\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        check(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process),
              "Crash-transition child did not start");
        CloseHandle(process.hThread);
        check(WaitForSingleObject(process.hProcess, 5000) == WAIT_OBJECT_0,
              "Crash-transition child did not terminate within bound");
        DWORD exit_code = 0;
        check(GetExitCodeProcess(process.hProcess, &exit_code),
              "Crash-transition child exit code was unavailable");
        CloseHandle(process.hProcess);
        check(exit_code == static_cast<DWORD>(100 + stage),
              "Crash-transition child terminated at an unexpected stage");

        ActionJournal journal(path);
        const auto recovery = journal.recover();
        if (stage == 0) {
            check(recovery.records.empty(),
                  "Crash before intent left a durable transition");
        } else {
            check(!recovery.records.empty(),
                  "Crash transition did not leave a recoverable journal prefix");
        }
        if (stage == 7) {
            check(!journal.compact(),
                  "Interrupted compaction did not leave a safely rejected state");
            const auto temp = path.wstring() + L".compact.tmp";
            std::filesystem::remove(std::filesystem::path(temp), ignored);
        }
        std::filesystem::remove(path, ignored);
    }
}

void process_identity_tests()
{
#ifdef _WIN32
    const auto pid = static_cast<std::uint32_t>(GetCurrentProcessId());
    auto handle = StableProcessHandle::open(pid);
    check(handle.valid(), "Stable process handle did not open the current process");
    const auto probe = handle.inspect();
    check(probe.status == ProcessIdentityStatus::available &&
          probe.identity.pid == pid &&
          probe.identity.creation_100ns != 0,
          "Stable process identity did not verify creation time");
    const auto mismatched = handle.inspect_expected(probe.identity.creation_100ns + 1);
    check(mismatched.status == ProcessIdentityStatus::identity_mismatch,
          "Stable process identity did not detect a creation-time mismatch");
    auto missing = StableProcessHandle::open(0);
    check(!missing.valid(), "Stable process identity accepted PID zero");
#else
    check(true, "Non-Windows identity test is intentionally unavailable");
#endif
}

void intervention_evaluation_tests()
{
    InterventionEvaluationInput beneficial;
    beneficial.baseline_samples = 100;
    beneficial.intervention_samples = 100;
    beneficial.post_restore_samples = 100;
    beneficial.baseline.latency_p95_ms = 20.0;
    beneficial.baseline.deadline_misses = 5.0;
    beneficial.baseline.background_throughput = 100.0;
    beneficial.intervention.latency_p95_ms = 14.0;
    beneficial.intervention.deadline_misses = 2.0;
    beneficial.intervention.background_throughput = 99.0;
    beneficial.intervention.cpu_overhead_percent = 0.5;
    beneficial.post_restore.latency_p95_ms = 20.0;
    beneficial.post_restore.background_throughput = 100.0;
    check(evaluate_intervention(beneficial).outcome ==
          InterventionEvaluationOutcome::beneficial,
          "Deterministic beneficial evaluation was not detected");

    InterventionEvaluationInput insufficient = beneficial;
    insufficient.intervention_samples = 2;
    check(evaluate_intervention(insufficient).outcome ==
          InterventionEvaluationOutcome::insufficient_evidence,
          "Insufficient evidence was classified as a decision");

    InterventionEvaluationInput harmful = beneficial;
    harmful.intervention.latency_p95_ms = 30.0;
    harmful.intervention.deadline_misses = 8.0;
    harmful.intervention.background_throughput = 80.0;
    check(evaluate_intervention(harmful).outcome ==
          InterventionEvaluationOutcome::harmful,
          "Regression was not classified as harmful");

    InterventionEvaluationInput throughput_cost = beneficial;
    throughput_cost.intervention.background_throughput = 90.0;
    check(evaluate_intervention(throughput_cost).outcome ==
          InterventionEvaluationOutcome::harmful,
          "Latency improvement hid a material background throughput loss");

    InterventionEvaluationInput overhead = beneficial;
    overhead.intervention.cpu_overhead_percent = 2.5;
    check(evaluate_intervention(overhead).outcome ==
          InterventionEvaluationOutcome::harmful,
          "Latency improvement hid excessive monitoring overhead");

    InterventionEvaluationInput neutral = beneficial;
    neutral.intervention.latency_p95_ms = 19.8;
    neutral.intervention.deadline_misses = 5.0;
    neutral.intervention.background_throughput = 100.0;
    check(evaluate_intervention(neutral).outcome ==
          InterventionEvaluationOutcome::neutral,
          "A non-meaningful latency change was not neutral");

    InterventionEvaluationInput conflicting = beneficial;
    conflicting.intervention.latency_p95_ms = 18.0;
    conflicting.intervention.deadline_misses = 7.0;
    check(evaluate_intervention(conflicting).outcome ==
          InterventionEvaluationOutcome::harmful,
          "Conflicting deadline and latency metrics were not classified as harmful");

    InterventionEvaluationInput missing = beneficial;
    missing.post_restore_samples = 0;
    check(evaluate_intervention(missing).outcome ==
          InterventionEvaluationOutcome::insufficient_evidence,
          "Missing restoration observations were treated as sufficient evidence");

    InterventionEvaluationInput invalid = beneficial;
    invalid.baseline.latency_p95_ms = 0.0;
    check(evaluate_intervention(invalid).outcome ==
          InterventionEvaluationOutcome::inconclusive,
          "A zero latency baseline was evaluated");

    InterventionEvaluationInput restored_regression = beneficial;
    restored_regression.post_restore.latency_p95_ms = 22.0;
    check(evaluate_intervention(restored_regression).outcome ==
          InterventionEvaluationOutcome::harmful,
          "Post-restoration latency regression was ignored");

    ResponsivenessProbe probe(128, 15.0);
    for (double latency : {10.0, 11.0, 12.0, 16.0, 20.0}) {
        probe.record(latency);
    }
    const auto summary = probe.summary();
    check(summary.samples == 5 && summary.p50_ms == 12.0 &&
          summary.p95_ms == 20.0 && summary.maximum_ms == 20.0 &&
          summary.deadline_miss_rate > 0.39,
          "Synthetic responsiveness probe percentiles or miss rate were incorrect");
}

void policy_tests()
{
    ExecutorPolicyConfig config;
    config.mode = ExecutionMode::dry_run;
    config.max_actions = 2;
    config.lease_duration = 5s;
    config.cooldown_duration = 30s;
    config.allowlist[0] = {42, 1234};
    config.allowlist_size = 1;
    ExecutorPolicy dry_run(config);
    DecisionResult decision;
    ProcessDecisionObservation process;
    process.verified = true;
    process.identity = {42, 1234};
    const auto dry = dry_run.evaluate(decision, &process, time_at(10));
    check(dry.decision == ExecutionDecision::skip &&
          dry.rejection == ExecutionRejection::active_execution_not_authorized,
          "Dry-run policy did not block active execution");

    config.mode = ExecutionMode::active_authorized;
    ExecutorPolicy active(config);
    const auto unallowlisted = active.evaluate(decision, nullptr, time_at(10));
    check(unallowlisted.rejection == ExecutionRejection::process_not_verified,
          "Missing process evidence was authorized");

    decision.history_status = HistoryStatus::continuous;
    decision.resources[index(Resource::cpu)].measurement = Confidence::high;
    decision.resources[index(Resource::cpu)].coverage = 1.0;
    decision.resources[index(Resource::cpu)].evidence_seconds = 31;
    decision.resources[index(Resource::cpu)].kind = DecisionKind::review_background_cpu;
    process.ownership = Ownership::same_user_session;
    process.role = ProcessRole::ordinary_background;
    process.association = Association::independent;
    process.priority = SchedulingClass::normal;
    process.critical = false;

    const auto allowed = active.evaluate(decision, &process, time_at(10));
    check(allowed.decision == ExecutionDecision::allow &&
          allowed.identity == process.identity &&
          allowed.lease_duration == 5s, "Eligible sustained process evidence was not authorized");
    const auto reused_identity = process;
    ProcessDecisionObservation reused;
    reused = reused_identity;
    reused.identity.creation_100ns = 9999;
    const auto reused_result = active.evaluate(decision, &reused, time_at(10));
    check(reused_result.rejection == ExecutionRejection::process_not_allowlisted,
          "A reused PID with a different creation time bypassed the allowlist");

    active.record_action(time_at(10));
    const auto cooled = active.evaluate(decision, &process, time_at(20));
    check(cooled.decision == ExecutionDecision::reject &&
          cooled.rejection == ExecutionRejection::cooldown,
          "Cooldown allowed a repeated priority change");

    active.record_action(time_at(40));
    const auto limited = active.evaluate(decision, &process, time_at(100));
    check(limited.decision == ExecutionDecision::reject &&
          limited.rejection == ExecutionRejection::action_limit_reached,
          "Action limit did not prevent repeated mutations");
}

} // namespace

void run_phase4_tests()
{
    journal_tests();
    execution_controller_tests();
    recovery_watchdog_tests();
    actual_crash_transition_tests();
    process_identity_tests();
    intervention_evaluation_tests();
    policy_tests();
    std::cout << checks << " Phase 4B infrastructure assertions passed across 3 suites\n" << std::flush;
}
