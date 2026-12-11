"""Declarative benchmark catalog mapping fine-grained benchmarks to source paths and PRs."""

from __future__ import annotations

import fnmatch
from dataclasses import dataclass, field
from typing import Any, Callable, Dict, List, Optional, Sequence

from .bench_harness import MetricResult, RunConfig, Toolchain


@dataclass
class BenchmarkDef:
    id: str
    suite: str
    description: str
    source_paths: List[str]
    prs: List[int]
    metrics_desc: List[str]
    prepare_fn: Callable[[RunConfig, Toolchain, str], Any]
    run_once_fn: Callable[[Any, RunConfig, Toolchain], Dict[str, MetricResult]]
    tags: List[str] = field(default_factory=list)
    heavy: bool = False
    default_runs: Optional[int] = None
    default_warmup: Optional[int] = None

    def matches_path(self, rel_path: str) -> bool:
        norm = rel_path.lstrip("./")
        for pat in self.source_paths:
            if fnmatch.fnmatch(norm, pat):
                return True
            if pat.endswith("/") and norm.startswith(pat):
                return True
            if norm == pat:
                return True
        return False


_REGISTRY: Dict[str, BenchmarkDef] = {}


def register(b: BenchmarkDef) -> BenchmarkDef:
    if b.id in _REGISTRY:
        raise ValueError(f"Duplicate benchmark id: {b.id}")
    _REGISTRY[b.id] = b
    return b


def all_benchmarks() -> List[BenchmarkDef]:
    return sorted(_REGISTRY.values(), key=lambda b: b.id)


def get_benchmark(bid: str) -> Optional[BenchmarkDef]:
    return _REGISTRY.get(bid)


def suites() -> List[str]:
    return sorted({b.suite for b in _REGISTRY.values()})


def filter_benchmarks(
    *,
    ids_or_globs: Sequence[str] = (),
    suite: Optional[str] = None,
    tags: Sequence[str] = (),
    pr: Optional[int] = None,
    paths: Sequence[str] = (),
    search: Optional[str] = None,
    include_heavy: bool = False,
) -> List[BenchmarkDef]:
    items = all_benchmarks()

    if ids_or_globs:
        matched: List[BenchmarkDef] = []
        for b in items:
            if any(
                b.id == pat
                or b.suite == pat
                or fnmatch.fnmatch(b.id, pat)
                or fnmatch.fnmatch(b.id, f"{pat}/*")
                for pat in ids_or_globs
            ):
                matched.append(b)
        items = matched
        # Explicit ID match allows heavy benchmarks automatically.
        include_heavy = True

    if suite:
        items = [b for b in items if b.suite == suite]
    if tags:
        tset = set(tags)
        items = [b for b in items if tset.issubset(set(b.tags))]
    if pr is not None:
        items = [b for b in items if pr in b.prs]
    if paths:
        items = [b for b in items if any(b.matches_path(p) for p in paths)]
    if search:
        q = search.lower()
        items = [
            b
            for b in items
            if q in b.id.lower()
            or q in b.description.lower()
            or any(q in m.lower() for m in b.metrics_desc)
            or any(q in p.lower() for p in b.source_paths)
        ]
    if not include_heavy and not ids_or_globs:
        items = [b for b in items if not b.heavy]

    return items


def load_all_suites() -> None:
    """Import every suite module so it registers its benchmarks."""
    from . import suites_registry  # noqa: F401
