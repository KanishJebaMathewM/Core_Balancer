#include "../src/analysis/pressure_analyzer.h"
#include "../src/cli/pressure_report.h"
#include "../src/monitoring/lifecycle.h"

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
std::uint64_t checks = 0;

void check(bool ok, const char* message)
{
    ++checks;
    if (!ok) { throw std::runtime_error(message); }
}

bool approximately(std::optional<double> value, double expected)
{
    return value && std::abs(*value - expected) < 1e-6;
}

PressureTime seconds(double value) { return PressureTime{std::chrono::duration<double>{value}}; }

SystemSample normal_sample()
{
    SystemSample sample;
    sample.interval_seconds = 2;
    sample.physical_total_bytes = 4096 * mib;
    sample.physical_available_bytes = 2048 * mib;
    sample.committed_bytes = 4096 * mib;
    sample.commit_limit_bytes = 8192 * mib;
    sample.cpu_percent = 15;
    sample.pages_input_per_second = 4;
    sample.pages_output_per_second = 0;
    sample.page_reads_per_second = 1;
    sample.page_writes_per_second = 0;
    sample.disk_queue_length = 0;
    sample.disk_read_bytes_per_second = 16 * 1024;
    sample.disk_write_bytes_per_second = 0;
    return sample;
}

const Assessment& at(const PressureAnalyzer& analyzer, Resource resource)
{
    return analyzer.latest().resources[index(resource)];
}

const MetricStats& metric(const PressureAnalyzer& analyzer, Metric field)
{
    return analyzer.latest().metrics[index(field)];
}

void feed(PressureAnalyzer& analyzer, const SystemSample& sample, int start, int end,
          const ProcessSnapshot* processes = nullptr)
{
    for (int i = start; i <= end; i += 2) { analyzer.observe(seconds(i), sample, processes); }
}

