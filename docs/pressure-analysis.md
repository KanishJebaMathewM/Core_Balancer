# Resource pressure analysis

`--analyze` evaluates existing samples on the monitoring thread. The analysis library uses C++17 and accepts synthetic monotonic timestamps. The CLI shows the first assessment, then at roughly ten-second intervals, when a state change can pass a four-second reporting cooldown, and at the end of a bounded run. Evaluation still runs for each observation. A console interrupt ends observation through the existing lifecycle.

## History and observation quality

The analyzer stores up to 128 compact records for a default 60-second horizon. Each record contains aggregate metrics, a monotonic collection time, interval support for rates, and up to five optional process identities. Time expiration keeps one left-hand anchor when needed to clip an interval across the window edge. Capacity exhaustion evicts the oldest record and can reduce valid coverage. Insertion is amortized O(1), with O(N) worst-case time expiration after one insertion. For N retained samples, M metrics and W windows, analysis takes O(N × M × W) time with M and W fixed. The optional leader scan adds O(P) time for P process rows and five fixed metrics. Analysis memory is O(capacity) and is allocated when analysis is enabled. The existing process sampler owns the current process rows and its separate rate baselines.

The windows are 10, 30, and 60 seconds. For an instantaneous gauge, the earlier value represents the time until the next valid endpoint. A gauge interval with either endpoint missing contributes zero coverage. For a rate, the newer sample describes the interval ending at that sample. The analyzer clips its support to the declared duration, the preceding timestamp, and the window edge. A shorter support interval leaves a hole. A rate that extends past the preceding observation by more than the 1 ms alignment tolerance is discarded. The tolerance accommodates timestamp conversion and is used when deciding continuity. Weighting clips the support to the rate's duration. A first observation can expose a valid current rate, with zero elapsed history. PDH uses its own counter timestamps to calculate each rate. CoreBalancer approximates its endpoints with the adjacent monotonic collection times.

Windows expose valid seconds, coverage relative to the full window, average over valid seconds, and peak. The peak includes valid instantaneous points within the window. The latest valid value and its age are available separately from the current reading. Where the current reading and both windows have sufficient coverage, the trend is the short average minus the medium average. For available RAM, a negative trend represents lower recent availability. Resource results also include cumulative seconds per window and trailing continuous seconds that qualify against entry and exit bands. A current gauge is checked before a state transition so a new reading can interrupt an older trend immediately.

Duplicate times are ignored. A backward or non-finite timestamp discards the observation and clears evidence. A gap greater than eight seconds clears available analysis history, and that first post-gap observation contributes no rates. A missing counter leaves the current result unknown. A short outage can retain the prior severity internally while fresh evidence accumulates. More than eight seconds since a valid reading clears that severity. No UTC timestamps enter duration calculations.

The reporter distinguishes pending instantaneous evidence from the sustained state. Bounded gap records and last-valid diagnostics survive forward gaps separately from the analysis windows. See [monitoring reliability](reliability.md).

## Provisional thresholds

All policy values live in `src/analysis/pressure_config.h` and are checked at construction. They are starting points for investigation and have no universal device or workload calibration.

| Assessment | Elevated entry | High entry | Exit from elevated | Exit from high |
| --- | --- | --- | --- | --- |
| Total CPU utilization | ≥75% for 20 s | ≥90% for 30 s | <65% | <85% |
| Physical RAM available | ≤15% band for 20 s | ≤7% band for 30 s | >20% band | >10% band |
| System commit utilization | ≥80% for 20 s | ≥90% for 30 s | <75% | <85% |
| Paging activity, larger of input and output | ≥128 pages/s for 15 s | ≥1,024 pages/s for 25 s | <64 pages/s | <512 pages/s |
| Storage contention | Insufficient evidence from the collected counters | Insufficient evidence | — | — |

CPU and commit bands leave space for ordinary variation and report only sustained changes. A CPU label describes the fraction of capacity used. CPU contention and user-perceived responsiveness need other evidence, such as runnable-thread delay. Computing each commit ratio from the contemporaneous commit limit handles changes to that limit. An observed ratio may exceed 100% when the reported commitment exceeds the reported limit.

