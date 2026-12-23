# Roadmap

## Implemented

- **Phase 1** provides native Windows system monitoring, optional process tables, and an explicit monitoring lifecycle. Sampling runs locally under standard-user permissions.
- **Phase 2** adds opt-in resource pressure analysis with bounded history and explainable evidence. [Pressure analysis](pressure-analysis.md)
- **Phase 3** adds opt-in dry-run decisions and foreground protection. The monitor issues system-level advice and checks a bounded process cohort when process monitoring is enabled. [Decision engine](decision-engine.md)
- **Phase 3.5** adds absolute sampling deadlines, pressure continuity diagnostics, and bounded timing summaries. [Monitoring reliability](reliability.md)
- **Phase 4A** exercises a reversible priority lease and controller-loss containment in a separate test executable that owns its disposable worker. [Owned-worker tests](owned-worker-test.md)
- **Diagnostic export** previews bounded timing aggregates and writes them to a user-selected local file after confirmation. [Diagnostic export](reliability.md#export-a-timing-summary)

## Proposed Phase 4B

Phase 4B describes a possible opt-in action boundary for real applications. It calls for verified ownership, explicit approval, fresh evidence, a finite lease, and conditional rollback. The design requires separate owner approval and review before implementation. [Phase 4B design](phase-4-design.md)

## Other proposed work

- Broader Windows compatibility and repeated overhead validation under controlled workloads.

Future work should keep collection and analysis independent and preserve a simple path to OFF. Any proposal that changes system behavior needs separate approval and review. Publication decisions, including licensing and a verified private reporting route, are separate from feature development.
