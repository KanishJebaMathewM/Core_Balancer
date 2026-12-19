# Testing and measurement

## Local checks

Build the monitor and test executable using [the build instructions](building.md), then run the checks from the repository root.

```powershell
.\build\corebalancer_tests.exe
.\build\corebalancer.exe --samples 5
.\build\corebalancer.exe --processes --top 10 --sort cpu --samples 5
.\build\corebalancer_tests.exe --windows-integration
```

The default suite uses synthetic data and simulated resources. It covers PID reuse, missing and invalid baselines, rate arithmetic, inaccessible samples, ranking, argument handling, and lifecycle transitions. The opt-in Windows integration mode uses real local snapshots to verify cleanup and access-limited behavior. Keep its output local.

To check cancellation, start the monitor without a sample limit and press Ctrl+C after a report. Verify that the application finishes cleanup and exits successfully. A query already in progress can delay the stop.

## Reproducible overhead checks

1. Define and record the workload before measuring. Run the same workload with the monitor off, in system-only mode, and with process monitoring enabled. Keep the run duration, machine state, and output destination comparable.
2. Use bounded runs. For a short comparison, choose the same sample limit for the two monitoring modes. For idle overhead, leave the host at idle during repeated trials and account for initialization separately from steady-state measurements.
3. Record elapsed time, process CPU seconds, peak working set and private commit, handle-count range, actual sample intervals, and access or sampling failures. Express aggregate CPU overhead as CPU seconds divided by elapsed seconds and active logical processor count. Report whether measurements include startup.
4. Repeat trials and report the spread across runs. Use Windows performance tools to check comparable readings where practical. Document whether the reference sampling overlapped the runs and could have changed the workload.
5. Publish the procedure rather than raw local captures. If an example uses generated data, label it as synthetic and keep it separate from measured results.
