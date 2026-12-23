# CoreBalancer

CoreBalancer is a native Windows command-line resource monitor written in C++17. It runs in user mode and reports read-only measurements for investigating resource contention on a local machine.

**Status** · Early development through Phase 4A. The monitor starts in read-only system mode. Process monitoring, pressure analysis, dry-run recommendations, and timing diagnostics are opt-in. Phase 4A adds a separate test target that exercises a priority lease on its own disposable worker.

## Why CoreBalancer

CPU load, paging activity, disk throughput, and memory usage answer different questions. Sampling them together gives you evidence to investigate which resources are busy and which processes contribute to that activity.

| Area | Current capabilities |
| --- | --- |
| System | Total and logical CPU utilization, physical memory, system commit, paging rates, disk throughput, and disk queue length |
| Process | Optional top table by CPU, working set, private commit, or read and write transfer rates |
| Analysis | Opt-in sustained CPU, RAM, commit, and paging assessments, with storage activity and optional process contributors |
| Decisions | Opt-in workload classification, foreground protection, and simulated resource recommendations |
| Diagnostics | Deadline coverage, pressure continuity, bounded per-stage timings, and optional local timing export |
| Lifecycle | Synchronous setup, timed sampling, bounded runs, and Ctrl+C shutdown |

The CLI owns the sampling loop and presentation. A monitoring session owns the system sampler and, when enabled, the process sampler. Windows Performance Counters and Win32 APIs supply measurements. Process rates use elapsed monotonic time and match successive samples by PID and creation time. See [architecture](docs/architecture.md) and [lifecycle](docs/lifecycle.md).

## Build

The current build has been tested on 64-bit Windows 10 using Windows PowerShell 5.1 and the MSYS2 UCRT64 G++ 13.2 toolchain. You need the UCRT64 C++ compiler and its Windows headers, import libraries, and runtime DLLs available through the toolchain installation. Put its bin directory on your shell's PATH.

Run from the repository root in PowerShell.

```powershell
$compiler = (Get-Command g++.exe -CommandType Application -ErrorAction Stop).Source
New-Item -ItemType Directory -Path .\build -Force | Out-Null
$flags = @(
    '-std=c++17', '-O2', '-Wall', '-Wextra', '-Wpedantic', '-Wconversion',
    '-Wsign-conversion', '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX',
    '-D_WIN32_WINNT=0x0A00', '-DPSAPI_VERSION=1'
)
$commonSources = @(
    'src\analysis\pressure_analyzer.cpp', 'src\decision\decision_engine.cpp',
    'src\cli\options.cpp', 'src\cli\process_report.cpp', 'src\cli\pressure_report.cpp',
    'src\cli\decision_report.cpp', 'src\monitoring\foreground_sampler.cpp',
    'src\monitoring\diagnostics.cpp',
    'src\monitoring\monitoring_session.cpp', 'src\monitoring\pdh_session.cpp',
    'src\monitoring\system_sampler.cpp', 'src\monitoring\process_history.cpp',
    'src\monitoring\process_sampler.cpp'
)
& $compiler @flags -municode src\main.cpp src\cli\report.cpp src\cli\diagnostics_export.cpp @commonSources -o build\corebalancer.exe -lpdh -lpsapi -luser32 -ladvapi32
if ($LASTEXITCODE -ne 0) { throw "CoreBalancer build failed (exit $LASTEXITCODE)." }
```

See [building and troubleshooting](docs/building.md) for toolchain checks and the test build command.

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

The [Phase 4A owned-worker test](docs/owned-worker-test.md) is a separate executable. It verifies conditional priority restoration and controller-loss containment on a worker it creates. [Phase 4B](docs/phase-4-design.md) is a proposal for reversible actions on real applications and requires a separate implementation decision.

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