void history_and_weights()
{
    PressureAnalyzer analyzer;
    check(analyzer.history_size() == 0 && !analyzer.latest().time &&
          at(analyzer, Resource::cpu).state == State::unknown, "Empty history reported evidence");
    auto sample = normal_sample();
    sample.cpu_percent = 100;
    sample.physical_available_bytes = 3072 * mib;
    analyzer.observe(seconds(0), sample);
    check(analyzer.history_size() == 1 && metric(analyzer, Metric::cpu).current == 100 &&
          !metric(analyzer, Metric::cpu).windows.front().average &&
          at(analyzer, Resource::cpu).state == State::warming_up, "Single rate was extrapolated");

    sample.cpu_percent = 30;
    sample.physical_available_bytes = 1024 * mib;
    analyzer.observe(seconds(2), sample);
    sample.interval_seconds = 5;
    sample.cpu_percent = 80;
    sample.physical_available_bytes = 2048 * mib;
    analyzer.observe(seconds(7), sample);
    const auto& cpu = metric(analyzer, Metric::cpu).windows.front();
    const auto& ram = metric(analyzer, Metric::available_percent).windows.front();
    check(approximately(cpu.average, (30 * 2 + 80 * 5) / 7.0) && cpu.valid_seconds == 7 &&
          approximately(ram.average, (75 * 2 + 25 * 5) / 7.0), "Irregular gauges and rates used wrong intervals");
    check(cpu.peak == 100 && cpu.coverage == 0.7 && ram.peak == 75, "Peak or short window coverage incorrect");

    sample.interval_seconds = 5;
    sample.cpu_percent = 60;
    sample.physical_available_bytes = 0;
    analyzer.observe(seconds(12), sample);
    check(approximately(metric(analyzer, Metric::cpu).windows.front().average, 70) &&
          metric(analyzer, Metric::cpu).windows.front().valid_seconds == 10 &&
          metric(analyzer, Metric::cpu).windows.front().peak == 80 &&
          approximately(metric(analyzer, Metric::available_percent).windows.front().average, 37.5),
          "Sliding window did not clip the oldest interval");
    check(analyzer.observe(seconds(12), normal_sample()).input_status == InputStatus::duplicate &&
          analyzer.history_size() == 4 && metric(analyzer, Metric::cpu).current == 60,
          "Duplicate time overwrote a valid point");

    sample.interval_seconds = 1; // Sampling stream skipped part of this two-second interval.
    analyzer.observe(seconds(14), sample);
    check(at(analyzer, Resource::cpu).continuous_seconds == 1 &&
          metric(analyzer, Metric::cpu).windows.front().valid_seconds == 9,
          "Short rate support incorrectly filled the observation hole");
    sample.interval_seconds = 4; // The declared rate would overlap an earlier observation.
    analyzer.observe(seconds(16), sample);
    check(!metric(analyzer, Metric::cpu).current && metric(analyzer, Metric::cpu).latest_valid == 60 &&
          metric(analyzer, Metric::cpu).latest_valid_age == 2 && at(analyzer, Resource::cpu).state == State::unknown,
          "Overlapping rate or stale current value was accepted");
    check(analyzer.observe(seconds(40), sample).input_status == InputStatus::observation_gap &&
          analyzer.history_size() == 1 && !metric(analyzer, Metric::cpu).latest_valid,
          "Large gap retained rates or history");
    check(analyzer.observe(seconds(39), sample).input_status == InputStatus::backward_time &&
          analyzer.history_size() == 0, "Backward clock did not invalidate the epoch");
    check(analyzer.observe(seconds(std::numeric_limits<double>::quiet_NaN()), sample).input_status ==
          InputStatus::invalid_time && analyzer.history_size() == 0, "NaN clock accepted");
    analyzer.observe(seconds(-std::numeric_limits<double>::max()), normal_sample());
    check(analyzer.observe(seconds(std::numeric_limits<double>::max()), normal_sample()).input_status ==
          InputStatus::observation_gap, "Overflow-sized clock delta did not reset");

    PressureConfig config;
    config.history_capacity = 4;
    PressureAnalyzer bounded(config);
    sample = normal_sample();
    for (int i = 0; i <= 40; i += 2) {
        sample.cpu_percent = i;
        bounded.observe(seconds(i), sample);
        check(bounded.history_size() <= 4, "Circular history capacity exhausted");
    }
    check(bounded.history_size() == 4 && approximately(metric(bounded, Metric::cpu).windows.back().average, 38) &&
          metric(bounded, Metric::cpu).windows.back().valid_seconds == 6 &&
          at(bounded, Resource::cpu).state == State::warming_up,
          "Circular wraparound invented coverage from evicted observations");
    PressureAnalyzer expired;
    feed(expired, normal_sample(), 0, 80);
    check(expired.history_size() == 31 && metric(expired, Metric::cpu).windows.back().valid_seconds == 60,
          "Time expiration failed to retain exactly the left boundary");

    config.history_capacity = 0;
    bool rejected = false;
    try { PressureAnalyzer invalid(config); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "Zero configured capacity accepted");
    config.history_capacity = 128;
    config.cpu.high = 50;
    rejected = false;
    try { PressureAnalyzer invalid(config); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "Unordered hysteresis thresholds accepted");
}

