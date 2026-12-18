"""Suite: runtime-gc — Hybrid generational Immix GC microbenchmarks."""

from __future__ import annotations

import subprocess
from pathlib import Path
from typing import Any, Dict, List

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

_GC_RUNTIME_C_FILES = [
    "copy.c",
    "gc_heap.c",
    "hashtable.c",
    "intern.c",
    "obstack.c",
    "runtime.c",
    "ryu/d2s.c",
    "ryu/s2d.c",
    "stack.c",
    "string.c",
]

_GC_PATHS = [
    "skiplang/prelude/runtime/gc_heap.c",
    "skiplang/prelude/runtime/runtime.h",
    "skiplang/prelude/runtime/obstack.c",
    "skiplang/prelude/preamble/preamble64.ll",
]


def _make_gc_bench(
    case: str,
    desc: str,
    prs: List[int],
    metrics: List[str],
    extra_paths: List[str] | None = None,
    tags: List[str] | None = None,
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        return build_c_bench_binary(
            cfg,
            tc,
            BENCH_ROOT / "runtime" / "bench_gc.c",
            _GC_RUNTIME_C_FILES,
            "bench_gc",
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
            id=f"runtime-gc/{case}",
            suite="runtime-gc",
            description=desc,
            source_paths=_GC_PATHS + (extra_paths or []),
            prs=prs,
            metrics_desc=metrics,
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["c", "runtime", "gc"] + (tags or []),
        )
    )


_make_gc_bench(
    "minor-alloc-churn",
    "5M nursery allocations with minor GC churn",
    [2035, 2066, 2081, 2092],
    ["time_ms", "ns_per_alloc", "minor_gcs", "peak_rss_mb"],
)
_make_gc_bench(
    "minor-evac-dag",
    "200 minor GCs evacuating shared DAGs with OLD->YOUNG edges",
    [2081, 2092],
    ["time_ms", "us_per_gc"],
)
_make_gc_bench(
    "major-serial-tree",
    "10 serial Major GCs on 524K-node zero-dup binary tree",
    [2081],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "major-serial-dag",
    "10 serial Major GCs on 400K-node high-sharing DAG",
    [2081, 2092],
    ["time_ms", "ms_per_gc"],
)
_make_gc_bench(
    "major-ptr-arrays",
    "40 serial Major GCs on 512x1000 pointer arrays",
    [2081],
    ["time_ms", "ms_per_gc"],
)
_make_gc_bench(
    "major-parallel-dag",
    "10 parallel Major GCs (4 threads) on 800K-node DAG (>32 MiB)",
    [2066, 2081, 2092, 2093, 2106],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "major-parallel-8t",
    "30 parallel Major GCs (8 threads) exercising thread pool & parallel clear",
    [2092, 2093, 2106],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "major-parallel-pool-4t",
    "60 parallel Major GCs (4 threads) on ~550-block leaf-heavy forest",
    [2093, 2106],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "major-parallel-pool-8t",
    "60 parallel Major GCs (8 threads) on ~550-block leaf-heavy forest",
    [2093, 2106],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "major-parallel-pool-12t",
    "60 parallel Major GCs (12 threads) on ~550-block leaf-heavy forest",
    [2093, 2106],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "major-parallel-skewed-8t",
    "30 parallel Major GCs (8 threads) on skewed 64-root graph (chunked work-stealing)",
    [2106],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "write-barrier-old",
    "5M slow-path OLD->YOUNG write barriers inside active @gc region",
    [2081],
    ["time_ms", "ns_per_write"],
)
_make_gc_bench(
    "gc-region-enter-exit",
    "20k @gc region enter/exit cycles",
    [2036, 2066, 2070],
    ["time_ms", "ns_per_call"],
)
_make_gc_bench(
    "gc-region-evac",
    "40x @gc region evacuations with multi-block surviving graphs",
    [2036, 2070, 2092],
    ["time_ms", "ms_per_evac"],
)
_make_gc_bench(
    "gc-region-large",
    "10k @gc regions alongside 64 persistent large objects",
    [2066, 2070],
    ["time_ms", "us_per_region"],
)
_make_gc_bench(
    "obstack-region-gc",
    "20k SKIP_new/destroy_Obstack under --gc with 5 KiB native stack scan",
    [2057, 2066],
    ["time_ms", "us_per_call"],
)
_make_gc_bench(
    "pin-clear",
    "2M x 4 SKIP_gc_pin + SKIP_gc_clear_pins cycles",
    [2057, 2066],
    ["time_ms", "ns_per_cycle"],
)
_make_gc_bench(
    "calloc-small",
    "4M small (40-48 B) SKIP_gc_calloc_{scan,noscan} calls",
    [2093],
    ["time_ms", "ns_per_alloc"],
)
_make_gc_bench(
    "calloc-large",
    "500x 256 KiB SKIP_gc_calloc_noscan calls",
    [2093],
    ["time_ms", "us_per_alloc"],
)
_make_gc_bench(
    "worker-transfer",
    "parallel_map worker GC heaps: 15x 100k-node transfer + 40x 4-worker batches",
    [2045, 2089, 2093],
    ["transfer_ms", "batch_ms", "peak_rss_mb"],
    extra_paths=["skiplang/prelude/runtime/parallel_map.cpp"],
)
_make_gc_bench(
    "block-pool-worker-batches",
    "40x 4-worker parallel_map batches (~2 MiB/worker) exercising warm 64 KiB block pool",
    [2093, 2106],
    ["time_ms", "ms_per_batch", "peak_rss_mb"],
    extra_paths=["skiplang/prelude/runtime/parallel_map.cpp"],
)


