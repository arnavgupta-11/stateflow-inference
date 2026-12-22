#!/usr/bin/env python3
"""Run the StateFlow experiment suite and write results, plots and a summary.

Every number produced here is MODELED (simulated time from configured costs)
except the scheduler/index overheads and the tier benchmark, which are
MEASURED wall-clock on the machine running the suite.

    python3 benchmarks/scripts/run_experiments.py              # full suite
    python3 benchmarks/scripts/run_experiments.py --quick      # CI-sized
    python3 benchmarks/scripts/run_experiments.py --only q1,q3 # subset
"""

from __future__ import annotations

import argparse
import concurrent.futures as cf
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python"))
from stateflow import analysis as A  # noqa: E402

CONFIGS = ROOT / "configs"
GiB = 1 << 30


def find_binary() -> str:
    for cand in [
        os.environ.get("STATEFLOW_BIN"),
        ROOT / "build" / "stateflow",
        ROOT / "build" / "Release" / "stateflow",
    ]:
        if cand and Path(cand).exists():
            return str(cand)
    found = shutil.which("stateflow")
    if not found:
        sys.exit("stateflow binary not found: build it first (scripts/build.sh) or set STATEFLOW_BIN")
    return found


class Runner:
    def __init__(self, out: Path, scale: float, jobs: int, force: bool):
        self.bin = find_binary()
        self.out = out
        self.raw = out / "raw"
        self.raw.mkdir(parents=True, exist_ok=True)
        self.scale = scale
        self.jobs = jobs
        self.force = force
        self.runs = 0
        st = Path(self.bin).stat()
        # Cached results are only reused for the exact same binary build.
        self.bin_tag = f"{st.st_size}-{int(st.st_mtime)}"

    def key(self, config: str, sets: dict, preset: str | None) -> str:
        args = [f"{k}={json.dumps(v)}" for k, v in sorted(sets.items())]
        return hashlib.sha1(json.dumps([config, args, preset, self.bin_tag]).encode()).hexdigest()[:16]

    def n(self, count: int) -> int:
        return max(50, int(count * self.scale))

    def run(self, config: str, sets: dict, preset: str | None = None, csv: bool = False) -> dict:
        args = [f"{k}={json.dumps(v)}" for k, v in sorted(sets.items())]
        key = self.key(config, sets, preset)
        dst = self.raw / f"{Path(config).stem}-{key}.json"
        csv_path = dst.with_suffix(".csv")
        if dst.exists() and not self.force and (not csv or csv_path.exists()):
            return json.loads(dst.read_text())
        cfg = json.loads((CONFIGS / config).read_text())
        if preset:
            cfg["preset"] = preset
        tmp_cfg = self.raw / f"cfg-{key}.json"
        tmp_cfg.write_text(json.dumps(cfg))
        cmd = [self.bin, "simulate", str(tmp_cfg), "--out", str(dst), "--quiet"]
        for a in args:
            cmd += ["--set", a]
        if csv:
            cmd += ["--requests-csv", str(csv_path)]
        if preset:
            # Presets are applied by `compare`; emulate them with the same --set rules.
            for k, v in preset_sets(preset).items():
                cmd += ["--set", f"{k}={json.dumps(v)}"]
        subprocess.run(cmd, check=True)
        tmp_cfg.unlink(missing_ok=True)
        self.runs += 1
        return json.loads(dst.read_text())

    def many(self, jobs: list[tuple]) -> list[dict]:
        with cf.ThreadPoolExecutor(max_workers=self.jobs) as ex:
            futs = [ex.submit(self.run, *j) for j in jobs]
            return [f.result() for f in futs]


def preset_sets(preset: str) -> dict:
    """Mirror of stateflow::apply_preset for the presets used here."""
    out: dict = {}
    for p in preset.split("+"):
        if p in ("round_robin", "least_queued", "prefix", "affinity", "adaptive"):
            out["scheduler.policy"] = p
        elif p == "local_only":
            out["scheduler.policy"] = "least_queued"
        elif p == "prefix_affinity":
            out["scheduler.policy"] = "prefix"
        elif p == "no_cache":
            out["cache.enabled"] = False
            out["scheduler.policy"] = "least_queued"
        elif p == "adaptive_no_p2p":
            out["scheduler.policy"] = "adaptive"
            out["scheduler.allow_peer_pull"] = False
        elif p == "never_restore":
            # Cache normally, but recompute anything that is not already in HBM.
            out["scheduler.policy"] = "adaptive"
            out["scheduler.allow_peer_pull"] = False
            out["scheduler.transfer_cost_bias"] = 1e9
        elif p in ("always_reuse", "always_restore"):
            out["scheduler.policy"] = "adaptive"
            out["scheduler.consider_transfer_cost"] = False
            out["scheduler.allow_peer_pull"] = False
        elif p in ("lru", "fifo", "lfu", "cost_aware", "prefix_aware"):
            out["eviction.policy"] = p
        elif p in ("tiered", "baseline", ""):
            pass
        else:
            raise ValueError(p)
    out["preset"] = preset
    return out


