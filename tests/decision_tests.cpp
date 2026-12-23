#include "../src/analysis/pressure_analyzer.h"
#include "../src/cli/decision_report.h"
#include "../src/decision/decision_engine.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>

namespace {

using namespace corebalancer;
constexpr std::uint64_t mib = 1'048'576;
constexpr ProcessIdentity editor{101, 501};
constexpr ProcessIdentity worker{201, 601};
constexpr ProcessIdentity second_worker{202, 602};
std::uint64_t checks = 0;

void check(bool condition, const char* message)
{
    ++checks;
    if (!condition) { throw std::runtime_error(message); }
}

PressureTime at(double seconds) { return PressureTime{std::chrono::duration<double>{seconds}}; }

PressureResult pressure(double now, bool cpu = false, bool ram = false, bool commit = false,
                        bool paging = false, bool io = false)
{
    PressureResult result;
    result.time = at(now);
    result.storage_activity = io ? StorageActivity::observed : StorageActivity::quiet;
    result.low_ram_with_page_ins = ram && paging;
    const auto set = [&](Metric metric, double value) {
        auto& stats = result.metrics[index(metric)];
        stats.current = value;
        stats.windows.front().average = value;
        stats.windows.front().coverage = 1;
        stats.windows.front().valid_seconds = 10;
    };
    const auto assess = [&](Resource resource, bool active) {
        auto& value = result.resources[index(resource)];
        value.state = active ? State::high : State::normal;
        value.confidence = Confidence::high;
        value.continuous_seconds = 40;
        value.current_meets_elevated = value.current_meets_high = active;
        if (active) { value.continuous_thresholds.high = value.continuous_thresholds.elevated = 40; }
    };
    assess(Resource::cpu, cpu);
    assess(Resource::physical_memory, ram);
    assess(Resource::commit, commit);
    assess(Resource::paging, paging);
    set(Metric::cpu, cpu ? 95 : 15);
    set(Metric::available_percent, ram ? 5 : 55);
    set(Metric::available_mib, ram ? 200 : 2200);
    set(Metric::physical_total_mib, 4000);
    set(Metric::commit_percent, commit ? 95 : 60);
    set(Metric::committed_mib, commit ? 7600 : 4800);
    set(Metric::commit_limit_mib, 8000);
    set(Metric::paging_rate, paging ? 2048 : 0);
    set(Metric::pages_in, paging ? 2048 : 0);
    set(Metric::pages_out, paging ? 15 : 0);
    set(Metric::disk_queue, io ? 2 : 0);
    set(Metric::disk_read, io ? 20 * mib : 0);
    set(Metric::disk_write, 0);
    return result;
}

ProcessDecisionObservation row(ProcessIdentity id, double cpu)
{
    ProcessDecisionObservation r;
    r.identity = id;
    r.verified = true;
    r.ownership = Ownership::same_user_session;
    r.critical = false;
    r.role = ProcessRole::ordinary_background;
    r.association = Association::independent;
    r.priority = SchedulingClass::normal;
    r.simulation_opt_in = true;
    r.cpu_percent = cpu;
    r.cpu_seconds = 2;
    r.working_bytes = 850 * mib;
    r.private_bytes = 650 * mib;
    r.read_bytes_per_second = 2 * mib;
    r.write_bytes_per_second = 0;
    r.io_seconds = 2;
    return r;
}

DecisionProcessFrame desktop()
{
    DecisionProcessFrame frame;
    frame.foreground = {ForegroundStatus::verified, editor};
    frame.complete = true;
    frame.rows[0] = row(editor, 55);
    frame.rows[1] = row(worker, 22.4);
    frame.observed = frame.size = 2;
    return frame;
}

void cpu_series(DecisionEngine& engine, const DecisionProcessFrame& frame, int start, int end)
{
    for (int time = start; time <= end; time += 2) { engine.observe(pressure(time, true), &frame); }
}

bool has(const DecisionResult& result, DecisionKind kind)
{
    return std::any_of(result.recommendations.begin(), result.recommendations.begin() +
        static_cast<std::ptrdiff_t>(result.recommendation_count), [&](const auto& rec) { return rec.kind == kind; });
}

const Recommendation* top(const DecisionResult& result, Resource resource)
{
    for (std::size_t i = 0; i < result.recommendation_count; ++i) {
        if (result.recommendations[i].resource == resource) { return &result.recommendations[i]; }
    }
    return nullptr;
}

Protection protection(const DecisionResult& result, ProcessIdentity identity)
{
    for (std::size_t i = 0; i < result.assessed; ++i) {
        if (result.process_assessments[i].identity == identity) { return result.process_assessments[i].protection.status; }
    }
    return Protection::unknown;
}

void foreground_transitions()
{
    DecisionEngine engine;
    auto frame = desktop();
    cpu_series(engine, frame, 0, 52);
    check(engine.latest().foreground_settled && engine.latest().recommendation_count == 0,
          "A candidate was ranked before 80% of the full 30-second window");
    cpu_series(engine, frame, 54, 60);
    const auto& initial = engine.latest();
    check(protection(initial, editor) == Protection::protected_process && initial.foreground_decision == DecisionKind::protect_foreground,
          "Current foreground was not protected");
    const auto* rec = top(initial, Resource::cpu);
    check(rec && rec->identity == worker && rec->kind == DecisionKind::consider_below_normal_priority &&
          rec->suitability == Confidence::low && rec->risk == Risk::moderate && rec->owner_approval,
          "Sustained CPU-only scenario failed the explicit hypothetical policy");

    frame.foreground.identity = worker;
    cpu_series(engine, frame, 62, 62);
    check(engine.latest().recommendation_count == 0 && engine.latest().invalidated == 1 &&
          protection(engine.latest(), worker) == Protection::protected_process &&
          protection(engine.latest(), editor) == Protection::recent_foreground,
          "A new foreground process did not invalidate an existing recommendation immediately");
    frame.foreground = {ForegroundStatus::no_window, std::nullopt};
    const ProcessIdentity replacement{worker.pid, worker.creation_100ns + 1};
    frame.rows[1] = row(replacement, 22.4);
    cpu_series(engine, frame, 64, 64);
    check(!engine.latest().foreground_settled && engine.latest().foreground.status == ForegroundStatus::no_window &&
          protection(engine.latest(), replacement) != Protection::recent_foreground && engine.latest().recommendation_count == 0,
          "A reused foreground PID inherited protection by numeric PID alone or acquired a recommendation");
    frame.foreground = {ForegroundStatus::unverified, replacement};
    cpu_series(engine, frame, 66, 66);
    check(!engine.latest().foreground.identity && engine.latest().foreground.status == ForegroundStatus::unverified,
          "Inaccessible foreground metadata was treated as verified");
    frame.foreground = {ForegroundStatus::verified, replacement};
    cpu_series(engine, frame, 68, 68);
    check(protection(engine.latest(), replacement) == Protection::protected_process && !engine.latest().foreground_settled,
          "Verified replacement foreground did not start a fresh grace period");
    cpu_series(engine, frame, 70, 92);
    check(protection(engine.latest(), editor) == Protection::review_only, "Recent foreground did not expire at 30 seconds");

    DecisionEngine rapid;
    frame = desktop();
    for (int i = 0; i < 45; ++i) {
        frame.foreground.identity = ProcessIdentity{static_cast<std::uint32_t>(400 + i), 700};
        rapid.observe(pressure(i * 0.25, true), &frame);
        check(!rapid.latest().foreground_settled && rapid.latest().recommendation_count == 0,
              "Rapid foreground churn or recent-ring overflow permitted a decision");
    }
    frame.foreground.identity = editor;
    for (int i = 12; i <= 40; i += 2) { rapid.observe(pressure(i, true), &frame); }
    check(!rapid.latest().foreground_settled, "Foreground churn guard expired before the new grace period");
    rapid.observe(pressure(42, true), &frame);
    check(rapid.latest().foreground_settled, "Stable foreground was permanently blocked after churn");
    frame.complete = false;
    rapid.observe(pressure(44, true), &frame);
    check(!rapid.latest().complete_process_snapshot && !rapid.latest().foreground_settled && rapid.tracked_count() == 0,
          "Partial snapshot preserved verified foreground or candidate history");
}

void ranking_and_protection()
{
    DecisionEngine engine;
    auto frame = desktop();
    frame.rows[1] = row(second_worker, 22.4);
    frame.rows[2] = row(worker, 22.4);
    frame.rows[3] = row({203, 603}, 70);
    frame.rows[3].role = ProcessRole::protected_role;
    frame.rows[4] = row({204, 604}, 65);
    frame.rows[4].ownership = Ownership::unknown;
    frame.rows[5] = row({205, 605}, 72);
    frame.rows[5].association = Association::related;
    frame.rows[6] = row({206, 606}, 73);
    frame.rows[6].role = ProcessRole::unknown;
    frame.rows[6].association = Association::unknown;
    frame.rows[7] = row({207, 607}, 85);
    frame.rows[7].self = true;
    frame.rows[8] = row({208, 608}, 75);
    frame.rows[8].ownership = Ownership::other_user_or_session;
    frame.rows[9] = row({209, 609}, 74);
    frame.rows[9].critical.reset();
    frame.rows[10] = row({210, 610}, 74);
    frame.rows[10].verified = false;
    frame.observed = frame.size = 11;
    cpu_series(engine, frame, 0, 60);
    const auto& result = engine.latest();
    check(result.recommendation_count == 2 && result.recommendations[0].identity == worker &&
          result.recommendations[1].identity == second_worker &&
          result.recommendations[1].kind == DecisionKind::review_background_cpu,
          "Protection gates, tie ordering, or single hypothetical proposal failed");
    check(result.rejections[index(Rejection::self_or_protected)] == 3 &&
          result.rejections[index(Rejection::unknown_ownership)] == 1 &&
          result.rejections[index(Rejection::association_or_role_unknown)] == 1 &&
          result.rejections[index(Rejection::different_owner_or_session)] == 1 &&
          result.rejections[index(Rejection::unknown_critical_status)] == 1 &&
          result.rejections[index(Rejection::unknown_identity)] == 1,
          "Protection reasons did not account for excluded fixture rows");

    frame.rows[2].priority = SchedulingClass::lower;
    cpu_series(engine, frame, 62, 62);
    check(engine.latest().invalidated != 0 && !has(engine.latest(), DecisionKind::consider_below_normal_priority),
          "A changed scheduling class kept the prior hypothetical recommendation");
    // Isolate a low-priority process to ensure it can receive only a diagnostic review.
    DecisionEngine low;
    frame = desktop();
    frame.rows[1].priority = SchedulingClass::lower;
    cpu_series(low, frame, 0, 60);
    const auto* rec = top(low.latest(), Resource::cpu);
    check(rec && rec->kind == DecisionKind::review_background_cpu && rec->against_intervention == Rejection::existing_priority &&
          rec->eligibility == Eligibility::diagnostic_only, "Existing below-normal priority was proposed for another reduction");

    DecisionEngine replaced;
    frame = desktop();
    cpu_series(replaced, frame, 0, 60);
    const ProcessIdentity reused{worker.pid, worker.creation_100ns + 71};
    frame.rows[1] = row(reused, 22.4);
    cpu_series(replaced, frame, 62, 62);
    check(replaced.latest().invalidated == 1 && replaced.latest().recommendation_count == 0,
          "A terminated candidate or reused PID inherited a recommendation");
    cpu_series(replaced, frame, 64, 86);
    check(top(replaced.latest(), Resource::cpu) && top(replaced.latest(), Resource::cpu)->identity == reused,
          "A reused PID could not qualify from its own fresh evidence");
    frame.size = 1;
    cpu_series(replaced, frame, 88, 88);
    check(replaced.latest().invalidated == 1 && replaced.latest().recommendation_count == 0,
          "An absent process retained a recommendation");

    DecisionEngine identity_collision;
    frame = desktop();
    frame.rows[2] = row(reused, 22.4);
    frame.size = 3;
    cpu_series(identity_collision, frame, 0, 62);
    check(identity_collision.latest().recommendation_count == 0 &&
          identity_collision.latest().rejections[index(Rejection::unknown_identity)] == 2,
          "Two identities for one PID entered the same decision frame");
}

void independent_resource_rules()
{
    DecisionEngine engine;
    auto frame = desktop();
    frame.rows[1].cpu_percent = 2;
    frame.rows[1].simulation_opt_in = false;
    for (int time = 0; time <= 60; time += 2) { engine.observe(pressure(time), &frame); }
    check(engine.latest().workload[index(Workload::low_activity)] && engine.latest().recommendation_count == 0 &&
          engine.latest().resources[index(Resource::physical_memory)].kind == DecisionKind::no_action,
          "A large idle consumer alone produced a memory review");
    const auto& memory = engine.observe(pressure(62, false, true), &frame);
    const auto* mem = top(memory, Resource::physical_memory);
    check(mem && mem->kind == DecisionKind::review_memory_consumers && mem->evidence.working_mib == 850 &&
          mem->evidence.private_mib == 650 && mem->risk == Risk::low && !mem->owner_approval &&
          memory.resources[index(Resource::commit)].kind == DecisionKind::no_action,
          "Low RAM did not produce bounded review-only evidence independently of commit");
    const auto& committed = engine.observe(pressure(64, false, false, true), &frame);
    check(top(committed, Resource::commit) && committed.commit_headroom_mib == 400 &&
          committed.resources[index(Resource::physical_memory)].kind == DecisionKind::no_action,
          "Commit-only pressure was conflated with working set or headroom");
    DecisionEngine working_set_only;
    auto partial = frame;
    partial.rows[1].private_bytes.reset();
    for (int time = 0; time <= 60; time += 2) {
        working_set_only.observe(pressure(time, false, true, true), &partial);
    }
    const auto& partial_result = working_set_only.latest();
    const auto* partial_memory = top(partial_result, Resource::physical_memory);
    check(partial_memory && partial_memory->evidence.working_mib == 850 &&
          !partial_memory->evidence.private_mib && !top(partial_result, Resource::commit),
          "Unavailable private commit suppressed independent working-set evidence");
    const auto& page_healthy = engine.observe(pressure(66, false, false, false, true), &frame);
    check(page_healthy.resources[index(Resource::paging)].kind == DecisionKind::investigate_paging_cause &&
          page_healthy.resources[index(Resource::paging)].reason == DecisionReason::paging_cause_unknown &&
          !top(page_healthy, Resource::paging), "Paging with healthy RAM assigned unsupported process cause");
    const auto& page_low_ram = engine.observe(pressure(68, false, true, false, true), &frame);
    check(page_low_ram.resources[index(Resource::paging)].reason == DecisionReason::paging_with_low_ram &&
          page_low_ram.workload[index(Workload::mixed_pressure)], "Low RAM and paging lost their independent relationship");
    const auto& io = engine.observe(pressure(70, false, false, false, false, true), &frame);
    const auto* io_review = top(io, Resource::storage);
    check(io_review && io_review->eligibility == Eligibility::diagnostic_only &&
          io_review->measurement == Confidence::insufficient && io_review->evidence.read_bytes_per_second == 2 * mib &&
          io.resources[index(Resource::storage)].reason == DecisionReason::storage_activity_only,
          "Process transfer observations implied measured disk contention or a scheduling intervention");

    DecisionEngine mixed;
    frame = desktop();
    for (int time = 0; time <= 60; time += 2) { mixed.observe(pressure(time, true, true, true, true), &frame); }
    check(mixed.latest().workload[index(Workload::mixed_pressure)] &&
          has(mixed.latest(), DecisionKind::review_background_cpu) &&
          has(mixed.latest(), DecisionKind::review_memory_consumers) &&
          has(mixed.latest(), DecisionKind::review_commit_consumers) &&
          !has(mixed.latest(), DecisionKind::consider_below_normal_priority), "Mixed pressure permitted a scheduling intervention");

    DecisionEngine system;
    const auto& without_processes = system.observe(pressure(0, true, false, true));
    check(!without_processes.processes_enabled && without_processes.recommendation_count == 0 &&
          without_processes.resources[index(Resource::cpu)].kind == DecisionKind::review_background_cpu &&
          without_processes.resources[index(Resource::commit)].kind == DecisionKind::review_commit_consumers,
          "System decisions depended on foreground or process consent");
    auto missing = pressure(2, true, true);
    missing.metrics[index(Metric::cpu)].current.reset();
    missing.resources[index(Resource::physical_memory)].current_meets_elevated = false;
    system.observe(missing);
    check(system.latest().resources[index(Resource::cpu)].kind == DecisionKind::insufficient_evidence &&
          system.latest().resources[index(Resource::physical_memory)].reason == DecisionReason::pressure_disagrees &&
          system.latest().workload[index(Workload::insufficient_data)], "Missing readings or a stale latch implied current pressure");
}

void evidence_and_expiration()
{
    DecisionEngine engine;
    auto frame = desktop();
    frame.rows[1].cpu_percent = 2;
    cpu_series(engine, frame, 0, 54);
    frame.rows[1].cpu_percent = 85;
    cpu_series(engine, frame, 56, 56);
    check(engine.latest().recommendation_count == 0, "A single CPU spike qualified");
    frame.rows[1].cpu_percent = 22.4;
    frame.rows[1].cpu_seconds.reset();
    cpu_series(engine, frame, 58, 86);
    check(engine.latest().recommendation_count == 0, "Missing rate support increased contributor confidence");
    frame.rows[1].cpu_seconds = 2;
    frame.rows[1].cpu_percent = 98;
    cpu_series(engine, frame, 88, 116);
    check(engine.latest().recommendation_count == 0, "Process CPU contradicting total CPU qualified");
    frame.rows[1].cpu_percent = 22.4;
    cpu_series(engine, frame, 118, 144);
    const auto* established = top(engine.latest(), Resource::cpu);
    check(established != nullptr, "Fresh sustained contribution never qualified");
    const auto id = established->id;
    cpu_series(engine, frame, 146, 148);
    check(top(engine.latest(), Resource::cpu)->id == id && engine.latest().invalidated == 0,
          "Identical qualifying observations produced new IDs or invalidations");
    auto recovering = pressure(150, true);
    recovering.resources[index(Resource::cpu)].state = State::recovering;
    engine.observe(recovering, &frame);
    check(engine.latest().invalidated == 1 && engine.latest().recommendation_count == 0 &&
          engine.latest().resources[index(Resource::cpu)].kind == DecisionKind::recovery_in_progress,
          "Recovery did not retire the active recommendation");
    cpu_series(engine, frame, 152, 160);
    check(engine.latest().recommendation_count == 0 && engine.latest().rejections[index(Rejection::cooldown)] != 0,
          "Cooldown did not deduplicate a reappearing decision");
    cpu_series(engine, frame, 162, 162);
    check(top(engine.latest(), Resource::cpu) && top(engine.latest(), Resource::cpu)->id != id,
          "Cooldown did not expire or resurrected an expired ID");
    engine.observe(pressure(162, true), &frame);
    check(engine.latest().history_status == HistoryStatus::invalid_clock && engine.latest().invalidated == 1 &&
          engine.latest().recommendation_count == 0 && engine.tracked_count() == 0,
          "Duplicate timestamps retained a potentially stale decision");
    engine.observe(pressure(164, true), &frame);
    engine.observe(pressure(163, true), &frame);
    check(engine.latest().history_status == HistoryStatus::invalid_clock && !engine.latest().time,
          "Non-monotonic decision time was retained");
    engine.observe(pressure(std::numeric_limits<double>::infinity(), true), &frame);
    check(engine.latest().history_status == HistoryStatus::invalid_clock, "Non-finite time passed the decision gate");

    DecisionEngine delayed;
    cpu_series(delayed, frame, 0, 60);
    delayed.observe(pressure(62, true), &frame, at(68));
    check(delayed.latest().history_status == HistoryStatus::stale_frame && delayed.latest().invalidated == 1 &&
          delayed.latest().recommendation_count == 0 && delayed.tracked_count() == 0,
          "A frame that expired during Windows collection refreshed a decision");

    DecisionConfig config;
    config.recommendation_ttl_seconds = 3;
    DecisionEngine expiring(config);
    cpu_series(expiring, frame, 0, 60);
    const auto* before = top(expiring.latest(), Resource::cpu);
    check(before && before->expires == at(63), "Recommendation had the wrong expiry");
    frame.rows[1].cpu_seconds = 4;
    cpu_series(expiring, frame, 64, 64);
    check(expiring.latest().invalidated == 1 && expiring.latest().recommendation_count == 0 &&
          expiring.latest().rejections[index(Rejection::cooldown)] != 0, "An expired recommendation was renewed as the same observation");
    cpu_series(expiring, frame, 84, 84);
    check(expiring.latest().history_status == HistoryStatus::gap && !expiring.latest().foreground_settled &&
          expiring.latest().recommendation_count == 0, "Long sampling gap failed to reset foreground and process evidence");
    DecisionEngine restart;
    check(!restart.latest().time && restart.latest().recommendation_count == 0 && restart.tracked_count() == 0,
          "A newly constructed engine inherited prior decision state");

    config.minimum_cpu_share = 2;
    bool invalid = false;
    try { DecisionEngine bad(config); } catch (const std::invalid_argument&) { invalid = true; }
    check(invalid, "Invalid policy thresholds were accepted");
}

void real_pressure_contract()
{
    PressureAnalyzer analyzer;
    DecisionEngine engine;
    SystemSample sample;
    sample.interval_seconds = 2;
    sample.cpu_percent = 92;
    sample.physical_available_bytes = 2200 * mib;
    sample.physical_total_bytes = 4000 * mib;
    sample.committed_bytes = 2600 * mib;
    sample.commit_limit_bytes = 8000 * mib;
    sample.pages_input_per_second = 1;
    sample.pages_output_per_second = 0;
    sample.page_reads_per_second = 1;
    sample.page_writes_per_second = 0;
    sample.disk_queue_length = 0;
    sample.disk_read_bytes_per_second = 0;
    sample.disk_write_bytes_per_second = 0;
    auto frame = desktop();
    for (int time = 0; time <= 60; time += 2) { engine.observe(analyzer.observe(at(time), sample), &frame); }
    check(analyzer.latest().resources[index(Resource::cpu)].current_meets_high &&
          has(engine.latest(), DecisionKind::consider_below_normal_priority), "Phase 2 data did not flow through the real decision contract");
    sample.cpu_percent = 74;
    const auto& newer = analyzer.observe(at(62), sample);
    engine.observe(newer, &frame);
    check(newer.resources[index(Resource::cpu)].severity == Severity::high &&
          !newer.resources[index(Resource::cpu)].current_meets_elevated && engine.latest().invalidated == 1 &&
          engine.latest().resources[index(Resource::cpu)].reason == DecisionReason::pressure_disagrees,
          "A still-latched Phase 2 state survived contradictory current CPU evidence");
}

auto evidence_values(const ProcessEvidenceSummary& value)
{
    return std::tie(value.average, value.seconds, value.coverage, value.observations, value.cpu_busy_share, value.working_mib,
                    value.private_mib, value.working_change_mib, value.read_bytes_per_second, value.write_bytes_per_second);
}

bool equal(const DecisionResult& a, const DecisionResult& b)
{
    if (std::tie(a.time, a.workload, a.history_status, a.foreground_settled, a.foreground_seconds,
                 a.rejections, a.recommendation_count, a.invalidated, a.foreground.identity) !=
        std::tie(b.time, b.workload, b.history_status, b.foreground_settled, b.foreground_seconds,
                 b.rejections, b.recommendation_count, b.invalidated, b.foreground.identity)) { return false; }
    for (std::size_t i = 0; i < a.resources.size(); ++i) {
        const auto& x = a.resources[i];
        const auto& y = b.resources[i];
        if (std::tie(x.kind, x.reason, x.current, x.state, x.measurement, x.evidence_seconds, x.coverage) !=
            std::tie(y.kind, y.reason, y.current, y.state, y.measurement, y.evidence_seconds, y.coverage)) { return false; }
    }
    for (std::size_t i = 0; i < a.recommendation_count; ++i) {
        const auto& x = a.recommendations[i];
        const auto& y = b.recommendations[i];
        if (!(x.identity == y.identity) || evidence_values(x.evidence) != evidence_values(y.evidence) ||
            std::tie(x.id, x.kind, x.resource, x.protection, x.measurement, x.attribution, x.suitability, x.risk,
                     x.eligibility, x.expires, x.owner_approval, x.against_intervention) !=
            std::tie(y.id, y.kind, y.resource, y.protection, y.measurement, y.attribution, y.suitability, y.risk,
                     y.eligibility, y.expires, y.owner_approval, y.against_intervention)) { return false; }
    }
    return true;
}

void randomized_safety()
{
    constexpr int observations = 100'000;
    const DecisionConfig config;
    DecisionEngine first(config);
    DecisionEngine replay(config);
    std::mt19937 rng(0xDEC12026u);
    auto frame = desktop();
    double time = 0;
    std::size_t hypothetical = 0;
    std::size_t invalidated = 0;
    for (int i = 0; i < observations; ++i) {
        const auto draw = rng();
        const auto mode = i / 160 % 6;
        const double elapsed = i % 947 == 0 ? 11 : 1 + static_cast<double>(draw % 5) / 2;
        time += elapsed;
        frame.foreground = {ForegroundStatus::verified, editor};
        frame.rows[1].verified = draw % 197 != 1;
        frame.rows[1].ownership = draw % 199 == 2 ? Ownership::unknown : Ownership::same_user_session;
        frame.rows[1].role = draw % 211 == 3 ? ProcessRole::protected_role : ProcessRole::ordinary_background;
        frame.rows[1].association = draw % 223 == 4 ? Association::related : Association::independent;
        frame.rows[1].priority = draw % 227 == 5 ? SchedulingClass::lower : SchedulingClass::normal;
        frame.rows[1].cpu_seconds = frame.rows[1].io_seconds = elapsed;
        frame.rows[1].cpu_percent = draw % 229 == 6 ? std::optional<double>{} : std::optional<double>{22.4};
        if (i % 257 == 0) { frame.foreground = {ForegroundStatus::unverified, std::nullopt}; }
        if (i % 587 == 0) { frame.foreground.identity = frame.rows[1].identity; }
        if (i % 743 == 0) { ++frame.rows[1].identity.creation_100ns; }

        auto sample = pressure(time, mode == 1 || mode == 4, mode == 2 || mode == 4, mode == 3,
                               mode == 4 || mode == 5, mode == 5);
        if (draw % 239 == 8) { sample.metrics[index(Metric::cpu)].current.reset(); }
        if (draw % 241 == 9) { sample.metrics[index(Metric::available_percent)].current.reset(); }
        const auto& a = first.observe(sample, &frame);
        const auto& b = replay.observe(sample, &frame);
        check(equal(a, b), "Fixed-seed decision replay diverged");
        check(first.tracked_count() <= decision_cohort_size && first.retired_count() <= retirement_capacity &&
              a.recommendation_count <= recommendation_capacity, "Bounded history or recommendation limits exceeded");
        check(sample.metrics[index(Metric::cpu)].current ||
              (a.resources[index(Resource::cpu)].kind == DecisionKind::insufficient_evidence && !top(a, Resource::cpu)),
              "Missing CPU data created a recommendation or escalated confidence");
        check(i % 743 != 0 || a.recommendation_count == 0, "PID reuse inherited old process evidence");
        invalidated += a.invalidated;
        std::size_t hypothetical_now = 0;
        for (std::size_t j = 0; j < a.recommendation_count; ++j) {
            const auto& r = a.recommendations[j];
            const auto& source = frame.rows[1];
            check(r.identity == source.identity && source.verified && source.ownership == Ownership::same_user_session &&
                  source.role == ProcessRole::ordinary_background && source.association == Association::independent &&
                  frame.foreground.status == ForegroundStatus::verified && frame.foreground.identity == editor &&
                  r.expires > at(time) && r.evidence.coverage >= config.minimum_coverage &&
                  r.evidence.seconds >= config.minimum_contribution_seconds,
                  "Independent candidate safety checks failed");
            if (r.kind == DecisionKind::consider_below_normal_priority) {
                ++hypothetical_now;
                check(mode == 1 && source.simulation_opt_in && source.priority == SchedulingClass::normal &&
                      r.suitability == Confidence::low && r.owner_approval && a.foreground_settled,
                      "Independent scheduling suitability oracle rejected a proposal");
            }
        }
        check(hypothetical_now <= 1, "Several overlapping hypothetical interventions were emitted");
        hypothetical += hypothetical_now;
    }
    check(hypothetical > 0 && invalidated > 0, "Random workload never exercised proposal or invalidation paths");
    std::cout << "  " << observations << " observations per decision engine with independent protection and suitability checks\n";
}

} // namespace

void run_decision_tests()
{
    checks = 0;
    const std::pair<std::string_view, void(*)()> suites[] = {
        {"foreground protection and rapid switching", foreground_transitions},
        {"candidate ranking, ownership, identity and protection", ranking_and_protection},
        {"independent CPU, RAM, commit, paging and storage policies", independent_resource_rules},
        {"evidence, recovery, cooldown and expiration", evidence_and_expiration},
        {"Phase 2 pressure contract and stale-latch rejection", real_pressure_contract},
        {"high-volume decision safety with independent checks", randomized_safety}
    };
    for (const auto& suite : suites) {
        const auto before = checks;
        std::cout << "RUN  " << suite.first << '\n' << std::flush;
        suite.second();
        std::cout << "PASS " << suite.first << " (" << checks - before << " assertions)\n";
    }
    std::cout << checks << " decision assertions passed across " << std::size(suites) << " suites\n" << std::flush;
}

void print_decision_example()
{
    DecisionEngine engine;
    const auto frame = desktop();
    cpu_series(engine, frame, 0, 64);
    std::cout << "Synthetic decision fixture\n";
    print_decisions(std::cout, engine.latest());
}