void cpu_and_recovery()
{
    PressureAnalyzer analyzer;
    auto sample = normal_sample();
    feed(analyzer, sample, 0, 6);
    check(at(analyzer, Resource::cpu).state == State::warming_up, "CPU warm-up ended early");
    feed(analyzer, sample, 8, 12);
    check(at(analyzer, Resource::cpu).state == State::normal, "Stable low CPU did not reach NORMAL");
    sample.cpu_percent = 100;
    feed(analyzer, sample, 14, 14);
    check(at(analyzer, Resource::cpu).state == State::normal, "Single 100% spike caused pressure");
    for (int i = 16; i <= 40; i += 2) {
        sample.cpu_percent = i % 4 == 0 ? 74.9 : 100;
        feed(analyzer, sample, i, i);
        check(at(analyzer, Resource::cpu).state == State::normal, "Repeated brief spikes caused pressure");
    }
    sample.cpu_percent = 75;
    feed(analyzer, sample, 42, 58);
    check(at(analyzer, Resource::cpu).state == State::normal, "Elevated entry occurred before 20 s");
    feed(analyzer, sample, 60, 60);
    check(at(analyzer, Resource::cpu).state == State::elevated &&
          at(analyzer, Resource::cpu).continuous_thresholds.elevated == 20, "Inclusive elevated threshold failed");
    sample.cpu_percent = 90;
    feed(analyzer, sample, 62, 88);
    check(at(analyzer, Resource::cpu).state == State::elevated, "High entry occurred before 30 s");
    feed(analyzer, sample, 90, 90);
    check(at(analyzer, Resource::cpu).state == State::high && analyzer.latest().cpu_dominant_utilization &&
          at(analyzer, Resource::cpu).confidence == Confidence::high, "Exact high threshold or CPU correlation failed");
    sample.cpu_percent = 84;
    feed(analyzer, sample, 92, 92);
    check(at(analyzer, Resource::cpu).state == State::high && at(analyzer, Resource::cpu).recovery_seconds == 2,
          "A single better interval caused a recovery state transition");
    feed(analyzer, sample, 94, 94);
    check(at(analyzer, Resource::cpu).state == State::recovering &&
          at(analyzer, Resource::cpu).severity == Severity::high, "Brief improvement cleared high severity");
    sample.cpu_percent = 85;
    feed(analyzer, sample, 96, 96);
    check(at(analyzer, Resource::cpu).state == State::high &&
          at(analyzer, Resource::cpu).reason == Reason::recovery_interrupted, "High exit equality interrupted rule failed");
    sample.cpu_percent = 84;
    feed(analyzer, sample, 98, 106);
    check(at(analyzer, Resource::cpu).state == State::elevated &&
          at(analyzer, Resource::cpu).reason == Reason::stepped_down, "High recovery skipped elevated step");
    sample.cpu_percent = 65;
    feed(analyzer, sample, 108, 132);
    check(at(analyzer, Resource::cpu).state == State::elevated, "CPU oscillation band cleared the latch");
    sample.cpu_percent = 64;
    feed(analyzer, sample, 134, 142);
    check(at(analyzer, Resource::cpu).state == State::recovering, "Normal recovery ended before 12 s");
    feed(analyzer, sample, 144, 144);
    check(at(analyzer, Resource::cpu).state == State::normal &&
          at(analyzer, Resource::cpu).reason == Reason::recovered, "Sustained recovery did not return to normal");

    sample.cpu_percent = 99;
    feed(analyzer, sample, 146, 176);
    sample.cpu_percent.reset();
    feed(analyzer, sample, 178, 178);
    check(at(analyzer, Resource::cpu).state == State::unknown &&
          at(analyzer, Resource::cpu).severity == Severity::high, "Short counter outage silently cleared high pressure");
    sample.cpu_percent = 99;
    feed(analyzer, sample, 180, 184);
    check(at(analyzer, Resource::cpu).state == State::warming_up, "Restored counter bridged a missing interval");
    feed(analyzer, sample, 186, 186);
    check(at(analyzer, Resource::cpu).state == State::high, "Brief outage lost the high latch after warm-up");
    sample.cpu_percent.reset();
    feed(analyzer, sample, 188, 200);
    check(at(analyzer, Resource::cpu).state == State::unknown && at(analyzer, Resource::cpu).severity == Severity::none,
          "Prolonged counter loss kept stale severity");
    sample.cpu_percent = 20;
    feed(analyzer, sample, 202, 210);
    check(at(analyzer, Resource::cpu).state == State::normal, "Fresh counter evidence did not restore NORMAL");
}

