# CoreBalancer

CoreBalancer is a native Windows command-line resource monitor written in C++17. It runs in user mode and reports read-only measurements for investigating resource contention on a local machine.

**Status** · Early development with Phase 4R recovery infrastructure and a test-only controlled A/B/C experiment harness. The monitor starts in read-only system mode. Process monitoring, pressure analysis, dry-run recommendations, and timing diagnostics are opt-in. Stable process identity, durable action journaling, the independent recovery watchdog, and controlled priority leases with restoration support are implemented for test-only execution. Production execution remains read-only and refuses active mutation. The 45 repeated A/B/C trials classified three of 15 experimental leases as beneficial and twelve as harmful; all 15 leases were restored. These exploratory results do not establish optimization effectiveness.

## Why CoreBalancer

CPU load, paging activity, disk throughput, and memory usage answer different questions. Sampling them together gives you evidence to investigate which resources are busy and which processes contribute to that activity.

| Area | Current capabilities |
| --- | --- |
| System | Total and logical CPU utilization, physical memory, system commit, paging rates, disk throughput, and disk queue length |
| Process | Optional top table by CPU, working set, private commit, or read and write transfer rates |
| Analysis | Opt-in sustained CPU, RAM, commit, and paging assessments, with storage activity and optional process contributors |
| Decisions | Opt-in workload classification, foreground protection, and simulated resource recommendations |
| Diagnostics | Deadline coverage, pressure continuity, bounded per-stage timings, and optional local timing export |
| Recovery infrastructure | Stable PID-and-creation-time identity, durable action journaling, and an independent test-only recovery watchdog |
| Lifecycle | Synchronous setup, timed sampling, bounded runs, and Ctrl+C shutdown |
| Controlled experiments | Phase 4R.3 test-only A/B/C benchmark with disposable workers, controlled priority leases and restoration, responsiveness measurement, intervention evaluation, and raw latency/throughput measurements |

The CLI owns the sampling loop and presentation. A monitoring session owns the system sampler and, when enabled, the process sampler. Windows Performance Counters and Win32 APIs supply measurements. Process rates use elapsed monotonic time and match successive samples by PID and creation time. The separate experiment executable creates and contains its own workload workers in a Windows job; it does not enable production mutation or act on arbitrary processes. See [architecture](docs/architecture.md) and [lifecycle](docs/lifecycle.md).

## Build

The current build has been tested on 64-bit Windows using Windows PowerShell and the MSYS2 UCRT64 toolchain. You need CMake, the UCRT64 C++ compiler and its Windows headers, import libraries, and runtime DLLs. Put the toolchain bin directory on your shell's PATH.

Run from the repository root in PowerShell. CMake is the authoritative build and test workflow; it builds the production monitor, test executables, recovery watchdog, and the isolated experiment harness.

