# Memory hierarchy

| Tier | Class | Implementation | Costs |
|---|---|---|---|
| T0 | Accelerator HBM | `SimulatedHBMTier`: bytes held in process memory, capacity bounded | **modeled** |
| T1 | Host DRAM | `HostMemoryTier`: real byte buffers in process memory | modeled in simulated time; real I/O **measured** |
| T2 | Local SSD/NVMe | `LocalDiskTier`: one real file per block | modeled in simulated time; real I/O **measured** |
| T3 | Remote/shared | `RemoteTierSimulator`: in-memory, configurable latency/bandwidth | **modeled** |

Every worker owns one instance of each configured tier. (A shared remote tier
across workers is approximated by per-worker partitions in v0.1.)

## Logical vs materialized bytes

Capacity is charged in **logical bytes**: the size the KV block would have on
real hardware, `2 x layers x kv_heads x head_dim x dtype_size x block_tokens`
(8 MiB for a 64-token block of an 8B-class GQA model in FP16). Storing that many
bytes per block on a laptop would make experiments slow without changing any
decision, so each block's *materialized* payload is a deterministic synthetic
buffer of `cache.materialize_bytes` (default 4 KiB). The materialized bytes are
real: they are written to RAM or to files, read back, and CRC-32C checked on
every move. Capacity, eviction and every modeled transfer time use the logical
size.

## Placement and movement

* New blocks are inserted into the fastest tier. If it is full, the eviction
  policy for that tier picks an unpinned, idle victim and **demotes** it to the
  next slower tier (recursively making room there). The slowest tier evicts.
* If the fastest tier cannot make room (everything pinned), the insert falls
  back to the next slower tier.
* When a request reuses blocks that live in a slower tier, the worker pins them
  and **promotes** them to the fastest tier before prefill. The adaptive policy
  may decide to reuse only part of the prefix if restoring the rest costs more
  than recomputing it (`plan_reuse`).
* A recomputed block whose old copy sits in a slower tier is *refreshed*: the
  new copy goes to the fastest tier and the stale copy is dropped (no read).
* Making room is charged on the critical path for restored and newly computed
  blocks alike (`docs/transfer_model.md`, "Displacement").
* `cache.allow_offload=false` turns demotion off (pressure evicts directly).

Lifecycle of a block:

```text
CREATED -> RESIDENT_T0 -> DEMOTING_T0_T1 -> RESIDENT_T1 -> DEMOTING_T1_T2 -> RESIDENT_T2
                ^                                                              |
                +---------------- PROMOTING_T2_T0 <-------- requested again ---+
failure states: TRANSFER_FAILED (source kept) | CHECKSUM_FAILED (discarded)
                PENDING_DELETION (busy; removed when released) | EVICTED
```

## Default tier costs

These are illustrative configuration defaults, not hardware specifications:

| Tier | Latency | Bandwidth |
|---|---:|---:|
| HBM | 1 us | 1 TB/s |
| Host | 10 us | 25 GB/s (PCIe-class) |
| Disk | 80 us | 3 GB/s (NVMe-class) |
| Remote | 400 us | 1.25 GB/s |

Moving `b` bytes from tier A to tier B is modeled as
`latency_A + latency_B + b / min(bw_A, bw_B)`.

`stateflow benchmark tiers` measures the real put/get latency and throughput of
the host-memory and filesystem tiers on your machine, which you can use to set
these values for your hardware.
