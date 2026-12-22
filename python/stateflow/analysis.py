"""Load StateFlow results documents, compare runs, and plot them.

All latency/throughput numbers in results documents live under ``modeled``
(simulated time from configured cost models). Real wall-clock observations
live under ``measured``. The helpers here keep that distinction in labels.
"""

from __future__ import annotations

import csv
import json
from collections.abc import Iterable, Mapping, Sequence
from pathlib import Path
from typing import Any


def load(path: str | Path) -> dict:
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def runs_of(doc: dict) -> list[dict]:
    """A comparison document has ``runs``; a single results document is one run."""
    return list(doc["runs"]) if "runs" in doc else [doc]


def label(run: dict) -> str:
    return run.get("preset") or f"{run['policy']['scheduler']}/{run['policy']['eviction']}"


def get(run: Mapping[str, Any], path: str, default: Any = 0.0) -> Any:
    cur = run
    for part in path.split("."):
        if not isinstance(cur, dict) or part not in cur:
            return default
        cur = cur[part]
    return cur


def percentile(values: Sequence[float], p: float) -> float:
    """Nearest-rank percentile, matching the C++ implementation."""
    if not values:
        return 0.0
    v = sorted(values)
    if p <= 0:
        return v[0]
    if p >= 100:
        return v[-1]
    import math

    rank = max(1, math.ceil(p / 100.0 * len(v)))
    return v[rank - 1]


def summary_table(runs: Iterable[dict], metrics: list[str] | None = None) -> list[dict[str, object]]:
    metrics = metrics or [
        "modeled.ttft_ms.p50",
        "modeled.ttft_ms.p95",
        "modeled.ttft_ms.p99",
        "modeled.e2e_ms.p95",
        "cache.token_hit_rate",
        "cache.evictions",
        "modeled.scheduling.load_cv",
        "modeled.rejected",
    ]
    rows = []
    for r in runs:
        row: dict[str, object] = {"policy": label(r)}
        for m in metrics:
            row[m] = get(r, m)
        rows.append(row)
    return rows


def to_markdown(rows: list[dict[str, object]]) -> str:
    if not rows:
        return ""
    cols = list(rows[0].keys())
    out = ["| " + " | ".join(cols) + " |", "|" + "|".join("---" for _ in cols) + "|"]
    for row in rows:
        cells = []
        for c in cols:
            v = row[c]
            if isinstance(v, float):
                cells.append(f"{v:.3f}" if abs(v) < 10 else f"{v:.1f}")
            else:
                cells.append(str(v))
        out.append("| " + " | ".join(cells) + " |")
    return "\n".join(out) + "\n"


def best(runs: Iterable[dict], metric: str = "modeled.ttft_ms.p95") -> dict:
    return min(runs, key=lambda r: get(r, metric, float("inf")))


def read_requests_csv(path: str | Path) -> list[dict]:
    with open(path, encoding="utf-8") as f:
        return list(csv.DictReader(f))


# --------------------------------------------------------------------------- plots


def _plt():
    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    plt.rcParams.update(
        {
            "figure.dpi": 120,
            "axes.spines.top": False,
            "axes.spines.right": False,
            "axes.grid": True,
            "axes.titlesize": 10,
            "grid.alpha": 0.25,
            "font.size": 10,
        }
    )
    return plt


PALETTE = ["#2f6fb3", "#e07b39", "#3a9a5b", "#c4455a", "#7b62b5", "#8c6d46", "#d06fae", "#6f7782"]


