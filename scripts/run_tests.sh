#!/usr/bin/env bash
# Build and run the C++ and Python test suites. Usage: scripts/run_tests.sh [preset]
set -euo pipefail
cd "$(dirname "$0")/.."
preset="${1:-release}"
scripts/build.sh "$preset"
ctest --preset "$preset"
STATEFLOW_BIN="build/$preset/stateflow" python3 -m pytest python/tests -q
