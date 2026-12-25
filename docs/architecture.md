# Architecture

The CoreBalancer monitor is a single foreground Windows executable. The main thread owns collection, presentation, and the monitoring lifecycle. Sampling uses documented user-mode APIs. The [owned-worker test harness](owned-worker-test.md) is built as a separate executable.

| Area | Responsibility |
| --- | --- |
| `src/main.cpp` | Parses the mode through the CLI layer, schedules samples on a monotonic clock, handles console interrupts, and renders output. |
| `src/monitoring/monitoring_session.*` and `lifecycle.h` | Own the active session, establish baseline readings, and manage startup, stop, and cleanup. |
| `src/monitoring/system_sampler.*` and `pdh_session.*` | Collect local system and self metrics through PDH, Win32, and PSAPI. |
| `src/monitoring/process_sampler.*` and `process_history.*` | Enumerate processes when requested, query available counters through limited-access handles, and calculate rates for verified identities. |
| `src/analysis/` | Consume read-only samples, retain compact monotonic history, and produce structured resource assessments and contributor evidence. |
| `src/monitoring/foreground_sampler.*` | Verify foreground lifetime and compare minimal, read-only ownership and priority metadata for a bounded process cohort in combined decision mode. |
| `src/decision/` | Classify workloads, apply process protection, evaluate sustained candidate evidence, and rank and retire dry-run recommendations. |
| `src/model/` and `src/cli/` | Represent sample data and unavailable fields, parse options, rank process rows, and format console output. |
| `tests/` | Exercise deterministic calculations, pressure scenarios, and lifecycle paths, with a separate opt-in Windows integration mode. |
| `src/execution/` | Phase 4B policy, versioned action journal, stable-process identity, and future controlled execution infrastructure. External mutation is disabled in the normal executable. |
| `benchmarks/` | Reproducible PowerShell benchmark orchestration for native C++ timing stages. |

The CLI requests one sample from the session at a time. The system sampler reuses one report object and the counter arrays sized during initialization. The process sampler retains its current snapshot and the previous verified counters needed for deltas. It drops prior entries that disappear or lose a verified identity. The CLI then orders references to the current process rows without moving the underlying records.

For `n` processes, history lookup and sorting take O(n log n) time for comparable snapshot sizes and O(n) space. Ranking the top `k` takes O(n log k) comparisons for `k > 1` and O(n) comparisons for one row. Working storage tracks the largest snapshot seen in the current session.

With `--analyze`, the session passes each observer sample and its optional process snapshot by const reference to the platform-independent analyzer. The analyzer keeps only compact metrics and bounded leader identities. The CLI formats the structured result after the existing system and optional process reports. See [resource pressure analysis](pressure-analysis.md).

With `--recommend`, the observer passes the pressure result to a separate platform-independent decision engine. A process frame is available only in explicit process mode. The renderer consumes structured recommendations and owns time-based output throttling. See [dry-run resource decisions](decision-engine.md).

See [monitoring](monitoring.md) for metric semantics and [lifecycle](lifecycle.md) for ownership and failure behavior.

The execution subsystem has three test-only layers: `ExecutionBackend` and
`LeaseExecutionController` implement durable-intent and conditional restoration;
`ActionJournal` provides CRC/sequence reconciliation and cross-process locking;
and `RecoveryWatchdog` reconciles pending/applied records when the controller is
lost or Emergency OFF is latched. The watchdog is linked only into core/test
targets and does not install startup registration or a persistent service. A
test executable owns and verifies disposable workers through exact process
handles. The normal executable contains no priority-write import or external
mutation backend.
