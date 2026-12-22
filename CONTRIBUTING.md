# Contributing to StateFlow

Thanks for your interest. StateFlow is an experimental research system, so
contributions that add *evidence* (a new workload, a baseline, a negative
result) are as welcome as new features.

## Development setup

```bash
python3 -m pip install -r requirements-dev.txt && python3 -m pip install -e python
scripts/check.sh                # every check CI runs; must pass before a pull request
```

For a faster loop while working: `cmake --preset debug && cmake --build --preset debug && ctest --preset debug`.

Offline machines can use `--preset offline`, which replaces GoogleTest with a
small compatible harness in `tests/support/minitest`.

## Ground rules

1. **Core state-management logic stays in C++20.** Python is for workload
   generation, orchestration, analysis and plots.
2. **Never mix modeled and measured numbers.** Anything derived from the cost
   models goes under `modeled`; real wall-clock or byte counts go under
   `measured`. Reports must say which is which.
3. **Determinism.** Use `stateflow::Rng` (never `std::*_distribution`, whose
   output differs between libc++ and libstdc++). A fixed seed must reproduce
   the same modeled results.
4. **Safety invariants are tested.** Pinned blocks are never evicted, a failed
   transfer never destroys the only valid copy, a stale index never causes
   incorrect reuse, incompatible fingerprints never match. Add a test when you
   touch any of these paths, and run the concurrency suite under TSan
   (`--preset tsan`) when you change locking.
5. **Never log prompts or KV payloads.** Only hashes and sizes.

## Adding things

- *An eviction policy:* implement `EvictionPolicy` in `src/cache/policy.cpp`,
  register it in `make_eviction_policy` / `eviction_policy_from_string`, add it
  to `known_presets()`, and test it in `tests/unit/test_policy.cpp`.
- *A routing policy:* subclass `Scheduler` in `src/scheduler/scheduler.cpp` and
  register it in `make_scheduler`.
- *A storage tier:* subclass `StorageTier` (see `include/stateflow/storage_tier.hpp`)
  and add a `kind` to `make_tier`.
- *A workload pattern:* add it to both generators (`src/simulation/workload.cpp`
  and `python/stateflow/workloads.py`) and to the tests.

## Style

C++: C++20, `-Wall -Wextra -Wpedantic -Wshadow` clean (CI builds with
`-Werror`), RAII everywhere, no raw `new`/`delete`. Python: type hints and
`from __future__ import annotations`.

Design decisions with lasting consequences get a short record in
`docs/design_decisions/`.
