#!/usr/bin/env python3
"""Summarize and plot a results or comparison document. Example:

    scripts/analyze_results.py results/comparison.json --out-dir results/plots
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python"))
from stateflow.cli import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main(["analyze", *sys.argv[1:]]))
