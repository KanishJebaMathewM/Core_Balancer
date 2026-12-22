#include "../src/analysis/pressure_analyzer.h"
#include "../src/cli/decision_report.h"
#include "../src/cli/pressure_report.h"
#include "../src/decision/decision_engine.h"
#include "../src/monitoring/diagnostics.h"
#include "../src/monitoring/sampling_deadline.h"

#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>

namespace {

using namespace corebalancer;
using namespace std::chrono_literals;
std::uint64_t checks = 0;

void check(bool condition, const char* message)
{
    ++checks;
    if (!condition) { throw std::runtime_error(message); }
}

PressureTime at(double value)
{
    return PressureTime{std::chrono::duration<double>{value}};
}

SystemSample sample(double cpu, double interval = 2)
{
    SystemSample result;
    result.interval_seconds = interval;
    result.cpu_percent = cpu;
    result.physical_total_bytes = 4'000'000'000;
    result.physical_available_bytes = 2'000'000'000;
    result.commit_limit_bytes = 8'000'000'000;
    result.committed_bytes = 4'000'000'000;
    result.pages_input_per_second = result.pages_output_per_second = 0;
    result.page_reads_per_second = result.page_writes_per_second = 0;
    result.disk_queue_length = result.disk_read_bytes_per_second = result.disk_write_bytes_per_second = 0;
    return result;
}

void delayed_cycles()
{
    const SamplingDeadline::Clock::time_point start{};
    SamplingDeadline scheduler(start, 2s);
    check(scheduler.next() == start + 2s, "First deadline was not tied to the original anchor");
    check(scheduler.complete(start + 2200ms) == 0 && scheduler.next() == start + 4s,
          "A small overrun moved the original cadence");
    check(scheduler.complete(start + 11200ms) == 3 && scheduler.next() == start + 12s,
          "Delayed console output caused drift or catch-up instead of skipped slots");
    check(scheduler.complete(start + 14s) == 0 && scheduler.next() == start + 14s,
          "An exactly due slot was treated as missed");
    check(scheduler.complete(start + 18500ms) == 2 && scheduler.next() == start + 20s,
          "Repeated long observations moved the anchor");

    MonitoringDiagnostics diagnostics;
    for (std::size_t i = 1; i <= 150; ++i) {
        CycleTiming timing;
        timing.add(TimingStage::output, i == 1 ? 1000 : static_cast<double>(i));
        if (i % 2 == 0) {
            timing.add(TimingStage::process_queries, 1.5);
            timing.add(TimingStage::process_queries, 2.5);
        }
        timing.add(TimingStage::pdh, std::numeric_limits<double>::quiet_NaN());
        diagnostics.observe(timing, i % 5 == 0 ? 2 : 0, i == 150);
    }
    const auto output = diagnostics.summary(TimingStage::output);
    const auto queries = diagnostics.summary(TimingStage::process_queries);
    check(output.measured == 150 && output.retained == 128 && output.median == 86.5 &&
          output.p95 == 144 && output.maximum == 1000, "Rolling percentiles lost lifetime maximum or sample order");
    check(queries.measured == 75 && queries.median == 4 && diagnostics.summary(TimingStage::pdh).measured == 0,
          "Optional or repeated stage measurements contaminated coverage");
    check(diagnostics.cycles() == 150 && diagnostics.missed() == 60 && diagnostics.late_wakes() == 1 &&
          diagnostics.schedule_coverage() == 150.0 / 210, "Missed-deadline accounting was inconsistent");
    std::ostringstream summary;
    print_diagnostics(summary, diagnostics);
    check(summary.str().find("missed deadlines 60") != std::string::npos &&
          summary.str().find("coverage 50.000%") != std::string::npos,
          "Timing summary omitted stage coverage or missed deadlines");
}

void gaps_and_presentation()
{
    PressureAnalyzer analyzer;
    DecisionEngine engine;
    for (int i = 0; i <= 12; i += 2) {
        engine.observe(analyzer.observe(at(i), sample(20)));
    }
    check(analyzer.latest().diagnostics.health == MonitoringHealth::healthy, "Valid fresh evidence did not become healthy");
    const auto& spike = analyzer.observe(at(14), sample(99));
    engine.observe(spike);
    std::ostringstream pressure_text;
    std::ostringstream decision_text;
    print_pressure(pressure_text, spike);
    print_decisions(decision_text, engine.latest());
    check(spike.resources[index(Resource::cpu)].state == State::normal &&
          pressure_text.str().find("CPU utilization  PENDING_HIGH") != std::string::npos &&
          pressure_text.str().find("action evidence insufficient") != std::string::npos &&
          decision_text.str().find("CPU  CONTINUE_OBSERVING") != std::string::npos,
          "Severe instantaneous CPU was presented as healthy or received actionable semantics");
    check(engine.latest().recommendation_count == 0, "A single severe reading generated a recommendation");

    double time = 14;
    for (const double gap : {9.0, 16.0, 12.0, 15.0, 9.5, 14.0, 10.0, 11.0, 13.0, 16.0}) {
        const auto before = time;
        time += gap;
        const auto& interrupted = analyzer.observe(at(time), sample(95, gap));
        const auto& decision = engine.observe(interrupted);
        const auto& prior = interrupted.diagnostics.before_last_gap[index(Resource::cpu)];
        check(interrupted.input_status == InputStatus::observation_gap &&
              interrupted.diagnostics.health == MonitoringHealth::stale && prior && prior->time == at(before) &&
              !interrupted.metrics[index(Metric::cpu)].latest_valid && analyzer.history_size() == 1 &&
              decision.history_status == HistoryStatus::gap && decision.recommendation_count == 0,
              "A gap lost diagnostic context or reused it as valid pressure or decision evidence");
        time += 2;
        const auto& recovery = analyzer.observe(at(time), sample(93));
        engine.observe(recovery);
        check(recovery.diagnostics.health == MonitoringHealth::recovering &&
              recovery.resources[index(Resource::cpu)].continuous_seconds == 2 &&
              pending_severity(recovery.resources[index(Resource::cpu)]) == Severity::high,
              "A new continuous epoch did not start at its own valid observation");
    }
    const auto& bounded = analyzer.latest().diagnostics;
    check(bounded.gap_count == 10 && bounded.next_gap == 2 && bounded.gaps[1] &&
          (bounded.gaps[1]->after - bounded.gaps[1]->before).count() == 16,
          "Diagnostic gap history did not wrap at its fixed bound");
    const auto& invalid = analyzer.observe(at(time - 1), sample(85));
    check(invalid.diagnostics.health == MonitoringHealth::stale && invalid.diagnostics.gap_count == 0 &&
          !invalid.diagnostics.last_valid[index(Resource::cpu)], "Backward time retained incompatible diagnostic ages");

    PressureAnalyzer boundary;
    boundary.observe(at(0), sample(20));
    check(boundary.observe(at(8), sample(20, 8)).input_status == InputStatus::accepted,
          "An exact eight-second elapsed interval was mistaken for a greater observation gap");
    boundary.observe(at(9), sample(20, 1));
    const auto& old = boundary.observe(at(320), sample(20, 311));
    check(!old.diagnostics.before_last_gap[index(Resource::cpu)], "Expired readings remained available as diagnostic context");
}

void foreground_after_gap()
{
    PressureAnalyzer analyzer;
    DecisionEngine engine;
    const ProcessIdentity first{41, 1001};
    const ProcessIdentity next{42, 1002};
    DecisionProcessFrame frame;
    frame.complete = true;
    frame.size = 2;
    frame.rows[0].identity = first;
    frame.rows[1].identity = next;
    for (auto& row : frame.rows) {
        row.verified = true;
        row.critical = false;
        row.ownership = Ownership::same_user_session;
        row.role = ProcessRole::ordinary_background;
        row.association = Association::independent;
        row.priority = SchedulingClass::normal;
        row.simulation_opt_in = true;
        row.cpu_percent = 25;
        row.cpu_seconds = 2;
    }
    frame.foreground = {ForegroundStatus::verified, first};
    for (int i = 0; i <= 60; i += 2) {
        engine.observe(analyzer.observe(at(i), sample(94)), &frame);
    }
    check(engine.latest().recommendation_count == 1, "Positive scenario never accumulated a decision to invalidate");
    frame.foreground = {ForegroundStatus::verified, next};
    const auto& result = engine.observe(analyzer.observe(at(73), sample(94, 13)), &frame);
    check(result.invalidated == 1 && result.recommendation_count == 0 && !result.foreground_settled &&
          result.process_assessments[0].protection.status == Protection::recent_foreground &&
          result.process_assessments[1].protection.status == Protection::protected_process,
          "Forward gap transferred action evidence or removed recent foreground protection");
    frame.rows[0].identity.creation_100ns += 1;
    const auto& reused = engine.observe(analyzer.observe(at(75), sample(94)), &frame);
    check(reused.recommendation_count == 0 &&
          reused.process_assessments[0].protection.status != Protection::recent_foreground,
          "PID reuse transferred departed foreground identity or recommendation evidence");
}

void high_volume_schedule()
{
    std::mt19937 rng(0x3'500'057u);
    const SamplingDeadline::Clock::time_point start{};
    SamplingDeadline scheduler(start, 2s);
    MonitoringDiagnostics stats;
    std::int64_t expected = 2000;
    std::uint64_t total_missed = 0;
    for (std::uint64_t i = 1; i <= 100'000; ++i) {
        const auto draw = rng();
        const auto wake = expected + static_cast<std::int64_t>(draw % 150);
        const auto work = static_cast<std::int64_t>((draw >> 8) % (i % 7 == 0 ? 16000 : 2400));
        const auto finish = wake + work;
        expected += 2000;
        std::uint64_t skipped = 0;
        while (expected < finish) { expected += 2000; ++skipped; }
        total_missed += skipped;
        const auto consumed = scheduler.complete(start + std::chrono::milliseconds(finish));
        check(consumed == skipped && scheduler.next() == start + std::chrono::milliseconds(expected),
              "Scheduler disagreed with the independent periodic-slot model");
        CycleTiming timing;
        timing.add(TimingStage::cycle, static_cast<double>(work));
        stats.observe(timing, consumed, false);
        check(stats.cycles() == i && stats.missed() == total_missed, "Running slot accounting disagreed with the reference");
    }
    check(stats.summary(TimingStage::cycle).retained == MonitoringDiagnostics::capacity && total_missed != 0,
          "High-volume timing exceeded capacity or missed-deadline cases were untested");
}

} // namespace

void run_reliability_tests()
{
    delayed_cycles();
    gaps_and_presentation();
    foreground_after_gap();
    high_volume_schedule();
    std::cout << checks << " reliability assertions passed across 4 suites, including 100000 deterministic scheduling transitions\n"
              << std::flush;
}
