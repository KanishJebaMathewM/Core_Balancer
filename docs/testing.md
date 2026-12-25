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

## Phase 4R.3 controlled optimization experiments

The separate `corebalancer_phase4r3_experiment` target is a Windows-only,
test-only harness. It creates a periodic latency-sensitive worker and a
deterministic CPU worker in a kill-on-close job, pins both to one allowed logical
processor, and bounds the workers and experiment windows. Configuration A uses
default scheduling; B runs the real CoreBalancer monitor with dry-run
recommendations; C additionally applies an explicitly forced, finite
`NORMAL`-to-`BELOW_NORMAL` lease to only its owned background worker. C is not a
policy-selected action. The production executable remains read-only and refuses
active actions. The native watchdog and priority writes are test-only.

Build the experiment, production monitor, and independent watchdog, then run a
pilot before the repeated set:

```powershell
cmake --build build\cmake-release --target corebalancer_phase4r3_experiment corebalancer_test_recovery_watchdog corebalancer --config Release
.\benchmarks\phase4r3-run.ps1 -BuildDirectory build\cmake-release -Configuration Release `
  -PilotOnly -OutputDirectory private\benchmarks\phase4r3-pilot
.\benchmarks\phase4r3-run.ps1 -BuildDirectory build\cmake-release -Configuration Release `
  -SkipPilot -Repeats 5 -OutputDirectory private\benchmarks\phase4r3-repeated
```

The orchestrator randomizes A/B/C order within each repetition for low-duty,
sustained, and bursty background contention. B and C run live read-only
monitoring and recommendations concurrently with the owned-workload trial.
Recommendation output is recorded separately from C's forced authorization.
The short monitor window may not meet the decision engine's sustained-evidence
requirements; absence of a recommendation is not evidence that the policy would
never recommend under longer observation.

Each raw CSV contains individual scheduled wake and completion samples, phase
summaries (P50/P95/P99/maximum and deadline-miss rates), work units per second,
worker and monitor CPU/resource readings, watchdog CPU, journal append/reconcile
timings, lease transition time, authorization/application/restoration status,
and the existing intervention-evaluator outcome. `run-summary.csv` records the
live recommendation status and randomized run order. Host/compiler metadata and
raw output remain under ignored `private\benchmarks`; retain negative and failed
runs. The latency probe is a synthetic scheduled-work measurement, not actual
human-input latency. Compare independent repetitions for variability; one
within-run evaluator result is not proof of optimization benefit.

Summarize independent repeated runs and 95% t-intervals without discarding the
raw observations:

```powershell
python .\benchmarks\phase4r3-analyze.py `
  .\private\benchmarks\phase4r3-repeated\run-summary.csv `
  --output .\private\benchmarks\phase4r3-repeated\uncertainty.json
```

## Reproducible overhead checks

1. Define and record the workload before measuring. Use system-only monitoring, process monitoring, system-only with analysis, and process monitoring with analysis. Keep the run duration, machine state, and output destination comparable.
2. Use the same bounded sample count across modes. For idle overhead, leave the host at idle during repeated trials and account for initialization separately from steady-state measurements. A 35-sample analysis run exercises the complete 60-second window at the default cadence when counters are available.
3. Record elapsed time, process CPU seconds, peak working set and private commit, handle-count range, actual sample intervals, and access or sampling failures. Express aggregate CPU overhead as CPU seconds divided by elapsed seconds and active logical processor count. Report whether measurements include startup.
4. Repeat trials and report the spread across runs. Use Windows performance tools to check comparable readings where practical. Document whether the reference sampling overlapped the runs and could have changed the workload.
5. Keep actual machine captures in the ignored private report. Label published examples as synthetic.
