# Scheduling

The scheduler sees, for every worker: role, liveness, queue length and
capacity, estimated queue delay (remaining time of the running request plus the
estimated service time of queued ones), and the delay on its network link. It
also gets the request's chain, the prefix-index query result, tier and network
cost tables and the compute cost model.

## Policies

| # | Name | Rule |
|---|---|---|
| 1 | `round_robin` | Next eligible worker in turn. |
| 2 | `least_queued` | Shortest queue (ties: lower estimated delay, then id). |
| 3 | `prefix` | Longest reusable prefix (ties: shortest queue). Requests with no match anywhere fall back to the shortest queue, so they are never starved by affinity. |
| 4 | `affinity` | Maximize `matched_tokens - load_penalty_tokens x queue_length`; a worker whose queue exceeds `affinity_max_queue` gets no affinity credit (starvation guard). |
| 5 | `adaptive` | Minimize estimated `queue + retrieval + prefill` over workers *and* reuse strategies (below). |

Eligible workers are alive, not decode-only, and have queue space.

## Adaptive policy

For each eligible worker `w`:

1. **Local reuse.** The worker's matched blocks have tiers `t_0..t_{L-1}`.
   Reusing the first `k` costs `sum_i (restore(t_i) + integration)` and leaves
   `prompt - k*B` tokens to prefill with `k*B` tokens of context. `k` is chosen
   to minimize retrieval + prefill. Because a prefix must be contiguous, an
   expensive block (on a slow tier) is only restored if the blocks after it
   make it worthwhile.
2. **Peer pull.** For each other worker `s` holding a longer prefix, blocks
   `L..M_s` can be pulled over the network at
   `restore_at_source(t_i) + bytes/bandwidth` each, plus one network latency and
   the current link queue at both ends. Again the best contiguous length is
   chosen.
3. `total(w) = queue_delay(w) + min(local, peer)`.

The worker and strategy with the smallest total win. A cache hit is therefore
not automatically chosen: a busy owner loses to an idle worker that pulls the
prefix or recomputes it.

`transfer_cost_bias` multiplies all transfer estimates to study sensitivity to
estimation error. `consider_prefix_match`, `consider_queue_delay` and
`consider_transfer_cost` switch individual signals off for ablations.

### Late binding and prefetch

Decisions are made at arrival, but a request may wait in a queue. At execution
time the worker re-validates the prefix against its cache manager and, for the
adaptive policy, re-runs `plan_reuse` on the blocks it actually holds. Peer
pulls are started **at dispatch time** and run on the network links while the
request waits; when the request starts, it uses whatever has arrived and waits
only for the remainder. Overlapping data movement with queueing is what makes
peer reuse worthwhile under load.

## Queues, priorities, fairness and admission

* Each worker queue serves the lowest `priority_class - wait_time / priority_aging_us`
  first: interactive before agent before batch, but every request gains one
  class per `priority_aging_us` waited (default 2 s), so background work cannot
  starve.
* `queue_capacity` bounds each queue; full workers are ineligible.
* With `admission_control`, requests whose best estimated queue delay exceeds
  `max_queue_delay_us[priority]` are rejected (typically configured for batch
  only).

## Prefill/decode disaggregation

With `prefill` and `decode` workers, routing selects among prefill workers. At
prefill completion the full prompt KV (`prompt_tokens x kv_bytes_per_token`)
is handed off over the network to the decode worker with the smallest estimated
delay; link queueing is modeled on both ends. The prefill worker is released at
hand-off; TTFT includes the hand-off and the decode worker's queue.