def tiers(hbm: float, host: float | None = None, disk: float | None = None, disk_bw: float = 3.0e9) -> list:
    t = [
        {
            "id": "hbm",
            "type": "simulated",
            "capacity_bytes": int(hbm * GiB),
            "latency_us": 1.0,
            "bandwidth_bytes_per_second": 1.0e12,
        }
    ]
    if host:
        t.append(
            {
                "id": "host",
                "type": "memory",
                "capacity_bytes": int(host * GiB),
                "latency_us": 10.0,
                "bandwidth_bytes_per_second": 25.0e9,
            }
        )
    if disk:
        t.append(
            {
                "id": "disk",
                "type": "filesystem",
                "capacity_bytes": int(disk * GiB),
                "latency_us": 80.0,
                "bandwidth_bytes_per_second": disk_bw,
            }
        )
    return t


def g(r, path, d=0.0):
    return A.get(r, path, d)


def fmt_row(cells):
    return "| " + " | ".join(cells) + " |"


def table(headers, rows):
    out = [fmt_row(headers), "|" + "|".join("---" if i == 0 else "---:" for i in range(len(headers))) + "|"]
    out += [fmt_row([str(c) for c in r]) for r in rows]
    return "\n".join(out) + "\n"


def f1(x):
    return f"{x:.1f}"


def f2(x):
    return f"{x:.2f}"


def pct(x):
    return f"{100 * x:.1f}%"


# ---------------------------------------------------------------------------- experiments

E1_BASE = {
    "workload.request_count": 3000,
    "workload.rate_rps": 40,
    "workload.num_prefixes": 24,
    "workload.zipf_s": 1.2,
}


def e1_baselines(R: Runner, out: Path) -> str:
    """Section 11 baseline comparison on a memory-constrained shared-prefix cluster."""
    base = dict(E1_BASE, **{"workload.request_count": R.n(3000), "memory_tiers": tiers(1, 8, 32)})
    presets = ["no_cache", "local_only", "round_robin", "prefix_affinity", "affinity", "adaptive_no_p2p", "adaptive"]
    jobs = [("shared_prefix.json", base, p, True) for p in presets]
    jobs.append(("shared_prefix.json", dict(base, memory_tiers=tiers(1)), "prefix_affinity+hbm_only", False))
    results = R.many([(c, s, p.replace("+hbm_only", ""), csv) for c, s, p, csv in jobs])
    results[-1]["preset"] = "prefix_affinity (HBM only, no tiering)"
    runs = results
    A.plot_latency_bars(
        [r for r in runs if r["preset"] != "no_cache"],
        out / "e1_ttft.png",
        "TTFT by policy (shared prefix, 40 rps, modeled)",
    )
    A.plot_worker_load(runs[1:7], out / "e1_worker_load.png", "Worker utilization by policy (modeled)")
    # TTFT CDF from per-request CSVs.
    cdf: dict[str, list[float]] = {}
    for p in presets:
        if p == "no_cache":
            continue
        csv_rows = A.read_requests_csv(R.raw / f"shared_prefix-{R.key('shared_prefix.json', base, p)}.csv")
        cdf[p] = [float(x["ttft_us"]) / 1000 for x in csv_rows if x["rejected"] == "0"]
    A.plot_cdf(cdf, out / "e1_ttft_cdf.png", "TTFT distribution (modeled)", "TTFT (ms, log scale)")
    rows = []
    for r in runs:
        rows.append(
            [
                r["preset"],
                f1(g(r, "modeled.ttft_ms.p50")),
                f1(g(r, "modeled.ttft_ms.p95")),
                f1(g(r, "modeled.ttft_ms.p99")),
                f1(g(r, "modeled.e2e_ms.p95")),
                pct(g(r, "cache.token_hit_rate")),
                int(g(r, "cache.reused_tokens_peer")),
                int(g(r, "cache.evictions")),
                int(g(r, "cache.promotions")),
                f2(g(r, "modeled.scheduling.load_cv")),
                pct(g(r, "modeled.scheduling.utilization_max")),
                int(g(r, "modeled.rejected")),
                f2(g(r, "measured.scheduler_decision_us.mean")),
            ]
        )
    (out / "e1.json").write_text(json.dumps({"runs": runs}, indent=1))
    return (
        "## E1. Baseline comparison (spec section 11)\n\n"
        "Shared-prefix workload (24 system prompts, Zipf 1.2, 40 req/s, 4 workers; HBM 1 GiB, host 8 GiB, "
        "disk 32 GiB per worker).\n\n"
        + table(
            [
                "Policy",
                "TTFT p50",
                "TTFT p95",
                "TTFT p99",
                "E2E p95",
                "Token hit",
                "Peer tokens",
                "Evictions",
                "Promotions",
                "Load CV",
                "Max util",
                "Rejected",
                "Decision us (measured)",
            ],
            rows,
        )
        + "\n![TTFT by policy](e1_ttft.png)\n![TTFT CDF](e1_ttft_cdf.png)\n![Worker load](e1_worker_load.png)\n"
    )


