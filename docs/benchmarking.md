# Benchmarking methodology

## What is measured, and what is modeled

| Kind | Where in results | Source |
|---|---|---|
| **Modeled** | `modeled.*`, cache hit rates, tier utilization | Simulated time advanced only by the cost models in the configuration |
| **Measured** | `measured.*` | Real wall-clock on the machine running the simulation: scheduler decision time, index query time, real tier I/O time, peak RSS |

Simulated accelerator throughput, latency and utilization are **not**
measurements of real hardware. Results compare policies under explicitly stated
cost assumptions; changing the assumptions (for example with `--set` or the
sweeps in `run_experiments.py`) changes the numbers, and the report shows where
the conclusions are sensitive to them.

## Reproducibility

* Workloads are generated from fixed seeds with StateFlow's own RNG and Zipf
  sampler (no `std::*_distribution`, whose output differs across standard
  libraries). The same binary, configuration and seed reproduce identical
  modeled results; `tests/integration/test_simulator.cpp` asserts this.
* Floating-point math in exponential sampling may differ in the last bit
  between libm implementations, so modeled numbers can differ slightly between
  macOS and Linux. Conclusions should not.
* `stateflow generate` / `scripts/generate_workload.py` write traces that can be
  replayed with `stateflow replay` or `stateflow compare --workload`.

## Same workload, same environment

`stateflow compare` loads (or generates) the request list **once** and runs
every policy against the identical trace and configuration; only the preset's
fields differ. Presets:

| Preset | Change |
|---|---|
| `no_cache` | cache disabled, least-queued routing |
| `local_only`, `least_queued` | least-queued routing, reuse only what the chosen worker holds |
| `round_robin` | round robin |
| `prefix`, `prefix_affinity` | longest prefix match |
| `affinity` | cache affinity with load penalty |
| `adaptive` | cost-based routing with peer pulls |
| `adaptive_no_p2p` | cost-based routing, no peer pulls |
| `never_restore` | cache normally, but recompute anything not already in HBM |
| `always_restore` | reuse every cached block wherever it lives, ignoring transfer cost |
| `hbm_only` | remove all tiers except HBM |
| `lru`, `fifo`, `lfu`, `ttl`, `cost_aware`, `prefix_aware` | eviction policy |

Presets combine with `+`, e.g. `affinity+fifo`.

## Metrics

* Latency: TTFT (arrival → first token), end-to-end, queue time, retrieval
  time; mean, p50, p90, p95, p99 (nearest rank), and TTFT per priority class;
  interactive deadline attainment.
* Cache: request prefix hit rate, token hit rate, block hit rate, local vs peer
  reused tokens, inserts, promotions, demotions, evictions, expirations,
  transfer and checksum failures, stale-index requests, fallbacks, per-tier
  capacity/used/utilization/blocks, memory per cached token.
* Transfer: restore, peer-to-peer and KV hand-off bytes, bytes per request,
  hand-off latency.
* Scheduling: per-worker utilization and served count, load coefficient of
  variation, Jain fairness index, planned vs executed strategy counts,
  rejections.
* Index: events published/applied/dropped/stale, reconciliations and repairs,
  final divergence from authoritative state.
* Prefill compute: total, avoided by reuse, and time spent on retrieval.

`--requests-csv` writes every per-request record for custom analysis.

## Running the suite

```bash
scripts/build.sh release
scripts/run_benchmarks.sh            # full suite -> benchmarks/results/SUMMARY.md + plots
scripts/run_benchmarks.sh --quick    # ~15% request counts, used in CI
scripts/run_benchmarks.sh --only q3  # one experiment
```

Raw per-run JSON is cached in `benchmarks/results/raw/` keyed by
configuration; `--force` re-runs everything.

## Interpreting negative results

The suite deliberately includes regimes where the adaptive policy should not
help (light load, uniform popularity, accurate vs inaccurate estimates). A
policy that is not better there is an expected and useful result; the
technical report discusses them explicitly.
