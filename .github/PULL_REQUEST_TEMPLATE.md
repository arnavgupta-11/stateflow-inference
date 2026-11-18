## Summary

<!-- What does this change and why? -->

## Checklist

- [ ] `ctest` passes (and the concurrency suite under `--preset tsan` if you touched locking)
- [ ] `pytest python/tests` passes
- [ ] New behaviour is covered by tests
- [ ] Modeled vs measured numbers are labelled correctly in any new output
- [ ] Docs updated (`docs/`, README) if user-visible behaviour changed
- [ ] If benchmark results changed, `scripts/run_benchmarks.sh` was re-run and `benchmarks/results/` updated
