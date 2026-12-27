# Testing and measurement

## Local checks

Build the monitor and test executable using [the build instructions](building.md), then run the checks from the repository root.

```powershell
.\build\corebalancer_tests.exe
.\build\corebalancer.exe --samples 5
.\build\corebalancer.exe --processes --top 10 --sort cpu --samples 5
.\build\corebalancer.exe --analyze --samples 35
.\build\corebalancer.exe --analyze --processes --top 5 --sort cpu --samples 35
.\build\corebalancer_tests.exe --windows-integration
.\build\corebalancer_tests.exe --pressure-example
.\build\corebalancer.exe --analyze --recommend --samples 3
.\build\corebalancer.exe --analyze --processes --recommend --top 5 --sort cpu --samples 35
.\build\corebalancer_tests.exe --decision-windows-integration
.\build\corebalancer_tests.exe --decision-example
.\build\corebalancer.exe --analyze --processes --recommend --diagnostics --top 5 --sort cpu --samples 35
```

The default suite uses synthetic data and simulated resources. It covers PID reuse, missing and invalid baselines, rate arithmetic, inaccessible samples, ranking, argument handling, bounded windows, pressure transitions, correlation, and lifecycle. A fixed-seed 100,000-observation stream is replayed against two analyzers and checks history, metric, state, and attribution invariants. `--pressure-example` renders a synthetic fixture through the production reporter. The opt-in Windows integration mode takes local snapshots and verifies fresh analyzer history after restart. Keep its output local.

Decision tests exercise foreground protection, missing identity, independent resource policies, ranking, cooldown, restart, and expiration. A separate fixed-seed 100,000-observation decision stream checks deterministic output and independent safety conditions for each recommendation. `--decision-example` prints a purely synthetic policy-eligible contributor. The live decision lifecycle check verifies system-only consent and fresh evidence after restart. To compare decisions against Phase 2, run matching process and sample flags on both binaries and add only `--recommend` to the Phase 3 command. The Phase 3 final block includes median, P95, and maximum core evaluation time for up to 128 samples. This timing starts after Windows metadata queries.

The reliability suite checks pending pressure, repeated observation gaps, stale evidence isolation, foreground revalidation and the fixed cadence against 100,000 synthetic transitions. For a natural monitoring comparison, keep process mode, sample count and output destination consistent. Preserve a previous binary and record its measured intervals and resource usage. `--diagnostics` on the revised binary can also report per-stage timing and missed deadlines. Document unavailable baseline timing fields as unavailable. See [timing semantics](reliability.md).

To check cancellation, start the monitor without a sample limit and press Ctrl+C after a report. Verify that the application finishes cleanup and exits successfully. A query already in progress can delay the stop.

## Phase 4B infrastructure checks

The normal test executable includes deterministic executor-policy and action-journal checks. These verify dry-run default behavior, active authorization refusal, allowlists, action limits, cooldowns, sustained evidence, journal transitions, corrupted tails, and bounded recovery.

The production executable deliberately refuses `--enable-active-actions`. Do not remove this guard or test external priority mutation without a separate owner approval and an explicitly disposable, allowlisted process.

## Phase 4H CMake/CTest and adversarial checks

Use CMake/CTest for the authoritative Debug and Release target graph. CTest includes
the deterministic suite, Windows integration suites and owned-worker synthetic suite.

Coverage and sanitizer builds are available through CMake options. They supplement,
but do not replace, controlled Windows lifecycle testing and power-loss investigation.

Phase 4H fake execution tests cover lease application, readback, external change,
expiry, monitoring OFF, stale evidence, ambiguous application and emergency OFF.
These tests do not call `SetPriorityClass` or mutate an external process.

## Phase 4R.1 independent recovery test

The test-only `corebalancer_test_recovery_watchdog` executable is launched as a
separate process by `corebalancer_native_recovery_tests`. It receives only
inherited handles for the dedicated job, its one owned worker, the test
controller and readiness events; it does not accept a target PID for opening
or mutation. The supervisor starts the watchdog before resuming the suspended
controller and checks priority readback plus the terminal journal record.

Run the integration case with:

```powershell
cmake --build build\cmake-debug --target corebalancer_native_recovery_tests corebalancer_test_recovery_watchdog
ctest --test-dir build\cmake-debug -R corebalancer-independent-native-recovery --output-on-failure
```

The case covers controller loss before and after mutation, an active lease,
lease expiry while the controller remains alive, a duplicate recovery attempt,
unexpected priority changes, worker exit, watchdog termination, failed durable
intent writing, and Emergency OFF. Every native priority mutation is confined
to the single disposable worker assigned to the supervisor-owned test job.
Windows priority read/compare/write is not atomic; an external writer can race
between the final priority read and `SetPriorityClass`. `FlushFileBuffers`
requests durable flushing, but Windows/filesystem/device caches and sudden
power loss do not provide an absolute persistence guarantee.

## Phase 4A worker verification

