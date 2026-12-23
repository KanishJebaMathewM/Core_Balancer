#include "decision_engine.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace corebalancer {
namespace {

constexpr std::array primary_metrics{Metric::cpu, Metric::available_percent, Metric::commit_percent,
                                     Metric::paging_rate, Metric::disk_queue};
constexpr std::array active_decisions{DecisionKind::review_background_cpu, DecisionKind::review_memory_consumers,
                                      DecisionKind::review_commit_consumers, DecisionKind::investigate_paging_cause,
                                      DecisionKind::review_background_io};
constexpr std::array ranked_resources{Resource::cpu, Resource::physical_memory, Resource::commit, Resource::storage};

bool valid_identity(ProcessIdentity identity) noexcept
{
    return identity.pid != 0 && identity.creation_100ns != 0;
}

std::optional<double> valid(std::optional<double> value, double max = std::numeric_limits<double>::max()) noexcept
{
    return value && *value >= 0 && *value <= max ? value : std::nullopt;
}

std::optional<double> mib(std::optional<std::uint64_t> value) noexcept
{
    return value ? std::optional<double>(static_cast<double>(*value) / decision_bytes_per_mib) : std::nullopt;
}

PressureTime after(PressureTime now, double seconds) noexcept
{
    return now + std::chrono::duration<double>(seconds);
}

std::optional<double> headroom(std::optional<double> limit, std::optional<double> committed) noexcept
{
    const auto capacity = valid(limit);
    const auto in_use = valid(committed);
    return capacity && *capacity > 0 && in_use ? std::optional<double>(std::max(0.0, *capacity - *in_use)) : std::nullopt;
}

bool same_key(const Recommendation& left, const Recommendation& right) noexcept
{
    return left.identity == right.identity && left.resource == right.resource;
}

bool same_policy(const Recommendation& left, const Recommendation& right) noexcept
{
    return same_key(left, right) && left.kind == right.kind && left.protection == right.protection &&
           left.priority == right.priority;
}

// Compare only candidates for the same resource. Physical units never compete with each other.
bool better(const Recommendation& left, const Recommendation& right) noexcept
{
    if (left.evidence.average != right.evidence.average) {
        return left.evidence.average > right.evidence.average;
    }
    if (left.evidence.seconds != right.evidence.seconds) {
        return left.evidence.seconds > right.evidence.seconds;
    }
    return std::tie(left.identity.pid, left.identity.creation_100ns) <
           std::tie(right.identity.pid, right.identity.creation_100ns);
}

double weighted(double previous, double value, double share) noexcept
{
    return std::clamp(previous + (value - previous) * share, std::min(previous, value), std::max(previous, value));
}

void add_optional(std::optional<double>& average, std::optional<double> value, double weight, double& total) noexcept
{
    if (value) {
        total += weight;
        average = weighted(average.value_or(*value), *value, weight / total);
    }
}

ResourceDecision policy(const PressureResult& pressure, Resource resource, const DecisionConfig& config) noexcept
{
    const auto i = index(resource);
    const auto& assessment = pressure.resources[i];
    const auto& stats = pressure.metrics[index(primary_metrics[i])];
    ResourceDecision decision;
    decision.state = assessment.state;
    decision.pending = pending_severity(assessment);
    decision.measurement = assessment.confidence;
    decision.current = valid(stats.current, resource == Resource::cpu || resource == Resource::physical_memory
                                          ? 100.0 : std::numeric_limits<double>::max());
    decision.coverage = stats.windows.front().coverage;
    decision.evidence_seconds = assessment.continuous_seconds;
    if (resource == Resource::storage) {
        const auto available = [&](Metric metric) {
            const auto& observation = pressure.metrics[index(metric)];
            return valid(observation.current) && observation.windows.front().coverage >= config.minimum_coverage;
        };
        if (pressure.storage_activity != StorageActivity::insufficient && available(Metric::disk_queue) &&
            available(Metric::disk_read) && available(Metric::disk_write)) {
            decision.coverage = std::min({decision.coverage,
                pressure.metrics[index(Metric::disk_read)].windows.front().coverage,
                pressure.metrics[index(Metric::disk_write)].windows.front().coverage});
            decision.evidence_seconds = std::min({stats.windows.front().valid_seconds,
                pressure.metrics[index(Metric::disk_read)].windows.front().valid_seconds,
                pressure.metrics[index(Metric::disk_write)].windows.front().valid_seconds});
            decision.kind = pressure.storage_activity == StorageActivity::observed
                ? DecisionKind::review_background_io : DecisionKind::no_action;
            decision.reason = DecisionReason::storage_activity_only;
        }
        return decision;
    }
    if (!decision.current || assessment.state == State::unknown) {
        return decision;
    }
    if (assessment.state == State::recovering) {
        decision.kind = DecisionKind::recovery_in_progress;
        decision.reason = DecisionReason::recovering;
        return decision;
    }
    if (assessment.state == State::warming_up || assessment.confidence < Confidence::medium ||
        !(decision.coverage >= config.minimum_coverage)) {
        decision.kind = DecisionKind::continue_observing;
        decision.reason = DecisionReason::warming_up;
        return decision;
    }
    if (assessment.state == State::normal) {
        decision.kind = decision.pending == Severity::none ? DecisionKind::no_action : DecisionKind::continue_observing;
        decision.reason = decision.pending == Severity::none ? DecisionReason::within_policy : DecisionReason::pending_pressure;
        return decision;
    }
    const auto required_seconds = resource == Resource::paging ? config.minimum_paging_seconds : config.minimum_pressure_seconds;
    if (!assessment.current_meets_elevated || !(assessment.continuous_thresholds.elevated >= required_seconds) ||
        !(assessment.continuous_seconds >= required_seconds)) {
        decision.kind = DecisionKind::continue_observing;
        decision.reason = DecisionReason::pressure_disagrees;
        return decision;
    }
    decision.kind = active_decisions[i];
    decision.evidence_seconds = assessment.continuous_thresholds.elevated;
    decision.reason = resource != Resource::paging ? DecisionReason::pressure_agrees :
        (pressure.low_ram_with_page_ins ? DecisionReason::paging_with_low_ram : DecisionReason::paging_cause_unknown);
    return decision;
}

void classify(DecisionResult& result, const DecisionConfig& config) noexcept
{
    auto& flags = result.workload;
    const auto kind = [&](Resource resource) { return result.resources[index(resource)].kind; };
    flags[index(Workload::interactive)] = result.foreground.status == ForegroundStatus::verified;
    flags[index(Workload::cpu_intensive)] = kind(Resource::cpu) == DecisionKind::review_background_cpu;
    flags[index(Workload::memory_pressure)] = kind(Resource::physical_memory) == DecisionKind::review_memory_consumers ||
                                             kind(Resource::commit) == DecisionKind::review_commit_consumers;
    flags[index(Workload::paging_intensive)] = kind(Resource::paging) == DecisionKind::investigate_paging_cause;
    flags[index(Workload::io_intensive_activity)] = kind(Resource::storage) == DecisionKind::review_background_io;
    std::size_t active = 0;
    bool quiet = true;
    for (std::size_t i = 0; i < index(Resource::storage); ++i) {
        const auto decision = result.resources[i].kind;
        active += decision == active_decisions[i] ? 1u : 0u;
        quiet = quiet && decision == DecisionKind::no_action;
        flags[index(Workload::recovering)] |= decision == DecisionKind::recovery_in_progress;
        flags[index(Workload::insufficient_data)] |= decision == DecisionKind::insufficient_evidence ||
                                                    decision == DecisionKind::continue_observing;
    }
    flags[index(Workload::mixed_pressure)] = active >= 2;
    const auto cpu = result.resources[index(Resource::cpu)].current;
    flags[index(Workload::low_activity)] = quiet && kind(Resource::storage) == DecisionKind::no_action &&
                                           cpu && *cpu <= config.quiet_cpu_percent;
}

} // namespace

