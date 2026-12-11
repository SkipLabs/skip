"""Suite: runtime-obstack — Obstack allocation, page lookup, and copy microbenchmarks."""

from __future__ import annotations

import subprocess
from pathlib import Path
from typing import Dict, List

from .bench_harness import (
    BENCH_ROOT,
    MetricResult,
    RunConfig,
    SkipBenchmark,
    Toolchain,
    build_c_bench_binary,
    build_wasm_bench_module,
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


# ---------------------------------------------------------------------------
# Wasm32 (SKIP32) obstack allocation & SKIP_copy_with_pages benchmark
# ---------------------------------------------------------------------------

_WASM_OBSTACK_EXPORTS = [
    "bench_init",
    "bench_alloc_small",
    "bench_copy_external_root",
    "bench_copy_graph_setup",
    "bench_copy_graph_run",
    "bench_copy_graph_teardown",
    "bench_get_last_pages",
    "bench_get_last_footprint_bytes",
    "bench_get_copy_inner_pages",
]


def _prep_wasm_obstack(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    if not tc.wasm_ld or not tc.node:
        raise SkipBenchmark("requires wasm-ld and node")
    return build_wasm_bench_module(
        cfg,
        tc,
        BENCH_ROOT / "runtime" / "bench_wasm_obstack.c",
        "bench_wasm_obstack",
        _WASM_OBSTACK_EXPORTS,
        tag=tag,
    )


def _run_wasm_obstack(
    wasm_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    assert tc.node is not None
    cmd = [
        tc.node,
        str(BENCH_ROOT / "runtime" / "bench_wasm_obstack.mjs"),
        str(wasm_path),
    ]
    if cfg.quick:
        cmd.append("--quick")
    out = subprocess.check_output(cmd, text=True)
    return parse_json_metrics(out)


register(
    BenchmarkDef(
        id="runtime-obstack/wasm-obstack-alloc-copy",
        suite="runtime-obstack",
        description="Wasm32 (SKIP32) small-object obstack alloc latency/footprint & multi-page SKIP_copy_with_pages",
        source_paths=[
            "skiplang/prelude/runtime/obstack.c",
            "skiplang/prelude/runtime/copy.c",
            "skiplang/prelude/runtime/memory.c",
            "skiplang/prelude/runtime/stack.c",
            "skiplang/prelude/runtime/runtime.h",
            "skiplang/prelude/runtime/runtime32_specific.c",
            "skiplang/prelude/preamble/preamble32.ll",
        ],
        prs=[1684, 2057, 2091, 2096, 2099],
        metrics_desc=[
            "alloc_16b_ns",
            "alloc_32b_ns",
            "alloc_32b_footprint_mb",
            "alloc_32b_pages",
            "copy_ext_root_ns",
            "copy_graph_ms",
            "copy_mobjs_s",
            "copy_pages",
        ],
        prepare_fn=_prep_wasm_obstack,
        run_once_fn=_run_wasm_obstack,
        tags=["wasm", "runtime", "obstack"],
    )
)
