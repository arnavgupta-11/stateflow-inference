import json
import math
import os
import shutil
import subprocess
from pathlib import Path

import pytest

from stateflow import PATTERNS, Request, Segment, WorkloadSpec, analysis, generate, read_trace, write_trace

ROOT = Path(__file__).resolve().parents[2]


def small(pattern, n=200, **kw):
    s = WorkloadSpec(
        pattern=pattern,
        request_count=n,
        seed=3,
        prefix_tokens=512,
        document_tokens=1024,
        long_tokens_min=2048,
        long_tokens_max=4096,
    )
    for k, v in kw.items():
        setattr(s, k, v)
    return s


@pytest.mark.parametrize("pattern", sorted(PATTERNS))
def test_every_pattern_generates_sorted_requests(pattern):
    reqs = generate(small(pattern))
    assert len(reqs) == 200
    assert [r.id for r in reqs] == list(range(200))
    assert all(a.arrival_us <= b.arrival_us for a, b in zip(reqs, reqs[1:], strict=False))
    assert all(r.prompt_tokens() > 0 and r.output_tokens > 0 for r in reqs)


def test_generation_is_deterministic():
    a = [r.to_json() for r in generate(small("agent"))]
    b = [r.to_json() for r in generate(small("agent"))]
    c = [r.to_json() for r in generate(small("agent", seed=4))]
    assert a == b
    assert a != c


def test_shared_prefix_reuses_identical_segments():
    reqs = generate(small("shared_prefix", num_prefixes=2))
    first = {json.dumps(r.prompt[0].to_json()) for r in reqs}
    assert len(first) <= 2


def test_multi_turn_prompts_extend_previous_turn():
    reqs = generate(small("multi_turn", n=60, turns=5))
    by_session: dict[int, list[Request]] = {}
    for r in reqs:
        by_session.setdefault(r.session, []).append(r)
    for turns in by_session.values():
        for prev, cur in zip(turns, turns[1:], strict=False):
            prefix = [s.to_json() for s in prev.prompt + prev.response]
            assert [s.to_json() for s in cur.prompt[: len(prefix)]] == prefix


def test_bursty_arrivals_cluster_in_on_phase():
    reqs = generate(small("burst", n=2000, rate_rps=1, burst_rate_rps=200, burst_on_s=1, burst_off_s=9))
    in_burst = sum(1 for r in reqs if math.fmod(r.arrival_us / 1e6, 10.0) < 1.0)
    assert in_burst > 1800


def test_mixed_priority_has_both_classes():
    reqs = generate(small("mixed_priority", n=500))
    prios = {r.priority for r in reqs}
    assert prios == {"interactive", "batch"}


def test_cross_tenant_sharing_sets_scope():
    reqs = generate(small("shared_prefix", tenants=3, cross_tenant_sharing=True))
    assert all(r.share_scope == "public" for r in reqs)
    assert len({r.tenant for r in reqs}) == 3


def test_invalid_spec_rejected():
    with pytest.raises(ValueError):
        generate(small("does_not_exist"))
    with pytest.raises(ValueError):
        generate(small("agent", rate_rps=0))


def test_trace_round_trip(tmp_path):
    reqs = generate(small("agent", n=50))
    reqs[0].prompt.append(Segment(tokens=[1, 2, 3]))
    p = tmp_path / "t.jsonl"
    write_trace(p, reqs)
    back = read_trace(p)
    assert [r.to_json() for r in back] == [r.to_json() for r in sorted(reqs, key=lambda r: r.arrival_us)]


def test_trace_errors_include_line_number(tmp_path):
    p = tmp_path / "bad.jsonl"
    p.write_text('# header\n{"id": 1, "prompt": [{"seed": 1, "len": 4}]}\n{"id": 2, "priority": "urgent"}\n')
    with pytest.raises(ValueError, match=":3:"):
        read_trace(p)


def test_percentile_matches_nearest_rank():
    v = list(range(1, 101))
    assert analysis.percentile(v, 50) == 50
    assert analysis.percentile(v, 99) == 99
    assert analysis.percentile([], 50) == 0.0
    assert analysis.percentile([5], 99) == 5


def _fake_run(name, p50):
    return {
        "preset": name,
        "policy": {"scheduler": name, "eviction": "lru"},
        "modeled": {
            "ttft_ms": {"p50": p50, "p95": p50 * 2, "p99": p50 * 3},
            "e2e_ms": {"p50": p50, "p95": p50 * 2, "p99": p50 * 3},
            "scheduling": {"workers": [{"utilization": 0.5}, {"utilization": 0.2}], "load_cv": 0.1},
            "rejected": 0,
        },
        "cache": {"token_hit_rate": 0.5, "evictions": 3},
    }


def test_analysis_tables_and_plots(tmp_path):
    runs = [_fake_run("a", 10.0), _fake_run("b", 5.0)]
    rows = analysis.summary_table(runs)
    assert rows[1]["modeled.ttft_ms.p95"] == 10.0
    md = analysis.to_markdown(rows)
    assert md.startswith("| policy |")
    assert analysis.best(runs)["preset"] == "b"
    analysis.plot_latency_bars(runs, tmp_path / "bars.png", "t")
    analysis.plot_worker_load(runs, tmp_path / "load.png", "t")
    analysis.plot_lines([1, 2], {"x": [1, 2]}, tmp_path / "l.png", "t", "x", "y", hline=1.5)
    analysis.plot_cdf({"x": [1, 2, 3]}, tmp_path / "c.png", "t", "ms")
    for f in ["bars.png", "load.png", "l.png", "c.png"]:
        assert (tmp_path / f).stat().st_size > 1000


def _binary():
    env = os.environ.get("STATEFLOW_BIN")
    if env and Path(env).exists():
        return env
    for cand in [ROOT / "build" / "stateflow", ROOT / "build" / "Release" / "stateflow"]:
        if cand.exists():
            return str(cand)
    return shutil.which("stateflow")


@pytest.mark.skipif(_binary() is None, reason="stateflow binary not built")
def test_python_trace_replays_in_cpp_simulator(tmp_path):
    reqs = generate(small("shared_prefix", n=150, num_prefixes=3, rate_rps=20))
    trace = tmp_path / "t.jsonl"
    write_trace(trace, reqs)
    out = tmp_path / "r.json"
    subprocess.run([_binary(), "replay", str(trace), "--out", str(out), "--quiet"], check=True)
    r = analysis.load(out)
    assert r["modeled"]["completed"] == 150
    assert "note" in r["modeled"] and "note" in r["measured"]
    assert r["cache"]["token_hit_rate"] > 0.3