void DecisionConfig::validate() const
{
    const auto within = [](double value, double min, double max) { return value >= min && value <= max; };
    if (!within(evidence_window_seconds, 1, 60) ||
        !within(minimum_contribution_seconds, 1, evidence_window_seconds) ||
        !within(minimum_coverage, 0.01, 1) || minimum_observations < 2 || minimum_observations > decision_history_samples ||
        !within(max_gap_seconds, 1, 8) || !within(foreground_grace_seconds, 1, 120) ||
        !within(recommendation_ttl_seconds, 1, max_gap_seconds) || !within(cooldown_seconds, 1, 120) ||
        !within(minimum_pressure_seconds, 1, 60) || !within(minimum_high_cpu_seconds, minimum_pressure_seconds, 60) ||
        !within(minimum_paging_seconds, 1, 60) || !within(minimum_cpu_percent, 0.01, 100) ||
        !within(minimum_cpu_share, 0.001, 1) || !within(quiet_cpu_percent, 0, 100) ||
        !within(minimum_memory_mib, 1, 1024 * 1024) || !within(minimum_memory_share, 0.0001, 1) ||
        !within(minimum_transfer_bytes_per_second, 1, 1e12)) {
        throw std::invalid_argument("Invalid decision policy configuration");
    }
}

DecisionEngine::DecisionEngine(DecisionConfig config) : config_(config)
{
    config_.validate();
    tracks_.reserve(decision_cohort_size);
}

