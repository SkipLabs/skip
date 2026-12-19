"""Suite: runtime-graph — C runtime graph walkers, hashing, Ryu, palloc compaction, Wasm intern."""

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

_GRAPH_RUNTIME_C_FILES = [
    "blake3.c",
    "copy.c",
    "free.c",
    "hash.c",
    "hashtable.c",
    "intern.c",
    "memory.c",
    "native_eq.c",
    "obstack.c",
    "palloc.c",
    "runtime.c",
    "ryu/d2s.c",
    "ryu/s2d.c",
    "stack.c",
    "string.c",
    "xxh3.c",
    "xxhash64.c",
]


def _make_graph_bench(
    case: str,
    desc: str,
    prs: List[int],
    metrics: List[str],
    paths: List[str],
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        return build_c_bench_binary(
            cfg,
            tc,
            BENCH_ROOT / "runtime" / "bench_graph.c",
            _GRAPH_RUNTIME_C_FILES,
            "bench_graph",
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
            id=f"runtime-graph/{case}",
            suite="runtime-graph",
            description=desc,
            source_paths=paths + ["skiplang/prelude/runtime/runtime.h"],
            prs=prs,
            metrics_desc=metrics,
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["c", "runtime"],
        )
    )


_make_graph_bench(
    "intern-persistent-root",
    "5M SKIP_intern_shared calls on already-persistent root",
    [2096],
    ["ns_per_call"],
    ["skiplang/prelude/runtime/intern.c"],
)
_make_graph_bench(
    "intern-sparse-graph",
    "10k SKIP_intern_shared calls on 64-node sparse obstack graphs",
    [2096],
    ["ns_per_graph"],
    [
        "skiplang/prelude/runtime/intern.c",
        "skiplang/prelude/runtime/palloc.c",
        "skiplang/prelude/runtime/stack.c",
    ],
)
_make_graph_bench(
    "free-refcount-gt1",
    "10M sk_free_root calls on refcount > 1 fast path",
    [2096],
    ["ns_per_call"],
    ["skiplang/prelude/runtime/free.c"],
)
_make_graph_bench(
    "free-sparse-graph",
    "10k sk_free_root calls on 64-node persistent sparse graphs",
    [2096],
    ["ns_per_graph"],
    [
        "skiplang/prelude/runtime/free.c",
        "skiplang/prelude/runtime/palloc.c",
        "skiplang/prelude/runtime/stack.c",
    ],
)
_make_graph_bench(
    "native-eq-strings",
    "10M SKIP_isEq comparisons on unequal & equal 64-byte strings",
    [2096, 2099],
    ["unequal_ns_per_op", "equal_ns_per_op"],
    [
        "skiplang/prelude/runtime/native_eq.c",
        "skiplang/prelude/runtime/string.c",
    ],
)
_make_graph_bench(
    "native-eq-sparse-graph",
    "500k SKIP_isEq calls on equal 16-node sparse graphs (inline stack)",
    [2096],
    ["ns_per_call"],
    [
        "skiplang/prelude/runtime/native_eq.c",
        "skiplang/prelude/runtime/stack.c",
    ],
)
_make_graph_bench(
    "native-eq-diamond-dag",
    "SKIP_isEq on 20-level shared diamond DAG (catches O(2^N) vs O(N))",
    [2096],
    ["time_us"],
    ["skiplang/prelude/runtime/native_eq.c"],
)
_make_graph_bench(
    "hash-string",
    "SKIP_hash, SKIP_hash128, XXHash64, XXH3-128, Blake3-128 on 28B/1KB strings",
    [1848, 1851, 1879, 1932, 2096],
    [
        "skip_hash_28b_ns",
        "skip_hash128_28b_ns",
        "xxh64_1kb_ns",
        "xxh3_128_1kb_ns",
        "blake3_128_1kb_ns",
    ],
    [
        "skiplang/prelude/runtime/hash.c",
        "skiplang/prelude/runtime/rapidhash.h",
        "skiplang/prelude/runtime/string.c",
        "skiplang/prelude/runtime/xxhash64.c",
        "skiplang/prelude/runtime/xxh3.c",
        "skiplang/prelude/runtime/blake3.c",
    ],
)
_make_graph_bench(
    "hash-graph",
    "SKIP_hash & SKIP_hash128 on 64-node sparse object graphs",
    [1851, 1932, 2096],
    ["hash_64node_ns", "hash128_64node_ns"],
    [
        "skiplang/prelude/runtime/hash.c",
        "skiplang/prelude/runtime/rapidhash.h",
        "skiplang/prelude/runtime/stack.c",
    ],
)
_make_graph_bench(
    "float-parse-format",
    "Ryu SKIP_String__toFloat_raw & SKIP_Float_toStringShortest throughput",
    [1287, 1288, 1714],
    ["to_float_ns", "to_string_ns"],
    [
        "skiplang/prelude/runtime/string.c",
        "skiplang/prelude/runtime/ryu/*",
    ],
)
_make_graph_bench(
    "ryu-detail",
    "Ryu s2d/d2s breakdown across common, int, subnormal, sci, and long inputs",
    [1287, 1288, 1714],
    [
        "s2d_common_ns",
        "s2d_int_ns",
        "s2d_subnormal_ns",
        "s2d_sci_ns",
        "s2d_long_ns",
        "d2s_common_ns",
        "d2s_int_ns",
        "d2s_subnormal_ns",
        "d2s_sci_ns",
    ],
    [
        "skiplang/prelude/runtime/string.c",
        "skiplang/prelude/runtime/ryu/*",
    ],
)
_make_graph_bench(
    "palloc-compact",
    "Persistent heap compaction (40k leaves + 80% fragmentation) & no-op check",
    [1969, 2035, 2098],
    [
        "compact_ms",
        "noop_check_us",
        "live_before_mb",
        "live_after_mb",
        "mapped_before_mb",
        "mapped_after_mb",
        "punched_mb",
    ],
    [
        "skiplang/prelude/runtime/palloc.c",
        "skiplang/prelude/runtime/intern.c",
        "skiplang/prelude/runtime/free.c",
    ],
)


# Wasm32 SKIP_intern_shared benchmark (PR #2066).
def _prep_wasm_intern(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    if not tc.wasm_ld or not tc.node:
        raise SkipBenchmark("requires wasm-ld and node")
    return build_wasm_bench_module(
        cfg,
        tc,
        BENCH_ROOT / "runtime" / "bench_wasm_intern.c",
        "bench_wasm_intern",
        ["bench_intern_dag"],
        tag=tag,
    )


def _run_wasm_intern(
    wasm_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    assert tc.node is not None
    cmd = [
        tc.node,
        str(BENCH_ROOT / "runtime" / "bench_wasm_intern.mjs"),
        str(wasm_path),
    ]
    if cfg.quick:
        cmd.append("--quick")
    out = subprocess.check_output(cmd, text=True)
    return parse_json_metrics(out)


register(
    BenchmarkDef(
        id="runtime-graph/wasm-intern",
        suite="runtime-graph",
        description="Wasm32 SKIP_intern_shared on small (200x100) and large (10x10k) DAGs",
        source_paths=[
            "skiplang/prelude/runtime/intern.c",
            "skiplang/prelude/runtime/memory.c",
            "skiplang/prelude/runtime/gc_heap.c",
        ],
        prs=[2035, 2057, 2066],
        metrics_desc=["intern_small_ms", "intern_large_ms"],
        prepare_fn=_prep_wasm_intern,
        run_once_fn=_run_wasm_intern,
        tags=["wasm", "runtime"],
    )
)