void memory_and_commit()
{
    PressureAnalyzer analyzer;
    auto sample = normal_sample();
    sample.physical_used_percent = 99; // Classification uses bytes still available for reuse.
    feed(analyzer, sample, 0, 32);
    check(at(analyzer, Resource::physical_memory).state == State::normal, "Available RAM was misclassified as used cache");
    sample.committed_bytes = 7680 * mib;
    feed(analyzer, sample, 34, 66);
    check(at(analyzer, Resource::commit).state == State::high &&
          at(analyzer, Resource::physical_memory).state == State::normal &&
          analyzer.latest().commit_with_adequate_ram, "High commit with healthy RAM was conflated");
    sample.commit_limit_bytes = 15360 * mib;
    feed(analyzer, sample, 68, 68);
    check(metric(analyzer, Metric::commit_percent).current == 50 &&
          at(analyzer, Resource::commit).state == State::high &&
          at(analyzer, Resource::commit).recovery_seconds == 0, "Commit limit changed retroactive gauge time");
    feed(analyzer, sample, 70, 82);
    sample.physical_available_bytes = 180 * mib;
    feed(analyzer, sample, 84, 114);
    check(at(analyzer, Resource::physical_memory).state == State::high &&
          at(analyzer, Resource::commit).state == State::normal &&
          metric(analyzer, Metric::available_mib).short_minus_medium.value_or(1) <= 0,
          "Low physical memory with normal commit was missed");
    sample.commit_limit_bytes = 8192 * mib;
    feed(analyzer, sample, 116, 146);
    check(at(analyzer, Resource::physical_memory).state == State::high && at(analyzer, Resource::commit).state == State::high,
          "Independent memory findings could not coexist");
    sample.physical_available_bytes.reset();
    sample.commit_limit_bytes = 0;
    feed(analyzer, sample, 148, 148);
    check(at(analyzer, Resource::physical_memory).state == State::unknown &&
          at(analyzer, Resource::commit).state == State::unknown && !metric(analyzer, Metric::commit_percent).current,
          "Missing memory metrics or zero commit limit were interpreted as measured");

    PressureAnalyzer small;
    sample = normal_sample();
    sample.physical_total_bytes = 1024 * mib;
    sample.physical_available_bytes = 200 * mib;
    feed(small, sample, 0, 24);
    check(at(small, Resource::physical_memory).state == State::elevated,
          "Small RAM system did not use the available-byte floor");
    PressureAnalyzer large;
    sample.physical_total_bytes = 64 * 1024 * mib;
    sample.physical_available_bytes = 4 * 1024 * mib;
    feed(large, sample, 0, 34);
    check(at(large, Resource::physical_memory).state == State::normal,
          "Large RAM system ignored the pressure threshold ceiling");
    PressureAnalyzer extremes;
    const auto max = std::numeric_limits<std::uint64_t>::max();
    sample.physical_total_bytes = max;
    sample.physical_available_bytes = max;
    sample.committed_bytes = max;
    sample.commit_limit_bytes = 1;
    sample.disk_read_bytes_per_second = std::numeric_limits<double>::max();
    sample.disk_write_bytes_per_second = std::numeric_limits<double>::max();
    feed(extremes, sample, 0, 32);
    check(metric(extremes, Metric::available_percent).current == 100 &&
          metric(extremes, Metric::commit_percent).current > 100 &&
          std::isfinite(*metric(extremes, Metric::disk_read).windows.back().average) &&
          extremes.latest().storage_activity == StorageActivity::observed,
          "Very large byte counters or rates overflowed");
    sample.disk_read_bytes_per_second = std::numeric_limits<double>::infinity();
    sample.pages_input_per_second = -9;
    sample.pages_output_per_second = std::numeric_limits<double>::quiet_NaN();
    sample.cpu_percent = 101;
    sample.physical_available_bytes = 2;
    sample.physical_total_bytes = 1;
    feed(extremes, sample, 34, 34);
    check(!metric(extremes, Metric::disk_read).current && !metric(extremes, Metric::pages_in).current &&
          !metric(extremes, Metric::pages_out).current && !metric(extremes, Metric::cpu).current &&
          !metric(extremes, Metric::available_percent).current, "Invalid readings escaped sanitization");
    sample = normal_sample();
    sample.physical_available_bytes.reset();
    feed(extremes, sample, 36, 36);
    check(metric(extremes, Metric::available_percent).windows.front().valid_seconds == 6 &&
          at(extremes, Resource::physical_memory).continuous_seconds == 0,
          "Missing gauge endpoint contributed time or continuity");
}