std::size_t DecisionEngine::IdentityHash::operator()(ProcessIdentity identity) const noexcept
{
    const auto creation = std::hash<std::uint64_t>{}(identity.creation_100ns);
    return creation ^ (std::hash<std::uint32_t>{}(identity.pid) + std::size_t{0x9e3779b9} +
                       (creation << 6) + (creation >> 2));
}

const DecisionEngine::Point& DecisionEngine::Track::at(std::size_t offset) const noexcept
{
    return points[(head + offset) % points.size()];
}

void DecisionEngine::Track::push(Point point, double horizon) noexcept
{
    const auto pop = [&] { head = (head + 1) % points.size(); --size; };
    while (size > 1 && (point.time - at(1).time).count() >= horizon) { pop(); }
    if (size == points.size()) { pop(); }
    points[(head + size) % points.size()] = point;
    ++size;
}

void DecisionEngine::reset_history(bool keep_recent_foreground) noexcept
{
    tracks_.clear();
    foreground_since_.reset();
    if (!keep_recent_foreground) {
        recent_size_ = 0;
        foreground_overflow_.reset();
    }
    retired_size_ = retired_head_ = 0;
    cooldown_overflow_.reset();
    scheduling_cooldown_.reset();
}

void DecisionEngine::update_foreground(const DecisionProcessFrame* frame, const ForegroundObservation& previous,
                                       PressureTime now)
{
    if (frame) { result_.foreground = frame->foreground; }
    auto& foreground = result_.foreground;
    if (foreground.status != ForegroundStatus::verified || !foreground.identity || !valid_identity(*foreground.identity)) {
        if (foreground.status == ForegroundStatus::verified) { foreground.status = ForegroundStatus::unverified; }
        foreground.identity.reset();
    }

    auto end = recent_.begin() + static_cast<std::ptrdiff_t>(recent_size_);
    end = std::remove_if(recent_.begin(), end, [&](const auto& entry) {
        return (now - entry.last_seen).count() >= config_.foreground_grace_seconds;
    });
    recent_size_ = static_cast<std::size_t>(end - recent_.begin());
    const auto remember = [&](ProcessIdentity identity) {
        auto last = recent_.begin() + static_cast<std::ptrdiff_t>(recent_size_);
        auto found = std::find_if(recent_.begin(), last, [&](const auto& entry) { return entry.identity == identity; });
        if (found == last) {
            if (recent_size_ == recent_.size()) {
                foreground_overflow_ = after(now, config_.foreground_grace_seconds);
                found = std::min_element(recent_.begin(), last, [](const auto& a, const auto& b) {
                    return a.last_seen < b.last_seen;
                });
            } else {
                ++recent_size_;
            }
        }
        *found = {identity, now};
    };
    const bool unchanged = previous.identity && foreground.identity && *previous.identity == *foreground.identity;
    if (previous.identity && !unchanged) { remember(*previous.identity); }
    if (!foreground.identity) {
        foreground_since_.reset();
        return;
    }
    if (!unchanged || !foreground_since_) { foreground_since_ = now; }
    remember(*foreground.identity);
    result_.foreground_decision = DecisionKind::protect_foreground;
    result_.foreground_seconds = (now - *foreground_since_).count();
    result_.foreground_settled = (!foreground_overflow_ || now >= *foreground_overflow_) &&
                                  result_.foreground_seconds >= config_.foreground_grace_seconds;
}

