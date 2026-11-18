#!/usr/bin/env bash
# Demo 5: failure handling.
set -euo pipefail
cd "$(dirname "$0")"; ROOT=../..; SF=${STATEFLOW_BIN:-$ROOT/build/stateflow}; mkdir -p out
JOURNAL=out/events.db; $SF version | grep -q sqlite || JOURNAL=out/events.jsonl
$SF simulate $ROOT/configs/worker_failure.json --set workload.request_count=2500 \
  --set output.journal_path=\"$JOURNAL\" --out out/results.json --report out/report.md
sed -n '/## Index and faults/,/## Measured/p' out/report.md
echo "Rebuilding the index from the persistent event journal:"; $SF journal "$JOURNAL"
