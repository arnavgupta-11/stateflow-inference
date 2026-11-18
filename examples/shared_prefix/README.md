# Shared system prompts (Demos 2 and 3)

Many requests share one of a few long system prompts (Zipf popularity). The
script runs seven policies on the identical trace and writes a comparison table
(`out/comparison.md`) and plots (`out/plots/`).

What to look for:

* `no_cache` saturates the cluster: every request recomputes ~2,300 tokens.
* With reuse, ~87% of prompt tokens are served from cache; the per-request
  report shows the prefill computation avoided.
* `prefix`/`affinity` concentrate hot prompts on their owners (higher max
  utilization, worse tail latency at moderate load); `adaptive` trades a little
  reuse for balance and pulls state from busy owners over the network.
