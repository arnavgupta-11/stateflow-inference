# 0003. The global index is a hint

**Context.** An event-driven global index scales better than scanning every
cache, but events can be lost, delayed, duplicated or reordered, and workers fail.

**Decision.** Routing uses the index; execution re-validates against the
worker's `CacheManager`. The index rejects stale events using per-worker
sequence numbers, tombstones and generations, and is periodically reconciled
against authoritative snapshots.

**Consequences.** A stale index can only cost performance (an unexpected
recompute), never correctness. Results report stale-index requests and final
divergence so the cost is visible.
