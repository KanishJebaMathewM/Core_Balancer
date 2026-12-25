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
    "p95_completion_ms",
    "p95_wake_ms",
    "background_units_per_second",
    "monitoring_cpu_overhead_percent",
    "evaluation_benefit_percent",
    "throughput_cost_percent",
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


def main():
    parser = argparse.ArgumentParser(
        description="Summarize independent Phase 4R.3 A/B/C runs with uncertainty."
    )
    parser.add_argument("summary_csv")
    parser.add_argument("--output", help="Write JSON to this path instead of stdout.")
    args = parser.parse_args()

    groups = defaultdict(list)
    with open(args.summary_csv, newline="", encoding="utf-8-sig") as source:
        for row in csv.DictReader(source):
            if row.get("set") != "repeated":
                continue
            groups[(row["contention"], row["configuration"])].append(row)

    report = []
    for (contention, configuration), rows in sorted(groups.items()):
        measurements = {}
        for name in MEASURES:
            values = []
            for row in rows:
                try:
                    value = float(row[name])
                except (KeyError, TypeError, ValueError):
                    continue
                if math.isfinite(value):
                    values.append(value)
            measurements[name] = summarize(values) if values else {"n": 0}
        report.append({
            "contention": contention,
            "configuration": configuration,
            "independent_runs": len(rows),
            "evaluation_outcomes": dict(Counter(row["evaluation"] for row in rows)),
            "measurements": measurements,
        })

    output = json.dumps(report, indent=2, sort_keys=True)
    if args.output:
        with open(args.output, "w", encoding="utf-8") as destination:
            destination.write(output + "\n")
    else:
        print(output)


if __name__ == "__main__":
    main()
