# Contributing

CoreBalancer targets a small, native, read-only Windows monitor. Keep changes focused, use the existing toolchain and documented Windows APIs, and preserve system-only behavior when optional process monitoring is disabled.

## Engineering rules

- Use the minimum necessary access rights. Avoid administrator requirements, new dependencies, automatic analytics, and undocumented background behavior.
- Preserve both lifecycle outcomes. OFF releases monitoring resources and allows a caller to remain open. Complete exit releases the application's remaining resources.
- Add deterministic tests for changes to sampling logic, identity matching, normalization, ranking, and lifecycle behavior. Use the existing local C++ test harness.
- Document the expected resource impact and record observed CPU, memory, handle counts, and cadence for relevant changes under a reproducible workload. Keep machine-specific results in the local-only evidence area.
- Obtain explicit approval before implementing system-changing features.

## Privacy review

- Use synthetic fixtures with clear labels. Keep real user telemetry, traces, raw diagnostics, screenshots, credentials, and hardcoded personal paths out of commits.
- Review every intended file before staging, including generated outputs, binary metadata, and documentation examples. Check local ignore rules and review the complete staged diff before committing when publication work is authorized.
- Review archives separately. Git ignore rules govern Git's default file selection. They do not protect files explicitly force-staged or included by an archive tool.

See [build and toolchain notes](docs/building.md), [testing](docs/testing.md), and [security reporting](SECURITY.md) for the project workflow.
