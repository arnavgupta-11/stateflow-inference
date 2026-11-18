#!/usr/bin/env bash
# Bursty traffic: queueing, cache pressure and peer-to-peer reuse.
set -euo pipefail
cd "$(dirname "$0")"; ROOT=../..; SF=${STATEFLOW_BIN:-$ROOT/build/stateflow}; mkdir -p out
$SF compare --config $ROOT/configs/burst_traffic.json --set workload.request_count=3000 --set workload.burst_rate_rps=160 \
  --policies round_robin,least_queued,prefix,adaptive_no_p2p,adaptive --out out/comparison.json --report out/comparison.md