void paging_and_storage()
{
    PressureAnalyzer analyzer;
    auto sample = normal_sample();
    feed(analyzer, sample, 0, 12);
    sample.pages_input_per_second = 2000;
    feed(analyzer, sample, 14, 18);
    sample.pages_input_per_second = 4;
    feed(analyzer, sample, 20, 24);
    check(at(analyzer, Resource::paging).state == State::normal && !analyzer.latest().low_ram_with_page_ins,
          "Application startup page-in burst caused sustained pressure");
    sample.pages_input_per_second = 200;
    sample.disk_read_bytes_per_second = 400 * mib;
    sample.disk_queue_length = 12;
    feed(analyzer, sample, 26, 50);
    check(at(analyzer, Resource::paging).state == State::elevated && !analyzer.latest().low_ram_with_page_ins &&
          at(analyzer, Resource::storage).state == State::unknown &&
          at(analyzer, Resource::storage).confidence == Confidence::insufficient &&
          analyzer.latest().storage_activity == StorageActivity::observed,
          "Paging with healthy RAM or busy storage was misdiagnosed");
    sample.physical_available_bytes = 420 * mib;
    sample.cpu_percent = 97;
    sample.disk_queue_length = 0;
    feed(analyzer, sample, 52, 86);
    check(at(analyzer, Resource::cpu).state == State::high &&
          at(analyzer, Resource::physical_memory).state == State::elevated && analyzer.latest().low_ram_with_page_ins &&
          !analyzer.latest().cpu_dominant_utilization && analyzer.latest().storage_activity == StorageActivity::observed &&
          at(analyzer, Resource::storage).state == State::unknown, "Correlations forced one cause or inferred contention");
    sample.disk_queue_length.reset();
    sample.disk_read_bytes_per_second.reset();
    sample.pages_output_per_second.reset();
    feed(analyzer, sample, 88, 88);
    check(analyzer.latest().storage_activity == StorageActivity::insufficient &&
          at(analyzer, Resource::paging).state == State::unknown && analyzer.latest().low_ram_with_page_ins,
          "Missing counters erased independent page-in evidence or produced false normal");

    PressureAnalyzer outputs;
    sample = normal_sample();
    sample.pages_output_per_second = 1024;
    sample.page_reads_per_second.reset();
    feed(outputs, sample, 0, 32);
    check(at(outputs, Resource::paging).state == State::high && !outputs.latest().low_ram_with_page_ins &&
          at(outputs, Resource::paging).confidence == Confidence::medium, "Output-only activity or missing corroboration mishandled");
}

ProcessSnapshot make_processes()
{
    ProcessSnapshot snapshot;
    auto& row = snapshot.rows.emplace_back();
    row.pid = 42;
    row.creation_100ns = 500;
    row.access = ProcessAccess::queried;
    row.cpu_percent = 5;
    row.working_set_bytes = std::numeric_limits<std::uint64_t>::max() - 1;
    row.private_commit_bytes = 110 * mib;
    row.read_bytes_per_second = 500;
    row.write_bytes_per_second = 10;
    auto& other = snapshot.rows.emplace_back();
    other.pid = 43;
    other.creation_100ns = 600;
    other.access = ProcessAccess::queried;
    other.cpu_percent = 5;
    other.working_set_bytes = std::numeric_limits<std::uint64_t>::max();
    other.private_commit_bytes = 10 * mib;
    other.read_bytes_per_second = 80;
    other.write_bytes_per_second = 600;
    auto& denied = snapshot.rows.emplace_back();
    denied.pid = 41;
    denied.access = ProcessAccess::denied;
    denied.cpu_percent = 99;
    snapshot.denied = 1;
    return snapshot;
}

void process_contributors()
{
    auto snapshot = make_processes();
    PressureAnalyzer analyzer;
    auto sample = normal_sample();
    const auto leader = [&](ContributorMetric value) { return analyzer.latest().processes->leaders[index(value)]; };
    feed(analyzer, sample, 0, 4, &snapshot);
    check(leader(ContributorMetric::cpu)->identity.pid == 42 && leader(ContributorMetric::cpu)->rows_with_metric == 2 &&
          leader(ContributorMetric::working_set)->identity.pid == 43 &&
          leader(ContributorMetric::private_commit)->identity.pid == 42 &&
          leader(ContributorMetric::read)->identity.pid == 42 && leader(ContributorMetric::write)->identity.pid == 43,
          "Contributor metric ranking, PID ties, or large byte comparisons failed");
    check(leader(ContributorMetric::cpu)->consecutive_observations == 3 &&
          leader(ContributorMetric::cpu)->observed_span_seconds == 4 &&
          analyzer.latest().processes->unverified == 1 && analyzer.latest().processes->denied == 1,
          "Contributor history or access accounting failed");
    snapshot.rows[0].creation_100ns = 501;
    feed(analyzer, sample, 6, 6, &snapshot);
    check(leader(ContributorMetric::cpu)->identity.creation_100ns == 501 &&
          leader(ContributorMetric::cpu)->consecutive_observations == 1, "PID reuse inherited previous leading history");
    snapshot.rows.erase(snapshot.rows.begin());
    feed(analyzer, sample, 8, 8, &snapshot);
    check(leader(ContributorMetric::cpu)->identity.pid == 43, "Disappeared process remained a contributor");
    snapshot.enumeration_error = 5;
    feed(analyzer, sample, 10, 10, &snapshot);
    check(analyzer.latest().processes->incomplete_snapshot &&
          leader(ContributorMetric::cpu)->consecutive_observations == 1, "Partial snapshot extended attribution");
    snapshot.enumeration_error = 0;
    feed(analyzer, sample, 12, 12, &snapshot);
    check(leader(ContributorMetric::cpu)->consecutive_observations == 1,
          "Complete snapshot crossed a prior enumeration failure");
    snapshot.rows[0].access = ProcessAccess::unverified;
    feed(analyzer, sample, 14, 14, &snapshot);
    check(!leader(ContributorMetric::cpu) && !leader(ContributorMetric::working_set), "Inaccessible contributor retained metrics");
    feed(analyzer, sample, 16, 16);
    check(!analyzer.latest().processes && at(analyzer, Resource::cpu).state == State::normal,
          "System assessment depended on process visibility");
}

