"""Suite: skstore — Reactive SKStore engine benchmarks (timing, RSS, GC stats)."""

from __future__ import annotations

from pathlib import Path
from typing import Dict, List

from .bench_harness import (
    BENCH_ROOT,
    MetricResult,
    RunConfig,
    Toolchain,
    build_skip_bench_binary,
    parse_json_metrics,
    run_timed_subprocess,
)
from .catalog import BenchmarkDef, register


def _make_skstore_bench(
    case: str,
    desc: str,
    prs: List[int],
    metrics: List[str],
    paths: List[str],
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        return build_skip_bench_binary(
            cfg,
            tc,
            BENCH_ROOT / "skstore" / "bench_skstore.sk",
            "bench_skstore",
            tag=tag,
        )

    def run_once(
        bin_path: Path, cfg: RunConfig, tc: Toolchain
    ) -> Dict[str, MetricResult]:
        cmd = [str(bin_path), case]
        if cfg.quick:
            cmd.append("--quick")
        res = run_timed_subprocess(cmd, capture_gc_stats=True)
        out = parse_json_metrics(res["stdout"])
        if res["peak_rss_mb"] is not None:
            out["peak_rss_mb"] = MetricResult.single(
                res["peak_rss_mb"], "MB", better="lower", regression_pct=5.0
            )
        for gk in ("gc_minor_ms", "gc_major_ms", "gc_total_ms"):
            if gk in res["gc_stats"]:
                out[gk] = MetricResult.single(
                    res["gc_stats"][gk],
                    "ms",
                    better="lower",
                    regression_pct=5.0,
                )
        return out

    register(
        BenchmarkDef(
            id=f"skstore/{case}",
            suite="skstore",
            description=desc,
            source_paths=paths,
            prs=prs,
            metrics_desc=metrics + ["peak_rss_mb"],
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["skip", "skstore"],
        )
    )


_make_skstore_bench(
    "eager-init-point-reads",
    "EagerDir init with 1 & 3 mappers doing 5 & 16 point reads/row + inc update",
    [1585, 1703, 1988],
    ["init_1m_5r_ms", "init_3m_16r_ms", "inc_update_ms"],
    [
        "skiplang/prelude/src/skstore/EagerDir.sk",
        "skiplang/prelude/src/skstore/Context.sk",
        "skiplang/prelude/src/skstore/DMap.sk",
        "skiplang/prelude/src/skstore/FixedDir.sk",
    ],
)
_make_skstore_bench(
    "fixed-source-lookups",
    "500k compact singleton source lookups & 25k unchanged writes",
    [1703, 1707, 1715],
    ["lookup_ms", "unchanged_write_ms"],
    [
        "skiplang/prelude/src/skstore/FixedDir.sk",
        "skiplang/prelude/src/skstore/EagerDir.sk",
    ],
)
_make_skstore_bench(
    "fixpoint-cold-and-inc",
    "FixpointDir cold build on 20k-node graph + 15 incremental dirty waves",
    [2008, 2021],
    ["cold_ms", "inc_waves_ms"],
    [
        "skiplang/prelude/src/skstore/FixpointDir.sk",
        "skiplang/prelude/src/skstore/Context.sk",
    ],
)
_make_skstore_bench(
    "mhandle-unchanged",
    "MHandle vs LHandle upstream churn when memoized summary is unchanged",
    [1764],
    ["mhandle_update_ms", "lhandle_update_ms"],
    [
        "skiplang/prelude/src/skstore/Handle.sk",
        "skiplang/prelude/src/skstore/LazyDir.sk",
    ],
)
_make_skstore_bench(
    "lazy-update-churn",
    "TLazyDir cold reads + 100 incremental update/re-read churn rounds",
    [2087, 2096],
    ["cold_reads_ms", "update_churn_ms"],
    [
        "skiplang/prelude/src/skstore/LazyDir.sk",
        "skiplang/prelude/src/skstore/Context.sk",
    ],
)
_make_skstore_bench(
    "lazy-evict-keys",
    "TLazyDir.evictKeys dead-key batch eviction, post-evict update speedup, and chain/active-reader eviction",
    [2087],
    [
        "evict_dead_ms",
        "unevicted_update_ms",
        "post_evict_update_ms",
        "evict_chain_ms",
    ],
    [
        "skiplang/prelude/src/skstore/LazyDir.sk",
        "skiplang/prelude/src/skstore/Context.sk",
    ],
)
_make_skstore_bench(
    "parallel-map",
    "EHandle.parallelMap (4 workers) vs serial map on 16k rows",
    [2045, 2089, 2093, 2096, 2106],
    ["parallel_4t_ms", "serial_ms"],
    [
        "skiplang/prelude/src/skstore/ParallelMap.sk",
        "skiplang/prelude/runtime/parallel_map.cpp",
        "skiplang/prelude/runtime/gc_heap.c",
    ],
)
_make_skstore_bench(
    "parallel-map-batches",
    "Repeated EHandle.parallelMap batches (persistent worker pool + O(blocks) retainWorkerArenas adopt)",
    [2106],
    ["batches_pool_ms", "retain_adopt_ms"],
    [
        "skiplang/prelude/src/skstore/ParallelMap.sk",
        "skiplang/prelude/runtime/parallel_map.cpp",
        "skiplang/prelude/runtime/gc_heap.c",
    ],
)
