# 0007. Minimal dependencies

**Context.** The project should build from a clean clone on macOS and Linux.

**Decision.** The core depends only on the C++20 standard library and threads,
with SQLite as an optional event-journal backend (JSON lines otherwise). JSON is
handled by a small in-tree parser. Tests use GoogleTest (installed or
downloaded), with an in-tree compatible fallback for offline builds. Python
tooling needs only matplotlib (pytest/hypothesis for tests).

**Consequences.** Fast, portable builds; a little more in-tree code to maintain.