```powershell
$cmake = (Get-Command cmake.exe -CommandType Application -ErrorAction Stop).Source
$ctest = (Get-Command ctest.exe -CommandType Application -ErrorAction Stop).Source
$compiler = (Get-Command g++.exe -CommandType Application -ErrorAction Stop).Source
& $cmake -S . -B build\cmake-release -G "MinGW Makefiles" `
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="$compiler"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed." }
& $cmake --build build\cmake-release --parallel
if ($LASTEXITCODE -ne 0) { throw "CoreBalancer build failed." }
& $ctest --test-dir build\cmake-release --output-on-failure
if ($LASTEXITCODE -ne 0) { throw "CoreBalancer tests failed." }
```

See [building and troubleshooting](docs/building.md) for Debug, sanitizer, and target-specific commands.

## Run

```powershell
.\build\corebalancer.exe --samples 5
.\build\corebalancer.exe --processes --top 10 --sort cpu --samples 5
.\build\corebalancer.exe --analyze --samples 35
.\build\corebalancer.exe --analyze --processes --top 5 --sort cpu --samples 35
.\build\corebalancer.exe --analyze --recommend --samples 35
.\build\corebalancer.exe --analyze --processes --recommend --top 5 --sort cpu --samples 35
.\build\corebalancer.exe --analyze --processes --recommend --diagnostics --top 5 --sort cpu --samples 35
.\build\corebalancer.exe --samples 5 --export-diagnostics .\build\timings.txt
.\build\corebalancer.exe --help
```

Samples are scheduled every two seconds. Omit `--samples` for continuous monitoring and press Ctrl+C to stop. The process table defaults to ten rows sorted by CPU. Available sort keys are `cpu`, `working-set`, `private`, `read`, and `write`.

`--analyze` adds periodic pressure assessments based on up to 60 seconds of existing measurements. A 35-sample run gives the 60-second window time to fill at the default cadence. See [resource pressure analysis](docs/pressure-analysis.md).

`--recommend` requires `--analyze` and adds read-only decisions. Foreground and per-process decision evidence require a separate explicit `--processes` flag. The advisor can issue system-level reviews when process eligibility is unknown. See [the decision engine](docs/decision-engine.md).

`--diagnostics` prints scheduling coverage and per-stage timings after a bounded run or Ctrl+C. See [monitoring reliability](docs/reliability.md).

`--export-diagnostics PATH` previews the same aggregate timing summary at the end of the run. Type `yes` to save it to a new local file at the path you chose. See [diagnostic export](docs/reliability.md#export-a-timing-summary).

The [Phase 4A owned-worker test](docs/owned-worker-test.md) and Phase 4R.3 experiment harness are separate test executables. They verify controlled priority leases, restoration, and controller-loss recovery only on workers they create. Phase 4B policy, journal, and identity infrastructure exists, but reversible actions on real applications remain a proposal requiring separate approval and implementation review.

The [Phase 4R.3 experiment harness](docs/testing.md#phase-4r3-controlled-optimization-experiments) compares default scheduling, live monitoring/recommendations, and a forced test-only priority lease against an owned background worker. It records owned-workload responsiveness, throughput, resource use, and restoration; it does not measure human-input latency. A forced intervention is an experimental condition, not evidence that the recommendation policy selected or authorized it. Across 45 repeated trials, all 15 forced leases were restored; three intervention outcomes were classified beneficial and twelve harmful. The evidence is exploratory and does not establish optimization effectiveness.

Synthetic example — not a real system measurement.

```text
Sample 1 | <UTC timestamp> | interval 2.000 s
  CPU           total 15.00% | logical processors 4 | 0:0 12.00% | 0:1 18.00% | 0:2 14.00% | 0:3 16.00%
  Physical RAM  total 8192.00 MiB | available 6144.00 MiB | used 2048.00 MiB (25.00%)
  System commit 3072.00 MiB / 16384.00 MiB (18.75%)
  Paging        input 8.00 pages/s | output 0.00 pages/s | reads 2.00 ops/s | writes 0.00 ops/s
  Disk          queue 0.00 requests | read 65536.00 B/s | write 32768.00 B/s
  CoreBalancer  working set 12.00 MiB | private commit 6.00 MiB | CPU 0.050%

  Processes     2 observed | 2 shown | 1 access denied | 0 rejected CPU deltas
     PID  Executable                  CPU%    WS MiB  Priv MiB       Read B/s      Write B/s Threads Handles  Access
   41001  ExampleWorker.exe            4.000    128.00     96.00        8192.00        4096.00       6      42  queried
   41002  ExampleBlocked.exe             N/A       N/A       N/A            N/A            N/A       2     N/A  denied
```

## Privacy and limitations

Monitoring stays local and uses standard-user permissions. CoreBalancer prints samples to the console and keeps the data needed for rate calculations in memory. Process details are opt-in. Treat copied, redirected, or captured console output as potentially sensitive. See [Privacy](PRIVACY.md) and [Security](SECURITY.md).

Windows may restrict access to processes and counters. The table ranks the accessible readings for each sample, and short-lived processes may exit between snapshots. Sampling intervals vary with scheduling. See [metric definitions and interpretation](docs/monitoring.md).

## Tests and contributions

Follow [the test instructions](docs/testing.md) to run the deterministic suites, bounded CLI checks, Windows integration modes, and separate owned-worker tests. Use [the contribution guide](CONTRIBUTING.md) for engineering and privacy review.

The [roadmap](docs/roadmap.md) records completed phases and future work. License selection is pending.
