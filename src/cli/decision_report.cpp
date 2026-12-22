#include "decision_report.h"
#include "pressure_report.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <ostream>

namespace corebalancer {
namespace {

constexpr std::array workload_names{"LOW_ACTIVITY", "INTERACTIVE", "CPU_INTENSIVE", "MEMORY_PRESSURE",
    "PAGING_INTENSIVE", "IO_INTENSIVE_ACTIVITY", "MIXED_PRESSURE", "RECOVERING", "INSUFFICIENT_DATA"};
constexpr std::array resource_names{"CPU", "Physical memory", "Commit", "Paging", "Storage"};
constexpr std::array confidence_names{"INSUFFICIENT", "LOW", "MEDIUM", "HIGH"};
constexpr std::array protection_names{"PROTECTED", "RECENT_FOREGROUND", "INELIGIBLE", "UNKNOWN", "REVIEW_ONLY",
    "SIMULATION_ELIGIBLE"};
constexpr std::array rejection_names{"current foreground", "recent foreground", "self/protected/related", "unverified identity",
    "ownership unknown", "different user/logon/session", "critical status unknown", "role or app association unknown",
    "foreground unsettled", "insufficient sustained process evidence", "priority not verified normal",
    "CPU-only high evidence absent or other pressure/recovery", "hypothetical consent absent", "recommendation cooldown"};

const char* name(DecisionKind kind)
{
    constexpr std::array names{"NO_ACTION", "CONTINUE_OBSERVING", "PROTECT_FOREGROUND", "REVIEW_BACKGROUND_CPU",
        "CONSIDER_BELOW_NORMAL_PRIORITY", "REVIEW_MEMORY_CONSUMERS", "REVIEW_COMMIT_CONSUMERS", "REVIEW_BACKGROUND_IO",
        "INVESTIGATE_PAGING_CAUSE", "INSUFFICIENT_EVIDENCE", "RECOVERY_IN_PROGRESS"};
    return names[index(kind)];
}

const char* reason(DecisionReason rationale)
{
    constexpr std::array names{"sustained pressure criteria clear", "collecting fresh coverage", "usable evidence unavailable",
        "recovery is being confirmed", "current and sustained evidence agree", "latched pressure lacks fresh agreement",
        "throughput or queue activity only. Contention unconfirmed", "paging is sustained. Cause unconfirmed",
        "sustained page-ins coincide with low available RAM. Cause unconfirmed", "verified foreground identity",
        "sustained contribution with verified review eligibility", "leading CPU contributor under isolated high CPU load",
        "instantaneous threshold met while sustained evidence accumulates"};
    return names[index(rationale)];
}

void field(std::ostream& out, std::optional<double> value, const char* unit)
{
    if (value) { out << *value << unit; } else { out << "N/A"; }
}

void print_candidate(std::ostream& out, const Recommendation& item, PressureTime now)
{
    const auto& evidence = item.evidence;
    out << "  Recommendation " << item.id << " | " << resource_names[index(item.resource)] << " | " << name(item.kind)
        << " | PID " << item.identity.pid << " | " << protection_names[index(item.protection)] << '\n'
        << "    " << reason(item.rationale) << " | " << evidence.seconds << " s | " << 100 * evidence.coverage
        << "% coverage | " << evidence.observations << " observations | average " << evidence.average;
    if (item.resource == Resource::cpu) {
        out << "% total capacity | busy CPU share ";
        const auto share = evidence.cpu_busy_share;
        field(out, share ? std::optional<double>(*share * 100) : std::nullopt, "%");
    } else if (item.resource == Resource::storage) {
        out << " B/s larger transfer direction | read ";
        field(out, evidence.read_bytes_per_second, " B/s");
        out << " | write ";
        field(out, evidence.write_bytes_per_second, " B/s");
    } else {
        out << " MiB | working set ";
        field(out, evidence.working_mib, " MiB");
        out << " | private commit ";
        field(out, evidence.private_mib, " MiB");
        if (evidence.working_change_mib) { out << " | working-set change " << *evidence.working_change_mib << " MiB"; }
    }
    out << '\n' << "    Confidence measurement " << confidence_names[index(item.measurement)] << " | attribution "
        << confidence_names[index(item.attribution)] << " | intervention suitability " << confidence_names[index(item.suitability)]
        << " | risk " << (item.risk == Risk::moderate ? "MODERATE" : "LOW")
        << " | eligibility " << (item.eligibility == Eligibility::hypothetical ? "HYPOTHETICAL" : "DIAGNOSTIC_ONLY")
        << " | maximum age from capture " << (item.expires - now).count() << " s\n";
    if (item.against_intervention) {
        out << "    Scheduling review withheld. " << rejection_names[index(*item.against_intervention)] << ".\n";
    }
    if (item.owner_approval) {
        out << "    Owner approval REQUIRED for any future action. Lower scheduling preference can delay important work.\n"
            << "    Future rollback requires the original priority, confirmed identity and a matching applied class.\n";
    } else {
        out << "    Effect of this recommendation is manual inspection. Attribution is limited to measured contributors.\n";
    }
}

} // namespace

void print_decisions(std::ostream& out, const DecisionResult& result)
{
    const auto flags = out.flags();
    const auto precision = out.precision();
    out << std::fixed << std::setprecision(1) << "COREBALANCER DECISION ENGINE | DRY RUN\n  Workload";
    bool any = false;
    for (std::size_t i = 0; i < result.workload.size(); ++i) {
        if (result.workload[i]) {
            out << (any ? " | " : " ") << workload_names[i];
            any = true;
        }
    }
    if (!any) { out << " OBSERVING"; }
    out << "\n  Foreground ";
    switch (result.foreground.status) {
    case ForegroundStatus::disabled:
        out << (result.processes_enabled ? "unavailable" : "sampling disabled");
        break;
    case ForegroundStatus::no_window: out << "window unavailable"; break;
    case ForegroundStatus::unverified: out << "identity unverified"; break;
    case ForegroundStatus::verified:
        out << "PID " << result.foreground.identity->pid << " | " << name(result.foreground_decision)
            << " | observed for " << result.foreground_seconds << " s";
        break;
    }
    if (result.processes_enabled) {
        out << " | " << result.foreground_grace_seconds << " s protection grace | process review "
            << (result.foreground_settled ? "passes foreground timing gate" : "held while foreground evidence settles");
    }
    out << '\n';
    if (result.history_status != HistoryStatus::continuous) {
        out << "  Decision history cleared after "
            << (result.history_status == HistoryStatus::gap ? "an observation gap" :
                result.history_status == HistoryStatus::stale_frame ? "a stale observation frame" :
                "an invalid or repeated observation time") << ".\n";
    }
    for (std::size_t i = 0; i < result.resources.size(); ++i) {
        const auto& decision = result.resources[i];
        out << "  " << resource_names[i] << "  " << name(decision.kind) << " | " << reason(decision.reason);
        if (i != index(Resource::storage)) { out << " | pressure " << pressure_state_label(decision.state, decision.pending); }
        if (i == index(Resource::physical_memory)) { out << " | available "; field(out, result.available_ram_mib, " MiB"); }
        if (i == index(Resource::commit)) { out << " | headroom "; field(out, result.commit_headroom_mib, " MiB"); }
        if (i == index(Resource::paging)) {
            out << " | in "; field(out, result.pages_in, " pages/s");
            out << " | out "; field(out, result.pages_out, " pages/s");
        }
        out << '\n';
    }
    if (result.processes_enabled) {
        out << "  Process evidence " << result.assessed << " assessed of " << result.processes_observed << " observed | "
            << result.denied << " access denied | snapshot " << (result.complete_process_snapshot ? "complete" : "incomplete") << '\n';
        if (result.recommendation_count == 0) { out << "  No process qualified for a recommendation.\n"; }
        for (std::size_t i = 0; i < result.rejections.size(); ++i) {
            if (result.rejections[i] != 0) { out << "    " << rejection_names[i] << " (" << result.rejections[i] << ")\n"; }
        }
    }
    if (result.invalidated != 0) { out << "  Prior recommendations invalidated " << result.invalidated << '\n'; }
    for (std::size_t i = 0; result.time && i < result.recommendation_count; ++i) {
        print_candidate(out, result.recommendations[i], *result.time);
    }
    out << "  System modifications NONE\n\n";
    out.flags(flags);
    out.precision(precision);
    out << std::flush;
}

void DecisionReporter::write_if_due(std::ostream& out, const DecisionResult& result, double core_microseconds,
                                    bool final_sample)
{
    timings_[timing_head_] = core_microseconds;
    timing_head_ = (timing_head_ + 1) % timings_.size();
    timing_size_ = std::min(timings_.size(), timing_size_ + 1);
    std::array<DecisionKind, index(Resource::count)> kinds{};
    std::array<std::uint64_t, recommendation_capacity> ids{};
    for (std::size_t i = 0; i < kinds.size(); ++i) { kinds[i] = result.resources[i].kind; }
    for (std::size_t i = 0; i < result.recommendation_count; ++i) { ids[i] = result.recommendations[i].id; }
    bool due = true;
    if (last_report_ && result.time && !final_sample && result.invalidated == 0 &&
        result.history_status == HistoryStatus::continuous && result.foreground.status == last_foreground_.status &&
        result.foreground.identity == last_foreground_.identity && result.foreground_settled == last_settled_) {
        const auto elapsed = (*result.time - *last_report_).count();
        due = elapsed < 0 || elapsed >= 12 || (elapsed >= 4 && (kinds != last_decisions_ || ids != last_ids_));
    }
    if (due) {
        print_decisions(out, result);
        last_report_ = result.time;
        last_foreground_ = result.foreground;
        last_settled_ = result.foreground_settled;
        last_decisions_ = kinds;
        last_ids_ = ids;
    }
    if (final_sample) {
        auto sorted = timings_;
        const auto n = static_cast<std::ptrdiff_t>(timing_size_);
        std::sort(sorted.begin(), sorted.begin() + n);
        const auto median = sorted[static_cast<std::size_t>((n - 1) / 2)] / 2 + sorted[static_cast<std::size_t>(n / 2)] / 2;
        const auto p95 = sorted[static_cast<std::size_t>((n * 95 + 99) / 100 - 1)];
        out << "Decision core timing | " << n << " evaluations | median " << median << " us | p95 " << p95
            << " us | max " << sorted[timing_size_ - 1] << " us\n" << std::flush;
    }
}

} // namespace corebalancer
