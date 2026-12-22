#!/usr/bin/env bash
# Run every check: formatting, lint, type checks, header hygiene, a warnings-as-
# errors build, the C++ tests and the Python tests. CI runs exactly this.
#
# Usage: scripts/check.sh [preset]
#   preset  CMake preset to build (default: ci, which downloads GoogleTest;
#           use "offline" on a machine without network access)
# Tools:  python3 -m pip install -r requirements-dev.txt && python3 -m pip install -e python
#         clang-tidy is optional locally (the header check is skipped without it).
set -euo pipefail
cd "$(dirname "$0")/.."
preset="${1:-ci}"
step() { printf '\n==> %s\n' "$*"; }

step "C++ formatting (clang-format)"
git ls-files '*.cpp' '*.hpp' '*.h' | xargs clang-format --dry-run --Werror

step "Python lint and formatting (ruff)"
ruff check .
ruff format --check .

step "Python types (mypy)"
mypy

step "Configure and build ($preset, warnings as errors)"
cmake --preset "$preset" -DSTATEFLOW_WARNINGS_AS_ERRORS=ON
cmake --build --preset "$preset"

step "Standard headers (clang-tidy misc-include-cleaner)"
if command -v clang-tidy >/dev/null 2>&1; then
  scripts/check_includes.sh "build/$preset"
else
  echo "skipped: clang-tidy is not installed (CI runs this check)"
fi

step "C++ tests (ctest)"
ctest --preset "$preset"

step "Python tests (pytest)"
STATEFLOW_BIN="build/$preset/stateflow" python3 -m pytest python/tests -q

printf '\nAll checks passed.\n'
