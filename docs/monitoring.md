# Monitoring and metric interpretation

The default mode samples the system. Enable process monitoring with `--processes`. Each report includes a UTC timestamp and the elapsed system sampling interval measured with a monotonic clock. The scheduler aims for a two-second interval, and PDH rates use the Windows counter timestamps.

The same system samples can feed the optional [pressure analysis](pressure-analysis.md). The analyzer uses monotonic capture times for durations. The existing sample report displays UTC wall time.

## System metrics

| Metric | Interpretation |
| --- | --- |
| Total and logical CPU | Share of the observation interval spent outside the idle thread. Logical processors are identified by group and index. |
| Total, available, and used physical RAM | Physical RAM visible to Windows. Available includes reusable memory. Used is total minus available. |
| System commit and limit | Committed virtual memory and the current system commit limit. Commit can include nonresident memory. |
| Paging | Input and output count pages per second. Page reads and writes count I/O operations per second, each of which can transfer several pages. Input can include file-backed data. |
| Disk | Aggregate physical disk read and write bytes per second and outstanding requests at collection time. |
| Self metrics | CoreBalancer's working set, private commit, and CPU usage as a share of total machine capacity. |

## Process metrics

The optional process table includes executable basenames, PIDs, thread counts, access status, and query results where available. The working set is resident memory and can include shared pages. Adding working sets can count shared pages several times. Private commit is memory committed privately for a process and can include nonresident pages. Read and write rates come from process I/O transfer counters. Cached I/O and device transfers can contribute to them.

Process rates use verified PID and creation time to match observations. A new or inaccessible process needs a usable baseline before a rate is available. CPU normalization divides the change in kernel plus user CPU time by elapsed monotonic time and the number of active logical processors. I/O rates divide transfer-byte changes by the elapsed time between I/O readings. A rollback or invalid interval leaves a field unavailable.

`N/A` marks an unavailable value. Measured zero is displayed as zero. Rankings sort the requested field descending, put unavailable fields after measured ones, and use ascending PID and creation time for ties. A ranked table describes accessible data at the sampling instant. Short-lived processes may appear and disappear between samples.
