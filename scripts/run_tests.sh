#!/usr/bin/env bash
# Kept for compatibility: all checks, including the tests, now live in scripts/check.sh.
exec "$(dirname "$0")/check.sh" "$@"