def plot_latency_bars(runs: list[dict], out: str | Path, title: str, metric: str = "ttft_ms") -> None:
    """Grouped bars of modeled p50/p95/p99 per policy."""
    plt = _plt()
    labels = [label(r) for r in runs]
    stats = ["p50", "p95", "p99"]
    fig, ax = plt.subplots(figsize=(max(6, 1.1 * len(runs) + 2), 4))
    width = 0.8 / len(stats)
    for i, s in enumerate(stats):
        vals = [get(r, f"modeled.{metric}.{s}") for r in runs]
        xs = [x + (i - 1) * width for x in range(len(runs))]
        ax.bar(xs, vals, width=width, label=s, color=PALETTE[i])
    ax.set_xticks(range(len(runs)))
    ax.set_xticklabels(labels, rotation=25, ha="right")
    ax.set_ylabel(f"{metric.replace('_ms', '')} (ms, modeled)")
    ax.set_title(title)
    ax.legend(frameon=False)
    fig.tight_layout()
    fig.savefig(out)
    plt.close(fig)


def plot_lines(
    xs: Sequence[float],
    series: Mapping[str, Sequence[float]],
    out: str | Path,
    title: str,
    xlabel: str,
    ylabel: str,
    logx: bool = False,
    logy: bool = False,
    hline: float | None = None,
    hline_label: str = "",
) -> None:
    plt = _plt()
    fig, ax = plt.subplots(figsize=(6.5, 4))
    for i, (name, ys) in enumerate(series.items()):
        ax.plot(xs, ys, marker="o", ms=4, lw=1.8, label=name, color=PALETTE[i % len(PALETTE)])
    if hline is not None:
        ax.axhline(hline, ls="--", lw=1, color="#6f7782", label=hline_label or None)
    if logx:
        from matplotlib.ticker import FixedLocator, NullFormatter, NullLocator

        ax.set_xscale("log")
        ax.xaxis.set_major_locator(FixedLocator(list(xs)))
        ax.xaxis.set_minor_locator(NullLocator())
        ax.xaxis.set_minor_formatter(NullFormatter())
        ax.set_xticklabels([f"{x:g}" for x in xs])
    if logy:
        ax.set_yscale("log")
    ax.set_xlabel(xlabel)
    ax.set_ylabel(ylabel)
    ax.set_title(title)
    if len(series) > 1 or hline is not None:
        ax.legend(frameon=False)
    fig.tight_layout()
    fig.savefig(out)
    plt.close(fig)


def plot_cdf(samples: Mapping[str, Sequence[float]], out: str | Path, title: str, xlabel: str) -> None:
    plt = _plt()
    fig, ax = plt.subplots(figsize=(6.5, 4))
    for i, (name, vals) in enumerate(samples.items()):
        v = sorted(vals)
        if not v:
            continue
        ys = [(k + 1) / len(v) for k in range(len(v))]
        ax.plot(v, ys, lw=1.8, label=name, color=PALETTE[i % len(PALETTE)])
    ax.set_xscale("log")
    ax.set_xlabel(xlabel)
    ax.set_ylabel("fraction of requests")
    ax.set_title(title)
    ax.legend(frameon=False)
    fig.tight_layout()
    fig.savefig(out)
    plt.close(fig)


def plot_worker_load(runs: list[dict], out: str | Path, title: str) -> None:
    plt = _plt()
    fig, ax = plt.subplots(figsize=(max(6, 1.1 * len(runs) + 2), 4))
    nworkers = max(len(get(r, "modeled.scheduling.workers", [])) for r in runs)
    width = 0.8 / max(1, nworkers)
    for w in range(nworkers):
        vals = []
        for r in runs:
            ws = get(r, "modeled.scheduling.workers", [])
            vals.append(ws[w]["utilization"] * 100 if w < len(ws) else 0)
        xs = [x + (w - (nworkers - 1) / 2) * width for x in range(len(runs))]
        ax.bar(xs, vals, width=width, color=PALETTE[w % len(PALETTE)], label=f"worker {w + 1}")
    ax.set_xticks(range(len(runs)))
    ax.set_xticklabels([label(r) for r in runs], rotation=25, ha="right")
    ax.set_ylabel("utilization (%, modeled)")
    ax.set_title(title)
    ax.legend(frameon=False, ncol=min(nworkers, 4))
    fig.tight_layout()
    fig.savefig(out)
    plt.close(fig)
