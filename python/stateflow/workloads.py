"""Workload generator for patterns A-H of the StateFlow specification.

Every generator is deterministic for a given seed (Python's ``random.Random``
is platform independent). The C++ binary has an equivalent built-in generator
for ``stateflow simulate``; this module exists for producing standalone traces
that can be inspected, edited, versioned and replayed with ``stateflow replay``.
"""

from __future__ import annotations

import bisect
import math
import random
from dataclasses import asdict, dataclass
from typing import Callable, Dict, List

from .trace import Request, Segment


@dataclass
class WorkloadSpec:
    pattern: str = "shared_prefix"
    seed: int = 42
    request_count: int = 1000
    arrival: str = "poisson"  # poisson | uniform | bursty
    rate_rps: float = 10.0
    burst_rate_rps: float = 100.0
    burst_on_s: float = 2.0
    burst_off_s: float = 8.0
    tenants: int = 1
    cross_tenant_sharing: bool = False
    num_prefixes: int = 8
    prefix_tokens: int = 2048
    zipf_s: float = 1.1
    suffix_tokens_min: int = 64
    suffix_tokens_max: int = 512
    output_tokens_min: int = 32
    output_tokens_max: int = 256
    turns: int = 6
    think_time_s: float = 5.0
    documents: int = 16
    document_tokens: int = 4096
    long_tokens_min: int = 8192
    long_tokens_max: int = 32768
    interactive_fraction: float = 0.7
    interactive_deadline_us: int = 2_000_000

    def to_dict(self) -> dict:
        return asdict(self)


class _Zipf:
    def __init__(self, n: int, s: float):
        weights = [1.0 / (i + 1) ** s for i in range(max(1, n))]
        total = sum(weights)
        acc = 0.0
        self.cdf = []
        for w in weights:
            acc += w / total
            self.cdf.append(acc)

    def sample(self, rng: random.Random) -> int:
        return min(bisect.bisect_left(self.cdf, rng.random()), len(self.cdf) - 1)


class _Arrivals:
    def __init__(self, spec: WorkloadSpec, rng: random.Random):
        self.s = spec
        self.rng = rng
        self.t = 0.0

    def next(self) -> int:
        s = self.s
        if s.arrival == "uniform":
            self.t += 1e6 / s.rate_rps
        elif s.arrival == "bursty" or s.pattern == "burst":
            period = (s.burst_on_s + s.burst_off_s) * 1e6
            while True:
                phase = math.fmod(self.t, period)
                on = phase < s.burst_on_s * 1e6
                rate = s.burst_rate_rps if on else s.rate_rps
                gap = self.rng.expovariate(rate / 1e6)
                boundary = self.t - phase + (s.burst_on_s * 1e6 if on else period)
                if self.t + gap <= boundary:
                    self.t += gap
                    break
                self.t = boundary
        else:
            self.t += self.rng.expovariate(s.rate_rps / 1e6)
        return int(self.t)