def q1_load_sweep(R: Runner, out: Path) -> str:
    rates = [10, 20, 30, 40, 50, 60, 70, 80]
    policies = ["round_robin", "least_queued", "prefix", "affinity", "adaptive"]
    jobs = [
        (
            "shared_prefix.json",
            dict(
                E1_BASE,
                **{"workload.request_count": R.n(2500), "workload.rate_rps": rate, "memory_tiers": tiers(1, 8, 32)},
            ),
            p,
        )
        for rate in rates
        for p in policies
    ]
    res = R.many(jobs)
    by: dict[str, list[float]] = {p: [] for p in policies}
    util: dict[str, list[float]] = {p: [] for p in policies}
    for (_c, _s, p), r in zip(jobs, res, strict=False):
        by[p].append(g(r, "modeled.ttft_ms.p95"))
        util[p].append(100 * g(r, "modeled.scheduling.utilization_max"))
    A.plot_lines(
        rates,
        by,
        out / "q1_ttft_vs_load.png",
        "TTFT p95 vs offered load (modeled)",
        "offered load (req/s)",
        "TTFT p95 (ms)",
        logy=True,
    )
    A.plot_lines(
        rates,
        util,
        out / "q1_maxutil_vs_load.png",
        "Busiest worker utilization vs load (modeled)",
        "offered load (req/s)",
        "max worker utilization (%)",
    )
    rows = [[rate] + [f1(by[p][i]) for p in policies] for i, rate in enumerate(rates)]
    return (
        "## Q1. Prefix-aware routing vs load (TTFT p95, ms)\n\n"
        + table(["req/s"] + policies, rows)
        + "\n![TTFT vs load](q1_ttft_vs_load.png)\n![Max utilization vs load](q1_maxutil_vs_load.png)\n"
    )


def q2_hotspots(R: Runner, out: Path) -> str:
    skews = [0.6, 1.0, 1.4, 1.8, 2.2]
    policies = ["least_queued", "prefix", "affinity", "adaptive"]
    jobs = [
        (
            "shared_prefix.json",
            dict(
                E1_BASE,
                **{
                    "workload.request_count": R.n(2500),
                    "workload.rate_rps": 35,
                    "workload.zipf_s": z,
                    "memory_tiers": tiers(1, 8, 32),
                },
            ),
            p,
        )
        for z in skews
        for p in policies
    ]
    res = R.many(jobs)
    p99: dict[str, list[float]] = {p: [] for p in policies}
    umax: dict[str, list[float]] = {p: [] for p in policies}
    for (_c, _s, p), r in zip(jobs, res, strict=False):
        p99[p].append(g(r, "modeled.ttft_ms.p99"))
        umax[p].append(100 * g(r, "modeled.scheduling.utilization_max"))
    A.plot_lines(
        skews,
        p99,
        out / "q2_p99_vs_skew.png",
        "TTFT p99 vs popularity skew (35 req/s, modeled)",
        "Zipf exponent of system-prompt popularity",
        "TTFT p99 (ms)",
        logy=True,
    )
    A.plot_lines(
        skews,
        umax,
        out / "q2_util_vs_skew.png",
        "Busiest worker utilization vs skew (modeled)",
        "Zipf exponent",
        "max worker utilization (%)",
    )
    rows = [[z] + [f"{f1(p99[p][i])} / {umax[p][i]:.0f}%" for p in policies] for i, z in enumerate(skews)]
    return (
        "## Q2. When does cache affinity create hotspots? (TTFT p99 ms / busiest-worker utilization)\n\n"
        "35 req/s (below saturation for every policy), 24 system prompts, popularity skew varied.\n\n"
        + table(["Zipf s"] + policies, rows)
        + "\n![p99 vs skew](q2_p99_vs_skew.png)\n![util vs skew](q2_util_vs_skew.png)\n"
    )


Q3_BASE = {
    # One worker, very light load: isolates restore-vs-recompute from routing and queueing.
    "workers": [{"id": "worker-1"}],
    "workload.request_count": 300,
    "workload.rate_rps": 0.05,
    "workload.num_prefixes": 32,
    "workload.zipf_s": 0.0,
    "workload.prefix_tokens": 4096,
    "workload.suffix_tokens_min": 64,
    "workload.suffix_tokens_max": 64,
}


def crossover_tokens(R: Runner, disk_bw: float) -> str:
    """Smallest prefix for which restoring from the SSD tier beats recomputing (`stateflow crossover`)."""
    cfg = CONFIGS / "shared_prefix.json"
    sets = ["--set", f"memory_tiers={json.dumps(tiers(0.75, None, 32, disk_bw=disk_bw))}"]
    out = subprocess.run([R.bin, "crossover", str(cfg), *sets], check=True, capture_output=True, text=True).stdout
    for line in out.splitlines():
        if line.startswith("disk"):
            found = re.findall(r"\d+ tokens|never", line)
            if found:
                return found[-1]
    return "?"


