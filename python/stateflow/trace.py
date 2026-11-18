"""StateFlow JSONL trace format.

Each line is one request::

    {"id": 0, "arrival_us": 1200, "tenant": "tenant-0", "priority": "interactive",
     "session": 0, "prompt": [{"seed": 11, "len": 2048}, {"tokens": [1, 2, 3]}],
     "response": [{"seed": 99, "len": 128}], "output_tokens": 128}

A segment is either a literal token list or a (seed, len) pair that expands to
deterministic synthetic tokens. Identical segments expand to identical token
sequences, so prefix reuse in the simulator is based on exact token identity.
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable, List, Optional

PRIORITIES = ("interactive", "agent", "batch")


@dataclass
class Segment:
    seed: int = 0
    length: int = 0
    tokens: Optional[List[int]] = None

    def size(self) -> int:
        return len(self.tokens) if self.tokens is not None else self.length

    def to_json(self) -> dict:
        if self.tokens is not None:
            return {"tokens": list(self.tokens)}
        return {"seed": self.seed, "len": self.length}

    @staticmethod
    def from_json(d: dict) -> "Segment":
        if "tokens" in d:
            return Segment(tokens=[int(t) for t in d["tokens"]])
        return Segment(seed=int(d["seed"]), length=int(d["len"]))


@dataclass
class Request:
    id: int
    arrival_us: int
    prompt: List[Segment]
    output_tokens: int
    tenant: str = "default"
    priority: str = "interactive"
    session: int = 0
    response: List[Segment] = field(default_factory=list)
    share_scope: str = ""
    deadline_us: int = 0

    def prompt_tokens(self) -> int:
        return sum(s.size() for s in self.prompt)

    def to_json(self) -> dict:
        d = {
            "id": self.id,
            "arrival_us": self.arrival_us,
            "tenant": self.tenant,
            "priority": self.priority,
            "session": self.session,
            "prompt": [s.to_json() for s in self.prompt],
            "output_tokens": self.output_tokens,
        }
        if self.response:
            d["response"] = [s.to_json() for s in self.response]
        if self.share_scope:
            d["share_scope"] = self.share_scope
        if self.deadline_us:
            d["deadline_us"] = self.deadline_us
        return d

    @staticmethod
    def from_json(d: dict) -> "Request":
        if d.get("priority", "interactive") not in PRIORITIES + ("background",):
            raise ValueError(f"unknown priority {d.get('priority')!r}")
        return Request(
            id=int(d["id"]),
            arrival_us=int(d.get("arrival_us", 0)),
            prompt=[Segment.from_json(s) for s in d.get("prompt", [])],
            output_tokens=int(d.get("output_tokens", 0)),
            tenant=d.get("tenant", "default"),
            priority=d.get("priority", "interactive"),
            session=int(d.get("session", 0)),
            response=[Segment.from_json(s) for s in d.get("response", [])],
            share_scope=d.get("share_scope", ""),
            deadline_us=int(d.get("deadline_us", 0)),
        )


def write_trace(path: str | Path, requests: Iterable[Request]) -> int:
    n = 0
    with open(path, "w", encoding="utf-8") as f:
        for r in requests:
            f.write(json.dumps(r.to_json(), separators=(",", ":")))
            f.write("\n")
            n += 1
    return n


def read_trace(path: str | Path) -> List[Request]:
    out: List[Request] = []
    with open(path, encoding="utf-8") as f:
        for lineno, line in enumerate(f, 1):
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            try:
                out.append(Request.from_json(json.loads(s)))
            except (ValueError, KeyError) as e:
                raise ValueError(f"{path}:{lineno}: {e}") from e
    out.sort(key=lambda r: r.arrival_us)
    return out
