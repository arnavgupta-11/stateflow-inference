#!/usr/bin/env bash
# Demo 1: tiered KV-cache movement under memory pressure.
set -euo pipefail
cd "$(dirname "$0")"; ROOT=../..; SF=${STATEFLOW_BIN:-$ROOT/build/stateflow}; mkdir -p out
# Small HBM (256 MiB = 32 blocks) so the working set spills to host memory and SSD.
$SF simulate $ROOT/configs/multi_turn.json \
  --set workload.request_count=1500 \
  --set memory_tiers.0.capacity_bytes=268435456 \
  --set memory_tiers.1.capacity_bytes=1073741824 \
  --out out/results.json --report out/report.md --state out/state.json --requests-csv out/requests.csv
$SF cache-stats --state out/state.json
BLOCK=$(python3 -c "import json;s=json.load(open('out/state.json'));print(next(b['block_id'] for w in s for b in w['blocks'] if b['state']=='RESIDENT_T2'))")
echo; echo "A block that ended on the SSD tier:"; $SF inspect block "$BLOCK" --state out/state.json
grep -E "promotions|demotions|evictions" out/report.md
