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

## Phase 4A worker verification

Build the separate [owned-worker test target](building.md#build-the-owned-worker-test-target). Run `--synthetic` for expiry, cancellation, conditional restoration and injected failure cases. In a non-elevated interactive Windows session, run `--owned-worker-test` to verify the priority readbacks and `--controller-loss-test` to verify that the exact worker exits. Record whether the latter observed an active lease before controller loss. See [the test protocol](owned-worker-test.md).

## Reproducible overhead checks

1. Define and record the workload before measuring. Use system-only monitoring, process monitoring, system-only with analysis, and process monitoring with analysis. Keep the run duration, machine state, and output destination comparable.
2. Use the same bounded sample count across modes. For idle overhead, leave the host at idle during repeated trials and account for initialization separately from steady-state measurements. A 35-sample analysis run exercises the complete 60-second window at the default cadence when counters are available.
3. Record elapsed time, process CPU seconds, peak working set and private commit, handle-count range, actual sample intervals, and access or sampling failures. Express aggregate CPU overhead as CPU seconds divided by elapsed seconds and active logical processor count. Report whether measurements include startup.
4. Repeat trials and report the spread across runs. Use Windows performance tools to check comparable readings where practical. Document whether the reference sampling overlapped the runs and could have changed the workload.
5. Keep actual machine captures in the ignored private report. Label published examples as synthetic.
