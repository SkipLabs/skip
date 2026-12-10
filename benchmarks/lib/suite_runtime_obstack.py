"""Suite: runtime-obstack — Obstack allocation, page lookup, and copy microbenchmarks."""

from __future__ import annotations

import subprocess
from pathlib import Path
from typing import Dict, List

from .bench_harness import (
    BENCH_ROOT,
    MetricResult,
    RunConfig,
    Toolchain,
    build_c_bench_binary,
    parse_json_metrics,
)
from .catalog import BenchmarkDef, register

_OBSTACK_RUNTIME_C_FILES = [
    "copy.c",
    "hashtable.c",
    "obstack.c",
    "runtime.c",
    "ryu/d2s.c",
    "ryu/s2d.c",
    "stack.c",
    "string.c",
]

_OBSTACK_PATHS = [
    "skiplang/prelude/runtime/obstack.c",
    "skiplang/prelude/runtime/copy.c",
    "skiplang/prelude/runtime/stack.c",
    "skiplang/prelude/runtime/runtime.h",
    "skiplang/prelude/preamble/preamble64.ll",
]


def _make_obstack_bench(
    case: str,
    desc: str,
    prs: List[int],
    metrics: List[str],
    paths: List[str] | None = None,
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        return build_c_bench_binary(
            cfg,
            tc,
            BENCH_ROOT / "runtime" / "bench_obstack.c",
            _OBSTACK_RUNTIME_C_FILES,
            "bench_obstack",
            tag=tag,
        )

    def run_once(
        bin_path: Path, cfg: RunConfig, tc: Toolchain
    ) -> Dict[str, MetricResult]:
        cmd = [str(bin_path), case]
        if cfg.quick:
            cmd.append("--quick")
        out = subprocess.check_output(cmd, text=True)
        return parse_json_metrics(out)

    register(
        BenchmarkDef(
            id=f"runtime-obstack/{case}",
            suite="runtime-obstack",
            description=desc,
            source_paths=paths if paths is not None else _OBSTACK_PATHS,
            prs=prs,
            metrics_desc=metrics,
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["c", "runtime", "obstack"],
        )
    )


for _sz in (16, 24, 32, 48):
    _make_obstack_bench(
        f"alloc-small-{_sz}",
        f"4M {_sz}-byte SKIP_Obstack_alloc + write (latency + memory footprint)",
        [2091, 2099],
        ["time_ms", "ns_per_op", "mops_s", "footprint_mb", "page_count"],
        paths=[
            "skiplang/prelude/runtime/obstack.c",
            "skiplang/prelude/preamble/preamble64.ll",
        ],
    )

_make_obstack_bench(
    "page-churn",
    "200x obstack region enter + 10 MiB alloc + destroy (warm page pool)",
    [1684, 2099],
    ["time_ms", "us_per_cycle", "peak_rss_mb"],
    paths=["skiplang/prelude/runtime/obstack.c"],
)
_make_obstack_bench(
    "page-lookup-oor",
    "10M out-of-range sk_get_obstack_idx lookups (64 & 512 pages)",
    [2091],
    ["ns_per_lookup_64p", "ns_per_lookup_512p"],
    paths=["skiplang/prelude/runtime/obstack.c"],
)
_make_obstack_bench(
    "page-lookup-mixed",
    "10M mixed (80% OOR / 20% in-range) sk_get_obstack_idx lookups",
    [2091],
    ["ns_per_lookup_64p", "ns_per_lookup_512p"],
    paths=["skiplang/prelude/runtime/obstack.c"],
)
_make_obstack_bench(
    "page-lookup-inrange",
    "10M uniform random in-range sk_get_obstack_idx lookups",
    [2091],
    ["ns_per_lookup_64p", "ns_per_lookup_512p"],
    paths=["skiplang/prelude/runtime/obstack.c"],
)
_make_obstack_bench(
    "copy-external-root",
    "10M SKIP_copy_with_pages calls on root outside 8 copied pages",
    [2096],
    ["ns_per_call"],
    paths=[
        "skiplang/prelude/runtime/copy.c",
        "skiplang/prelude/runtime/obstack.c",
    ],
)
_make_obstack_bench(
    "copy-graph-mixed",
    "SKIP_copy_with_pages on 198k-obj multi-page mixed graph (60% outer refs)",
    [2091, 2096],
    ["time_ms", "mobjs_s"],
)
_make_obstack_bench(
    "copy-graph-sparse",
    "SKIP_copy_with_pages on 138k-obj sparse 16w/72w multi-page graph (80%/10% outer)",
    [2091, 2096],
    ["outer80_ms", "outer10_ms"],
)
