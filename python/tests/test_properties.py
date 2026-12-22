"""Property-based tests (Hypothesis). Skipped when Hypothesis is not installed."""

import pytest

hypothesis = pytest.importorskip("hypothesis")
from hypothesis import given, settings  # noqa: E402
from hypothesis import strategies as st  # noqa: E402

from stateflow import (  # noqa: E402
    Request,
    Segment,
    WorkloadSpec,
    analysis,  # noqa: E402
    generate,
)

segments = st.one_of(
    st.builds(lambda s, n: Segment(seed=s, length=n), st.integers(0, 2**62), st.integers(1, 5000)),
    st.builds(lambda t: Segment(tokens=t), st.lists(st.integers(0, 50000), min_size=1, max_size=20)),
)


@given(
    st.lists(segments, min_size=1, max_size=5),
    st.integers(0, 10**9),
    st.sampled_from(["interactive", "agent", "batch"]),
)
def test_request_json_round_trip(segs, arrival, prio):
    r = Request(id=1, arrival_us=arrival, prompt=segs, output_tokens=5, priority=prio)
    assert Request.from_json(r.to_json()).to_json() == r.to_json()


@given(st.lists(st.floats(0, 1e6, allow_nan=False), min_size=1, max_size=200))
def test_percentiles_are_monotone(values):
    ps = [analysis.percentile(values, p) for p in (0, 50, 90, 95, 99, 100)]
    assert ps == sorted(ps)
    assert ps[0] == min(values) and ps[-1] == max(values)


@settings(max_examples=25, deadline=None)
@given(
    st.sampled_from(["shared_prefix", "multi_turn", "agent", "long_context", "burst", "thrashing", "mixed_priority"]),
    st.integers(0, 2**31),
    st.integers(1, 120),
)
def test_generator_invariants(pattern, seed, n):
    spec = WorkloadSpec(
        pattern=pattern,
        seed=seed,
        request_count=n,
        prefix_tokens=128,
        document_tokens=256,
        long_tokens_min=256,
        long_tokens_max=512,
    )
    reqs = generate(spec)
    assert len(reqs) <= n
    assert [r.id for r in reqs] == list(range(len(reqs)))
    assert all(a.arrival_us <= b.arrival_us for a, b in zip(reqs, reqs[1:], strict=False))
