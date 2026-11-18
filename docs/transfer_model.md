# Transfer and compute cost model

All formulas below produce **modeled** time. They are configuration, not
measurements, and every result document keeps them under `modeled`.

## Compute

```text
prefill(n new tokens, c cached context) = n * prefill_us_per_token
                                        + prefill_attn_us_per_token2 * n * (c + n/2)
decode(m tokens, context c)             = m * decode_us_per_token
                                        + decode_attn_us_per_ctx_token * m * (c + m/2)
```

The linear term stands for projection/MLP work, the quadratic term for
attention over the growing context. `decode_us_per_token` is the *amortized
worker occupancy* per generated token (a batched server serves many sequences
at once), not the per-sequence inter-token latency.

Reused blocks cost `cache_integration_us_per_block` each; every request pays
`scheduling_overhead_us`.

## Data movement

```text
tier move (A -> B, b bytes) = latency_A + latency_B + b / min(bw_A, bw_B)
restore(t, b)               = tier move (t -> fastest tier)     (0 if already there)
network (b bytes)           = network.latency_us + b / network.bandwidth
```

Network links are modeled as FIFO resources per worker: a transfer starts when
both endpoint links are free, which yields queueing delay and contention.

## Displacement (making room)

Every block that enters a full fastest tier, whether restored from a slower
tier, pulled from a peer or freshly computed, first displaces a resident block
(demoting it one tier down, or evicting it when there is no slower tier):

```text
displacement(b bytes) = latency_fast + latency_next + b / min(bw_fast, bw_next)
```

The simulator charges displacement on the critical path for restored blocks
(before prefill) and for newly computed prompt blocks (before the first token).
Re-inserting a recomputed block whose old copy lives in a slower tier places the
fresh copy in the fast tier and drops the stale one, so recomputation needs
room exactly like restoration does. Because both paths pay it, displacement
cancels out of the restore-versus-recompute decision; it still matters when
comparing workers (a worker with free HBM is cheaper) and when comparing caching
against not caching at all. Modeling it synchronously (not overlapped with
compute) is a deliberately pessimistic assumption; see Q3 in the technical
report and `docs/design_decisions/0008-symmetric-displacement.md`.

## Reuse versus recomputation

For a prefix of `n` blocks on tier `t` (block size `B` tokens, `b` bytes):

```text
reuse     = n * (restore(t, b) + integration) + prefill(suffix, n*B)
recompute = prefill(n*B + suffix, 0)
```

(Displacement, paid equally by both paths, is omitted.) Per block, restoring
costs `restore(t, b)` and recomputing costs roughly
`B * prefill_us_per_token` plus a growing attention term. If restoring a block
is cheaper than the linear prefill cost, reuse wins for every prefix length. If
it is more expensive, reuse can still win for long prefixes because recomputing
them is quadratic. `stateflow crossover <config>` prints the smallest prefix
for which restoring from each tier beats recomputing it; Q3 in the technical
report validates this against simulation.

## Real I/O

Host and filesystem tiers execute real reads and writes (with CRC-32C
verification). Their wall-clock time is accumulated in `measured.tier_io` and
never fed back into simulated time, so modeled results stay deterministic.
`stateflow benchmark tiers` measures them directly.

## Asynchronous transfer engine

`TransferEngine` executes `CacheManager::move` on a thread pool:

* bounded priority queue (`priority`, then FIFO); full queue → `submit` returns
  nothing (backpressure);
* identical in-flight requests (same cache, block and destination) are
  coalesced and all callbacks fire once;
* queued tasks can be cancelled; running tasks always finish their protocol;
* completion and failure are reported through callbacks and the cache
  manager's events.

It is used for live tier movement, in the concurrency tests and by
`stateflow benchmark tiers` (asynchronous host→disk demotion throughput).
The simulator models the same effects (queueing, overlap) in simulated time.