ProtectionAssessment DecisionEngine::protect(const ProcessDecisionObservation& row, bool identity_ok) const
{
    if (!identity_ok) { return {Protection::unknown, Rejection::unknown_identity}; }
    if (result_.foreground.identity && *result_.foreground.identity == row.identity) {
        return {Protection::protected_process, Rejection::current_foreground};
    }
    const auto end = recent_.begin() + static_cast<std::ptrdiff_t>(recent_size_);
    if (std::any_of(recent_.begin(), end, [&](const auto& entry) { return entry.identity == row.identity; })) {
        return {Protection::recent_foreground, Rejection::recent_foreground};
    }
    if (row.self || row.critical == true || row.role == ProcessRole::protected_role || row.association == Association::related) {
        return {Protection::protected_process, Rejection::self_or_protected};
    }
    if (row.ownership == Ownership::other_user_or_session) {
        return {Protection::ineligible, Rejection::different_owner_or_session};
    }
    if (row.ownership != Ownership::same_user_session) {
        return {Protection::unknown, Rejection::unknown_ownership};
    }
    if (!row.critical) {
        return {Protection::unknown, Rejection::unknown_critical_status};
    }
    if (row.role != ProcessRole::ordinary_background || row.association != Association::independent) {
        return {Protection::review_only, Rejection::association_or_role_unknown};
    }
    if (!result_.foreground_settled) {
        return {Protection::review_only, Rejection::foreground_unsettled};
    }
    if (!row.simulation_opt_in) { return {Protection::review_only, Rejection::permission_missing, true}; }
    if (row.priority != SchedulingClass::normal) { return {Protection::review_only, Rejection::existing_priority, true}; }
    return {Protection::simulation_eligible, std::nullopt, true};
}

ProcessEvidenceSummary DecisionEngine::evaluate(const Track& track, Resource resource,
                                                const PressureResult& pressure) const
{
    ProcessEvidenceSummary summary;
    if (track.size < 2) { return summary; }
    const auto& current = track.at(track.size - 1);
    const auto& total = pressure.metrics[index(resource == Resource::commit ? Metric::commit_limit_mib
                                                                           : Metric::physical_total_mib)].current;
    const double memory_floor = std::max(config_.minimum_memory_mib, valid(total).value_or(0) * config_.minimum_memory_share);
    double system_cpu = 0;
    double read_weight = 0;
    double write_weight = 0;
    for (std::size_t i = track.size - 1; i > 0; --i) {
        const auto& newer = track.at(i);
        const auto& older = track.at(i - 1);
        const double elapsed = (newer.time - older.time).count();
        if (!(elapsed > 0 && elapsed <= config_.max_gap_seconds)) { break; }
        const double remaining = config_.evidence_window_seconds - (current.time - newer.time).count();
        if (!(remaining > 0)) { break; }

        double support = elapsed;
        std::optional<double> value;
        if (resource == Resource::cpu) {
            if (!newer.cpu || !newer.system_cpu || *newer.cpu > *newer.system_cpu ||
                *newer.cpu < config_.minimum_cpu_percent || *newer.cpu < *newer.system_cpu * config_.minimum_cpu_share) { break; }
            value = newer.cpu;
            support = std::min(elapsed, newer.cpu_seconds.value_or(0));
        } else if (resource == Resource::storage) {
            if (!newer.read || !newer.write) { break; }
            value = std::max(*newer.read, *newer.write);
            if (*value < config_.minimum_transfer_bytes_per_second) { break; }
            support = std::min(elapsed, newer.io_seconds.value_or(0));
        } else {
            if (!valid(total) || *total <= 0) { break; }
            const bool commit = resource == Resource::commit;
            value = commit ? older.priv : older.working;
            const auto latest = commit ? newer.priv : newer.working;
            if (!value || !latest || *value < memory_floor || *latest < memory_floor) { break; }
        }

        if (support < elapsed * config_.minimum_coverage) { break; }
        const double weight = std::min(remaining, support);
        summary.seconds += weight;
        const double fraction = weight / summary.seconds;
        summary.average = weighted(summary.average, *value, fraction);
        ++summary.observations;
        if (resource == Resource::cpu) {
            system_cpu = weighted(system_cpu, *newer.system_cpu, fraction);
        }
        if (resource == Resource::storage) {
            add_optional(summary.read_bytes_per_second, newer.read, weight, read_weight);
            add_optional(summary.write_bytes_per_second, newer.write, weight, write_weight);
        }
        if (resource == Resource::physical_memory) { summary.working_change_mib = *current.working - *older.working; }
    }
    if (summary.observations != 0) { ++summary.observations; }
    summary.coverage = std::min(1.0, summary.seconds / config_.evidence_window_seconds);
    if (system_cpu > 0) { summary.cpu_busy_share = summary.average / system_cpu; }
    summary.working_mib = current.working;
    summary.private_mib = current.priv;
    return summary;
}

