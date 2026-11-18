# Benchmarks

* `scripts/run_experiments.py` runs every experiment of the technical report
  (E1 baselines, research questions Q1-Q14, demos, tier benchmark), writes
  `results/SUMMARY.md` and the plots it references.
* `results/` holds the committed results of the v0.1.0 run. Per-run JSON is
  cached in `results/raw/` (git-ignored), keyed by configuration and binary.

```bash
scripts/run_benchmarks.sh                 # full suite (~15 min on 2 cores)
scripts/run_benchmarks.sh --quick         # ~15% of the requests (CI)
scripts/run_benchmarks.sh --only q3,q7    # selected experiments -> results/section_<id>.md
```

Configurations live in `../configs/`; experiments override fields with
`stateflow simulate --set`. All latency, throughput, utilization and hit-rate
numbers are **modeled**; overheads and the tier benchmark are **measured**.
