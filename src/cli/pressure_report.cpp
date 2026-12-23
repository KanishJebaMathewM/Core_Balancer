#include "pressure_report.h"

#include <cmath>
#include <iomanip>
#include <ostream>

namespace corebalancer {

const char* pressure_state_label(State state, Severity pending) noexcept
{
    if (pending == Severity::high) { return "PENDING_HIGH"; }
    if (pending == Severity::elevated) { return "PENDING_ELEVATED"; }
    switch (state) {
    case State::unknown: return "UNKNOWN";
    case State::warming_up: return "WARMING_UP";
    case State::normal: return "NORMAL";
    case State::elevated: return "ELEVATED";
    case State::high: return "HIGH";
    case State::recovering: return "RECOVERING";
    }
    return "UNKNOWN";
}

namespace {

const char* health_name(MonitoringHealth health) noexcept
{
    switch (health) {
    case MonitoringHealth::healthy: return "HEALTHY";
    case MonitoringHealth::degraded: return "DEGRADED";
    case MonitoringHealth::stale: return "STALE";
    case MonitoringHealth::recovering: return "RECOVERING";
    }
    return "STALE";
}

const char* name(Confidence confidence)
{
    switch (confidence) {
    case Confidence::insufficient: return "INSUFFICIENT";
    case Confidence::low: return "LOW";
    case Confidence::medium: return "MEDIUM";
    case Confidence::high: return "HIGH";
    }
    return "INSUFFICIENT";
}

const char* explanation(Reason reason)
{
    switch (reason) {
    case Reason::missing: return "current measurement unavailable";
    case Reason::collecting: return "collecting continuous observations";
    case Reason::within_thresholds: return "sustained entry criteria have not been met";
    case Reason::sustained_elevated: return "sustained elevated evidence";
    case Reason::sustained_high: return "sustained high evidence";
    case Reason::recovering: return "below the recovery threshold";
    case Reason::recovery_interrupted: return "recovery interrupted";
    case Reason::retained_severity: return "prior severity retained";
    case Reason::stepped_down: return "exit from high pressure confirmed";
    case Reason::recovered: return "recovery confirmed";
    case Reason::contention_unconfirmed: return "contention unconfirmed";
    }
    return "";
}

void number(std::ostream& out, std::optional<double> value, const char* unit)
{
    if (value) {
        out << *value << unit;
    } else {
        out << "N/A";
    }
}

void resource_line(std::ostream& out, const PressureResult& result, Resource resource,
                   Metric metric, const char* label, const char* unit)
{
    const auto& assessment = result.resources[index(resource)];
    const auto& stats = result.metrics[index(metric)];
    const auto pending = pending_severity(assessment);
    out << "  " << label << "  " << pressure_state_label(assessment.state, pending) << " | current ";
    number(out, stats.current, unit);
    out << " | " << result.window_seconds[index(Window::medium)] << " s avg ";
    number(out, stats.windows[index(Window::medium)].average, unit);
    out << " | " << assessment.continuous_seconds << " s continuous | "
        << stats.windows.front().coverage * 100 << "% short coverage | "
        << name(assessment.confidence) << " confidence | " << explanation(assessment.reason);
    if (pending != Severity::none) {
        out << " | sustained " << (assessment.severity == Severity::elevated ? "ELEVATED" : "UNCONFIRMED")
            << " | fresh qualifying evidence "
            << (pending == Severity::high ? assessment.continuous_thresholds.high : assessment.continuous_thresholds.elevated)
            << " s | action evidence insufficient";
    }
    if (assessment.state == State::recovering) {
        out << " (" << assessment.recovery_seconds << " s)";
    } else if ((assessment.state == State::unknown || assessment.state == State::warming_up) &&
               assessment.severity != Severity::none) {
        out << " | prior severity " << (assessment.severity == Severity::high ? "HIGH" : "ELEVATED");
    }
    out << '\n';
}

void print_contributors(std::ostream& out, const ProcessEvidence& evidence)
{
    constexpr std::array labels{"CPU", "Working set", "Private commit", "Read transfers", "Write transfers"};
    out << "  Accessible process leaders | " << evidence.observed << " observed | " << evidence.unverified
        << " unverified (" << evidence.denied << " access denied)";
    if (evidence.incomplete_snapshot) {
        out << " | incomplete enumeration";
    }
    out << '\n';
    for (std::size_t i = 0; i < evidence.leaders.size(); ++i) {
        out << "    " << labels[i] << ' ';
        const auto& leader = evidence.leaders[i];
        if (!leader) {
            out << "N/A\n";
            continue;
        }
        out << "PID " << leader->identity.pid << ' ';
        if (const auto* bytes = std::get_if<std::uint64_t>(&leader->value)) {
            out << static_cast<double>(*bytes) / 1'048'576.0 << " MiB";
        } else {
            out << std::get<double>(leader->value) << (i == index(ContributorMetric::cpu) ? "%" : " B/s");
        }
        out << " | " << leader->rows_with_metric << '/' << evidence.observed << " measured | "
            << leader->consecutive_observations << " consecutive lead observations\n";
    }
    out << "    Visible contributors only. Working sets can overlap. Transfers include cached and device I/O.\n";
}

} // namespace

void print_pressure(std::ostream& out, const PressureResult& result)
{
    const auto flags = out.flags();
    const auto precision = out.precision();
    out << std::fixed << std::setprecision(1) << "RESOURCE PRESSURE ANALYSIS | "
        << result.window_seconds.back() << " s observation window\n";
    out << "  Monitoring health " << health_name(result.diagnostics.health)
        << " | observed gaps " << result.diagnostics.gap_count << '\n';
    if (result.input_status == InputStatus::observation_gap || result.input_status == InputStatus::invalid_time ||
        result.input_status == InputStatus::backward_time) {
        out << "  Observation history reset following an observation gap or clock discontinuity.\n";
    }
    if (result.input_status == InputStatus::observation_gap && result.time) {
        const auto last = (result.diagnostics.next_gap + result.diagnostics.gaps.size() - 1) % result.diagnostics.gaps.size();
        if (const auto& gap = result.diagnostics.gaps[last]) {
            const double elapsed = (gap->after - gap->before).count();
            out << "  Latest gap ";
            number(out, std::isfinite(elapsed) ? std::optional<double>(elapsed) : std::nullopt, " s");
            out << ". Diagnostic readings are excluded from continuity.\n";
        }
        if (const auto& prior = result.diagnostics.before_last_gap[index(Resource::cpu)]) {
            out << "  Last pre-gap CPU " << prior->value << "% | age " << (*result.time - prior->time).count() << " s\n";
        }
    }
    const auto current = [&](Metric metric) { return result.metrics[index(metric)].current; };
    resource_line(out, result, Resource::cpu, Metric::cpu, "CPU utilization", "%");
    resource_line(out, result, Resource::physical_memory, Metric::available_percent, "RAM available", "%");
    out << "    ";
    number(out, current(Metric::available_mib), " MiB available");
    out << " / ";
    number(out, current(Metric::physical_total_mib), " MiB total");
    if (auto trend = result.metrics[index(Metric::available_mib)].short_minus_medium) {
        out << " | short vs. medium average ";
        number(out, trend, " MiB");
    }
    out << '\n';
    resource_line(out, result, Resource::commit, Metric::commit_percent, "Commit utilization", "%");
    out << "    ";
    number(out, current(Metric::committed_mib), " MiB committed");
    out << " / ";
    number(out, current(Metric::commit_limit_mib), " MiB limit");
    out << '\n';
    resource_line(out, result, Resource::paging, Metric::paging_rate, "Paging activity", " pages/s");
    out << "    In ";
    number(out, current(Metric::pages_in), " pages/s");
    out << " | out ";
    number(out, current(Metric::pages_out), " pages/s");
    out << " | reads ";
    number(out, current(Metric::page_reads), " ops/s");
    out << " | writes ";
    number(out, current(Metric::page_writes), " ops/s");
    const auto paging = result.resources[index(Resource::paging)].state;
    if (paging == State::elevated || paging == State::high || paging == State::recovering || result.low_ram_with_page_ins) {
        out << " | cause unconfirmed. Hard faults can read images, mapped files, or the pagefile.";
    }
    out << "\n  Storage  INSUFFICIENT CONTENTION EVIDENCE | ";
    switch (result.storage_activity) {
    case StorageActivity::quiet: out << "quiet readings"; break;
    case StorageActivity::observed: out << "activity observed"; break;
    case StorageActivity::insufficient: out << "activity evidence incomplete"; break;
    }
    out << " | queue ";
    number(out, current(Metric::disk_queue), " requests");
    out << " | read ";
    number(out, current(Metric::disk_read), " B/s");
    out << " | write ";
    number(out, current(Metric::disk_write), " B/s");
    out << '\n';
    if (result.cpu_dominant_utilization) {
        out << "  Finding: CPU-dominant utilization with adequate RAM and quiet storage readings.\n";
    }
    if (result.low_ram_with_page_ins) {
        out << "  Finding: Sustained low available RAM coincides with sustained page-ins.\n";
    }
    if (result.commit_with_adequate_ram) {
        out << "  Finding: Sustained commit pressure while available physical RAM is adequate.\n";
    }
    if (result.processes) {
        print_contributors(out, *result.processes);
    }
    out << "  No optimization actions performed.\n\n";
    out.flags(flags);
    out.precision(precision);
    out << std::flush;
}

void PressureReporter::write_if_due(std::ostream& out, const PressureResult& result, bool final_sample)
{
    constexpr double periodic_seconds = 10;
    constexpr double transition_cooldown_seconds = 4;
    if (result.input_status == InputStatus::duplicate) {
        return;
    }
    decltype(reported_states_) current{};
    for (std::size_t i = 0; i < current.size(); ++i) {
        current[i] = {result.resources[i].state, pending_severity(result.resources[i])};
    }
    if (last_report_ && result.time && !final_sample && result.input_status == InputStatus::accepted) {
        const auto elapsed = (*result.time - *last_report_).count();
        if (elapsed >= 0 && elapsed < periodic_seconds &&
            ((current == reported_states_ && result.diagnostics.health == reported_health_) ||
             elapsed < transition_cooldown_seconds)) {
            return;
        }
    }
    print_pressure(out, result);
    last_report_ = result.time;
    reported_states_ = current;
    reported_health_ = result.diagnostics.health;
}

} // namespace corebalancer
