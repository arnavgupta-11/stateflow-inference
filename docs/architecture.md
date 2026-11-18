# Architecture

StateFlow separates **decisions** (where should a request run, how much cached
state should it reuse) from **data movement** (moving KV blocks between tiers
and workers) and from **knowledge** (which blocks exist where). Each concern is
a separate, replaceable component.

```text
                         trace / workload generator
                                    |
                              Request arrival
                                    |
            +-----------------------+------------------------+
            |                                                |
   chain hashing (block.hpp)                      worker views (queue, links)
            |                                                |
   PrefixCacheIndex::query  --- longest prefix per worker ---+
            |                                                |
            +-------------------> Scheduler::decide <--------+
                                        |
                       Decision {worker, strategy, k, peer}
                                        |
           +----------------------------+---------------------------+
           | dispatch-time P2P prefetch (overlaps queueing)          |
           v                                                         v
     worker queue (priority + aging)                       peer CacheManager
           |                                              read_payload + CRC
     start: re-validate against the worker's CacheManager (authoritative)
           |  pin -> promote lower-tier blocks (8-step safe move) -> prefill
           v
     PrefillDone: insert new blocks (pinned)  --->  [prefill/decode split:
           |                                         KV hand-off over network]
     Complete: insert response blocks, unpin
           |
     CacheManager events --> EventBus --> PrefixCacheIndex (+ EventJournal)
                                  ^
                     periodic reconcile(snapshot)
```

## Components

| Component | Header | Responsibility |
|---|---|---|
| Model fingerprint | `model_fingerprint.hpp` | 128-bit digest of every compatibility-relevant model field |
| Block identity | `block.hpp` | Chained block hashes over exact token ids (+ namespace, model, multimodal content ids) |
| Storage tiers | `storage_tier.hpp` | `SimulatedHBMTier`, `HostMemoryTier`, `LocalDiskTier`, `RemoteTierSimulator`; logical capacity accounting; fault injection |
| Eviction policies | `policy.hpp` | LRU, FIFO, LFU, TTL, cost-aware, prefix-aware victim selection |
| KV-cache manager | `cache_manager.hpp` | Per-worker, authoritative block metadata and placement; pin/unpin; safe moves; checksums; events |
| Transfer engine | `transfer_engine.hpp` | Asynchronous, prioritized, bounded transfer queue with coalescing, backpressure and cancellation |
| Prefix index | `cache_index.hpp` | Global event-driven view of block locations; sequence/generation staleness; reconciliation |
| Cost models | `cost_model.hpp` | Prefill/decode compute, tier restore and network transfer costs; reuse planning; crossover |
| Scheduler | `scheduler.hpp` | Round robin, least queued, longest prefix, affinity with load penalty, adaptive cost-based |
| Simulator | `simulator.hpp` | Deterministic discrete-event cluster simulation, failures, disaggregation, metrics |
| Events / journal | `event.hpp` | Event bus, recorder, SQLite (or JSONL) journal and replay |
| Metrics / reports | `metrics.hpp`, `report.hpp` | Percentiles, fairness, markdown reports |

## Principles

**The index is a hint; the cache manager is the truth.** The scheduler plans
with the global index, which can be stale (lost events, failures). At execution
time the worker re-validates the prefix against its own `CacheManager`; a block
that is missing simply becomes a cache miss and is recomputed. A stale index
can cost performance but never correctness.

**Pin before use.** Every block a running request depends on is pinned; pinned
blocks cannot be evicted or demoted. Deletion of a busy block is deferred until
it is released.

**Never destroy the only valid copy.** A move copies, verifies the destination
checksum, commits, and only then releases the source (see
`docs/failure_recovery.md`).

**Modeled vs measured.** Simulated time advances only through cost models, so
results are deterministic. Host-memory and filesystem tiers still perform real
I/O on real bytes, whose wall-clock cost is reported separately.

## Threading model

`CacheManager`, `PrefixCacheIndex`, `EventBus`, `EventJournal`, every
`StorageTier` and `TransferEngine` are thread-safe. In `CacheManager::move`, tier
I/O runs *outside* the manager lock: phase 1 (locked) validates the block, marks
it `Promoting`/`Demoting`, makes room in the destination and reserves capacity;
phase 2 (unlocked) reads, writes and verifies; phase 3 (locked) commits or rolls
back. A generation counter detects a `reset()` that happened during phase 2.
Events are published in per-worker sequence order through a dedicated publish
mutex. The concurrency suite (`tests/concurrency`) runs under ThreadSanitizer in CI.

The simulator itself is single-threaded on purpose: determinism matters more
for experiments than simulation speed.

## Source layout

```text
include/stateflow/   public headers (one per component)
src/core/            types, hashing, CRC-32C, RNG, JSON
src/metadata/        model fingerprint, block identity
src/tiers/           storage tiers
src/cache/           cache manager, eviction policies
src/index/           prefix index
src/transfer/        asynchronous transfer engine
src/scheduler/       cost model, routing policies
src/workers/         requests
src/simulation/      config, workload generator, traces, simulator, tier benchmark
src/telemetry/       events and journal, metrics, reports
src/cli/             `stateflow` command
python/stateflow/    trace format, workload generator, analysis and plots
benchmarks/          experiment runner and results
```
