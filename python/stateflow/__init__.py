"""Python tooling for StateFlow: workload generation, experiment orchestration and analysis.

The core model-state management logic lives in C++ (the ``stateflow`` binary).
This package only generates traces, drives the binary and analyses its output.
"""

__version__ = "0.1.0"

from .trace import Request, Segment, read_trace, write_trace  # noqa: F401
from .workloads import PATTERNS, WorkloadSpec, generate  # noqa: F401
