#!/usr/bin/env bash
# Run the full experiment suite and regenerate benchmarks/results/SUMMARY.md.
# Usage: scripts/run_benchmarks.sh [--quick] [--only e1,q3] [--force]
set -euo pipefail
cd "$(dirname "$0")/.."
[ -x build/stateflow ] || scripts/build.sh release
python3 benchmarks/scripts/run_experiments.py "$@"
