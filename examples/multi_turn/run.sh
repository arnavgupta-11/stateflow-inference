#!/usr/bin/env bash
# Python-generated multi-turn trace, replayed by the C++ simulator.
set -euo pipefail
cd "$(dirname "$0")"; ROOT=../..; SF=${STATEFLOW_BIN:-$ROOT/build/stateflow}; mkdir -p out
python3 $ROOT/scripts/generate_workload.py --pattern multi_turn --requests 1800 --turns 6 \
  --rate-rps 4 --prefix-tokens 1024 --seed 7 --out out/multi_turn.jsonl
$SF compare --config $ROOT/configs/multi_turn.json --workload out/multi_turn.jsonl \
  --policies no_cache,least_queued,prefix,adaptive --report out/comparison.md --out out/comparison.json
# Without caching generated tokens, each turn can only reuse the previous *prompt*:
$SF replay out/multi_turn.jsonl --config $ROOT/configs/multi_turn.json --set cache.cache_responses=false --out out/no_response_cache.json
