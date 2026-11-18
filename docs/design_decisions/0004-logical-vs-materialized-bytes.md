# 0004. Logical capacity, small materialized payloads

**Context.** Realistic KV blocks are megabytes; tens of thousands of them would
make laptop experiments I/O bound without changing any decision.

**Decision.** Capacity, eviction and modeled transfer times use the logical block
size; tiers store a deterministic synthetic payload of `materialize_bytes`
(default 4 KiB) that is really written, read and checksummed.

**Consequences.** Real I/O paths (atomic file writes, checksum verification,
failure injection) are exercised on every move at low cost. Measured tier I/O
reflects the materialized size, which is why it is never used as a hardware
claim; `stateflow benchmark tiers` measures realistic sizes separately.