def _content_seed(base: int, kind: int, ident: int) -> int:
    # Stable 63-bit mix so shared content gets the same seed in every request.
    x = (base * 0x9E3779B97F4A7C15 + kind * 1_000_003 + ident) & 0xFFFFFFFFFFFFFFFF
    x ^= x >> 30
    x = (x * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
    x ^= x >> 27
    x = (x * 0x94D049BB133111EB) & 0xFFFFFFFFFFFFFFFF
    return (x ^ (x >> 31)) & 0x7FFFFFFFFFFFFFFF


class _Builder:
    def __init__(self, spec: WorkloadSpec, rng: random.Random):
        self.s = spec
        self.rng = rng
        self.out: List[Request] = []

    def seg(self, length: int) -> Segment:
        return Segment(seed=self.rng.getrandbits(63), length=length)

    def make(self, arrival: int, priority: str = "interactive") -> Request:
        tenant = f"tenant-{self.rng.randrange(self.s.tenants)}"
        r = Request(id=0, arrival_us=arrival, prompt=[], output_tokens=0, tenant=tenant, priority=priority)
        if self.s.cross_tenant_sharing:
            r.share_scope = "public"
        if priority == "interactive":
            r.deadline_us = self.s.interactive_deadline_us
        return r

    def respond(self, r: Request, lo: int, hi: int) -> None:
        r.output_tokens = self.rng.randint(lo, max(lo, hi))
        r.response = [self.seg(r.output_tokens)]


def _shared_prefix(b: _Builder, spec: WorkloadSpec) -> None:
    arr = _Arrivals(spec, random.Random(spec.seed * 31 + 1))
    pick = _Zipf(spec.num_prefixes, spec.zipf_s)
    for i in range(spec.request_count):
        r = b.make(arr.next())
        p = pick.sample(b.rng)
        r.prompt = [
            Segment(seed=_content_seed(spec.seed, 1, p), length=spec.prefix_tokens),
            b.seg(b.rng.randint(spec.suffix_tokens_min, spec.suffix_tokens_max)),
        ]
        b.respond(r, spec.output_tokens_min, spec.output_tokens_max)
        r.session = i
        b.out.append(r)


def _thrashing(b: _Builder, spec: WorkloadSpec) -> None:
    import copy

    s = copy.copy(spec)
    s.num_prefixes = max(spec.num_prefixes, 512)
    s.zipf_s = 0.0
    _shared_prefix(b, s)


def _multi_turn(b: _Builder, spec: WorkloadSpec) -> None:
    arr = _Arrivals(spec, random.Random(spec.seed * 31 + 2))
    pick = _Zipf(spec.num_prefixes, spec.zipf_s)
    sessions = max(1, -(-spec.request_count // spec.turns))
    for sess in range(sessions):
        t = arr.next()
        history = [Segment(seed=_content_seed(spec.seed, 1, pick.sample(b.rng)), length=spec.prefix_tokens)]
        for _ in range(spec.turns):
            if len(b.out) >= spec.request_count:
                break
            r = b.make(t)
            r.session = sess
            r.prompt = history + [b.seg(b.rng.randint(spec.suffix_tokens_min, spec.suffix_tokens_max))]
            b.respond(r, spec.output_tokens_min, spec.output_tokens_max)
            history = r.prompt + r.response
            b.out.append(r)
            t += int(b.rng.expovariate(1.0 / (spec.think_time_s * 1e6))) + 1


def _agent(b: _Builder, spec: WorkloadSpec) -> None:
    arr = _Arrivals(spec, random.Random(spec.seed * 31 + 3))
    pick_i = _Zipf(spec.num_prefixes, spec.zipf_s)
    pick_d = _Zipf(spec.documents, spec.zipf_s)
    wf = 0
    while len(b.out) < spec.request_count:
        t = arr.next()
        batch = b.rng.random() > spec.interactive_fraction
        ctx = [
            Segment(seed=_content_seed(spec.seed, 1, pick_i.sample(b.rng)), length=spec.prefix_tokens),
            Segment(seed=_content_seed(spec.seed, 2, pick_d.sample(b.rng)), length=spec.document_tokens),
        ]
        for step in range(b.rng.randint(3, 8)):
            if len(b.out) >= spec.request_count:
                break
            prio = "batch" if batch else ("interactive" if step == 0 else "agent")
            r = b.make(t, prio)
            r.session = wf
            r.prompt = ctx + [b.seg(b.rng.randint(32, 256))]
            b.respond(r, 16, 128)
            ctx = r.prompt + r.response
            b.out.append(r)
            t += b.rng.randint(200_000, 2_000_000)
        wf += 1


def _long_context(b: _Builder, spec: WorkloadSpec) -> None:
    arr = _Arrivals(spec, random.Random(spec.seed * 31 + 4))
    pick = _Zipf(spec.documents, spec.zipf_s)
    lrng = random.Random(spec.seed * 31 + 9)
    lengths = [lrng.randint(spec.long_tokens_min, spec.long_tokens_max) for _ in range(spec.documents)]
    for i in range(spec.request_count):
        r = b.make(arr.next())
        r.deadline_us = 0
        d = pick.sample(b.rng)
        r.prompt = [Segment(seed=_content_seed(spec.seed, 2, d), length=lengths[d]), b.seg(b.rng.randint(32, 256))]
        b.respond(r, 16, 1024)
        r.session = i
        b.out.append(r)


def _mixed_priority(b: _Builder, spec: WorkloadSpec) -> None:
    arr = _Arrivals(spec, random.Random(spec.seed * 31 + 5))
    pick = _Zipf(spec.num_prefixes, spec.zipf_s)
    for i in range(spec.request_count):
        interactive = b.rng.random() < spec.interactive_fraction
        r = b.make(arr.next(), "interactive" if interactive else "batch")
        r.session = i
        if interactive:
            r.prompt = [
                Segment(seed=_content_seed(spec.seed, 1, pick.sample(b.rng)), length=spec.prefix_tokens),
                b.seg(b.rng.randint(spec.suffix_tokens_min, spec.suffix_tokens_max)),
            ]
            b.respond(r, spec.output_tokens_min, spec.output_tokens_max)
        else:
            r.prompt = [b.seg(b.rng.randint(2048, 8192))]
            b.respond(r, 256, 1024)
        b.out.append(r)


PATTERNS: Dict[str, Callable[[_Builder, WorkloadSpec], None]] = {
    "shared_prefix": _shared_prefix,  # A
    "multi_turn": _multi_turn,  # B
    "agent": _agent,  # C
    "long_context": _long_context,  # D
    "burst": _shared_prefix,  # E (bursty arrivals)
    "thrashing": _thrashing,  # F
    "worker_failure": _shared_prefix,  # G (pair with a faults config)
    "mixed_priority": _mixed_priority,  # H
}


def generate(spec: WorkloadSpec) -> List[Request]:
    if spec.pattern not in PATTERNS:
        raise ValueError(f"unknown pattern {spec.pattern!r}; choose from {sorted(PATTERNS)}")
    if spec.request_count < 0 or spec.rate_rps <= 0 or spec.tenants < 1:
        raise ValueError("request_count must be >= 0, rate_rps > 0 and tenants >= 1")
    b = _Builder(spec, random.Random(spec.seed))
    PATTERNS[spec.pattern](b, spec)
    b.out.sort(key=lambda r: r.arrival_us)
    for i, r in enumerate(b.out):
        r.id = i
    return b.out
