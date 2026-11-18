# StateFlow simulation report: multi_turn

- Version: 0.1.0
- Scheduler: `adaptive`, eviction: `lru`, peer pull: yes, cache: yes
- Workload: `multi_turn`, 1500 requests, seed 42
- Workers: 4, block size: 64 tokens (8.0 MiB logical KV per block)

> **Modeled** numbers come from configured cost models in simulated time. **Measured** numbers are real
> wall-clock observations on the machine that ran the simulation. They are never mixed.

## Latency (modeled)

| Metric | Mean | P50 | P95 | P99 |
|---|---:|---:|---:|---:|
| ttft_ms | 107.50 | 94.44 | 256.40 | 324.38 |
| e2e_ms | 152.67 | 137.90 | 299.68 | 363.07 |
| queue_ms | 18.91 | 0.00 | 103.99 | 164.32 |
| retrieval_ms | 53.03 | 43.23 | 108.85 | 192.99 |

**TTFT by priority (ms):**

| Priority | Count | P50 | P95 | P99 |
|---|---:|---:|---:|---:|
| interactive | 1500 | 94.44 | 256.40 | 324.38 |

- Throughput: 9.66 req/s over 155.21 s; completed 1500, rejected 0
- Deadline attainment (interactive TTFT targets): 100.0%
- Prefill compute: 52.87 s; avoided by reuse: 136.37 s; spent on retrieval: 79.55 s

## Cache

| Metric | Value |
|---|---:|
| Request prefix hit rate | 99.2% |
| Token hit rate | 72.2% |
| Block hit rate | 73.3% |
| Reused tokens (local / peer) | 2075968 / 184256 |
| inserts | 16335 |
| promotions | 21454 |
| demotions | 56547 |
| evictions | 0 |
| expirations | 0 |
| transfer_failures | 0 |
| checksum_failures | 0 |
| stale_index_requests | 0 |
| fallback_requests | 584 |
| insert_skipped | 0 |

| Tier | Capacity (all workers) | Used at end | Utilization | Blocks |
|---|---:|---:|---:|---:|
| hbm | 1.0 GiB | 1.0 GiB | 100.0% | 128 |
| host | 4.0 GiB | 4.0 GiB | 100.0% | 512 |
| disk | 256.0 GiB | 122.6 GiB | 47.9% | 15695 |

## Scheduling (modeled)

| Worker | Role | Served | Utilization |
|---|---|---:|---:|
| worker-1 | unified | 407 | 34.4% |
| worker-2 | unified | 400 | 32.5% |
| worker-3 | unified | 369 | 31.9% |
| worker-4 | unified | 324 | 30.4% |

- Load CV: 0.087, Jain index: 0.992
- Transfer bytes per request: 313.6 MiB (restore 408.0 GiB, peer 51.4 GiB, KV hand-off 0 B)

## Index and faults

- Events published/applied/dropped: 266677 / 266677 / 0
- Reconciliations: 0 (repaired 0 missing, 0 phantom, 0 moved)
- Final index divergence from authoritative cache state: 0
- Worker failures: 0, re-dispatched requests: 0, P2P failures: 0

## Measured on this machine

- Wall time: 9.686 s; peak RSS: 19.7 MiB
- Scheduler decision: mean 4.87 us, p99 20.84 us
- Prefix index query: mean 25.59 us, p99 59.76 us
- Real tier I/O time (host RAM + filesystem + in-memory simulated tiers): 6610.0 ms
