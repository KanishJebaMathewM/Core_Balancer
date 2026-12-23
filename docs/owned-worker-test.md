# Phase 4A owned-worker priority lease

The normal CoreBalancer executable monitors and recommends in dry-run mode. The priority lease and Windows write backend are compiled only into `corebalancer_lease_tests.exe`. The regular binary contains no lease or arbitrary PID command. Use a non-elevated interactive PowerShell for the real tests. See [building the test target](building.md#build-the-owned-worker-test-target).

```powershell
.\build\corebalancer_lease_tests.exe --synthetic
.\build\corebalancer_lease_tests.exe --owned-worker-test
.\build\corebalancer_lease_tests.exe --controller-loss-test
```

## Capability and shutdown boundaries

The test controller launches the same test binary through its fixed worker entry. `CreateProcessW` creates the worker without a console and atomically assigns it to an unnamed, one-process job with kill-on-close. The only inherited handles are a synchronization-only controller handle and the readiness and stop events. The worker checks that it has no console, signals readiness, and waits for its controller, its stop event, or a nine-second timeout. It performs no workload generation. The controller rechecks job membership, the PID, creation time and process lifetime through the `CreateProcessW` process handle. The mutation backend is privately constructed from that handle. Caller-provided PIDs and handles cannot enter this backend. [Process creation attributes](https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute) · [Job object lifetime and containment](https://learn.microsoft.com/windows/win32/procthread/job-objects).

The test has a five-second lease and a hard ten-second policy limit. It accepts only a verified normal original class and requires a stable, fresh foreground observation excluding the worker. The harness checks the current foreground window and owning thread and PID again before application. A disappearing window, an unverified foreground, or a noninteractive test session can prevent the real transition. Run it in the interactive session in that case. Exit code 3 means foreground verification blocked the test. A priority-class write must report success and the controller must read the expected class back from Windows before treating the lease as active.

Expiry, cancellation, monitoring OFF, a monotonic gap or stale or changed foreground context request restoration. A console handler sets a lock-free flag and leaves all work to the controller. RAII also requests cleanup during exceptions. Restoration rechecks worker identity and liveness and compares the current class with the applied class before restoring the verified original. External changes, exit, and unverified conditions stop the operation. Cleanup is idempotent. A failed readback or Windows error remains visible, and the worker then exits or is contained by its job. A check and a scheduling write are separate Windows operations. Another actor can change priority between them or change it away and back. The test does not provide atomic compare-and-swap. [Windows priority-class API](https://learn.microsoft.com/windows/win32/api/processthreadsapi/nf-processthreadsapi-setpriorityclass).

The controller-loss validation launches a dedicated controller from a separate supervisor job. A private inherited pipe carries the worker's creation-handle receipt. The supervisor duplicates that handle from the controller it just created, with only query and synchronization access, and independently verifies PID and creation time. It releases the controller to exit without destructors and waits for both exact process handles to signal. Output states whether the worker had a verified active lease at the time. Worker exit is containment. A sudden controller exit supplies no verified priority restoration. The jobs contain only test-owned processes and the normal application never opens these jobs.

## Scheduling and interpretation

Windows schedules runnable threads using priorities. Process priority class contributes to thread base priority. Individual thread priority and dynamic scheduling boosts also affect the scheduler. Below-normal class can reduce preference during competition and can leave a process running at full capacity when CPU is available. The owned worker is waiting throughout this experiment. The results validate capability isolation and state transitions on a disposable target. They establish no change in laptop responsiveness and no fixed CPU cap. [Windows scheduling priorities](https://learn.microsoft.com/windows/win32/procthread/scheduling-priorities).

The synthetic backend checks rejected identities, invalid durations, gaps, contention from external priority changes, duplicate requests, failure injection and conditional rollback without modifying Windows. Evidence from this test does not authorize changes to existing applications. See [the proposed Phase 4B boundary](phase-4-design.md).
