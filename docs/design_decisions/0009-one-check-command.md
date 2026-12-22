# 0009. One check command, pinned tools

**Context.** CI never passed after the first push: a test used `std::sort`
without `<algorithm>`. It compiled locally because the offline test harness
happened to include that header, and only the Clang/libc++ builds exposed it.
Separately, the macOS job targeted a retired runner, and there was no
formatter, linter or type checker.

**Decision.** `scripts/check.sh` runs every check (formatting, lint, types,
standard-header hygiene via clang-tidy `misc-include-cleaner`, a
warnings-as-errors build, C++ and Python tests), and CI runs exactly that
command on Linux/GCC, Linux/Clang and macOS. Tool versions are pinned in
`requirements-dev.txt` (clang-format comes from PyPI so every platform formats
identically). The GoogleTest download is verified by SHA-256.

**Consequences.** "Passes locally" and "passes in CI" mean the same thing. The
header check takes about a minute; it is skipped locally when clang-tidy is
not installed. Upgrading a tool is a deliberate one-line change.
