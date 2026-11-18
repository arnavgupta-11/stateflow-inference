#!/usr/bin/env bash
# Build StateFlow. Usage: scripts/build.sh [release|debug|offline|asan|tsan|ci]
set -euo pipefail
cd "$(dirname "$0")/.."
preset="${1:-release}"
cmake --preset "$preset"
cmake --build --preset "$preset"
ln -sf "$preset/stateflow" build/stateflow
echo "built build/$preset/stateflow (linked as build/stateflow)"
