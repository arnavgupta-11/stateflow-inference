# Decisions

Significant decisions and the reasons for them. Each record (context, decision,
consequences) lives in [`docs/design_decisions/`](docs/design_decisions/).

| # | Decision |
|---|---|
| [0001](docs/design_decisions/0001-simulation-first.md) | Simulate accelerators and the network; keep host RAM and SSD tiers real |
| [0002](docs/design_decisions/0002-chained-exact-token-hashing.md) | Chained 128-bit hashes over exact token ids |
| [0003](docs/design_decisions/0003-index-is-a-hint.md) | The global index is a hint; per-worker cache managers are authoritative |
| [0004](docs/design_decisions/0004-logical-vs-materialized-bytes.md) | Charge capacity in logical bytes, store small materialized payloads |
| [0005](docs/design_decisions/0005-deterministic-rng.md) | Own RNG and distributions for cross-platform determinism |
| [0006](docs/design_decisions/0006-dispatch-time-prefetch.md) | Start peer-to-peer pulls at dispatch time |
| [0007](docs/design_decisions/0007-minimal-dependencies.md) | No third-party runtime dependencies except optional SQLite |
| [0008](docs/design_decisions/0008-symmetric-displacement.md) | Charge the cost of making room symmetrically for restored and recomputed KV |
| [0009](docs/design_decisions/0009-one-check-command.md) | One check command that CI also runs; pinned tool versions |
| [0010](docs/design_decisions/0010-validate-trace-input.md) | Treat traces and configurations as untrusted input |
| [0011](docs/design_decisions/0011-python-310.md) | Python 3.10 minimum for the tooling |