Each physical memory band first calculates the percentage of total RAM in MiB. It then clamps that amount between a floor and a ceiling. The effective floor is the smaller of the listed floor and twice the proportional amount. This preserves available headroom on smaller systems and avoids treating many available GiB in a large system as intrinsically low. The underlying RAM gauge includes reusable standby pages. [Microsoft Learn on available and standby memory](https://learn.microsoft.com/en-us/windows-hardware/test/assessments/results-for-the-memory-footprint-assessment).

| RAM band | Listed floor | Ceiling |
| --- | --- | --- |
| Elevated entry | 256 MiB | 2,048 MiB |
| High entry | 128 MiB | 1,024 MiB |
| Elevated exit | 384 MiB | 2,560 MiB |
| High exit | 192 MiB | 1,536 MiB |

Paging bands flag sustained activity worth reading alongside available RAM. At 4 KiB per page, the entry bands correspond to about 0.5 and 4 MiB/s of page transfer volume. Actual latency depends on access patterns and storage. Page input and page reads give evidence of hard faults serviced by I/O. Executable images, mapped files, and pagefile reads can all contribute. Launching applications can create a brief cluster of file-backed faults. Output and write counters describe pages and I/O operations written for paging, respectively. These aggregate counters provide no per-process origin, pagefile occupancy, or evidence of thrashing. The paging assessment requires both page rates, while all four measurements remain accessible separately. [Microsoft Learn on hard faults and paging counters](https://learn.microsoft.com/troubleshoot/windows-client/performance/how-to-determine-the-appropriate-page-file-size-for-64-bit-versions-of-windows).

Storage is quiet for correlation if current and short-window queue are zero and the read and write rates are each at or below 1 MiB/s both currently and on average. With sufficient coverage, other readings indicate observed activity. Aggregate queue and throughput can show work in progress, while device-specific latency or wait evidence would be needed to assess contention. This phase adds zero PDH counters or Windows queries. [Microsoft Learn on physical disk throughput and latency counters](https://learn.microsoft.com/en-us/windows-server/storage/storage-spaces/performance-history-for-drives).

## State and findings

1. A missing primary reading yields `UNKNOWN`. With a reading, `WARMING_UP` continues until there are eight continuous valid seconds and at least 80% coverage in the short window. When ready, `NORMAL` means the sustained entry criteria have yet to be met or recovery has completed.
2. A current reading and its continuous history must meet the selected entry band. `ELEVATED` can escalate to `HIGH`. A brief spike can increase the peak without changing severity.
3. An elevated or high assessment retains its severity through short favorable changes. Four continuous seconds past the relevant exit threshold begin `RECOVERING`. A rebound across that threshold returns to the latched state and breaks the recovery streak. Ten seconds of high exit evidence step severity down to elevated. Twelve seconds of elevated exit evidence clear severity, at the earliest on the next evaluation after stepping down from high.
4. Evidence confidence is insufficient during unknown and warm-up, low during initial classification with less than a full short window of continuous evidence, and medium thereafter. High confidence requires at least 20 continuous seconds and at least 80% medium-window coverage. The paging operation counters must also be present in the current sample to reach high confidence. These labels refer to the quality of the measured signal.

The result can carry several findings. Sustained CPU above its entry threshold with RAM above its recovery boundary and quiet measured storage suggests CPU-dominant utilization. Low available RAM can coincide with sustained page-ins, even if page-outs are unavailable. Sustained commit pressure can occur with adequate RAM. Each finding describes co-observed evidence. Individual states remain visible alongside findings.

With `--processes`, each assessment summary can show the leading verified process by CPU, working set, private commit, and each transfer direction. PID and creation time must agree through consecutive observations for a lead to count as continuous. Disappearance, loss of visibility, lead changes, incomplete enumeration, or reused PIDs break that history. A row count per metric shows partial visibility. Resident working sets can share pages. Transfer counters can include cached or device I/O. Visible leaders describe measured contributors and their metrics, while root cause remains open.
