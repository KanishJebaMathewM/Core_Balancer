# Roadmap

## Implemented through Phase 3.5

- **Phase 1** provides native Windows system monitoring, optional process tables, and an explicit monitoring lifecycle. Sampling runs locally under standard-user permissions.
- **Phase 2** adds opt-in resource pressure analysis with bounded history and explainable evidence. [Pressure analysis](pressure-analysis.md)
- **Phase 3** adds opt-in dry-run decisions and foreground protection. The monitor issues system-level advice and checks a bounded process cohort when process monitoring is enabled. [Decision engine](decision-engine.md)
- **Phase 3.5** adds absolute sampling deadlines, pressure continuity diagnostics, and bounded timing summaries. [Monitoring reliability](reliability.md)

## Proposed

- Explicitly initiated local diagnostic export with a redacted preview, a user-selected destination, and bounded data retention.
- Broader Windows compatibility and repeated overhead validation under controlled workloads.

Future work should keep collection and analysis independent and preserve a simple path to OFF. Any proposal that changes system behavior needs separate approval and review. Publication decisions, including licensing and a verified private reporting route, are separate from feature development.
