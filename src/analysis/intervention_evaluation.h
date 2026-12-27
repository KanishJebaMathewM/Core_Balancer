#pragma once

#include <cstdint>

namespace corebalancer {

enum class InterventionEvaluationOutcome {
    beneficial,
    neutral,
    harmful,
    inconclusive,
    insufficient_evidence
};

struct InterventionMeasurement {
    double latency_p50_ms = 0.0;
    double latency_p95_ms = 0.0;
    double latency_p99_ms = 0.0;
    double deadline_misses = 0.0;
    double background_throughput = 0.0;
    double cpu_overhead_percent = 0.0;
};

struct InterventionEvaluationInput {
    InterventionMeasurement baseline;
    InterventionMeasurement intervention;
    InterventionMeasurement post_restore;
    std::uint64_t baseline_samples = 0;
    std::uint64_t intervention_samples = 0;
    std::uint64_t post_restore_samples = 0;
    std::uint64_t minimum_samples = 20;
};

struct InterventionEvaluationResult {
    InterventionEvaluationOutcome outcome = InterventionEvaluationOutcome::insufficient_evidence;
    double estimated_latency_benefit_percent = 0.0;
    double background_throughput_cost_percent = 0.0;
    double confidence = 0.0;
};

InterventionEvaluationResult evaluate_intervention(const InterventionEvaluationInput& input) noexcept;

// Evaluates the observed lease while rollback is still possible.
InterventionEvaluationResult evaluate_live_intervention(const InterventionEvaluationInput& input) noexcept;

} // namespace corebalancer