# ---------------------------------------------------------------------------
# Wasm32 (SKIP32) hybrid generational GC benchmarks
# ---------------------------------------------------------------------------

_WASM_GC_EXPORTS = [
    "bench_init_heap",
    "bench_minor_alloc_churn",
    "bench_minor_evac_dag",
    "bench_major_tree_setup",
    "bench_major_dag_setup",
    "bench_major_collect",
    "bench_major_teardown",
    "bench_region_enter_exit",
    "bench_region_evac",
    "bench_linear_pressure",
    "bench_get_minor_gcs",
    "bench_get_major_gcs",
    "bench_get_region_evacs",
    "bench_get_live_bytes",
    "bench_get_linear_used_bytes",
]

_WASM_GC_PATHS = [
    "skiplang/prelude/runtime/gc_heap.c",
    "skiplang/prelude/runtime/memory.c",
    "skiplang/prelude/runtime/obstack.c",
    "skiplang/prelude/runtime/runtime.h",
    "skiplang/prelude/runtime/runtime32_specific.c",
    "skiplang/prelude/preamble/preamble32.ll",
]


def _make_wasm_gc_bench(
    case: str,
    desc: str,
    prs: List[int],
    metrics: List[str],
    extra_paths: List[str] | None = None,
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        if not tc.wasm_ld or not tc.node:
            raise SkipBenchmark("requires wasm-ld and node")
        return build_wasm_bench_module(
            cfg,
            tc,
            BENCH_ROOT / "runtime" / "bench_wasm_gc.c",
            "bench_wasm_gc",
            _WASM_GC_EXPORTS,
            tag=tag,
        )

    def run_once(
        wasm_path: Path, cfg: RunConfig, tc: Toolchain
    ) -> Dict[str, MetricResult]:
        assert tc.node is not None
        cmd = [
            tc.node,
            str(BENCH_ROOT / "runtime" / "bench_wasm_gc.mjs"),
            str(wasm_path),
            case,
        ]
        if cfg.quick:
            cmd.append("--quick")
        out = subprocess.check_output(cmd, text=True)
        return parse_json_metrics(out)

    register(
        BenchmarkDef(
            id=f"runtime-gc/{case}",
            suite="runtime-gc",
            description=desc,
            source_paths=_WASM_GC_PATHS + (extra_paths or []),
            prs=prs,
            metrics_desc=metrics,
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["wasm", "runtime", "gc"],
        )
    )


_make_wasm_gc_bench(
    "wasm-minor-evac",
    "Wasm32 (SKIP32) nursery churn (2M allocs) + 150 minor GC DAG evacuations",
    [2035, 2052, 2057, 2066, 2081, 2092],
    [
        "churn_ms",
        "churn_ns_per_alloc",
        "evac_ms",
        "evac_us_per_gc",
        "minor_gcs",
        "linear_mem_mb",
    ],
)
_make_wasm_gc_bench(
    "wasm-major-mark",
    "Wasm32 (SKIP32) serial Major GC mark/sweep on 262K tree & 250K shared DAG",
    [2035, 2057, 2081, 2092],
    ["tree_ms_per_gc", "tree_live_mb", "dag_ms_per_gc", "dag_live_mb"],
)
_make_wasm_gc_bench(
    "wasm-region-evac",
    "Wasm32 (SKIP32) @gc region enter/exit & 40x multi-block survivor evacuations",
    [2036, 2057, 2066, 2070, 2092],
    [
        "enter_exit_ns",
        "evac_ms",
        "ms_per_evac",
        "region_evacs",
        "linear_mem_mb",
    ],
)
_make_wasm_gc_bench(
    "wasm-linear-pressure",
    "Wasm32 (SKIP32) 16 MiB linear-memory pressure triggering OOM-hook major GC & segment reuse",
    [2035, 2057, 2066, 2081, 2092],
    ["time_ms", "ms_per_round", "major_gcs", "minor_gcs", "linear_mem_mb"],
    extra_paths=["skiplang/prelude/runtime/alloc_size_classes.h"],
)
