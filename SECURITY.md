# Security

## Support status

CoreBalancer is in early development. Security reports should identify the revision or build tested. A supported release policy and a verified private reporting channel are pending owner configuration before publication.

## Reporting a vulnerability

If you already have a trusted private way to reach the project owner, use it. Otherwise, ask for a private reporting route without providing vulnerability details. Share a concise description, affected revision, observed impact, and safe reproduction steps using synthetic data where practical.

Keep credentials, raw diagnostic logs, and personal information out of public issues and comments. Before sharing diagnostics privately, remove usernames, hostnames, absolute paths, account and network identifiers, process names and PIDs, exact activity timestamps, tokens, and unrelated output. Prefer a small redacted excerpt or a synthetic fixture. Review screenshots and terminal captures as carefully as text files.

## Execution model and limitations

CoreBalancer runs as a standard user in a foreground console. System collection uses local Windows counter and query APIs. Optional process collection uses limited query access. Permission failures can leave fields unavailable. Monitoring resources are owned by the active session and released when the session stops.

Phase 4B execution infrastructure is inactive by default. `--enable-active-actions` is a compatibility and authorization boundary; this build refuses active external-process mutation. Future mutation code must use stable process handles, PID and creation-time verification, allowlists, finite leases, conditional rollback, and a crash-consistent local journal. It must not use elevation silently or modify critical, foreground, protected, or non-allowlisted processes.

The Phase 4H journal uses a named cross-process mutex and CRC-validated 256-byte
records. It remains advisory recovery infrastructure, not proof of an atomic
priority-change transaction. Power loss and simultaneous controller/watchdog failure
remain unresolved safety limitations.

The recovery watchdog is a C++17 testable state machine with no startup
registration, service, elevation, or production mutation backend. The test
owned-worker adapter uses exact handles and dedicated workers only. It does not
claim elimination of Windows process-handle or priority-ownership races.

Windows permissions, counter availability, and the surrounding environment constrain what the monitor can verify. The program reports resource measurements and has no security enforcement role. Host tools, redirection, and copied output can retain details beyond the monitor's lifetime.

Contributors should preserve the least-privilege model. Changes that request elevation, enable debug privileges, expand process access, or collect more intrusive data require explicit scope approval and a review of the privacy and security impact.