void DecisionEngine::evaluate_processes(const DecisionProcessFrame& frame, const PressureResult& pressure)
{
    result_.processes_enabled = true;
    result_.complete_process_snapshot = frame.complete && frame.size <= frame.rows.size();
    result_.processes_observed = frame.observed;
    result_.denied = frame.denied;
    result_.rejections[index(Rejection::unknown_identity)] = frame.unverified;
    if (!result_.complete_process_snapshot) {
        tracks_.clear();
        return;
    }

    const auto end = frame.rows.begin() + static_cast<std::ptrdiff_t>(frame.size);
    std::array<std::uint32_t, decision_cohort_size> pids{};
    const auto pids_end = std::transform(frame.rows.begin(), end, pids.begin(),
                                       [](const auto& row) { return row.identity.pid; });
    std::sort(pids.begin(), pids_end);
    const auto identity_ok = [&](const auto& row) {
        const auto range = std::equal_range(pids.begin(), pids_end, row.identity.pid);
        return row.verified && valid_identity(row.identity) && range.second - range.first == 1;
    };
    // Remove the previous identities first so the map cannot transiently exceed the cohort cap.
    std::array<ProcessIdentity, decision_cohort_size> identities{};
    std::size_t identity_count = 0;
    for (auto row = frame.rows.begin(); row != end; ++row) {
        if (identity_ok(*row)) { identities[identity_count++] = row->identity; }
    }
    const auto id_end = identities.begin() + static_cast<std::ptrdiff_t>(identity_count);
    const auto identity_order = [](const auto& a, const auto& b) {
        return std::tie(a.pid, a.creation_100ns) < std::tie(b.pid, b.creation_100ns);
    };
    std::sort(identities.begin(), id_end, identity_order);
    for (auto it = tracks_.begin(); it != tracks_.end();) {
        if (!std::binary_search(identities.begin(), id_end, it->first, identity_order)) {
            it = tracks_.erase(it);
        } else {
            ++it;
        }
    }

    std::array<std::array<Recommendation, recommendations_per_resource>, ranked_resources.size()> ranked{};
    std::array<std::size_t, ranked_resources.size()> sizes{};
    const auto now = *result_.time;
    const auto system_cpu = valid(pressure.metrics[index(Metric::cpu)].current, 100);
    const bool schedulable_system = result_.resources[index(Resource::cpu)].state == State::high &&
        pressure.resources[index(Resource::cpu)].current_meets_high &&
        pressure.resources[index(Resource::cpu)].continuous_thresholds.high >= config_.minimum_high_cpu_seconds &&
        result_.resources[index(Resource::physical_memory)].kind == DecisionKind::no_action &&
        result_.resources[index(Resource::commit)].kind == DecisionKind::no_action &&
        result_.resources[index(Resource::paging)].kind == DecisionKind::no_action &&
        result_.resources[index(Resource::storage)].kind == DecisionKind::no_action;

    for (auto row = frame.rows.begin(); row != end; ++row) {
        const auto assessment = protect(*row, identity_ok(*row));
        result_.process_assessments[result_.assessed++] = {row->identity, assessment};
        if (assessment.reason) { ++result_.rejections[index(*assessment.reason)]; }
        // Only rows eligible for ranking need a retained contribution history.
        if (!assessment.diagnostic_eligible) {
            tracks_.erase(row->identity);
            continue;
        }
        auto& track = tracks_[row->identity];
        if (track.protection.status != assessment.status || track.protection.reason != assessment.reason ||
            track.priority != row->priority) { track.size = track.head = 0; }
        track.protection = assessment;
        track.priority = row->priority;
        track.push({now, valid(row->cpu_percent, 100), system_cpu, valid(row->cpu_seconds, config_.max_gap_seconds),
                    mib(row->working_bytes), mib(row->private_bytes), valid(row->read_bytes_per_second),
                    valid(row->write_bytes_per_second), valid(row->io_seconds, config_.max_gap_seconds)},
                   config_.evidence_window_seconds);
        for (std::size_t r = 0; r < ranked_resources.size(); ++r) {
            const auto resource = ranked_resources[r];
            const auto& system = result_.resources[index(resource)];
            if (system.kind != active_decisions[index(resource)]) { continue; }
            auto evidence = evaluate(track, resource, pressure);
            if (evidence.observations < config_.minimum_observations || evidence.coverage < config_.minimum_coverage ||
                evidence.seconds < config_.minimum_contribution_seconds) {
                ++result_.rejections[index(Rejection::insufficient_process_evidence)];
                continue;
            }
            Recommendation item;
            item.resource = resource;
            item.kind = system.kind;
            item.identity = row->identity;
            item.protection = assessment.status;
            item.priority = row->priority;
            item.measurement = system.measurement;
            item.attribution = evidence.coverage >= 0.95 && evidence.observations >= 8 ? Confidence::high : Confidence::medium;
            item.evidence = evidence;
            if (resource == Resource::cpu) {
                item.against_intervention = assessment.reason;
                if (!item.against_intervention && !schedulable_system) {
                    item.against_intervention = Rejection::mixed_or_recovery;
                    ++result_.rejections[index(Rejection::mixed_or_recovery)];
                }
            }
            auto& list = ranked[r];
            auto& count = sizes[r];
            const auto last = list.begin() + static_cast<std::ptrdiff_t>(count);
            const auto position = std::lower_bound(list.begin(), last, item, better);
            if (position == list.end()) { continue; }
            if (count == list.size()) {
                std::move_backward(position, last - 1, last);
            } else {
                std::move_backward(position, last, last + 1);
                ++count;
            }
            *position = item;
        }
    }

    // Only the leading CPU candidate can qualify for a hypothetical scheduling proposal.
    if (sizes.front() != 0) {
        auto& leader = ranked.front().front();
        if (leader.protection == Protection::simulation_eligible && schedulable_system) {
            leader.kind = DecisionKind::consider_below_normal_priority;
            leader.rationale = DecisionReason::simulated_scheduling_review;
            leader.risk = Risk::moderate;
            leader.suitability = Confidence::low;
            leader.eligibility = Eligibility::hypothetical;
            leader.owner_approval = true;
        }
    }
    for (std::size_t r = 0; r < ranked.size(); ++r) {
        for (std::size_t i = 0; i < sizes[r]; ++i) {
            result_.recommendations[result_.recommendation_count++] = ranked[r][i];
        }
    }
}

