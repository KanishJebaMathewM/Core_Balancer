#include "pressure_analyzer.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <type_traits>

namespace corebalancer {
namespace {

constexpr double bytes_per_mib = 1'048'576;
constexpr std::array<Metric, index(Resource::storage)> primary{
    Metric::cpu, Metric::available_percent, Metric::commit_percent, Metric::paging_rate
};

bool in_range(double value, double minimum, double maximum) noexcept
{
    return value >= minimum && value <= maximum;
}

std::optional<double> nonnegative(std::optional<double> value) noexcept
{
    return value && std::isfinite(*value) && *value >= 0 ? value : std::nullopt;
}

std::optional<double> mib(std::optional<std::uint64_t> bytes) noexcept
{
    return bytes ? std::optional<double>{static_cast<double>(*bytes) / bytes_per_mib} : std::nullopt;
}

bool is_rate(Metric metric) noexcept
{
    return metric == Metric::cpu || (metric >= Metric::pages_in && metric != Metric::disk_queue);
}

HistorySample compact(PressureTime time, const SystemSample& sample, double rate_seconds) noexcept
{
    HistorySample result{time, rate_seconds};
    auto& values = result.values;
    values[index(Metric::disk_queue)] = nonnegative(sample.disk_queue_length);
    if (sample.physical_total_bytes && *sample.physical_total_bytes > 0) {
        values[index(Metric::physical_total_mib)] = mib(sample.physical_total_bytes);
        if (sample.physical_available_bytes && *sample.physical_available_bytes <= *sample.physical_total_bytes) {
            values[index(Metric::available_mib)] = mib(sample.physical_available_bytes);
            values[index(Metric::available_percent)] =
                100.0 * (static_cast<double>(*sample.physical_available_bytes) /
                         static_cast<double>(*sample.physical_total_bytes));
        }
    }
    values[index(Metric::committed_mib)] = mib(sample.committed_bytes);
    values[index(Metric::commit_limit_mib)] = mib(sample.commit_limit_bytes);
    if (sample.committed_bytes && sample.commit_limit_bytes && *sample.commit_limit_bytes > 0) {
        values[index(Metric::commit_percent)] =
            100.0 * (static_cast<double>(*sample.committed_bytes) / static_cast<double>(*sample.commit_limit_bytes));
    }
    if (rate_seconds > 0) {
        if (sample.cpu_percent && in_range(*sample.cpu_percent, 0, 100)) {
            values[index(Metric::cpu)] = sample.cpu_percent;
        }
        values[index(Metric::pages_in)] = nonnegative(sample.pages_input_per_second);
        values[index(Metric::pages_out)] = nonnegative(sample.pages_output_per_second);
        values[index(Metric::page_reads)] = nonnegative(sample.page_reads_per_second);
        values[index(Metric::page_writes)] = nonnegative(sample.page_writes_per_second);
        values[index(Metric::disk_read)] = nonnegative(sample.disk_read_bytes_per_second);
        values[index(Metric::disk_write)] = nonnegative(sample.disk_write_bytes_per_second);
        const auto input = values[index(Metric::pages_in)];
        const auto output = values[index(Metric::pages_out)];
        if (input && output) {
            values[index(Metric::paging_rate)] = std::max(*input, *output);
        }
    }
    return result;
}

struct Segment {
    const HistorySample& reading;
    double seconds;
    bool reaches_previous;
};

Segment segment(const HistorySample& older, const HistorySample& newer, Metric metric,
                double tolerance) noexcept
{
    const auto elapsed = (newer.time - older.time).count();
    if (!newer.values[index(metric)]) {
        return {newer, 0, false};
    }
    if (is_rate(metric)) {
        const bool aligned = elapsed - newer.rate_seconds <= tolerance;
        return {newer, std::min(elapsed, newer.rate_seconds), aligned};
    }
    return {older, older.values[index(metric)] ? elapsed : 0, true};
}

void peak(WindowStats& stats, double value) noexcept
{
    stats.peak = std::max(stats.peak.value_or(value), value);
}

void weigh(WindowStats& stats, double value, double seconds) noexcept
{
    stats.valid_seconds += seconds;
    const double previous = stats.average.value_or(value);
    const double weighted = previous + (value - previous) * (seconds / stats.valid_seconds);
    stats.average = std::clamp(weighted, std::min(previous, value), std::max(previous, value));
    peak(stats, value);
}

struct Conditions {
    bool elevated;
    bool high;
    bool elevated_exit;
    bool high_exit;
};

double memory_boundary(double total_mib, double percent, MemoryThresholdBounds bounds,
                       double floor_multiplier) noexcept
{
    const double proportional = total_mib * percent / 100.0;
    return std::clamp(proportional, std::min(bounds.minimum_mib, proportional * floor_multiplier),
                      bounds.maximum_mib);
}

Conditions conditions(const HistorySample& sample, Metric metric, const Thresholds& band,
                      const PressureConfig& config) noexcept
{
    if (metric == Metric::available_percent) {
        const auto available = *sample.values[index(Metric::available_mib)];
        const auto total = *sample.values[index(Metric::physical_total_mib)];
        const auto multiplier = config.memory_floor_multiplier;
        return {available <= memory_boundary(total, band.elevated, config.memory_elevated, multiplier),
                available <= memory_boundary(total, band.high, config.memory_high, multiplier),
                available > memory_boundary(total, band.elevated_exit, config.memory_elevated_exit, multiplier),
                available > memory_boundary(total, band.high_exit, config.memory_high_exit, multiplier)};
    }
    const auto value = *sample.values[index(metric)];
    return {value >= band.elevated, value >= band.high,
            value < band.elevated_exit, value < band.high_exit};
}

void count(ThresholdSeconds& totals, Conditions matched, double seconds) noexcept
{
    if (matched.elevated) { totals.elevated += seconds; }
    if (matched.high) { totals.high += seconds; }
    if (matched.elevated_exit) { totals.below_elevated_exit += seconds; }
    if (matched.high_exit) { totals.below_high_exit += seconds; }
}

void accumulate_evidence(Assessment& assessment, const SampleHistory& history, Metric metric,
                         const Thresholds& band, const PressureConfig& config) noexcept
{
    const auto now = history[history.size() - 1].time;
    Conditions streak{true, true, true, true};
    bool continuous = true;
    for (auto i = history.size() - 1; i > 0; --i) {
        const double age = (now - history[i].time).count();
        const auto span = segment(history[i - 1], history[i], metric, config.rate_alignment_tolerance_seconds);
        const double length = std::min(span.seconds, config.window_seconds.back() - age);
        if (length <= 0) {
            continuous = false;
            continue;
        }
        const auto matched = conditions(span.reading, metric, band, config);
        for (std::size_t w = 0; w < config.window_seconds.size(); ++w) {
            const double overlap = std::min(length, config.window_seconds[w] - age);
            if (overlap > 0) {
                count(assessment.threshold_seconds[w], matched, overlap);
            }
        }
        if (continuous) {
            assessment.continuous_seconds += length;
            streak = {streak.elevated && matched.elevated, streak.high && matched.high,
                      streak.elevated_exit && matched.elevated_exit, streak.high_exit && matched.high_exit};
            count(assessment.continuous_thresholds, streak, length);
            continuous = span.reaches_previous;
        }
    }
}

bool has_pressure(const Assessment& assessment) noexcept
{
    return assessment.state == State::elevated || assessment.state == State::high;
}

bool verified(const ProcessSample& row) noexcept
{
    return row.access == ProcessAccess::queried && row.pid != 0 &&
           row.creation_100ns && *row.creation_100ns != 0;
}

template <typename T>
std::optional<Contributor> leading(const ProcessSnapshot& snapshot, std::optional<T> ProcessSample::* field) noexcept
{
    const ProcessSample* leader = nullptr;
    std::size_t count = 0;
    for (const auto& row : snapshot.rows) {
        const auto value = row.*field;
        if (!verified(row) || !value) {
            continue;
        }
        if constexpr (std::is_same_v<T, double>) {
            if (!nonnegative(value) || (field == &ProcessSample::cpu_percent && *value > 100)) {
                continue;
            }
        }
        ++count;
        if (!leader || value > leader->*field ||
            (value == leader->*field && std::tie(row.pid, row.creation_100ns) <
                                        std::tie(leader->pid, leader->creation_100ns))) {
            leader = &row;
        }
    }
    if (!leader) {
        return std::nullopt;
    }
    return Contributor{{leader->pid, *leader->creation_100ns}, *(leader->*field), 1, 0, count};
}

ProcessEvidence process_evidence(const ProcessSnapshot& snapshot, bool gap) noexcept
{
    ProcessEvidence evidence;
    evidence.observed = snapshot.rows.size();
    evidence.denied = snapshot.denied;
    evidence.incomplete_snapshot = snapshot.enumeration_error != 0;
    evidence.unverified = static_cast<std::size_t>(std::count_if(snapshot.rows.begin(), snapshot.rows.end(),
        [](const ProcessSample& row) { return !verified(row); }));
    auto& leaders = evidence.leaders;
    leaders[index(ContributorMetric::working_set)] = leading(snapshot, &ProcessSample::working_set_bytes);
    leaders[index(ContributorMetric::private_commit)] = leading(snapshot, &ProcessSample::private_commit_bytes);
    if (!gap) {
        leaders[index(ContributorMetric::cpu)] = leading(snapshot, &ProcessSample::cpu_percent);
        leaders[index(ContributorMetric::read)] = leading(snapshot, &ProcessSample::read_bytes_per_second);
        leaders[index(ContributorMetric::write)] = leading(snapshot, &ProcessSample::write_bytes_per_second);
    }
    return evidence;
}

PressureConfig validated(PressureConfig config)
{
    config.validate();
    return config;
}

} // namespace

void PressureConfig::validate() const
{
    const auto short_window = window_seconds.front();
    const auto horizon = window_seconds.back();
    const auto band_valid = [this, horizon](const Thresholds& band, double maximum, bool lower_is_worse) {
        const bool ordered = lower_is_worse
            ? band.high < band.high_exit && band.high_exit < band.elevated && band.elevated < band.elevated_exit
            : band.elevated_exit < band.elevated && band.elevated < band.high_exit && band.high_exit < band.high;
        return ordered && in_range(band.elevated_exit, 0, maximum) && in_range(band.elevated, 0, maximum) &&
               in_range(band.high_exit, 0, maximum) && in_range(band.high, 0, maximum) &&
               in_range(band.elevated_seconds, minimum_valid_seconds, horizon) &&
               in_range(band.high_seconds, band.elevated_seconds, horizon);
    };
    const std::array bounds{memory_high, memory_high_exit, memory_elevated, memory_elevated_exit};
    double previous_floor = 0;
    double previous_ceiling = 0;
    for (const auto& bound : bounds) {
        if (!in_range(bound.minimum_mib, 0, bound.maximum_mib) ||
            !std::isfinite(bound.maximum_mib) || bound.minimum_mib <= previous_floor ||
            bound.maximum_mib <= previous_ceiling) {
            throw std::invalid_argument("Invalid physical memory threshold bounds");
        }
        previous_floor = bound.minimum_mib;
        previous_ceiling = bound.maximum_mib;
    }
    if (history_capacity < 2 || history_capacity > max_history_capacity ||
        !(0 < short_window && short_window < window_seconds[index(Window::medium)] &&
          window_seconds[index(Window::medium)] < horizon && horizon <= 3600) ||
        !in_range(max_gap_seconds, 0.001, short_window) ||
        !in_range(minimum_valid_seconds, 0.001, short_window) ||
        !in_range(minimum_coverage, 0.01, 1) ||
        !in_range(recovery_start_seconds, 0.001, high_exit_seconds) ||
        !in_range(high_exit_seconds, minimum_valid_seconds, horizon) ||
        !in_range(recovery_seconds, high_exit_seconds, horizon) ||
        !in_range(high_confidence_seconds, minimum_valid_seconds, horizon) ||
        !in_range(rate_alignment_tolerance_seconds, 0, max_gap_seconds / 100) ||
        !in_range(memory_floor_multiplier, 1, 4) || !(memory_floor_multiplier * memory.elevated_exit < 100) ||
        !nonnegative(disk_quiet_bytes_per_second) || !band_valid(cpu, 100, false) ||
        !band_valid(memory, 100, true) || !band_valid(commit, 100, false) ||
        !band_valid(paging, 1e9, false)) {
        throw std::invalid_argument("Invalid pressure analyzer configuration");
    }
}

PressureAnalyzer::PressureAnalyzer(PressureConfig config)
    : config_(validated(config)), history_(config_.history_capacity)
{
    reset();
}

void PressureAnalyzer::reset() noexcept
{
    history_.clear();
    states_ = {};
    result_ = {};
    result_.window_seconds = config_.window_seconds;
}

const PressureResult& PressureAnalyzer::observe(PressureTime time, const SystemSample& sample,
                                               const ProcessSnapshot* processes) noexcept
{
    if (!std::isfinite(time.time_since_epoch().count())) {
        reset();
        diagnostics_ = {};
        result_.diagnostics.health = MonitoringHealth::stale;
        result_.input_status = InputStatus::invalid_time;
        return result_;
    }
    double elapsed = 0;
    bool gap = false;
    if (result_.time) {
        if (time == *result_.time) {
            result_.input_status = InputStatus::duplicate;
            result_.diagnostics.health = MonitoringHealth::stale;
            return result_;
        }
        if (time < *result_.time) {
            reset();
            diagnostics_ = {};
            result_.diagnostics.health = MonitoringHealth::stale;
            result_.input_status = InputStatus::backward_time;
            return result_;
        }
        elapsed = (time - *result_.time).count();
        gap = elapsed > config_.max_gap_seconds;
        if (gap) {
            diagnostics_.before_last_gap = diagnostics_.last_valid;
            diagnostics_.gaps[diagnostics_.next_gap] = ObservationGap{*result_.time, time};
            diagnostics_.next_gap = (diagnostics_.next_gap + 1) % diagnostics_.gaps.size();
            if (diagnostics_.gap_count != std::numeric_limits<std::uint64_t>::max()) {
                ++diagnostics_.gap_count;
            }
            reset();
        }
    }

    const auto interval = sample.interval_seconds;
    const bool interval_valid = !gap && interval > 0 && interval <= config_.max_gap_seconds &&
        (history_.size() == 0 || interval - elapsed <= config_.rate_alignment_tolerance_seconds);
    auto point = compact(time, sample, interval_valid ? interval : 0);
    result_ = {};
    result_.time = time;
    result_.window_seconds = config_.window_seconds;
    result_.input_status = gap ? InputStatus::observation_gap : InputStatus::accepted;
    if (processes) {
        result_.processes = process_evidence(*processes, gap);
        if (!result_.processes->incomplete_snapshot) {
            for (std::size_t i = 0; i < point.leaders.size(); ++i) {
                if (auto& leader = result_.processes->leaders[i]) {
                    point.leaders[i] = leader->identity;
                }
            }
        }
    }
    history_.push(point, config_.window_seconds.back());
    if (result_.processes && !result_.processes->incomplete_snapshot) {
        for (std::size_t slot = 0; slot < point.leaders.size(); ++slot) {
            auto& leader = result_.processes->leaders[slot];
            for (auto i = history_.size() - 1; leader && i > 0; --i) {
                const auto& previous = history_[i - 1];
                const double age = (time - previous.time).count();
                if (age > config_.window_seconds.back() || !previous.leaders[slot] ||
                    !(*previous.leaders[slot] == leader->identity)) {
                    break;
                }
                ++leader->consecutive_observations;
                leader->observed_span_seconds = age;
            }
        }
    }

    calculate_metrics();
    assess_resources();
    update_diagnostics();
    return result_;
}

void PressureAnalyzer::update_diagnostics() noexcept
{
    const auto now = *result_.time;
    constexpr std::array diagnostic_metrics{Metric::cpu, Metric::available_percent, Metric::commit_percent,
                                             Metric::paging_rate, Metric::disk_queue};
    bool missing = false;
    bool warming = false;
    const auto expire = [now](auto& entry) {
        if (entry && (now - entry->time).count() > PressureDiagnostics::reading_retention_seconds) { entry.reset(); }
    };
    for (std::size_t i = 0; i < diagnostic_metrics.size(); ++i) {
        expire(diagnostics_.last_valid[i]);
        expire(diagnostics_.before_last_gap[i]);
        const auto current = result_.metrics[index(diagnostic_metrics[i])].current;
        if (current) { diagnostics_.last_valid[i] = DiagnosticReading{*current, now}; }
        if (i < index(Resource::paging)) {
            missing = missing || !current;
            warming = warming || result_.resources[i].state == State::warming_up;
        }
    }
    diagnostics_.health = result_.input_status == InputStatus::observation_gap ? MonitoringHealth::stale :
        missing ? MonitoringHealth::degraded : warming ? MonitoringHealth::recovering : MonitoringHealth::healthy;
    result_.diagnostics = diagnostics_;
}

void PressureAnalyzer::calculate_metrics() noexcept
{
    const auto newest = history_.size() - 1;
    const auto now = history_[newest].time;
    for (std::size_t m = 0; m < result_.metrics.size(); ++m) {
        auto& stats = result_.metrics[m];
        stats.current = history_[newest].values[m];
        for (std::size_t i = newest + 1; i > 0; --i) {
            const auto& point = history_[i - 1];
            const auto value = point.values[m];
            const double age = (now - point.time).count();
            if (value && age <= config_.window_seconds.back() && !stats.latest_valid) {
                stats.latest_valid = value;
                stats.latest_valid_age = age;
            }
            if (i == 1) {
                if (value) {
                    for (std::size_t w = 0; w < stats.windows.size(); ++w) {
                        if (age <= config_.window_seconds[w]) { peak(stats.windows[w], *value); }
                    }
                }
                break;
            }
            const auto span = segment(history_[i - 2], point, static_cast<Metric>(m),
                                      config_.rate_alignment_tolerance_seconds);
            for (std::size_t w = 0; w < stats.windows.size(); ++w) {
                const double remaining = config_.window_seconds[w] - age;
                if (remaining >= 0 && value) { peak(stats.windows[w], *value); }
                const double overlap = std::min(span.seconds, remaining);
                if (overlap > 0) { weigh(stats.windows[w], *span.reading.values[m], overlap); }
            }
        }
        for (std::size_t w = 0; w < stats.windows.size(); ++w) {
            auto& window = stats.windows[w];
            window.coverage = std::min(1.0, window.valid_seconds / config_.window_seconds[w]);
        }
        const auto& recent = stats.windows[index(Window::short_term)];
        const auto& medium = stats.windows[index(Window::medium)];
        if (stats.current && recent.coverage >= config_.minimum_coverage &&
            medium.coverage >= config_.minimum_coverage) {
            stats.short_minus_medium = *recent.average - *medium.average;
        }
    }
}

void PressureAnalyzer::assess_resources() noexcept
{
    const auto now = *result_.time;
    const auto& current = history_[history_.size() - 1];
    const std::array bands{config_.cpu, config_.memory, config_.commit, config_.paging};
    for (std::size_t i = 0; i < states_.size(); ++i) {
        auto& assessment = result_.resources[i];
        auto& state = states_[i];
        const auto metric = primary[i];
        const auto& band = bands[i];
        const auto& stats = result_.metrics[index(metric)];
        accumulate_evidence(assessment, history_, metric, band, config_);
        const auto& streak = assessment.continuous_thresholds;
        if (state.last_valid && (now - *state.last_valid).count() > config_.max_gap_seconds) {
            state = {};
        }
        const auto set_state = [&](State next, Reason reason) {
            if (state.state != next) {
                state.state = next;
                state.reason = reason;
            }
        };
        if (!stats.current) {
            set_state(State::unknown, Reason::missing);
        } else {
            state.last_valid = now;
            const auto matched = conditions(current, metric, band, config_);
            assessment.current_meets_elevated = matched.elevated;
            assessment.current_meets_high = matched.high;
            if (assessment.continuous_seconds < config_.minimum_valid_seconds ||
                stats.windows.front().coverage < config_.minimum_coverage) {
                set_state(State::warming_up, Reason::collecting);
            } else {
                const bool interrupting = state.state == State::recovering;
                const bool paging = metric == Metric::paging_rate;
                const bool operations = result_.metrics[index(Metric::page_reads)].current.has_value() &&
                                        result_.metrics[index(Metric::page_writes)].current.has_value();
                assessment.confidence = assessment.continuous_seconds < config_.window_seconds.front()
                    ? Confidence::low : Confidence::medium;
                if (assessment.continuous_seconds >= config_.high_confidence_seconds &&
                    stats.windows[index(Window::medium)].coverage >= config_.minimum_coverage &&
                    (!paging || operations)) {
                    assessment.confidence = Confidence::high;
                }
                if (matched.high && streak.high >= band.high_seconds) {
                    state.severity = Severity::high;
                    set_state(State::high, interrupting ? Reason::recovery_interrupted : Reason::sustained_high);
                } else if (state.severity == Severity::high) {
                    if (!matched.high_exit) {
                        set_state(State::high, interrupting ? Reason::recovery_interrupted : Reason::retained_severity);
                    } else if (streak.below_high_exit >= config_.high_exit_seconds) {
                        state.severity = Severity::elevated;
                        set_state(State::elevated, Reason::stepped_down);
                    } else {
                        assessment.recovery_seconds = streak.below_high_exit;
                        if (assessment.recovery_seconds >= config_.recovery_start_seconds) {
                            set_state(State::recovering, Reason::recovering);
                        } else {
                            set_state(State::high, Reason::retained_severity);
                        }
                    }
                } else if (matched.elevated && streak.elevated >= band.elevated_seconds) {
                    state.severity = Severity::elevated;
                    set_state(State::elevated, interrupting ? Reason::recovery_interrupted : Reason::sustained_elevated);
                } else if (state.severity == Severity::elevated) {
                    if (!matched.elevated_exit) {
                        set_state(State::elevated, interrupting ? Reason::recovery_interrupted : Reason::retained_severity);
                    } else if (streak.below_elevated_exit >= config_.recovery_seconds) {
                        state.severity = Severity::none;
                        set_state(State::normal, Reason::recovered);
                    } else {
                        assessment.recovery_seconds = streak.below_elevated_exit;
                        if (assessment.recovery_seconds >= config_.recovery_start_seconds) {
                            set_state(State::recovering, Reason::recovering);
                        } else {
                            set_state(State::elevated, Reason::retained_severity);
                        }
                    }
                } else {
                    set_state(State::normal, Reason::within_thresholds);
                }
            }
        }
        assessment.state = state.state;
        assessment.severity = state.severity;
        assessment.reason = state.reason;
    }

    const auto storage_metric = [&](Metric metric) -> const MetricStats& { return result_.metrics[index(metric)]; };
    const auto covered = [&](const MetricStats& stats) {
        return stats.current && stats.windows.front().coverage >= config_.minimum_coverage;
    };
    const auto& queue = storage_metric(Metric::disk_queue);
    const auto& read = storage_metric(Metric::disk_read);
    const auto& write = storage_metric(Metric::disk_write);
    auto& storage = result_.resources[index(Resource::storage)];
    if (covered(queue) && covered(read) && covered(write)) {
        const auto quiet = [&](const MetricStats& stats, double limit) {
            return *stats.current <= limit && *stats.windows.front().average <= limit;
        };
        result_.storage_activity = quiet(queue, 0) && quiet(read, config_.disk_quiet_bytes_per_second) &&
            quiet(write, config_.disk_quiet_bytes_per_second) ? StorageActivity::quiet : StorageActivity::observed;
        storage.reason = Reason::contention_unconfirmed;
    }

    const auto& memory = result_.resources[index(Resource::physical_memory)];
    const bool memory_available = memory.state == State::normal &&
        conditions(current, Metric::available_percent, config_.memory, config_).elevated_exit;
    result_.cpu_dominant_utilization = has_pressure(result_.resources[index(Resource::cpu)]) &&
        result_.resources[index(Resource::cpu)].continuous_thresholds.elevated >= config_.cpu.elevated_seconds &&
        current.values[index(Metric::cpu)] >= config_.cpu.elevated && memory_available &&
        result_.storage_activity == StorageActivity::quiet;
    result_.commit_with_adequate_ram = has_pressure(result_.resources[index(Resource::commit)]) && memory_available &&
        result_.resources[index(Resource::commit)].continuous_thresholds.elevated >= config_.commit.elevated_seconds &&
        current.values[index(Metric::commit_percent)] >= config_.commit.elevated;
    const auto page_ins = current.values[index(Metric::pages_in)];
    if (has_pressure(memory) && conditions(current, Metric::available_percent, config_.memory, config_).elevated &&
        memory.continuous_thresholds.elevated >= config_.memory.elevated_seconds &&
        page_ins && *page_ins >= config_.paging.elevated) {
        Assessment input_evidence;
        accumulate_evidence(input_evidence, history_, Metric::pages_in, config_.paging, config_);
        result_.low_ram_with_page_ins = input_evidence.continuous_thresholds.elevated >= config_.paging.elevated_seconds;
    }
}

} // namespace corebalancer
