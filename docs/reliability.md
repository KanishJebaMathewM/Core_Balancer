# Monitoring reliability and diagnostics

`--diagnostics` times the normal foreground monitor without adding a sampler, worker, or Windows performance counter. It can be combined with `--analyze`, `--processes`, and `--recommend`. A bounded run or Ctrl+C prints a timing summary after the monitoring session closes.

```powershell
.\build\corebalancer.exe --analyze --processes --recommend --diagnostics --top 5 --sort cpu --samples 35
```

## Export a timing summary

```powershell
.\build\corebalancer.exe --samples 5 --export-diagnostics ".\build\timing summary.txt"
```

Choose a new file in an existing folder on a local Windows drive. At the sample limit or after Ctrl+C, CoreBalancer closes the monitoring session and previews the complete report. Enter `yes` to save it, or press Enter to cancel. An existing destination is preserved. If no cycle completed, the run skips the export.

The file contains the previewed deadline counts, coverage, and per-stage timing aggregates. Those aggregates reveal how long stages took to run. The report excludes timestamps, process names and identifiers, raw samples, and pressure or decision details even when those modes are enabled. Timing history remains limited to 128 observations per stage. You control how long the saved file is kept. See [Privacy](../PRIVACY.md).

## Deadlines and observer overhead

The first deadline is two seconds after the scheduling loop starts. Later deadlines stay on that same monotonic cadence. After a completed cycle, every scheduled slot already in the past is skipped in one bounded calculation. CoreBalancer takes its next sample at the next due slot. This prevents a slow read or output flush from moving every future deadline and avoids back-to-back attempts to invent missed observations. Each sample retains the actual capture time and the interval measured between captures.

Wake lateness measures how long the thread took to resume after its scheduled deadline. The observation cycle measures collection, analysis, reporting and time spent waiting to run after wake-up. System collection includes PDH collection. Process collection includes enumeration and process queries, with the remaining time covering copying, history and aggregation. The other timing rows distinguish foreground checks, candidate metadata checks, pressure analysis, decision evaluation, formatting, and the write and flush. Nested rows overlap and should not be summed. A Windows scheduling interruption can occur inside any timed stage, so a long stage alone cannot prove its API or the console caused the delay.

The summary reports lifetime completed cycles, skipped deadlines, wakes at least one period late, and scheduled coverage. Coverage divides completed cycles by completed cycles plus skipped slots. Stage coverage measures the share of completed cycles in which the stage ran. Each stage uses the last 128 observed timings for its median and nearest-rank P95 and keeps a lifetime maximum. An interrupted partial cycle and the final diagnostic summary are excluded. The per-process stage timer incurs instrumentation overhead only in diagnostic mode.

The owner thread formats each sample into one buffer and writes and flushes it once. A terminal or a full pipe can still block a synchronous write. CoreBalancer keeps scheduling, display and shutdown on one owner thread because asynchronous reporting would need a bounded latest-snapshot handoff, explicit coalescing semantics and graceful shutdown when a consumer stalls. A single shared latest snapshot would cap memory and drop superseded output, while timing and safety decisions would still need to use every actual observation. This phase retains the synchronous path.

The process sampler already reuses compact previous counters for verified identities and closes handles within each pass. The decision adapter bounds its additional queries. The monitor still reads changing counters, account context and foreground evidence from the current observation. Caching handles or stale privilege and eligibility facts would add state and create invalidation and visibility risks. The measurements determine which repeated queries deserve further investigation.

## Pressure and observation gaps

`PENDING_ELEVATED` and `PENDING_HIGH` show that a fresh reading meets an entry band while its sustained evidence is still incomplete. The display includes the qualifying duration and whether an elevated severity is already sustained. Pending removes an apparent `NORMAL` presentation for a severe instantaneous reading. The existing sustained state machine, duration rules and confidence gates still apply. The decision engine observes pending pressure without treating it as an intervention signal.

For example, a synthetic CPU reading of 97% after eight qualifying seconds displays `PENDING_HIGH`. The high sustained state still needs 30 continuous seconds in that band. An observation gap greater than eight seconds clears pressure and decision continuity. Exit-latch state and stale recommendations are invalidated, and the rate sample spanning the gap contributes no evidence. A forward gap retains recent foreground identities inside the protection grace period and restarts the settled-foreground timer. A clock discontinuity clears timestamp-dependent context.

Diagnostic context retains the last eight gap boundaries and timestamped last-valid readings for the five declared resources. The last pre-gap readings are kept separately from continuously valid observations and expire after five minutes. They cannot feed analysis or decisions. `STALE` marks a gap or discontinuity, `RECOVERING` marks valid core telemetry rebuilding coverage, `DEGRADED` marks missing core readings, and `HEALTHY` means the core CPU, physical memory and commit streams have established fresh coverage. Health describes telemetry continuity. A system can have healthy telemetry during high resource pressure.