void DecisionEngine::update_recommendations(const DecisionResult& previous)
{
    const auto now = *result_.time;
    while (retired_size_ != 0 && (now - retired_[retired_head_].time).count() >= config_.cooldown_seconds) {
        retired_head_ = (retired_head_ + 1) % retired_.size();
        --retired_size_;
    }
    const auto prior_end = previous.recommendations.begin() + static_cast<std::ptrdiff_t>(previous.recommendation_count);
    const auto fresh_end = result_.recommendations.begin() + static_cast<std::ptrdiff_t>(result_.recommendation_count);
    const auto prior_proposal = std::find_if(previous.recommendations.begin(), prior_end, [](const auto& item) {
        return item.kind == DecisionKind::consider_below_normal_priority;
    });
    if (prior_proposal != prior_end && (now >= prior_proposal->expires ||
        std::none_of(result_.recommendations.begin(), fresh_end, [&](const auto& item) {
            return same_policy(*prior_proposal, item);
        }))) {
        scheduling_cooldown_ = after(now, config_.cooldown_seconds);
    }
    if (scheduling_cooldown_ && now < *scheduling_cooldown_) {
        for (auto item = result_.recommendations.begin(); item != fresh_end; ++item) {
            if (item->kind != DecisionKind::consider_below_normal_priority) { continue; }
            item->kind = DecisionKind::review_background_cpu;
            item->rationale = DecisionReason::sustained_contribution;
            item->risk = Risk::low;
            item->suitability = Confidence::insufficient;
            item->eligibility = Eligibility::diagnostic_only;
            item->against_intervention = Rejection::cooldown;
            item->owner_approval = false;
        }
    }
    for (auto prior = previous.recommendations.begin(); prior != prior_end; ++prior) {
        if (now < prior->expires && std::any_of(result_.recommendations.begin(), fresh_end,
            [&](const auto& item) { return same_policy(*prior, item); })) { continue; }
        ++result_.invalidated;
        if (retired_size_ == retired_.size()) {
            cooldown_overflow_ = after(now, config_.cooldown_seconds);
            retired_head_ = (retired_head_ + 1) % retired_.size();
            --retired_size_;
        }
        retired_[(retired_head_ + retired_size_) % retired_.size()] = {prior->identity, prior->resource, now};
        ++retired_size_;
    }

    std::size_t kept = 0;
    for (auto fresh = result_.recommendations.begin(); fresh != fresh_end; ++fresh) {
        const auto previous_match = std::find_if(previous.recommendations.begin(), prior_end, [&](const auto& item) {
            return now < item.expires && same_policy(*fresh, item);
        });
        if (previous_match == prior_end) {
            bool cooling = cooldown_overflow_ && now < *cooldown_overflow_;
            for (std::size_t i = 0; !cooling && i < retired_size_; ++i) {
                const auto& entry = retired_[(retired_head_ + i) % retired_.size()];
                cooling = entry.resource == fresh->resource && entry.identity == fresh->identity;
            }
            if (cooling) {
                ++result_.rejections[index(Rejection::cooldown)];
                continue;
            }
        }
        fresh->id = previous_match == prior_end ? next_id_++ : previous_match->id;
        fresh->expires = after(now, config_.recommendation_ttl_seconds);
        result_.recommendations[kept++] = *fresh;
    }
    result_.recommendation_count = kept;
}

