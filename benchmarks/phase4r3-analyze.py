import argparse
import csv
import json
import math
import statistics
from collections import defaultdict, Counter


T_95 = {
    1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571, 6: 2.447,
    7: 2.365, 8: 2.306, 9: 2.262, 10: 2.228, 11: 2.201, 12: 2.179,
    13: 2.160, 14: 2.145, 15: 2.131, 16: 2.120, 17: 2.110, 18: 2.101,
    19: 2.093, 20: 2.086, 21: 2.080, 22: 2.074, 23: 2.069, 24: 2.064,
    25: 2.060, 26: 2.056, 27: 2.052, 28: 2.048, 29: 2.045,
}
MEASURES = (
    "p50_completion_ms",
    "p95_completion_ms",
    "p99_completion_ms",
    "max_completion_ms",
    "p50_wake_ms",
    "p95_wake_ms",
    "p99_wake_ms",
    "max_wake_ms",
    "wake_deadline_miss_rate",
    "intervention_samples",
    "execution_p95_ms",
    "sample_coverage",
    "expected_releases",
    "measured_local_cpu_fraction",
    "pressure_history_seconds",
    "background_units_per_second",
    "monitoring_cpu_overhead_percent",
    "evaluation_benefit_percent",
    "throughput_cost_percent",
    "completion_deadline_miss_rate",
    "monitor_cpu_ms",
    "watchdog_cpu_ms",
    "coordinator_cpu_ms",
    "monitor_working_set_bytes",
    "monitor_private_bytes",
    "watchdog_working_set_bytes",
    "watchdog_private_bytes",
    "journal_transition_ms",
    "journal_append_prepared_ms",
    "journal_append_terminal_ms",
    "journal_reconcile_ms",
    "phase_elapsed_ms",
    "lease_duration_ms",
    "background_units",
    "post_p95_completion_ms",
    "post_throughput",
)


def summarize(values):
    count = len(values)
    mean = statistics.mean(values)
    deviation = statistics.stdev(values) if count > 1 else None
    margin = None
    if deviation is not None:
        critical = T_95.get(count - 1, 1.96 if count >= 30 else None)
        if critical is not None:
            margin = critical * deviation / math.sqrt(count)
    return {
        "n": count,
        "mean": mean,
        "sample_sd": deviation,
        "ci95_low": mean - margin if margin is not None else None,
        "ci95_high": mean + margin if margin is not None else None,
    }


def numeric(row, name):
    try:
        value = float(row[name])
    except (KeyError, TypeError, ValueError):
        return None
    return value if math.isfinite(value) else None


def analyze(rows):
    groups = defaultdict(list)
    blocks = defaultdict(dict)
    for row in rows:
        groups[(row["contention"], row["configuration"])].append(row)
        if row.get("status", "completed") == "completed":
            key = row["contention"], row["repetition"]
            if row["configuration"] in blocks[key]:
                raise ValueError(f"duplicate configuration in block {key}")
            blocks[key][row["configuration"]] = row

    report = []
    for (contention, configuration), attempts in sorted(groups.items()):
        completed = [row for row in attempts if row.get("status", "completed") == "completed"]
        measurements = {}
        for name in MEASURES:
            values = [value for row in completed if (value := numeric(row, name)) is not None]
            measurements[name] = summarize(values) if values else {"n": 0}
        report.append({
            "contention": contention,
            "configuration": configuration,
            "attempts": len(attempts),
            "independent_runs": len(completed),
            "failed_runs": len(attempts) - len(completed),
            "evaluations": dict(Counter(row["evaluation"] for row in completed)),
            "policy_decisions": dict(Counter(row["policy_recommendation"] for row in completed)),
            "measurement_quality": dict(Counter(row.get("comparable_windows", "unrecorded") for row in completed)),
            "applied": sum(row["priority_applied"] == "yes" for row in completed),
            "restored": sum(row["priority_applied"] == "yes" and row["priority_restored"] == "yes"
                            for row in completed),
            "measurements": measurements,
        })

    comparisons = []
    profiles = sorted({profile for profile, _ in groups})
    for profile in profiles:
        for left, right in (("B", "A"), ("C", "B"), ("D", "A"), ("D", "B"), ("D", "C")):
            pair_rows = [(block[left], block[right]) for (workload, _), block in blocks.items()
                         if workload == profile and left in block and right in block]
            measures = {}
            for name in MEASURES:
                diffs = []
                for a, b in pair_rows:
                    a_value, b_value = numeric(a, name), numeric(b, name)
                    if a_value is not None and b_value is not None:
                        diffs.append(a_value - b_value)
                measures[name] = summarize(diffs) if diffs else {"n": 0}
            comparisons.append({"contention": profile, "left": left, "right": right,
                                "pairs": len(pair_rows), "left_minus_right": measures})
    return {"groups": report, "paired_differences": comparisons}


def main():
    parser = argparse.ArgumentParser(
        description="Summarize CoreBalancer experiments and paired block differences."
    )
    parser.add_argument("summary_csv")
    parser.add_argument("--set", choices=("pilot", "repeated"), default="repeated")
    parser.add_argument("--output", help="Write JSON to this path instead of stdout.")
    args = parser.parse_args()

    with open(args.summary_csv, newline="", encoding="utf-8-sig") as source:
        rows = [row for row in csv.DictReader(source) if row["set"] == args.set]
    output = json.dumps(analyze(rows), indent=2, sort_keys=True)
    if args.output:
        with open(args.output, "w", encoding="utf-8") as destination:
            destination.write(output + "\n")
    else:
        print(output)


if __name__ == "__main__":
    main()
