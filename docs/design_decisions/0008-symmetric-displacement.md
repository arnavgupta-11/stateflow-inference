# 0008. Displacement is charged symmetrically

**Context.** The first full benchmark run showed the adaptive policy restoring
4,096-token prefixes from a 2.5-4 GB/s SSD, as the analytic crossover predicted,
yet ending up slower than recomputing them. Investigation found that the
simulator charged the cost of making room in a full HBM (demoting a resident
block) only when a block was *restored*: newly computed blocks were inserted
without charge, and recomputing a block that already had a copy on the SSD
counted as a duplicate that needed no room at all.

A first fix taught the planner about the asymmetry (charge displacement per
restored block). It made decisions consistent with the simulator, but it fitted
the model to a simulator artifact: physically, freshly computed KV needs HBM
space exactly like restored KV does.

**Decision.**

* Every block entering a full fastest tier pays displacement: restored blocks
  before prefill, newly computed prompt blocks before the first token.
* Re-inserting a recomputed block whose copy lives in a slower tier places the
  fresh copy in the fast tier (a *refresh*) and drops the stale copy.
* The planner and the adaptive scheduler count displacement for all entering
  blocks. It cancels between restoring and recomputing, but still separates
  workers (free HBM is cheaper) and only HBM-resident reuse avoids it.

**Consequences.** The analytic crossover of `stateflow crossover` now predicts
the simulated winner at every bandwidth in Q3, and the adaptive policy matches
the better strategy everywhere. The run also exposed a real effect: with
synchronous write-back to a slow SSD and low reuse probability, offloading
can be slower than not caching at all, which motivates asynchronous write-back
and cache-admission policies (roadmap v0.2).
