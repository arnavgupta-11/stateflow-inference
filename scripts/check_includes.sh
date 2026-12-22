#!/usr/bin/env bash
# Fail if any C++ file uses a standard-library name without including its header.
# Such code compiles with one standard library and breaks with another (this is
# what broke the Clang CI jobs). Needs clang-tidy and a compile_commands.json.
# Usage: scripts/check_includes.sh <build-dir>
set -euo pipefail
cd "$(dirname "$0")/.."
build_dir="${1:?usage: scripts/check_includes.sh <build-dir>}"

# Internal headers of one C library (glibc's <bits/...> and friends) compile on
# Linux but do not exist on macOS. clang-tidy can suggest them, so reject them.
internal="$(git grep -nE '#include <(bits|asm|linux|gnu)/|#include <(features|sys/cdefs)\.h>' -- src include tests || true)"
if [ -n "$internal" ]; then
  echo "$internal"
  echo "error: use the portable public header instead of the platform-internal ones above" >&2
  exit 1
fi
config='{CheckOptions: {misc-include-cleaner.IgnoreHeaders: "gtest/.*;stateflow/.*;test_util.hpp"}}'
jobs="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)"
report="$(git ls-files 'src/*.cpp' 'tests/*.cpp' 'include/*.hpp' 'tests/*.hpp' | grep -v minitest |
  xargs -P "$jobs" -n 4 clang-tidy -p "$build_dir" --quiet --checks='-*,misc-include-cleaner' --config="$config" 2>/dev/null |
  grep 'no header providing "std::' || true)"
if [ -n "$report" ]; then
  echo "$report"
  echo "error: add the standard headers listed above" >&2
  exit 1
fi
echo "includes: every standard-library name has its header included directly"