struct SyntheticSession {
    bool fail_initialization;
    std::unique_ptr<PressureAnalyzer> analyzer;

    void initialize()
    {
        analyzer = std::make_unique<PressureAnalyzer>();
        if (fail_initialization) { throw std::runtime_error("Synthetic initialization failure after analyzer allocation"); }
    }
    void close() { analyzer.reset(); }
};

void lifecycle_and_reporting()
{
    MonitorLifecycle<SyntheticSession> lifecycle;
    const auto create = [] { return std::make_unique<SyntheticSession>(SyntheticSession{false, nullptr}); };
    check(lifecycle.stop() && !lifecycle.observer(), "OFF exposed synthetic analysis");
    check(!lifecycle.start([] { return std::make_unique<SyntheticSession>(SyntheticSession{true, nullptr}); }) &&
          lifecycle.state() == MonitorState::error && lifecycle.failure() && !lifecycle.observer(),
          "Partial initialization failure was hidden");
    check(lifecycle.start(create), "Could not retry failed initialization");
    auto* active = lifecycle.observer()->analyzer.get();
    auto sample = normal_sample();
    sample.cpu_percent = 99;
    feed(*active, sample, 0, 32);
    check(lifecycle.start(create) && active == lifecycle.observer()->analyzer.get() &&
          at(*active, Resource::cpu).state == State::high, "Duplicate start replaced active pressure history");
    check(lifecycle.stop() && lifecycle.stop() && !lifecycle.observer(), "Stop retained pressure observation");
    check(lifecycle.start(create) && lifecycle.observer()->analyzer->history_size() == 0 &&
          at(*lifecycle.observer()->analyzer, Resource::cpu).state == State::unknown,
          "Restart reused high pressure evidence");
    lifecycle.fail(std::make_exception_ptr(std::runtime_error("Collection failure")));
    check(lifecycle.state() == MonitorState::error && lifecycle.failure() && !lifecycle.observer(),
          "Collection failure left the analyzer visible");

    PressureAnalyzer analyzer;
    PressureReporter reporter;
    std::ostringstream output;
    for (int i = 0; i <= 32; i += 2) {
        analyzer.observe(seconds(i), sample);
        reporter.write_if_due(output, analyzer.latest(), i == 32);
    }
    const auto written = output.str();
    std::size_t summaries = 0;
    for (std::size_t found = 0; (found = written.find("RESOURCE PRESSURE ANALYSIS", found)) != std::string::npos; ++found) {
        ++summaries;
    }
    check(summaries < 10 && summaries > 2 && written.find("CPU utilization  HIGH") != std::string::npos &&
          written.find("No optimization actions performed.") != std::string::npos,
          "Reporting cooldown affected analysis or suppressed final summary");
}

auto threshold_values(const ThresholdSeconds& stats)
{
    return std::tie(stats.elevated, stats.high, stats.below_elevated_exit, stats.below_high_exit);
}

