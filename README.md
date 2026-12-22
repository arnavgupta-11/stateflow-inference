# StateFlow

**Move less. Recompute less. Schedule smarter.**

An experimental C++ inference-systems framework for tiered KV-cache management,
prefix-aware routing, state transfer, and adaptive LLM request scheduling.

[![CI](https://github.com/arnavgupta-11/stateflow-inference/actions/workflows/ci.yml/badge.svg)](.github/workflows/ci.yml)
[![Sanitizers](https://github.com/arnavgupta-11/stateflow-inference/actions/workflows/sanitizer.yml/badge.svg)](.github/workflows/sanitizer.yml)
License: Apache-2.0 · C++20 · Python 3.10+ · macOS and Linux

> **Simulated vs measured.** StateFlow v0.1 runs on a CPU. Accelerator memory,
> compute, the network and remote storage are **modeled** with configurable
> costs in a deterministic discrete-event simulator. Host-memory and SSD tiers
> are **real** (real buffers, real files, checksummed) and their wall-clock cost
> is reported separately. Latency and throughput numbers in this README are
> modeled results under stated assumptions, not measurements of accelerators.

---

## 1. What problem does it solve?

When an LLM processes a prompt it produces Key-Value (KV) cache tensors. Reusing
them avoids recomputing a shared prefix (a system prompt, a conversation's
history, an agent's instructions and documents). As workloads become longer,
more concurrent and more agentic, a serving system has to decide:

* where each KV block should live (accelerator HBM, host DRAM, SSD, remote);
* which blocks to keep, demote, promote or evict;
* which requests can reuse which prefixes, on which worker;
* whether a request should go to the worker that holds its prefix, to an idle
  worker that pulls the prefix over the network, or to one that recomputes it;
* how to stay correct when transfers fail, payloads are corrupted, the global
  cache index is stale, or a worker dies.

StateFlow implements these decisions as a unified model-state manager and
measures, on reproducible workloads, **when each strategy wins and when it
does not**.

## 2. Research motivation

StateFlow is inspired by two production directions:

* **Google TPU Sync** — a native C++ model-state layer that moves KV caches and
  weights across HBM, host DRAM, local and shared storage and network-connected
  hosts, with a global KV registry and transfers overlapped with computation
  ([announcement](https://cloud.google.com/blog/topics/ai-infrastructure/introducing-tpu-sync-fast-kv-cache-and-weight-transfer-on-tpu),
  [code](https://github.com/google/tpu-sync)).
* **llm-d** — inference as an orchestrated distributed system with an
  event-driven KV-cache index, prefix-cache-aware routing, KV offloading,
  peer-to-peer KV sharing and prefill/decode disaggregation
  ([architecture](https://llm-d.ai/docs/architecture)).

StateFlow does not try to rebuild either. Its contribution is a focused
experimental implementation of the *interaction* between placement, prefix
reuse, transfer cost, memory pressure and routing, plus the benchmark framework
to evaluate it. Central question:

> Can a model-state manager that jointly considers cache location, prefix reuse,
> transfer cost, memory pressure and request scheduling outperform conventional
> caching and routing strategies, and under which workloads does it not?

## 3. Architecture

```text
 trace / workload generator
            |
     request arrival --> chain hashing (exact tokens, model, tenant)
            |
     PrefixCacheIndex.query ----------+
     (event-driven, global hint)      |
            |                         v
            +--------------> Scheduler.decide  (5 policies; adaptive = min queue + restore + prefill)
                                      |
                 +--------------------+----------------------+
                 |  P2P prefetch starts at dispatch           |
                 v  (overlaps the queue wait)                 v
      worker queue (priority + aging)              peer CacheManager
                 |
      execute: re-validate against the worker's CacheManager (authoritative)
               pin -> promote from host/SSD (8-step safe move) -> prefill
                 |
      new blocks inserted (pinned) -> [optional KV hand-off to a decode worker]
                 |
      CacheManager --events--> EventBus --> PrefixCacheIndex  (+ SQLite journal)
                                               ^ periodic reconcile(snapshot)

      Per worker:  T0 HBM (simulated) | T1 host RAM (real) | T2 SSD (real files) | T3 remote (simulated)
```

The scheduler decides where a request goes, the cache manager decides where
its state lives, the transfer protocol moves blocks, workers execute, and
events keep the global view up to date. The global index is only a hint: each
worker re-validates before reuse, so a stale index can cost performance but
never correctness. See [docs/architecture.md](docs/architecture.md).

## 4. Memory tiers

| Tier | Implementation | Costs | Default latency / bandwidth |
|---|---|---|---|
| T0 HBM | `SimulatedHBMTier` (bounded, in memory) | modeled | 1 us / 1 TB/s |
| T1 host DRAM | `HostMemoryTier` (real buffers) | modeled in sim time, real I/O measured | 10 us / 25 GB/s |
| T2 SSD | `LocalDiskTier` (one `0600` file per block, atomic rename) | modeled in sim time, real I/O measured | 80 us / 3 GB/s |
| T3 remote | `RemoteTierSimulator` | modeled | 400 us / 1.25 GB/s |

Capacity is charged in *logical* KV bytes (8 MiB per 64-token block of an
8B-class GQA model in FP16) while a small deterministic payload is really
stored and CRC-32C checked on every move. Pressure demotes victims down the
hierarchy; reuse promotes them back. Eviction policies: LRU, FIFO, LFU, TTL,
cost-aware (recompute cost x frequency x recency per byte) and prefix-aware
(protects shared ancestors, evicts leaves first). Details:
[docs/memory_hierarchy.md](docs/memory_hierarchy.md).

## 5. Prefix reuse

Prompts are split into blocks of `block_tokens` exact token ids. Block *i*'s
128-bit identity chains the model fingerprint, the tenant namespace, block
*i-1*'s hash, the block's tokens, and any multimodal content ids:

```text
Prompt [A B C D | E F G H], block size 4:  H1 = Hash(model, tenant, H0, [E F G H])
```

So a block is reusable only together with its whole causal prefix, the index
looks for the longest contiguous chain, incompatible models or adapters never
match, and tenants are isolated unless a request opts into a shared scope.
A hash is an identifier, not encryption. See
[docs/cache_identity.md](docs/cache_identity.md) and
[docs/prefix_matching.md](docs/prefix_matching.md).

## 6. Request routing

| Policy | Idea |
|---|---|
| `round_robin` | Even distribution |
| `least_queued` | Shortest queue |
| `prefix` | Longest reusable prefix (no-match requests fall back to least queued) |
| `affinity` | Prefix match minus a per-queued-request penalty, with a starvation guard |
| `adaptive` | Minimum estimated `queue delay + restore/transfer + prefill`, over workers and over local reuse, peer pull and recompute; chooses *how much* of a prefix to restore |

Plus priority queues with aging (interactive > agent > batch), admission
control, and prefill/decode disaggregation with modeled KV hand-off. See
[docs/scheduling.md](docs/scheduling.md).

## 7. Installation

Requirements: a C++20 compiler (Clang 15+/Apple Clang 15+ or GCC 12+), CMake
3.25+, Ninja (recommended), Python 3.10+ with matplotlib for the tooling.
SQLite 3 is optional (event journal; JSON lines otherwise).

```bash
# macOS
brew install cmake ninja
# Ubuntu / Debian
sudo apt-get install -y cmake ninja-build g++ libsqlite3-dev python3-matplotlib

git clone https://github.com/arnavgupta-11/stateflow-inference.git
cd stateflow-inference
# Development tools (exact versions) and the Python tooling:
python3 -m pip install -r requirements-dev.txt && python3 -m pip install -e python
```

## 8. Build and test

**One command runs every check**, exactly as CI does:

```bash
scripts/check.sh            # or: scripts/check.sh offline   (no network: skips the GoogleTest download)
```

It runs, in order: C++ formatting (clang-format), Python lint and formatting
(ruff), Python types (mypy), a warnings-as-errors build, a check that every
standard-library name has its header included (clang-tidy; skipped locally if
clang-tidy is not installed), the C++ tests (unit, integration, concurrency,
CLI) and the Python tests. To fix formatting rather than check it:
`git ls-files '*.cpp' '*.hpp' '*.h' | xargs clang-format -i && ruff format .`

Individual steps:

```bash
scripts/build.sh release        # cmake --preset release && cmake --build --preset release
ctest --preset release          # C++ tests
STATEFLOW_BIN=build/release/stateflow python3 -m pytest python/tests

cmake --preset asan && cmake --build --preset asan && ctest --preset asan   # ASan + UBSan
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan   # ThreadSanitizer
```

GoogleTest is used when installed and otherwise downloaded by CMake. Offline
machines can use `--preset offline`, which swaps in a small GoogleTest-compatible
harness bundled in `tests/support/minitest`.

### Environment variables

StateFlow needs no secrets, credentials or `.env` file. Optional variables:

| Variable | Used by | Meaning |
|---|---|---|
| `STATEFLOW_BIN` | Python tests, `run_experiments.py` | Path to the `stateflow` binary (default: `build/stateflow`) |
| `CC`, `CXX` | CMake | Compiler to build with |
| `SF_TEST_FILTER` | offline test harness | Run only tests whose name contains this text |
| `ASAN_OPTIONS`, `UBSAN_OPTIONS`, `TSAN_OPTIONS` | sanitizer builds | Standard sanitizer settings (CI's are in `.github/workflows/sanitizer.yml`) |

### Deployment

There is nothing to deploy: StateFlow is a command-line tool and C++ library
that runs locally. Releases are git tags (`v0.1.0`); `cmake --install` installs
the `stateflow` binary.

## 9. Example configuration

```json
{
  "name": "shared_prefix", "seed": 42,
  "model": {"model_id": "synthetic-transformer-8b", "num_layers": 32, "num_attention_heads": 32,
            "num_kv_heads": 8, "head_dim": 128, "kv_dtype": "fp16", "block_tokens": 64},
  "cost_model": {"prefill_us_per_token": 60, "prefill_attn_us_per_token2": 0.0004, "decode_us_per_token": 200},
  "workers": [{"id": "worker-1"}, {"id": "worker-2"}, {"id": "worker-3"}, {"id": "worker-4"}],
  "memory_tiers": [
    {"id": "hbm",  "type": "simulated",  "capacity_bytes": 4294967296},
    {"id": "host", "type": "memory",     "capacity_bytes": 17179869184},
    {"id": "disk", "type": "filesystem", "capacity_bytes": 68719476736, "bandwidth_bytes_per_second": 3e9}
  ],
  "network": {"p2p_enabled": true, "bandwidth_bytes_per_second": 12.5e9},
  "scheduler": {"policy": "adaptive"},
  "eviction": {"policy": "lru"},
  "workload": {"pattern": "shared_prefix", "request_count": 4000, "rate_rps": 20,
               "num_prefixes": 8, "prefix_tokens": 2048, "zipf_s": 1.1}
}
```

Ready-made configurations in [`configs/`](configs/) cover all eight workload
patterns of the specification (shared prompts, multi-turn, agent workflows,
long context, bursts, thrashing, worker failure, mixed priority) plus
disaggregated serving and the specification's illustrative example. Any field
can be overridden on the command line with `--set dotted.path=value`.

## 10. CLI usage

```bash
stateflow validate configs/shared_prefix.json
stateflow simulate configs/shared_prefix.json --out results.json --report report.md \
                   --requests-csv requests.csv --state state.json
stateflow compare  --config configs/shared_prefix.json \
                   --policies no_cache,round_robin,least_queued,prefix,affinity,adaptive --report cmp.md
stateflow generate configs/agent_workflow.json --out agent.jsonl
stateflow replay   agent.jsonl --config configs/agent_workflow.json
stateflow report   results.json --format markdown
stateflow inspect  block <block_id> --state state.json
stateflow inspect  model configs/shared_prefix.json
stateflow cache-stats --state state.json
stateflow benchmark tiers --out tiers.json          # real host-RAM / SSD measurements
stateflow crossover configs/shared_prefix.json      # restore-vs-recompute break-even per tier
stateflow journal  events.db                        # rebuild the index from a persistent journal
```

Python tooling: `scripts/generate_workload.py --pattern multi_turn --requests 2000 --out t.jsonl`
and `scripts/analyze_results.py cmp.json --out-dir plots/`.

## 11. Benchmark methodology

Every policy runs on the identical trace and configuration; only the policy
fields change (`stateflow compare` presets). Workloads are seeded and generated
with StateFlow's own RNG so they are reproducible across standard libraries.
Results separate `modeled` metrics (TTFT, end-to-end, queue time, utilization,
hit rates, transfer bytes, prefill avoided) from `measured` ones (scheduler
decision time, index query time, real tier I/O, peak memory). The full suite is
`scripts/run_benchmarks.sh`; see [docs/benchmarking.md](docs/benchmarking.md).

## 12. Example results (modeled)

Shared system prompts (24 prompts, Zipf 1.2), 40 req/s, 4 workers, HBM 1 GiB +
host 8 GiB + SSD 32 GiB per worker, 3,000 requests
([full results and plots](benchmarks/results/SUMMARY.md)):

| Policy | TTFT p50 | TTFT p95 | TTFT p99 | Token hit | Load CV |
|---|---:|---:|---:|---:|---:|
| no cache | 10,727 ms | 11,002 ms | 11,089 ms | 0% | overloaded, 993 rejected |
| round robin | 117.9 ms | 512.1 ms | 741.3 ms | 84.9% | 0.00 |
| least queued (local reuse only) | 90.5 ms | 375.8 ms | 501.3 ms | 84.9% | 0.05 |
| longest prefix | 86.7 ms | 412.3 ms | 555.3 ms | 86.9% | 0.39 |
| affinity + load penalty | 61.6 ms | 199.5 ms | 271.6 ms | 86.8% | 0.23 |
| adaptive, no P2P | 54.0 ms | 168.7 ms | 264.1 ms | 86.2% | 0.09 |
| **adaptive (StateFlow)** | **52.0 ms** | **139.3 ms** | **201.6 ms** | 86.9% | 0.04 |
| longest prefix, HBM only | 1,355 ms | 3,365 ms | 3,816 ms | 49.0% | 0.12 |

Highlights from the [technical report](docs/technical_report.md):

* **Offloading creates the capacity.** Host RAM and SSD tiers raise the hit
  rate from 49% to 87% and cut median TTFT ~15x for the same routing policy.
* **Cost-based routing wins up to moderately heavy load**: best p95 TTFT from
  10 to 40 req/s, with the most even load. **Near saturation, pure prefix
  affinity wins** (3x better p95 at 60 req/s): locality beats balance once every
  worker is busy. We keep this negative result.
* **Restore-vs-recompute is predictable**: the closed-form crossover from
  `stateflow crossover` predicted the simulated winner at all ten SSD
  bandwidths tested, and the adaptive policy picked the faster option every
  time. With synchronous write-back to a slow SSD, though, caching can be
  slower than not caching at all.
* **Smarter eviction did not beat LRU** on multi-turn and agent workloads, and
  P2P reuse did not help under bursts, where compute is the bottleneck.
* **A stale index costs latency, never correctness**: losing 60% of index
  events never caused a wrong reuse; reconciliation every 2 s removed the
  latency penalty.

## 13. Supported policies

* Routing: `round_robin`, `least_queued`, `prefix`, `affinity`, `adaptive`
  (+ `allow_peer_pull`, `transfer_cost_bias`, admission control, priority aging)
* Eviction: `lru`, `fifo`, `lfu`, `ttl`, `cost_aware`, `prefix_aware`
* Tiers: any subset of `hbm`, `host`, `disk`, `remote` with their own capacity,
  latency and bandwidth; offloading can be disabled
* Serving topology: unified workers, or prefill + decode workers with KV hand-off

## 14. Current limitations

* No real accelerator, real inference engine or real network: compute, HBM,
  network and remote storage are modeled. Results depend on the cost model; the
  report includes sensitivity sweeps but not hardware validation.
* A worker executes one request at a time; batching is represented only
  through an amortized decode cost per token.
* KV payloads are small synthetic buffers; capacity uses logical sizes.
* Making room in a full HBM (demoting a block) is charged synchronously on the
  critical path, a pessimistic assumption; real systems overlap write-back
  with compute.
* The remote tier is per-worker, not a single shared store.
* Cross-platform determinism is exact within a platform; libm differences can
  change the last bit of exponential sampling between macOS and Linux.
* Security: tenant namespaces, checksums, deletion and private file permissions
  only; no encryption or authentication (see [SECURITY.md](SECURITY.md)).

## 15. Roadmap

| Version | Scope |
|---|---|
| **v0.1.0** (this release) | Fingerprints, block identity, tiers, cache manager, prefix index, five routing policies, six eviction policies, transfer-vs-recompute planning, P2P prefetch, disaggregation, failure injection, journal, simulator, benchmarks |
| v0.2.0 | Learned/online cost calibration from measured tier benchmarks; eviction that accounts for future locality; event reconciliation tuning |
| v0.3.0 | Shared remote tier, cache replica tracking, network contention between multiple flows |
| v0.4.0 | Batched execution model, independent prefill/decode scheduling policies, tail-latency targets |
| v0.5.0 | vLLM / SGLang adapter: real request traces and KV events, export routing decisions |
| v1.0.0 | Stable public APIs and documented tier interfaces |

## 16. Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). Negative results with good evidence are
welcome contributions.

## 17. References

* Google Cloud, *Introducing TPU Sync: fast KV cache and weight transfer on TPU* —
  https://cloud.google.com/blog/topics/ai-infrastructure/introducing-tpu-sync-fast-kv-cache-and-weight-transfer-on-tpu ;
  code: https://github.com/google/tpu-sync
* llm-d architecture — https://llm-d.ai/docs/architecture ; KV indexer
  https://llm-d.ai/docs/architecture/kv-management/kv-indexer ; KV offloader
  https://llm-d.ai/docs/architecture/kv-management/kv-offloader ; P2P KV sharing
  https://llm-d.ai/docs/architecture/kv-management/p2p-kv-cache-sharing ;
  prefix-cache-aware routing https://llm-d.ai/docs/architecture/kv-management/prefix-cache-aware-routing ;
  disaggregation https://llm-d.ai/docs/architecture/disaggregation

## License

Apache License 2.0. See [LICENSE](LICENSE).
