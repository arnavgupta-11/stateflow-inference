#!/usr/bin/env bash
# Demo 2 + 3: prefix reuse and adaptive routing.
set -euo pipefail
cd "$(dirname "$0")"; ROOT=../..; SF=${STATEFLOW_BIN:-$ROOT/build/stateflow}; mkdir -p out
$SF compare --config $ROOT/configs/shared_prefix.json \
  --set workload.request_count=2500 --set workload.rate_rps=55 --set workload.zipf_s=1.4 \
  --policies no_cache,round_robin,least_queued,prefix,affinity,adaptive_no_p2p,adaptive \
  --out out/comparison.json --report out/comparison.md
python3 $ROOT/scripts/analyze_results.py out/comparison.json --out-dir out/plots
