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

Phase 4B.1 through the policy, journal, and identity-verification infrastructure is now implemented behind a disabled active-mutation boundary. The normal executable remains read-only and refuses `--enable-active-actions`. Phase 4B.4 external mutation and Phase 4B.5 operational recovery remain separate approved milestones.

## Phase 4H engineering hardening

Phase 4H adds CMake/CTest build authority, a versioned and locked journal protocol,
explicit PID-and-creation-time authorization, fake-only execution control, adversarial
tests, benchmark orchestration and warning/sanitizer build options. External-process
mutation remains disabled. Controlled disposable-worker execution still requires a
separate Phase 4B.4 approval.

Phase 4H.8 adds a native C++17 recovery state machine and deterministic subprocess
crash/journal exercises. A test-only owned-worker adapter now drives the hardened
controller and Emergency OFF restoration. Independent watchdog process behavior,
crash-transition evidence, 1,000-sample benchmarks and coverage must be recorded
before any external-process experiment gate is recommended.

Phase 5 foundation now includes a bounded synthetic responsiveness probe and
deterministic intervention evaluation. The evaluator is platform-independent and
has not enabled adaptive or production mutations.

## Phase 4R.3 controlled optimization effectiveness

A separate Windows benchmark target and PowerShell orchestrator now compare
default scheduling, live monitoring/recommendations, and a forced priority lease
against owned disposable workers. The intervention evaluator is connected to
measured baseline, intervention, and post-restoration windows. The harness and
native watchdog remain test-only. The completed repeated campaign ran 45
randomized A/B/C trials: all 15 forced experimental priority leases were restored,
with three outcomes classified beneficial and twelve harmful. These exploratory
per-run classifications and descriptive variability analysis do not establish
optimization effectiveness. Production execution remains read-only, and no
production mutation policy is enabled.

## Other proposed work

- Broader Windows compatibility and repeated overhead validation under controlled workloads.

Future work should keep collection and analysis independent and preserve a simple path to OFF. Any proposal that changes system behavior needs separate approval and review. Publication decisions, including licensing and a verified private reporting route, are separate from feature development.