bool equal(const PressureResult& lhs, const PressureResult& rhs)
{
    if (std::tie(lhs.time, lhs.input_status, lhs.window_seconds, lhs.storage_activity, lhs.cpu_dominant_utilization,
                 lhs.low_ram_with_page_ins, lhs.commit_with_adequate_ram) !=
        std::tie(rhs.time, rhs.input_status, rhs.window_seconds, rhs.storage_activity, rhs.cpu_dominant_utilization,
                 rhs.low_ram_with_page_ins, rhs.commit_with_adequate_ram) ||
        lhs.processes.has_value() != rhs.processes.has_value()) { return false; }
    if (lhs.processes) {
        const auto& a = *lhs.processes;
        const auto& b = *rhs.processes;
        if (std::tie(a.observed, a.unverified, a.denied, a.incomplete_snapshot) !=
            std::tie(b.observed, b.unverified, b.denied, b.incomplete_snapshot)) { return false; }
        for (std::size_t i = 0; i < a.leaders.size(); ++i) {
            const auto& x = a.leaders[i];
            const auto& y = b.leaders[i];
            if (x.has_value() != y.has_value() || (x && (!(x->identity == y->identity) ||
                std::tie(x->value, x->rows_with_metric, x->consecutive_observations, x->observed_span_seconds) !=
                std::tie(y->value, y->rows_with_metric, y->consecutive_observations, y->observed_span_seconds)))) {
                return false;
            }
        }
    }
    for (std::size_t i = 0; i < lhs.resources.size(); ++i) {
        const auto& a = lhs.resources[i];
        const auto& b = rhs.resources[i];
        if (std::tie(a.state, a.severity, a.confidence, a.reason, a.continuous_seconds, a.recovery_seconds) !=
            std::tie(b.state, b.severity, b.confidence, b.reason, b.continuous_seconds, b.recovery_seconds) ||
            threshold_values(a.continuous_thresholds) != threshold_values(b.continuous_thresholds)) { return false; }
        for (std::size_t w = 0; w < a.threshold_seconds.size(); ++w) {
            if (threshold_values(a.threshold_seconds[w]) != threshold_values(b.threshold_seconds[w])) { return false; }
        }
    }
    for (std::size_t i = 0; i < lhs.metrics.size(); ++i) {
        const auto& a = lhs.metrics[i];
        const auto& b = rhs.metrics[i];
        if (std::tie(a.current, a.latest_valid, a.latest_valid_age, a.short_minus_medium) !=
            std::tie(b.current, b.latest_valid, b.latest_valid_age, b.short_minus_medium)) { return false; }
        for (std::size_t w = 0; w < a.windows.size(); ++w) {
            const auto& x = a.windows[w];
            const auto& y = b.windows[w];
            if (std::tie(x.average, x.peak, x.valid_seconds, x.coverage) !=
                std::tie(y.average, y.peak, y.valid_seconds, y.coverage)) { return false; }
        }
    }
    return true;
}

