# Roadmap

## Implemented through Phase 2

- **Phase 1** provides native Windows system monitoring, optional process tables, and an explicit monitoring lifecycle. Sampling runs locally under standard-user permissions.
- **Phase 2** adds opt-in resource pressure analysis with bounded history and explainable evidence. [Pressure analysis](pressure-analysis.md)

## Proposed

- Explicitly initiated local diagnostic export with a redacted preview, a user-selected destination, and bounded data retention.
- Broader Windows compatibility and repeated overhead validation under controlled workloads.

Future work should keep collection and analysis independent and preserve a simple path to OFF. Any proposal that changes system behavior needs separate approval and review. Publication decisions, including licensing and a verified private reporting route, are separate from feature development.