def q3_crossover(R: Runner, out: Path) -> str:
    bws = [0.25e9, 0.5e9, 1.0e9, 1.5e9, 2.0e9, 2.5e9, 3.0e9, 4.0e9, 6.0e9, 8.0e9]
    strategies = ["no_cache", "never_restore", "always_reuse", "adaptive_no_p2p"]
    names = {
        "no_cache": "no cache",
        "never_restore": "cache, always recompute",
        "always_reuse": "cache, always restore",
        "adaptive_no_p2p": "cache, adaptive",
    }
    jobs = []
    for bw in bws:
        s = dict(Q3_BASE, **{"workload.request_count": R.n(300), "memory_tiers": tiers(0.75, None, 32, disk_bw=bw)})
        for st in strategies:
            jobs.append(("shared_prefix.json", s, st))
    res = R.many(jobs)
    series: dict[str, list[float]] = {names[s]: [] for s in strategies}
    hits: dict[str, list[float]] = {names[s]: [] for s in strategies}
    for (_c, _s, st), r in zip(jobs, res, strict=False):
        series[names[st]].append(g(r, "modeled.ttft_ms.p50"))
        hits[names[st]].append(g(r, "cache.token_hit_rate"))
    gbs = [b / 1e9 for b in bws]
    A.plot_lines(
        gbs,
        series,
        out / "q3_crossover.png",
        "Restore from SSD vs recompute, 4,096-token prefixes (modeled)",
        "SSD bandwidth (GB/s)",
        "TTFT p50 (ms)",
        logx=True,
        logy=True,
    )
    analytic = [crossover_tokens(R, bw) for bw in bws]

    def predicted(a: str) -> str:  # for a 4,096-token prefix
        m = re.match(r"(\d+) tokens", a)
        return "restore" if m and int(m.group(1)) <= 4096 else "recompute"

    rows = []
    for i, gb in enumerate(gbs):
        nc = series["no cache"][i]
        rec = series["cache, always recompute"][i]
        rst = series["cache, always restore"][i]
        ad = series["cache, adaptive"][i]
        rows.append(
            [
                f"{gb:g}",
                f1(nc),
                f1(rec),
                f1(rst),
                f1(ad),
                pct(hits["cache, adaptive"][i]),
                "restore" if rst < rec else "recompute",
                analytic[i],
                predicted(analytic[i]),
            ]
        )
    return (
        "## Q3. When is restoring KV state cheaper than recomputing it?\n\n"
        "One worker at very light load (one request every 20 s) so queueing plays no role. Each request uses one of "
        "32 equally popular 4,096-token prefixes (64 blocks x 8 MiB) followed by a 64-token suffix. HBM holds only "
        "~1.5 prefixes and there is no host tier, so cached prefixes live on the SSD, and every block entering a "
        "full HBM (restored or freshly computed) first displaces a resident block to the SSD. The three *cache* "
        "columns share that write-back cost; *no cache* keeps nothing and pays none. *Analytic crossover* is the "
        "smallest prefix for which `stateflow crossover` predicts that restoring beats recomputing; the predicted "
        "winner for a 4,096-token prefix follows from it.\n\n"
        + table(
            [
                "SSD GB/s",
                "No cache",
                "Cache, always recompute",
                "Cache, always restore",
                "Cache, adaptive",
                "Adaptive token hit",
                "Simulated winner",
                "Analytic crossover",
                "Predicted winner (4k)",
            ],
            rows,
        )
        + "\n(TTFT p50 in ms.)\n\n![crossover](q3_crossover.png)\n"
    )


