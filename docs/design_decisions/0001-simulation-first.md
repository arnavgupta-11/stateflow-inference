# 0001. Simulate accelerators and the network; keep host RAM and SSD tiers real

**Context.** Development happens on macOS without CUDA, TPUs, RDMA or a cluster.
The research question is about decisions (placement, reuse, routing), not
kernels.

**Decision.** Model accelerator memory, compute, network and remote storage with
configurable costs in a deterministic discrete-event simulator. Implement the
host-memory and filesystem tiers for real (real buffers, real files, checksums)
and report their wall-clock cost separately.

**Consequences.** Experiments run on a laptop and are reproducible. Every result
must label modeled vs measured numbers. Conclusions are conditional on the cost
model, so the report includes sensitivity sweeps. The `StorageTier` and
`Scheduler` interfaces are the integration points for a real engine later.
