# Roadmap

## Implemented

- Native Windows system monitoring with optional process resource tables.
- Read-only data collection, standard-user operation, and local console output.
- Explicit session lifecycle with bounded runs, Ctrl+C shutdown, and cleanup.
- Deterministic unit tests and an opt-in Windows integration check.

## Proposed

- A separate read-only analyzer that consumes bounded sample histories and explains sustained resource pressure using multiple signals.
- Explicitly initiated local diagnostic export with a redacted preview, a user-selected destination, and bounded data retention.
- Broader Windows compatibility and repeated overhead validation under controlled workloads.

Future work should keep collection and analysis independent and preserve a simple path to OFF. Any proposal that changes system behavior needs separate approval and review. Publication decisions, including licensing and a verified private reporting route, are separate from feature development.
