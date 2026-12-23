# Monitoring lifecycle

The controller runs synchronously on its owner thread. The same application can maintain an OFF state and later start another observer through the internal controller. The current CLI starts monitoring at launch and exits after the requested sample count or a console interrupt.

```mermaid
stateDiagram-v2
    [*] --> OFF
    OFF --> STARTING: start requested
    STARTING --> OBSERVER: initialization completes
    STARTING --> STOPPING: cancellation or failure
    OBSERVER --> STOPPING: stop or collection failure
    STOPPING --> OFF: normal cleanup completes
    STOPPING --> ERROR: startup, sampling or cleanup error
    ERROR --> STOPPING: retry incomplete cleanup
    ERROR --> STARTING: retry after resources are released
```

During STARTING, the controller creates the session and primes rate baselines. An observer becomes available after that initialization succeeds. Duplicate starts while observing and duplicate stops while off are safe. A stop requested during initialization leaves the controller in STOPPING until the initialization call returns and the controller can release the session.

An analysis-enabled session allocates its analyzer in STARTING. Baseline priming populates the samplers, and the first OBSERVER collection begins pressure history. During STOPPING the analyzer is released before closing the PDH query. A retry after cleanup creates fresh history. Startup and collection failures use the existing diagnostic path.

A decision-enabled session also initializes an empty policy engine during STARTING. Only OBSERVER samples can create decision history. Foreground and token handles are scoped to the observer collection pass. STOPPING releases foreground, candidate and recommendation history before the pressure analyzer and Windows query. Restart begins with fresh evidence and the normal foreground grace period.

Ctrl+C signals the console event. The owner thread wakes from its timed wait or finishes its current collection call before cleanup. The PDH query and optional process history belong to the session. The process enumeration snapshot and each individual process handle are scoped to the collection pass.

The scheduler retains the original absolute monotonic cadence across late cycles and skips deadlines already in the past. The diagnostic summary is printed after session cleanup and captures complete cycles only. See [monitoring reliability](reliability.md).

OFF has no active monitoring session, process handles, or retained query. Complete exit also releases the console event and ends the CLI process. A cleanup error leaves the controller in ERROR with diagnostic information so the caller can retry cleanup. The CLI reports a successful interruption after cleanup succeeds.
