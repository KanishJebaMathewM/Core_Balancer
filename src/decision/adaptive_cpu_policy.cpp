#include "adaptive_cpu_policy.h"

#include <algorithm>
#include <cmath>

namespace corebalancer {
using namespace std::chrono_literals;

void CpuWorkloadHistory::record(CpuObservation sample) noexcept
{
    const auto fraction = [](double value) { return value >= 0 && value <= 1.05; };
    if (sample.duration < 400ms || sample.duration > 750ms ||
        !fraction(sample.background_cpu) || !fraction(sample.occupied_cpu) ||
        sample.background_cpu > sample.occupied_cpu ||
        !std::isfinite(sample.latency_jobs_per_second) || sample.latency_jobs_per_second < 0) {
        count_ = 0;
        continuous_ = {};
        return;
    }
    if (count_ != 0) {
        const auto last = observations_[(next_ + observations_.size() - 1) % observations_.size()].end;
        const auto gap = sample.end - sample.duration - last;
        if (gap < -20ms || gap > 20ms) {
            count_ = 0;
            continuous_ = {};
        }
    }
    continuous_ += sample.duration;
    observations_[next_] = sample;
    next_ = (next_ + 1) % observations_.size();
    count_ = std::min(count_ + 1, observations_.size());
}

CpuWorkloadHistory::Summary CpuWorkloadHistory::summarize() const noexcept
{
    Summary result;
    if (count_ == 0) { return result; }
    double active = 0, saturated = 0, square = 0, latency_active = 0;
    double latency_rate = 0, latency_square = 0;
    double permitted_cpu = 0;
    double permitted_coverage = 0;
    result.continuous_seconds = std::chrono::duration<double>(continuous_).count();
    result.end = observations_[(next_ + observations_.size() - 1) % observations_.size()].end;
    for (std::size_t i = 0; i < count_; ++i) {
        const auto& s = observations_[(next_ + observations_.size() - count_ + i) % observations_.size()];
        const double seconds = std::chrono::duration<double>(s.duration).count();
        result.seconds += seconds;
        result.background_cpu += s.background_cpu * seconds;
        result.occupied_cpu += s.occupied_cpu * seconds;
        square += s.background_cpu * s.background_cpu * seconds;
        active += s.background_cpu >= 0.15 ? seconds : 0;
        saturated += s.occupied_cpu >= 0.75 ? seconds : 0;
        latency_active += s.latency_jobs_per_second >= 5 ? seconds : 0;
        latency_rate += s.latency_jobs_per_second * seconds;
        latency_square += s.latency_jobs_per_second * s.latency_jobs_per_second * seconds;
        if (s.permitted_cpu_fraction && *s.permitted_cpu_fraction >= 0 && *s.permitted_cpu_fraction <= 1) {
            permitted_cpu += *s.permitted_cpu_fraction * seconds;
            permitted_coverage += seconds;
        }
    }
    if (permitted_coverage == result.seconds) {
        result.permitted_cpu_fraction = permitted_cpu / permitted_coverage;
    }
    result.background_cpu /= result.seconds;
    result.occupied_cpu /= result.seconds;
    if (result.seconds < 5) {
        result.background = CpuWorkload::short_lived;
    } else if (result.seconds >= 30) {
        const auto duty = active / result.seconds;
        const auto variance = square / result.seconds - result.background_cpu * result.background_cpu;
        const auto latency_mean = latency_rate / result.seconds;
        const auto latency_variance = latency_square / result.seconds - latency_mean * latency_mean;
        result.background = duty < 0.10 ? CpuWorkload::idle :
            duty >= 0.9 && variance <= 0.025 && saturated / result.seconds >= 0.9 &&
                result.background_cpu >= 0.55 ? CpuWorkload::sustained : CpuWorkload::bursty;
        if (latency_active / result.seconds >= 0.9 && latency_variance <= 0.25 * latency_mean * latency_mean) {
            result.latency = CpuWorkload::periodic;
        }
    }
    return result;
}

CpuEligibilityChecks failed_cpu_gates(const AdaptiveCpuEvidence& evidence, CpuClock::time_point now) noexcept
{
    CpuEligibilityChecks failed{};
    const auto set = [&](CpuEligibility gate, bool value) {
        failed[static_cast<std::size_t>(gate)] = value;
    };
    const auto& workload = evidence.workload;
    const auto capacity = static_cast<double>(evidence.available_processors);
    set(CpuEligibility::unsafe_identity, !evidence.exact_owned_identity);
    set(CpuEligibility::foreground, !evidence.foreground_verified_clear);
    set(CpuEligibility::active_lease, evidence.lease_active);
    set(CpuEligibility::unknown_capacity, capacity == 0);
    set(CpuEligibility::insufficient_evidence, workload.seconds < 30 || !evidence.baseline_comparable);
    set(CpuEligibility::stale_evidence, now < workload.end || now - workload.end > 2s);
    set(CpuEligibility::incomplete_pressure_history, !evidence.pressure_history_complete);
    set(CpuEligibility::unmeasured_pressure, !workload.permitted_cpu_fraction);
    // Both local busy time and its attributable share must support intervention.
    set(CpuEligibility::low_pressure, (workload.permitted_cpu_fraction && *workload.permitted_cpu_fraction < 0.75) ||
        (capacity > 0 && workload.occupied_cpu / capacity < 0.75));
    set(CpuEligibility::unsuitable_background, workload.background != CpuWorkload::sustained);
    set(CpuEligibility::latency_inactive, workload.latency != CpuWorkload::periodic);
    set(CpuEligibility::excessive_cost,
        !(evidence.estimated_background_cost >= 0 && evidence.estimated_background_cost <= 0.10));
    return failed;
}

CpuEligibility recommend_cpu(const AdaptiveCpuEvidence& evidence, CpuClock::time_point now) noexcept
{
    constexpr std::array order{
        CpuEligibility::unsafe_identity, CpuEligibility::foreground, CpuEligibility::active_lease,
        CpuEligibility::unknown_capacity, CpuEligibility::insufficient_evidence, CpuEligibility::stale_evidence,
        CpuEligibility::incomplete_pressure_history, CpuEligibility::unmeasured_pressure,
        CpuEligibility::low_pressure, CpuEligibility::unsuitable_background, CpuEligibility::latency_inactive,
        CpuEligibility::excessive_cost};
    const auto failed = failed_cpu_gates(evidence, now);
    for (const auto gate : order) {
        if (failed[static_cast<std::size_t>(gate)]) { return gate; }
    }
    return CpuEligibility::recommend;
}

std::string_view eligibility_reason(CpuEligibility value) noexcept
{
    switch (value) {
    case CpuEligibility::recommend: return "sustained local pressure with recurring latency work";
    case CpuEligibility::insufficient_evidence: return "incomplete continuous observations or unstable baseline";
    case CpuEligibility::stale_evidence: return "stale workload evidence";
    case CpuEligibility::unsafe_identity: return "owned process identity not verified";
    case CpuEligibility::foreground: return "foreground protection";
    case CpuEligibility::active_lease: return "lease already active";
    case CpuEligibility::unknown_capacity: return "processor capacity unknown";
    case CpuEligibility::low_pressure: return "low sustained pressure on available processors";
    case CpuEligibility::unsuitable_background: return "background workload not sustained";
    case CpuEligibility::latency_inactive: return "recurring latency work not established";
    case CpuEligibility::count: break;
    case CpuEligibility::incomplete_pressure_history: return "incomplete production pressure history";
    case CpuEligibility::unmeasured_pressure: return "permitted processor pressure unavailable";
    case CpuEligibility::excessive_cost: return "background work cost unknown or excessive";
    }
    return "unknown eligibility";
}

} // namespace corebalancer
