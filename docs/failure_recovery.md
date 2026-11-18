# Failure handling and recovery

| Failure | Detection | Response | Guarantee |
|---|---|---|---|
| Tier write fails during a move | `put` returns false | destination removed, block stays `RESIDENT` in the source tier, `BLOCK_TRANSFER_FAILED` | source copy intact |
| Destination copy corrupted | CRC-32C mismatch on read-back | destination removed, source kept | corrupt data never committed |
| Source copy corrupted | CRC-32C mismatch on read | block discarded (`CHECKSUM_FAILED`), `BLOCK_REMOVED` | corrupt data never served; request recomputes |
| Source read fails (transient) | `get` returns nothing | block stays where it was | no state change |
| Peer-to-peer pull fails | injected network fault or peer read failure | remaining blocks recomputed | request completes |
| Index event lost | not detectable per event | stale hints; periodic reconciliation | correctness unaffected (worker re-validates) |
| Index event late / duplicated / reordered | sequence numbers + tombstones | ignored | index converges |
| Missed `CACHE_RESET` | newer generation on a block event | worker's entries purged | stale entries removed |
| Worker crash | failure event | cache reset, `WORKER_REMOVED`, queued and running requests re-dispatched | no request lost while any worker is alive |
| Worker recovery | recovery event | `WORKER_REGISTERED`, starts with an empty cache | |
| Whole cluster down | no events left | remaining requests reported as rejected | run terminates |
| Cache reset during an in-flight move | generation check at commit | destination copy discarded | accounting stays consistent |

## Safe move protocol (8 steps)

1. Mark the block `PROMOTING`/`DEMOTING` (it stays readable from the source).
2. This excludes it from eviction, from a second concurrent move and from
   immediate deletion (deletion becomes `PENDING_DELETION`).
3. Read the source copy and verify its checksum.
4. Write the destination copy (capacity was reserved in step 1).
5. Read the destination back and verify its checksum.
6. Update metadata.
7. Commit and publish `BLOCK_TRANSFER_COMPLETED` and `BLOCK_PROMOTED`/`DEMOTED`.
8. Only then release the source copy.

Steps 3-5 run without the manager lock, so unrelated requests are not blocked.

## Pinning

A request pins every block it uses (including blocks prefetched from a peer)
from execution start until completion. Pinned blocks cannot be demoted or
evicted; if a tier is full of pinned blocks, inserts fall back to a slower tier
and promotions report `NoCapacity`, which makes the request recompute the rest
of its prefix.

## Testing

* `tests/integration/test_scenarios.cpp` scenarios 5 (transfer failure),
  6 (index recovery) and 7 (memory pressure);
* `tests/integration/test_simulator.cpp`: worker failures with recovery, whole
  cluster failure, checksum corruption;
* `tests/concurrency/test_concurrency.cpp`: failed storage writes under
  concurrency, reset during in-flight transfers, reordered/duplicated events.

The `worker_failure` configuration combines worker crashes, tier write
failures, silent corruption, P2P failures and lost index events (Q12 and
Demo 5 in the technical report).