void high_volume()
{
    constexpr std::size_t steps = 100'000;
    std::mt19937 random(0xC0BA2026u);
    const PressureConfig config;
    PressureAnalyzer first(config);
    PressureAnalyzer second(config);
    double time = 0;
    Severity previous_cpu = Severity::none;
    State previous_cpu_state = State::unknown;
    auto processes = make_processes();
    bool cpu_high_seen = false;
    bool recovery_seen = false;
    for (std::size_t i = 0; i < steps; ++i) {
        const auto draw = random();
        const auto mode = i / 80 % 5;
        auto sample = normal_sample();
        sample.interval_seconds = 0.5 + static_cast<double>(draw % 8) / 2;
        if (i % 397 == 0) { sample.interval_seconds = 14; }
        time += sample.interval_seconds;
        sample.cpu_percent = mode == 1 ? 76 : mode == 2 ? 96 : 45;
        sample.physical_available_bytes = (mode == 3 ? 230 : 1900) * mib;
        sample.committed_bytes = (mode == 4 ? 7600 : 4200) * mib;
        sample.pages_input_per_second = mode == 3 ? 512 : 2;
        if (draw % 129 == 1) { sample.cpu_percent.reset(); }
        if (draw % 157 == 2) { sample.pages_output_per_second = std::numeric_limits<double>::quiet_NaN(); }
        if (draw % 193 == 3) { sample.physical_available_bytes.reset(); }
        if (draw % 211 == 4) { sample.commit_limit_bytes = 0; }
        if (i % 887 == 0) { ++*processes.rows.front().creation_100ns; }

        const auto& a = first.observe(seconds(time), sample, &processes);
        const auto& b = second.observe(seconds(time), sample, &processes);
        check(equal(a, b), "Identical high-volume streams diverged");
        check(first.history_size() <= config.history_capacity && first.history_size() == second.history_size(),
              "High-volume history exceeded its capacity");
        constexpr std::array primary{Metric::cpu, Metric::available_percent, Metric::commit_percent, Metric::paging_rate};
        for (std::size_t resource = 0; resource < primary.size(); ++resource) {
            const auto& reading = a.metrics[index(primary[resource])];
            const auto& state = a.resources[resource];
            check(reading.current || state.state == State::unknown, "Missing evidence produced a classified state");
            check(state.state != State::normal || (state.severity == Severity::none &&
                  reading.windows.front().coverage >= config.minimum_coverage &&
                  state.continuous_seconds >= config.minimum_valid_seconds), "NORMAL lacked valid continuous coverage");
            check((state.state != State::high || state.severity == Severity::high) &&
                  (state.state != State::elevated || state.severity == Severity::elevated) &&
                  (state.state != State::recovering || state.severity != Severity::none), "State and severity contradicted");
        }
        for (const auto& reading : a.metrics) {
            for (std::size_t w = 0; w < reading.windows.size(); ++w) {
                const auto& stats = reading.windows[w];
                check(stats.coverage >= 0 && stats.coverage <= 1 && stats.valid_seconds >= 0 &&
                      stats.valid_seconds <= config.window_seconds[w] + 1e-6 &&
                      (!stats.average || (std::isfinite(*stats.average) && *stats.average >= 0 &&
                                           stats.peak && *stats.average <= *stats.peak + 1e-6)),
                      "High-volume metric bounds or finiteness failed");
            }
        }
        const auto& cpu = a.resources[index(Resource::cpu)];
        const auto& leader = a.processes->leaders[index(ContributorMetric::cpu)];
        if (i % 887 == 0 && a.input_status != InputStatus::observation_gap) {
            check(leader && leader->identity.creation_100ns == *processes.rows.front().creation_100ns &&
                  leader->consecutive_observations == 1, "High-volume PID reuse kept stale attribution");
        }
        check(!(previous_cpu == Severity::high && previous_cpu_state == State::high && cpu.state == State::normal),
              "High-volume state jumped directly from high to normal");
        check(a.resources[index(Resource::storage)].state == State::unknown, "Storage activity falsely confirmed contention");
        cpu_high_seen = cpu_high_seen || cpu.state == State::high;
        recovery_seen = recovery_seen || cpu.state == State::recovering;
        previous_cpu = cpu.severity;
        previous_cpu_state = cpu.state;
    }
    check(cpu_high_seen && recovery_seen, "High-volume test never exercised high pressure and recovery");
    std::cout << "  " << steps << " deterministic transitions per analyzer, replayed against a second analyzer\n";
}

} // namespace

void run_pressure_tests()
{
    checks = 0;
    const std::pair<std::string_view, void(*)()> suites[] = {
        {"history, capacity, timestamps and time weighting", history_and_weights},
        {"CPU thresholds, hysteresis, recovery and counter outages", cpu_and_recovery},
        {"physical memory, changing commit limits and invalid values", memory_and_commit},
        {"paging and storage evidence and correlations", paging_and_storage},
        {"process contributor identity, visibility and bounded history", process_contributors},
        {"analysis lifecycle and CLI reporting", lifecycle_and_reporting},
        {"high-volume fixed-seed pressure validation", high_volume}
    };
    for (const auto& suite : suites) {
        const auto before = checks;
        std::cout << "RUN  " << suite.first << '\n' << std::flush;
        suite.second();
        std::cout << "PASS " << suite.first << " (" << checks - before << " assertions)\n";
    }
    std::cout << checks << " pressure assertions passed across " << std::size(suites) << " suites\n";
}

void print_pressure_example()
{
    PressureAnalyzer analyzer;
    auto sample = normal_sample();
    sample.cpu_percent = 94.2;
    sample.physical_available_bytes = 470 * mib;
    sample.committed_bytes = 5595 * mib;
    sample.pages_input_per_second = 224;
    sample.page_reads_per_second = 20;
    sample.disk_read_bytes_per_second = 40 * mib;
    feed(analyzer, sample, 0, 64);
    std::cout << "Synthetic test fixture\n";
    print_pressure(std::cout, analyzer.latest());
}
