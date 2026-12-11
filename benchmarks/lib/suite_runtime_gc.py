"""Suite: runtime-gc — Hybrid generational Immix GC microbenchmarks."""

from __future__ import annotations

import subprocess
from pathlib import Path
from typing import Any, Dict, List

from .bench_harness import (
    BENCH_ROOT,
    MetricResult,
    RunConfig,
    Toolchain,
    build_c_bench_binary,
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
    [2066, 2081, 2092, 2093],
    ["time_ms", "ms_per_gc", "live_mb"],
)
_make_gc_bench(
    "major-parallel-8t",
    "30 parallel Major GCs (8 threads) exercising thread pool & parallel clear",
    [2092, 2093],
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
