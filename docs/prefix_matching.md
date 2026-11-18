# Prefix matching and the event-driven index

## Two levels

| | `CacheManager` (per worker) | `PrefixCacheIndex` (global) |
|---|---|---|
| Role | authoritative state of one worker | routing hint across all workers |
| Updated by | direct operations | events published by every cache manager |
| Consistency | always exact | eventually consistent |
| Used for | executing a request | choosing a worker |

## Query

`PrefixCacheIndex::query(chain, model_digest, block_tokens)` walks the
request's chain once, keeping the set of workers that still match. A worker
leaves the set at the first block it does not hold; later blocks on that worker
are ignored because they are not reusable without their causal prefix. The
result lists, for every worker with at least one matching block, the matched
block count and token count, the tier of each matched block, and whether any of
them is mid-transfer. Blocks present under a different model digest are counted
as `incompatible_blocks` and never matched.

Specification example (request B0..B4):

```text
Worker A: B0 B1 B2 B3     -> 4 blocks
Worker B: B0 B1           -> 2 blocks
Worker C:       B2 B3 B4  -> 0 usable blocks (missing B0)
```

## Events

`BLOCK_CREATED, BLOCK_STORED, BLOCK_PROMOTED, BLOCK_DEMOTED, BLOCK_REMOVED,
BLOCK_TRANSFER_STARTED, BLOCK_TRANSFER_COMPLETED, BLOCK_TRANSFER_FAILED,
WORKER_REGISTERED, WORKER_REMOVED, CACHE_RESET`

Each event carries the worker, block hash, parent, model digest, tier, a
per-worker **sequence number** and the worker's **generation** (incremented by
`CACHE_RESET`).

The index applies an event only if it is newer than what it already knows:

* `generation < known generation` → stale, dropped;
* `generation > known generation` → a reset was missed; all of that worker's
  entries are purged first;
* `sequence <= sequence of the last event applied for (worker, block)` → stale
  or duplicate, dropped. Removals leave a tombstone holding the sequence so a
  late `BLOCK_STORED` cannot resurrect a removed block.

`BLOCK_TRANSFER_STARTED` keeps a block available (the source copy stays valid)
but flags it as transferring. Worker-level events travel on the reliable
control path in the simulator; block events can be dropped
(`faults.event_drop_probability`).

## Reconciliation

Lost events cannot be detected from sequence numbers alone (nothing newer
arrives for that block). `reconcile(snapshot)` therefore replaces the index's
view of one worker with the cache manager's authoritative snapshot and reports
how many entries were missing, phantom or in the wrong tier. The simulator runs
it every `faults.reconcile_interval_us`, and results report the final
divergence between index and truth.

## Persistence and replay

`EventJournal` records events in SQLite (`.db`) when available, otherwise in
JSON lines. `stateflow journal events.db` replays a journal into a fresh index,
which is how the index can be rebuilt after a restart. Journals never contain
prompts or payloads.
