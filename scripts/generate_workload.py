#!/usr/bin/env python3
"""Generate a StateFlow JSONL trace. Example:

    scripts/generate_workload.py --pattern multi_turn --requests 2000 --seed 7 --out traces/mt.jsonl
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python"))
from stateflow.cli import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main(["generate", *sys.argv[1:]]))
