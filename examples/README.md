# Examples

Each directory contains a `run.sh` that drives the `stateflow` binary (build it
first with `scripts/build.sh`). Outputs land in `examples/<name>/out/`.
All latency figures are **modeled**; see `docs/benchmarking.md`.

| Example | Demonstrates |
|---|---|
| [shared_prefix](shared_prefix/) | Demo 2 + 3: prefix reuse and adaptive routing vs round robin / least queued / prefix affinity |
| [tier_eviction](tier_eviction/) | Demo 1: blocks moving HBM -> host -> SSD under pressure; cache statistics and block inspection |
| [long_context](long_context/) | Demo 4: when restoring a long prefix beats recomputing it |
| [multi_turn](multi_turn/) | Conversation history reuse; Python-generated trace replayed by the C++ simulator |
| [burst_traffic](burst_traffic/) | Queueing under bursts; peer-to-peer reuse from overloaded owners |
| [failure_recovery](failure_recovery/) | Demo 5: worker crash, transfer failures, corruption, stale index, reconciliation |
