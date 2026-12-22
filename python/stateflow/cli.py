"""Command-line entry points for the Python tooling.

python -m stateflow.cli generate --pattern agent --requests 2000 --out agent.jsonl
python -m stateflow.cli analyze results/comparison.json --out-dir report/
"""

from __future__ import annotations

import argparse
import dataclasses
import sys
from pathlib import Path

from . import analysis
from .trace import write_trace
from .workloads import PATTERNS, WorkloadSpec, generate


def _add_spec_args(p: argparse.ArgumentParser) -> None:
    for f in dataclasses.fields(WorkloadSpec):
        flag = "--" + f.name.replace("_", "-")
        if f.type in ("bool", bool):
            p.add_argument(flag, action="store_true", default=None)
        else:
            typ = {"int": int, "float": float, "str": str}.get(str(f.type), str)
            p.add_argument(flag, type=typ, default=None)


def cmd_generate(a: argparse.Namespace) -> int:
    spec = WorkloadSpec()
    for f in dataclasses.fields(WorkloadSpec):
        v = getattr(a, f.name, None)
        if v is not None:
            setattr(spec, f.name, v)
    if a.requests is not None:
        spec.request_count = a.requests
    reqs = generate(spec)
    n = write_trace(a.out, reqs)
    tokens = sum(r.prompt_tokens() for r in reqs)
    print(f"wrote {n} requests ({tokens} prompt tokens, pattern={spec.pattern}, seed={spec.seed}) to {a.out}")
    return 0


def cmd_analyze(a: argparse.Namespace) -> int:
    doc = analysis.load(a.results)
    runs = analysis.runs_of(doc)
    out = Path(a.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    rows = analysis.summary_table(runs)
    md = f"# Analysis of {a.results}\n\nAll latency figures are modeled (simulated time).\n\n" + analysis.to_markdown(
        rows
    )
    (out / "summary.md").write_text(md, encoding="utf-8")
    analysis.plot_latency_bars(runs, out / "ttft.png", "Time to first token by policy")
    analysis.plot_latency_bars(runs, out / "e2e.png", "End-to-end latency by policy", metric="e2e_ms")
    analysis.plot_worker_load(runs, out / "worker_load.png", "Worker utilization by policy")
    print(md)
    print(f"plots written to {out}/")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="stateflow-tools")
    sub = ap.add_subparsers(dest="cmd", required=True)
    g = sub.add_parser("generate", help="generate a JSONL workload trace")
    g.add_argument("--out", required=True)
    g.add_argument("--requests", type=int, default=None)
    _add_spec_args(g)
    g.set_defaults(fn=cmd_generate)
    an = sub.add_parser("analyze", help="summarize and plot a results or comparison document")
    an.add_argument("results")
    an.add_argument("--out-dir", default="analysis")
    an.set_defaults(fn=cmd_analyze)
    a = ap.parse_args(argv)
    if getattr(a, "pattern", None) and a.pattern not in PATTERNS:
        ap.error(f"unknown pattern {a.pattern}; choose from {', '.join(sorted(PATTERNS))}")
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