Build the separate [owned-worker test target](building.md#build-the-owned-worker-test-target). Run `--synthetic` for expiry, cancellation, conditional restoration and injected failure cases. In a non-elevated interactive Windows session, run `--owned-worker-test` to verify the priority readbacks and `--controller-loss-test` to verify that the exact worker exits. Record whether the latter observed an active lease before controller loss. See [the test protocol](owned-worker-test.md).

The `--owned-worker-test` mode now also exercises the hardened journal/controller
adapter in the test executable. It verifies original priority, applies and readbacks
a finite lease, restores through latched Emergency OFF, and mutates no process
outside the dedicated owned worker. It is not a production mutation backend.

## Controlled CPU optimization experiments

The Windows-only experimental target reuses the Phase 4R.3 harness and its
two-child kill-on-close job. Both workers run on the same allowed logical
processor across all four configurations. The profiles vary background duty
cycle or the amount of work in each periodic latency job.

- A uses Windows default priority and no monitor.
- B adds the production monitor in dry-run recommendation mode.
- C adds a forced finite priority lease on the owned background worker.
- D uses the same monitor and the experimental adaptive policy. It records a
  reason when the policy declines a lease. When authorized, it reevaluates the
  lease halfway through the window and continues only with sufficient evidence
  of benefit. The original lease expiry still applies.

All mutation uses the existing test-only priority backend, durable journal, and
independent recovery watchdog. The production executable rejects active
mutation. In a directly launched experiment, Ctrl+C or Ctrl+Break schedules
Emergency OFF and conditional restoration.

Build the experiment, monitor, and watchdog. Run the pilot before the repeated
trials, and keep each campaign in a separate output directory.

```powershell
cmake --build build\cmake-release --target corebalancer_phase4r3_experiment corebalancer_test_recovery_watchdog corebalancer --config Release
.\benchmarks\phase4r3-run.ps1 -PilotOnly -OutputDirectory private\benchmarks\phase5a1-pilot
.\benchmarks\phase4r3-run.ps1 -SkipPilot -PilotEvidenceDirectory private\benchmarks\phase5a1-pilot -Repeats 5 -OutputDirectory private\benchmarks\phase5a1-repeated
python .\benchmarks\phase4r3-analyze.py .\private\benchmarks\phase5a1-repeated\run-summary.csv --output .\private\benchmarks\phase5a1-repeated\analysis.json
```

An interrupted repeated-only campaign can resume in the same output directory.
Pass the original seed, profiles, processor, timing, repeat count and pilot directory with
`-Resume` and `-SkipPilot`. The runner checks the recorded order before proceeding
and preserves artifacts from the interrupted trial under their original names.

The campaign runner randomizes profile order and shuffles A/B/C/D within each
profile and repetition using a recorded seed. The default trial warms up for
70 seconds and measures 16 seconds each for baseline, treatment and
post-restoration, followed by a two-second cooldown. The monitor
runs at its production cadence throughout the measurement. Compare paired B?A
to estimate the overhead of running the monitor and paired D?B and D?C to
assess the adaptive configuration. The analyzer uses the independent block as
the unit of replication and reports missing pairs.

Raw files contain per-wakeup and per-completion measurements, observed and
expected sample counts through phase duration, throughput, memory, diagnostics,
watchdog cost, lease duration and rollback outcomes. The evidence CSV contains
the interval measurements used by the adaptive policy. The deadline-miss rate
includes skipped and unfinished releases from the trial's absolute schedule.
When a D run restores early, the treatment window still reflects the entire assigned configuration.
The mid-window evaluator outcome covers only the actively measured checkpoint.
Latency refers to synthetic scheduled work.

## Reproducible overhead checks

1. Define and record the workload before measuring. Use system-only monitoring, process monitoring, system-only with analysis, and process monitoring with analysis. Keep the run duration, machine state, and output destination comparable.
2. Use the same bounded sample count across modes. For idle overhead, leave the host at idle during repeated trials and account for initialization separately from steady-state measurements. A 35-sample analysis run exercises the complete 60-second window at the default cadence when counters are available.
3. Record elapsed time, process CPU seconds, peak working set and private commit, handle-count range, actual sample intervals, and access or sampling failures. Express aggregate CPU overhead as CPU seconds divided by elapsed seconds and active logical processor count. Report whether measurements include startup.
4. Repeat trials and report the spread across runs. Use Windows performance tools to check comparable readings where practical. Document whether the reference sampling overlapped the runs and could have changed the workload.
5. Keep actual machine captures in the ignored private report. Label published examples as synthetic.


### Calibrated CPU pilot

Build the Release targets with UCRT64 CMake and Ninja, or pass the path to
an equivalent Windows build. Run the pilot with:

    powershell -File benchmarks/phase4r3-run.ps1 -BuildDirectory build -PilotOnly

The default profiles are low and sustained. Bursty and mixed remain available
for calibration. LogicalProcessor optionally selects an allowed slot within
the current processor group for the entire campaign. Each arm uses the same
owned worker setup, an 80 ms release period, a 5 ms deadline and a high-resolution timer where available. Use an
interactive Windows desktop for adaptive foreground verification. Save pilot
data in the ignored private directory. Raw evidence records measured host and
local busy time, process CPU time, release timestamps and every failed policy
gate. The ambient residual is approximate and is allowed to be negative.

The runner checks the pilot before running five paired repetitions. To run
the phases separately, supply the pilot directory via PilotEvidenceDirectory
together with SkipPilot and a new output directory. It checks that the build
hashes and timing settings match. Missing measurements are blank in the CSV.
Sample coverage counts the fraction of scheduled releases completed inside
each window. Deadline miss rates include releases that were skipped or
unfinished at the end of the window. Distinguish the full treatment assignment
from live checkpoint results when a lease restores early.

The corebalancer-adaptive-native-checkpoints CTest uses simulated workload
and checkpoint values and real disposable worker priority reads and writes.
It verifies durable intent, continued priority after a beneficial checkpoint,
early rollback after a harmful checkpoint, and verified terminal journal
records. It skips when Windows cannot verify the foreground on an interactive
desktop. Independent watchdog recovery remains covered by its existing test.
The legacy owned-worker controller CTest skips before worker creation when
its session is elevated. Run it from a standard Windows session to exercise
that authorization path. Owned fixture processes explicitly start at normal
priority so the hosted runner's initial scheduling class cannot affect their
baseline.
