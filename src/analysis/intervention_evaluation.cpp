#include "intervention_evaluation.h"

#include <algorithm>
#include <cmath>

namespace corebalancer {

static InterventionEvaluationResult evaluate(const InterventionEvaluationInput& input, bool live) noexcept
{
    InterventionEvaluationResult result;
    if (input.baseline_samples < input.minimum_samples ||
        input.intervention_samples < input.minimum_samples ||
        (!live && input.post_restore_samples < input.minimum_samples)) {
        result.outcome = InterventionEvaluationOutcome::insufficient_evidence;
        return result;
    }

    const double baseline_latency = input.baseline.latency_p95_ms;
    const double intervention_latency = input.intervention.latency_p95_ms;
    const double restored_latency = live ? baseline_latency : input.post_restore.latency_p95_ms;
    if (!std::isfinite(baseline_latency) || !std::isfinite(intervention_latency) ||
        !std::isfinite(restored_latency) || baseline_latency <= 0.0 ||
        intervention_latency < 0.0 || restored_latency < 0.0 ||
        !std::isfinite(input.baseline.background_throughput) ||
        !std::isfinite(input.intervention.background_throughput) ||
        !std::isfinite(input.post_restore.background_throughput) ||
        !std::isfinite(input.baseline.cpu_overhead_percent) ||
        !std::isfinite(input.intervention.cpu_overhead_percent) ||
        !std::isfinite(input.post_restore.cpu_overhead_percent) ||
        !std::isfinite(input.baseline.deadline_misses) ||
        !std::isfinite(input.intervention.deadline_misses) ||
        !std::isfinite(input.post_restore.deadline_misses) ||
        input.baseline.cpu_overhead_percent < 0.0 ||
        input.intervention.cpu_overhead_percent < 0.0 ||
        input.post_restore.cpu_overhead_percent < 0.0 ||
        input.baseline.deadline_misses < 0.0 ||
        input.intervention.deadline_misses < 0.0 ||
        input.post_restore.deadline_misses < 0.0) {
        result.outcome = InterventionEvaluationOutcome::inconclusive;
        return result;
    }

    result.estimated_latency_benefit_percent =
        (baseline_latency - intervention_latency) / baseline_latency * 100.0;

    const double baseline_throughput = input.baseline.background_throughput;
    if (baseline_throughput <= 0.0 ||
        input.intervention.background_throughput < 0.0) {
        result.outcome = InterventionEvaluationOutcome::inconclusive;
        return result;
    }
    result.background_throughput_cost_percent =
        (baseline_throughput - input.intervention.background_throughput) /
        baseline_throughput * 100.0;

    const double miss_delta = input.intervention.deadline_misses -
                             input.baseline.deadline_misses;
    const double restored_regression_percent =
        (input.post_restore.latency_p95_ms - baseline_latency) / baseline_latency * 100.0;
    const double overhead_delta = input.intervention.cpu_overhead_percent -
                                  input.baseline.cpu_overhead_percent;
    const double sample_ratio = std::min(
        1.0,
        static_cast<double>(std::min({input.baseline_samples,
                                      input.intervention_samples,
                                      live ? input.baseline_samples : input.post_restore_samples})) / 100.0);
    result.confidence = sample_ratio;

    if (result.estimated_latency_benefit_percent >= 5.0 &&
        result.background_throughput_cost_percent <= 2.0 &&
        miss_delta <= 0.0 && overhead_delta <= 2.0 &&
        restored_regression_percent < 5.0) {
        result.outcome = InterventionEvaluationOutcome::beneficial;
    } else if (result.estimated_latency_benefit_percent <= -5.0 ||
               result.background_throughput_cost_percent >= 10.0 ||
               miss_delta > 1.0 || overhead_delta > 2.0 ||
               restored_regression_percent >= 5.0) {
        result.outcome = InterventionEvaluationOutcome::harmful;
    } else if (std::abs(result.estimated_latency_benefit_percent) < 2.0 &&
               std::abs(result.background_throughput_cost_percent) < 2.0 &&
               std::abs(miss_delta) < 0.1 && overhead_delta <= 2.0 &&
               restored_regression_percent < 5.0) {
        result.outcome = InterventionEvaluationOutcome::neutral;
    } else {
        result.outcome = InterventionEvaluationOutcome::inconclusive;
    }
    return result;
}


InterventionEvaluationResult evaluate_intervention(const InterventionEvaluationInput& input) noexcept
{
    return evaluate(input, false);
}

InterventionEvaluationResult evaluate_live_intervention(const InterventionEvaluationInput& input) noexcept
{
    return evaluate(input, true);
}

} // namespace corebalancer
