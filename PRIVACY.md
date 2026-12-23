# Privacy

CoreBalancer monitors the local Windows system using standard-user privileges. Review of the current source and binaries found no outbound network or telemetry upload functionality. The console application collects samples while the monitoring session is active.

## Data collected

| Mode | Data |
| --- | --- |
| System monitoring | UTC sample time, elapsed sampling time, total and per-logical-processor CPU, physical memory, system commit, paging rates, disk throughput and queue length, and CoreBalancer's own CPU, working set, and private commit |
| Optional process monitoring | Executable basenames, PIDs, thread counts, access status, and available handle counts, working sets, private commit, CPU and read/write transfer rates |
| Internal process identity | Process creation timestamps paired with PIDs to keep rate calculations attached to the same process. The table omits creation timestamps. |
| Optional pressure analysis | Existing aggregate readings, monotonic observation times, bounded process leader identities when process mode is enabled, and derived statistics and findings |
| Optional decisions with process monitoring | Foreground PID and verified creation time, bounded recent foreground identities, and read-only ownership/logon/session checks and priority classes for a bounded process cohort |

The process sampler queries resource counters and process metadata. The implementation collects no external process memory contents, command-line or environment data, full executable paths, clipboard contents, browser history, window titles, or document contents.

## Retention and output

The system sampler keeps its current sample and the baselines needed for rates. With process monitoring enabled, the process sampler keeps the current snapshot and the previous verified counters it needs for deltas. These buffers belong to the active session and are released when it stops.

Analysis history is limited to 128 compact samples across a 60-second observation horizon with one boundary anchor. Process analysis retains up to five leader identities per sample. The analysis history contains no executable names or full process rows and is released when the session stops. The CLI shows a leader's PID and metric, and keeps creation times internal.

Decision history is limited to 40 process identities with at most 32 short-window observations per identity, 32 recent foreground identities, and a fixed recommendation history. The adapter compares account and logon identifiers in memory during the query and retains eligibility results rather than SID or token values. Decision output can display a foreground or contributor PID. System-only recommendations do not query foreground windows, tokens, or detailed process information. Foreground sampling uses periodic PID checks without titles, content, input collection, or hooks.

Timing diagnostics keep bounded elapsed timings and deadline counts in memory until the session closes. Pressure diagnostics keep up to eight monotonic gap boundaries and a small set of last-valid resource readings for up to five minutes. The monitor prints summaries to the console.

Samples, status messages, and diagnostic summaries go to standard output. Error messages go to standard error. CoreBalancer creates no automatic persistent monitoring logs. Other software can retain output. Shell redirection, terminal scrollback or logging, screenshots, and copied output can expose process names, PIDs, timestamps, and activity patterns when shared. Review and redact any capture before sharing it.

## Optional diagnostic export

`--export-diagnostics PATH` previews aggregate timings and deadline counts after the monitoring session closes. CoreBalancer creates a new file at the selected local destination only after confirmation. The file excludes raw metrics, timestamps, process identities, and paths. Timing aggregates can still reveal which stages ran and how long they took. CoreBalancer leaves retention and any later sharing of the saved report to the user. See [diagnostic export](docs/reliability.md#export-a-timing-summary).

These statements describe the reviewed implementation. The surrounding terminal, operating system, and user-selected tools govern their own data handling.