const DecisionResult& DecisionEngine::observe(const PressureResult& pressure, const DecisionProcessFrame* processes,
                                              std::optional<PressureTime> evaluated_at)
{
    const auto previous = result_;
    result_ = {};
    result_.foreground_grace_seconds = config_.foreground_grace_seconds;
    const bool invalid = !pressure.time || !std::isfinite(pressure.time->time_since_epoch().count()) ||
        pressure.input_status == InputStatus::invalid_time || pressure.input_status == InputStatus::backward_time ||
        pressure.input_status == InputStatus::duplicate || (previous.time && *pressure.time <= *previous.time) ||
        (evaluated_at && (!std::isfinite(evaluated_at->time_since_epoch().count()) || *evaluated_at < *pressure.time));
    const bool stale = !invalid && evaluated_at &&
        (*evaluated_at - *pressure.time).count() >= config_.recommendation_ttl_seconds;
    if (invalid || stale) {
        reset_history();
        result_.history_status = stale ? HistoryStatus::stale_frame : HistoryStatus::invalid_clock;
        result_.invalidated = previous.recommendation_count;
        result_.workload[index(Workload::insufficient_data)] = true;
        return result_;
    }

    const auto now = *pressure.time;
    result_.time = now;
    const bool gap = pressure.input_status == InputStatus::observation_gap ||
        (previous.time && (now - *previous.time).count() > config_.max_gap_seconds);
    if (gap) {
        reset_history(true);
        result_.history_status = HistoryStatus::gap;
    }

    for (std::size_t i = 0; i < result_.resources.size(); ++i) {
        result_.resources[i] = policy(pressure, static_cast<Resource>(i), config_);
    }
    result_.available_ram_mib = valid(pressure.metrics[index(Metric::available_mib)].current);
    result_.commit_headroom_mib = headroom(pressure.metrics[index(Metric::commit_limit_mib)].current,
                                           pressure.metrics[index(Metric::committed_mib)].current);
    result_.pages_in = valid(pressure.metrics[index(Metric::pages_in)].current);
    result_.pages_out = valid(pressure.metrics[index(Metric::pages_out)].current);
    result_.storage = pressure.storage_activity;
    const bool recent_previous = previous.time && (now - *previous.time).count() < config_.foreground_grace_seconds;
    update_foreground(processes && processes->complete ? processes : nullptr,
                      !gap || recent_previous ? previous.foreground : ForegroundObservation{}, now);
    classify(result_, config_);
    if (processes) {
        evaluate_processes(*processes, pressure);
    } else {
        tracks_.clear();
    }
    update_recommendations(previous);
    return result_;
}

} // namespace corebalancer