def q4_capacity(R: Runner, out: Path) -> str:
    hbms = [0.5, 1, 2, 4, 8]
    variants = {
        "HBM only": lambda h: tiers(h),
        "HBM + host": lambda h: tiers(h, 16),
        "HBM + host + SSD": lambda h: tiers(h, 16, 64),
    }
    jobs = []
    for h in hbms:
        for fn in variants.values():
            jobs.append(
                (
                    "multi_turn.json",
                    {"workload.request_count": R.n(3000), "workload.rate_rps": 4, "memory_tiers": fn(h)},
                    None,
                )
            )
    res = R.many(jobs)
    hit: dict[str, list[float]] = {k: [] for k in variants}
    ttft: dict[str, list[float]] = {k: [] for k in variants}
    detail = []
    for i, ((_c, _s, _), r) in enumerate(zip(jobs, res, strict=False)):
        name = list(variants)[i % len(variants)]
        hit[name].append(100 * g(r, "cache.token_hit_rate"))
        ttft[name].append(g(r, "modeled.ttft_ms.p95"))
        detail.append((hbms[i // len(variants)], name, r))
    A.plot_lines(
        hbms,
        hit,
        out / "q4_hit_vs_hbm.png",
        "Token hit rate vs HBM size (multi-turn, modeled)",
        "HBM per worker (GiB)",
        "token hit rate (%)",
        logx=True,
    )
    A.plot_lines(
        hbms,
        ttft,
        out / "q4_ttft_vs_hbm.png",
        "TTFT p95 vs HBM size (multi-turn, modeled)",
        "HBM per worker (GiB)",
        "TTFT p95 (ms)",
        logx=True,
        logy=True,
    )
    rows = [
        [
            h,
            n,
            pct(g(r, "cache.token_hit_rate")),
            f1(g(r, "modeled.ttft_ms.p50")),
            f1(g(r, "modeled.ttft_ms.p95")),
            f2(g(r, "modeled.retrieval_ms.mean")),
            int(g(r, "cache.promotions")),
            int(g(r, "cache.demotions")),
            int(g(r, "cache.evictions")),
        ]
        for h, n, r in detail
    ]
    return (
        "## Q4/Q5. Effective capacity from host-memory and SSD offloading\n\n"
        "Multi-turn conversations (6 turns, growing history). Host tier 16 GiB, SSD 64 GiB per worker.\n\n"
        + table(
            [
                "HBM GiB",
                "Tiers",
                "Token hit",
                "TTFT p50",
                "TTFT p95",
                "Restore ms (mean)",
                "Promotions",
                "Demotions",
                "Evictions",
            ],
            rows,
        )
        + "\n![hit vs hbm](q4_hit_vs_hbm.png)\n![ttft vs hbm](q4_ttft_vs_hbm.png)\n"
    )


def q6_eviction(R: Runner, out: Path) -> str:
    policies = ["lru", "fifo", "lfu", "cost_aware", "prefix_aware"]
    workloads = {
        "agent_workflow.json": {
            "workload.request_count": R.n(3000),
            "workload.rate_rps": 1,
            "memory_tiers": tiers(1, 2, 4),
        },
        "multi_turn.json": {
            "workload.request_count": R.n(3000),
            "workload.rate_rps": 4,
            "memory_tiers": tiers(1, 2, 4),
        },
        "cache_thrashing.json": {"workload.request_count": R.n(2500)},
    }
    jobs = [(w, s, "adaptive+" + p) for w, s in workloads.items() for p in policies]
    res = R.many(jobs)
    rows = []
    bars: dict[str, list[float]] = {w: [] for w in workloads}
    for (w, _s, p), r in zip(jobs, res, strict=False):
        rows.append(
            [
                w.replace(".json", ""),
                p.split("+")[1],
                pct(g(r, "cache.token_hit_rate")),
                f1(g(r, "modeled.ttft_ms.p50")),
                f1(g(r, "modeled.ttft_ms.p95")),
                int(g(r, "cache.evictions")),
                int(g(r, "cache.promotions")),
            ]
        )
        bars[w].append(100 * g(r, "cache.token_hit_rate"))
    A.plot_lines(
        list(range(len(policies))),
        {k.replace(".json", ""): v for k, v in bars.items()},
        out / "q6_eviction.png",
        "Token hit rate by eviction policy (modeled)",
        "policy: " + ", ".join(f"{i}={p}" for i, p in enumerate(policies)),
        "token hit rate (%)",
    )
    return (
        "## Q6. Eviction policies under multi-turn and agent workloads\n\n"
        "Constrained tiers (HBM 1 GiB, host 2 GiB, SSD 4 GiB per worker) for agent and multi-turn; the thrashing "
        "config uses 1/2/4 GiB with 600 uniformly popular prefixes.\n\n"
        + table(["Workload", "Eviction", "Token hit", "TTFT p50", "TTFT p95", "Evictions", "Promotions"], rows)
        + "\n![eviction](q6_eviction.png)\n"
    )


def q7_bias(R: Runner, out: Path) -> str:
    biases = [0.125, 0.25, 0.5, 1, 2, 4, 8]
    rows, series = [], {}
    for bw in (1.0e9, 4.0e9):
        s = dict(Q3_BASE, **{"workload.request_count": R.n(300), "memory_tiers": tiers(0.75, None, 32, disk_bw=bw)})
        res = R.many(
            [("shared_prefix.json", dict(s, **{"scheduler.transfer_cost_bias": b}), "adaptive_no_p2p") for b in biases]
        )
        p50 = [g(r, "modeled.ttft_ms.p50") for r in res]
        series[f"SSD {bw / 1e9:g} GB/s"] = p50
        for b, r in zip(biases, res, strict=False):
            rows.append(
                [
                    f"{bw / 1e9:g}",
                    b,
                    f1(g(r, "modeled.ttft_ms.p50")),
                    f1(g(r, "modeled.ttft_ms.p95")),
                    pct(g(r, "cache.token_hit_rate")),
                ]
            )
    A.plot_lines(
        biases,
        series,
        out / "q7_bias.png",
        "Sensitivity to transfer-cost estimation error (modeled)",
        "estimated / true transfer cost",
        "TTFT p50 (ms)",
        logx=True,
    )
    return (
        "## Q7. Sensitivity of the adaptive scheduler to inaccurate transfer-cost estimates\n\n"
        "Q3 setup at two SSD bandwidths: 1 GB/s (recompute is right) and 4 GB/s (restore is right). "
        "`bias` multiplies every transfer estimate used for decisions; the true costs are unchanged.\n\n"
        + table(["SSD GB/s", "bias", "TTFT p50", "TTFT p95", "Token hit"], rows)
        + "\n![bias](q7_bias.png)\n"
    )


def q8_bursts(R: Runner, out: Path) -> str:
    policies = ["round_robin", "least_queued", "prefix", "affinity", "adaptive_no_p2p", "adaptive"]
    jobs = [("burst_traffic.json", {"workload.request_count": R.n(4000)}, p) for p in policies]
    res = R.many(jobs)
    A.plot_latency_bars(res, out / "q8_burst.png", "TTFT under bursty traffic (120 req/s bursts, modeled)")
    rows = [
        [
            p,
            f1(g(r, "modeled.ttft_ms.p50")),
            f1(g(r, "modeled.ttft_ms.p99")),
            f1(g(r, "modeled.queue_ms.p99")),
            pct(g(r, "cache.token_hit_rate")),
            int(g(r, "cache.reused_tokens_peer")),
            int(g(r, "cache.demotions")),
            int(g(r, "modeled.rejected")),
        ]
        for p, r in zip(policies, res, strict=False)
    ]
    return (
        "## Q8/Q9. Bursty traffic and peer-to-peer reuse under overloaded owners\n\n"
        "2-second bursts at 120 req/s every 12 s (4 req/s between bursts).\n\n"
        + table(
            ["Policy", "TTFT p50", "TTFT p99", "Queue p99", "Token hit", "Peer tokens", "Demotions", "Rejected"], rows
        )
        + "\n![burst](q8_burst.png)\n"
    )


def q9_p2p_bandwidth(R: Runner, out: Path) -> str:
    bws = [1.25e9, 5e9, 12.5e9, 50e9]
    jobs = []
    for bw in bws:
        for p in ["adaptive_no_p2p", "adaptive"]:
            jobs.append(
                (
                    "burst_traffic.json",
                    {
                        "workload.request_count": R.n(3000),
                        "workload.burst_rate_rps": 160,
                        "network.bandwidth_bytes_per_second": bw,
                    },
                    p,
                )
            )
    res = R.many(jobs)
    rows: list[list[object]] = []
    s: dict[str, list[float]] = {"no P2P": [], "P2P": []}
    for i, bw in enumerate(bws):
        a, b = res[2 * i], res[2 * i + 1]
        s["no P2P"].append(g(a, "modeled.ttft_ms.p99"))
        s["P2P"].append(g(b, "modeled.ttft_ms.p99"))
        rows.append(
            [
                f"{bw / 1e9:g}",
                f1(g(a, "modeled.ttft_ms.p99")),
                f1(g(b, "modeled.ttft_ms.p99")),
                int(g(b, "cache.reused_tokens_peer")),
                f"{g(b, 'modeled.transfer.p2p_bytes') / GiB:.1f} GiB",
            ]
        )
    A.plot_lines(
        [b / 1e9 for b in bws],
        s,
        out / "q9_p2p.png",
        "TTFT p99 with and without P2P reuse (bursts of 160 req/s)",
        "network bandwidth (GB/s)",
        "TTFT p99 (ms)",
        logx=True,
    )
    return (
        "### P2P benefit vs network bandwidth (bursts of 160 req/s)\n\n"
        + table(["Net GB/s", "TTFT p99 no P2P", "TTFT p99 P2P", "Peer tokens", "P2P bytes"], rows)
        + "\n![p2p](q9_p2p.png)\n"
    )


def q11_block_size(R: Runner, out: Path) -> str:
    sizes = [16, 32, 64, 128, 256]
    jobs = [
        (
            "shared_prefix.json",
            {
                "workload.request_count": R.n(2500),
                "workload.rate_rps": 30,
                "model.block_tokens": b,
                "memory_tiers": tiers(1, 8, 32),
                "workload.num_prefixes": 24,
            },
            None,
        )
        for b in sizes
    ]
    res = R.many(jobs)
    rows = [
        [
            b,
            pct(g(r, "cache.token_hit_rate")),
            f1(g(r, "modeled.ttft_ms.p50")),
            f1(g(r, "modeled.ttft_ms.p95")),
            int(g(r, "index.events_published")),
            int(g(r, "index.indexed_blocks")),
            f2(g(r, "measured.index_query_us.mean")),
            f2(g(r, "measured.scheduler_decision_us.mean")),
            f2(g(r, "measured.wall_time_s")),
        ]
        for b, r in zip(sizes, res, strict=False)
    ]
    A.plot_lines(
        sizes,
        {
            "index query (us, measured)": [g(r, "measured.index_query_us.mean") for r in res],
            "scheduler decision (us, measured)": [g(r, "measured.scheduler_decision_us.mean") for r in res],
        },
        out / "q11_overhead.png",
        "Metadata overhead vs block size",
        "tokens per block",
        "microseconds",
        logx=True,
    )
    return (
        "## Q10/Q11. Scheduling overhead and block size\n\n"
        "Overheads are **measured** wall-clock per request on the machine that ran the suite; "
        "latency and hit rates are modeled.\n\n"
        + table(
            [
                "Block tokens",
                "Token hit",
                "TTFT p50",
                "TTFT p95",
                "Events",
                "Indexed blocks (end)",
                "Index query us",
                "Decision us",
                "Sim wall s",
            ],
            rows,
        )
        + "\n![overhead](q11_overhead.png)\n"
    )


def q12_stale_index(R: Runner, out: Path) -> str:
    drops = [0.0, 0.1, 0.3, 0.6]
    jobs = []
    for d in drops:
        for rec in [0, 2_000_000]:
            jobs.append(
                (
                    "worker_failure.json",
                    {
                        "workload.request_count": R.n(3000),
                        "faults.event_drop_probability": d,
                        "faults.reconcile_interval_us": rec,
                    },
                    None,
                )
            )
    res = R.many(jobs)
    rows = []
    for (_c, s, _), r in zip(jobs, res, strict=False):
        rows.append(
            [
                s["faults.event_drop_probability"],
                "every 2 s" if s["faults.reconcile_interval_us"] else "off",
                int(g(r, "cache.stale_index_requests")),
                int(g(r, "cache.fallback_requests")),
                pct(g(r, "cache.token_hit_rate")),
                f1(g(r, "modeled.ttft_ms.p95")),
                int(g(r, "index.final_divergence")),
                int(g(r, "modeled.completed")),
                int(g(r, "faults.redispatched_requests")),
            ]
        )
    return (
        "## Q12. Recovery from a stale global index (with worker failures)\n\n"
        "`worker_failure` config: worker-2 fails at 60 s and recovers at 120 s, worker-3 fails at 150 s; 1% tier "
        "write failures, 0.1% silent corruption, 2% P2P failures. Index events are dropped with the given "
        "probability.\n\n"
        + table(
            [
                "Event drop",
                "Reconcile",
                "Stale-index requests",
                "Fallbacks",
                "Token hit",
                "TTFT p95",
                "Final divergence",
                "Completed",
                "Re-dispatched",
            ],
            rows,
        )
    )


def q13_tenants(R: Runner, out: Path) -> str:
    jobs = [
        (
            "shared_prefix.json",
            {
                "workload.request_count": R.n(3000),
                "workload.tenants": 2,
                "workload.cross_tenant_sharing": share,
                "memory_tiers": tiers(1, 8, 32),
            },
            None,
        )
        for share in (False, True)
    ]
    res = R.many(jobs)
    rows = [
        [
            "isolated (default)" if not s["workload.cross_tenant_sharing"] else "shared scope (explicit opt-in)",
            pct(g(r, "cache.token_hit_rate")),
            f1(g(r, "modeled.ttft_ms.p50")),
            f1(g(r, "modeled.ttft_ms.p95")),
            int(g(r, "cache.inserts")),
        ]
        for (c, s, _), r in zip(jobs, res, strict=False)
    ]
    return "## Q13. Two tenants repeatedly using the same prompt\n\n" + table(
        ["Namespace", "Token hit", "TTFT p50", "TTFT p95", "Blocks inserted"], rows
    )


def q14_disagg(R: Runner, out: Path) -> str:
    unified = [{"id": f"worker-{i}", "role": "unified"} for i in range(1, 5)]
    jobs: list[tuple[str, dict[str, Any], str | None]] = [
        ("disaggregated.json", {"workload.request_count": R.n(3000), "workers": unified}, None)
    ]
    for bw in [3.125e9, 12.5e9, 50e9]:
        jobs.append(
            (
                "disaggregated.json",
                {"workload.request_count": R.n(3000), "network.bandwidth_bytes_per_second": bw},
                None,
            )
        )
    res = R.many(jobs)
    rows = []
    for (_c, s, _), r in zip(jobs, res, strict=False):
        name = (
            "unified x4"
            if "workers" in s
            else f"2 prefill + 2 decode @ {s['network.bandwidth_bytes_per_second'] / 1e9:g} GB/s"
        )
        rows.append(
            [
                name,
                f1(g(r, "modeled.ttft_ms.p50")),
                f1(g(r, "modeled.ttft_ms.p95")),
                f1(g(r, "modeled.e2e_ms.p95")),
                f1(g(r, "modeled.transfer.kv_handoff_ms.p50")),
                f"{g(r, 'modeled.transfer.kv_handoff_bytes') / GiB:.0f} GiB",
                pct(g(r, "cache.token_hit_rate")),
            ]
        )
    return "## Q14. Prefill/decode disaggregation and KV hand-off cost\n\n" + table(
        ["Topology", "TTFT p50", "TTFT p95", "E2E p95", "Hand-off p50 (ms)", "Hand-off bytes", "Token hit"], rows
    )


def demos(R: Runner, out: Path) -> str:
    res = R.many(
        [
            ("long_context.json", {"workload.request_count": R.n(1200), "workload.rate_rps": 2}, None),
            ("worker_failure.json", {"workload.request_count": R.n(4000)}, None),
        ]
    )
    lc, wf = res
    tiers_rows = [
        [
            t["tier"],
            f"{t['capacity_bytes'] / GiB:.0f} GiB",
            f"{t['used_bytes'] / GiB:.2f} GiB",
            pct(t["utilization"]),
            t["blocks"],
        ]
        for t in lc["cache"]["tiers"]
    ]
    return (
        "## Demos 1 and 5. Tiered movement and failure recovery\n\n"
        f"**Long-context workload** (8-32k token documents, FP8 KV): {int(g(lc, 'cache.promotions'))} promotions, "
        f"{int(g(lc, 'cache.demotions'))} demotions, {f2(g(lc, 'modeled.transfer.restore_bytes') / GiB)} GiB restored "
        f"into HBM; token hit {pct(g(lc, 'cache.token_hit_rate'))}; TTFT p50/p95 {f1(g(lc, 'modeled.ttft_ms.p50'))}/"
        f"{f1(g(lc, 'modeled.ttft_ms.p95'))} ms. "
        f"Real tier I/O time: {f1(g(lc, 'measured.tier_io_wall_ms'))} ms (measured).\n\n"
        + table(["Tier", "Capacity (4 workers)", "Used at end", "Utilization", "Blocks"], tiers_rows)
        + f"\n**Failure scenario** (`worker_failure`): {int(g(wf, 'faults.worker_failures'))} worker failures, "
        f"{int(g(wf, 'faults.redispatched_requests'))} requests re-dispatched, {int(g(wf, 'cache.transfer_failures'))} "
        f"tier transfer failures and {int(g(wf, 'cache.checksum_failures'))} checksum failures detected, "
        f"{int(g(wf, 'faults.p2p_failures'))} P2P failures, "
        f"{int(g(wf, 'cache.stale_index_requests'))} stale-index hints; "
        f"{int(g(wf, 'modeled.completed'))}/{int(g(wf, 'workload.requests'))} requests completed; final index "
        f"divergence {int(g(wf, 'index.final_divergence'))}.\n"
    )


def tier_bench(R: Runner, out: Path) -> str:
    dst = out / "tier_benchmark.json"
    if not dst.exists() or R.force:
        subprocess.run(
            [
                R.bin,
                "benchmark",
                "tiers",
                "--ops",
                "128",
                "--out",
                str(dst),
                "--report",
                str(out / "tier_benchmark.md"),
            ],
            check=True,
            capture_output=True,
        )
    return (
        (out / "tier_benchmark.md")
        .read_text()
        .replace("# StateFlow tier benchmark (measured)", "## Tier benchmark (measured)")
    )


EXPERIMENTS = {
    "e1": e1_baselines,
    "q1": q1_load_sweep,
    "q2": q2_hotspots,
    "q3": q3_crossover,
    "q4": q4_capacity,
    "q6": q6_eviction,
    "q7": q7_bias,
    "q8": q8_bursts,
    "q9": q9_p2p_bandwidth,
    "q11": q11_block_size,
    "q12": q12_stale_index,
    "q13": q13_tenants,
    "q14": q14_disagg,
    "demos": demos,
    "tiers": tier_bench,
}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(ROOT / "benchmarks" / "results"))
    ap.add_argument("--quick", action="store_true", help="scale request counts down (CI)")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 1))
    ap.add_argument("--only", default="")
    ap.add_argument("--force", action="store_true")
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    R = Runner(out, 0.15 if a.quick else 1.0, a.jobs, a.force)
    chosen = [k for k in EXPERIMENTS if not a.only or k in a.only.split(",")]
    sections = []
    t0 = time.time()
    for k in chosen:
        t = time.time()
        print(f"[{k}] running...", flush=True)
        sections.append(EXPERIMENTS[k](R, out))
        print(f"[{k}] done in {time.time() - t:.0f}s", flush=True)
    header = (
        "# StateFlow v0.1.0 benchmark results\n\n"
        "Generated by `benchmarks/scripts/run_experiments.py`"
        + (" (quick mode)" if a.quick else "")
        + ". **All latency, throughput, utilization and hit-rate figures are modeled** (simulated time from the "
        "configured cost models in `configs/`); they are not measurements of real accelerators. Figures marked "
        "*measured* are real wall-clock observations on the machine that ran the suite. Seeds are fixed, so "
        "re-running reproduces the modeled numbers exactly on the same platform.\n\n"
    )
    if not a.only:
        (out / "SUMMARY.md").write_text(header + "\n".join(sections), encoding="utf-8")
    else:
        for k, s in zip(chosen, sections, strict=False):
            (out / f"section_{k}.md").write_text(s, encoding="utf-8")
    print(f"{R.runs} simulations in {time.time() - t0:.0f}s; results in {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
