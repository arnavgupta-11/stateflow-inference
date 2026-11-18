#!/usr/bin/env bash
# Demo 4: transfer vs recomputation.
set -euo pipefail
cd "$(dirname "$0")"; ROOT=../..; SF=${STATEFLOW_BIN:-$ROOT/build/stateflow}; mkdir -p out
echo "Analytic crossover for the default tiers:"; $SF crossover $ROOT/configs/shared_prefix.json
for bw in 0.1e9 0.4e9 1.6e9 6.4e9; do
  echo; echo "== SSD bandwidth $bw B/s =="
  $SF crossover $ROOT/configs/shared_prefix.json --set memory_tiers.2.bandwidth_bytes_per_second=$bw | grep -E "^disk"
  $SF compare --config $ROOT/configs/shared_prefix.json \
    --set 'workers=[{"id":"w"}]' --set workload.request_count=300 --set workload.rate_rps=0.05 \
    --set workload.num_prefixes=32 --set workload.zipf_s=0 --set workload.prefix_tokens=4096 \
    --set workload.suffix_tokens_min=64 --set workload.suffix_tokens_max=64 \
    --set 'memory_tiers=[{"id":"hbm","type":"simulated","capacity_bytes":805306368},{"id":"disk","type":"filesystem","capacity_bytes":34359738368,"latency_us":80,"bandwidth_bytes_per_second":'$bw'}]' \
    --policies no_cache,never_restore,always_restore,adaptive_no_p2p --out out/bw_$bw.json --quiet
  python3 -c "import json;d=json.load(open('out/bw_$bw.json'));[print('  %-16s TTFT p50 %8.1f ms  token hit %5.1f%%'%(r['preset'],r['modeled']['ttft_ms']['p50'],100*r['cache']['token_hit_rate'])) for r in d['runs']]"
done
