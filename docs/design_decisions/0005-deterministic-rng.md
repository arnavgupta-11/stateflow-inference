# 0005. Own RNG and distributions

**Context.** `std::uniform_int_distribution` and friends are implementation
defined; libc++ (macOS) and libstdc++ (Linux) produce different sequences.

**Decision.** Use a SplitMix64 generator with hand-written uniform, exponential
and Zipf sampling everywhere (workloads, fault injection, event loss).

**Consequences.** A seed yields the same workload across standard libraries;
only last-bit libm differences in `log1p` can remain between platforms.
