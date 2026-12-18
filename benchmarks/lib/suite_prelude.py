"""Suite: prelude — Skip stdlib, compiler intrinsic, skbigint, and skjson benchmarks."""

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


def _make_prelude_bench(
    case: str,
    desc: str,
    prs: List[int],
    metrics: List[str],
    paths: List[str],
    *,
    capture_rss: bool = False,
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        return build_skip_bench_binary(
            cfg,
            tc,
            BENCH_ROOT / "prelude" / "bench_prelude.sk",
            "bench_prelude",
            tag=tag,
        )

    def run_once(
        bin_path: Path, cfg: RunConfig, tc: Toolchain
    ) -> Dict[str, MetricResult]:
        cmd = [str(bin_path), case]
        if cfg.quick:
            cmd.append("--quick")
        res = run_timed_subprocess(cmd, capture_gc_stats=False)
        out = parse_json_metrics(res["stdout"])
        if capture_rss and res["peak_rss_mb"] is not None:
            out["peak_rss_mb"] = MetricResult.single(
                res["peak_rss_mb"], "MB", better="lower", regression_pct=5.0
            )
        return out

    register(
        BenchmarkDef(
            id=f"prelude/{case}",
            suite="prelude",
            description=desc,
            source_paths=paths,
            prs=prs,
            metrics_desc=metrics + (["peak_rss_mb"] if capture_rss else []),
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["skip", "prelude"],
        )
    )


_make_prelude_bench(
    "string-bytesize",
    "100M String.byteSize calls (header load intrinsic)",
    [1867, 2099],
    ["time_ms", "ns_per_op"],
    [
        "skiplang/prelude/src/core/primitives/String.sk",
        "skiplang/prelude/preamble/preamble64.ll",
        "skiplang/compiler/src/backend/Emit.sk",
    ],
)
_make_prelude_bench(
    "string-getbyte",
    "Direct String.getByte loop + UTF-8 `for (c in s)` iteration",
    [1868, 2099],
    ["getbyte_ms", "utf8_iter_ms"],
    [
        "skiplang/prelude/src/core/primitives/String.sk",
        "skiplang/prelude/src/native/StringIterator.sk",
        "skiplang/prelude/preamble/preamble64.ll",
        "skiplang/compiler/src/backend/Emit.sk",
    ],
)
_make_prelude_bench(
    "string-eq",
    "20M String == comparisons (equal, unequal-same-len, pointer-identical)",
    [2099],
    ["time_ms", "ns_per_iter"],
    [
        "skiplang/prelude/runtime/string.c",
        "skiplang/prelude/preamble/preamble64.ll",
    ],
)
_make_prelude_bench(
    "sequence-join",
    "Vector<String>.join & Array<String>.join over 20k UTF-8 strings (llvm.memcpy)",
    [1715, 1716, 1719],
    ["vector_join_ms", "array_join_ms"],
    [
        "skiplang/prelude/src/core/language/Sequence.sk",
        "skiplang/prelude/src/core/primitives/String.sk",
        "skiplang/prelude/runtime/string.c",
        "skiplang/compiler/src/backend/Emit.sk",
    ],
)
_make_prelude_bench(
    "array-bounds-loop",
    "Range(0, arr.size()) & signed nonneg-guarded array sum loops (BCE)",
    [1730, 2060],
    ["range_loop_ms", "signed_guard_ms"],
    [
        "skiplang/compiler/src/backend/CSE.sk",
        "skiplang/compiler/src/backend/Inline.sk",
        "skiplang/compiler/src/backend/Emit.sk",
        "skiplang/prelude/src/core/primitives/Array.sk",
    ],
)
_make_prelude_bench(
    "array-fill-uninit",
    "Array::fillBy, slice, and Vector::mapToArray allocation & throughput",
    [1707, 1715, 2101],
    ["time_ms"],
    [
        "skiplang/prelude/src/core/primitives/Array.sk",
        "skiplang/prelude/src/core/language/Sequence.sk",
        "skiplang/compiler/src/backend/Emit.sk",
    ],
    capture_rss=True,
)
_make_prelude_bench(
    "array-small-alloc",
    "1M small Array<Int> (noscan) and Array<String> (scan) allocations (inline SKIP_gc_calloc_*_inl)",
    [2106],
    ["noscan_ms", "scan_ms"],
    [
        "skiplang/prelude/preamble/preamble64.ll",
        "skiplang/prelude/runtime/gc_heap.c",
        "skiplang/compiler/src/backend/Emit.sk",
    ],
)
_make_prelude_bench(
    "float-negate",
    "100M unary `-x` on Float (Float.negate -> LLVM fneg)",
    [1866],
    ["time_ms", "ns_per_op"],
    [
        "skiplang/prelude/src/core/primitives/Float.sk",
        "skiplang/compiler/src/backend/Emit.sk",
    ],
)
_make_prelude_bench(
    "int-conversions",
    "50M narrow integer & Int128/UInt128 conversion peephole loop",
    [1890],
    ["time_ms", "ns_per_op"],
    [
        "skiplang/compiler/src/backend/CSE.sk",
        "skiplang/compiler/src/backend/Inline.sk",
        "skiplang/compiler/src/backend/Emit.sk",
        "skiplang/prelude/src/stdlib/int/*",
    ],
)
_make_prelude_bench(
    "hashable-map-highbits",
    "UnorderedMap insert/lookup with high-bit keys + Hashable.combine/Option.hash",
    [1849, 1850],
    ["map_highbits_ms", "hash_combine_ms"],
    [
        "skiplang/prelude/src/stdlib/collections/mutable/Map.sk",
        "skiplang/prelude/src/stdlib/collections/mutable/UnorderedMap.sk",
        "skiplang/prelude/src/core/traits/Hashable.sk",
        "skiplang/prelude/src/core/Option.sk",
    ],
)
_make_prelude_bench(
    "sorted-noop-set",
    "1M no-op SortedSet#set & SortedMap#setWith (zero-alloc phys_eq check)",
    [1766, 1776],
    ["sorted_set_noop_ms", "sorted_map_noop_ms", "phys_eq_preserved"],
    [
        "skiplang/prelude/src/stdlib/collections/persistent/SortedSet.sk",
        "skiplang/prelude/src/stdlib/collections/persistent/SortedMap.sk",
    ],
    capture_rss=True,
)
_make_prelude_bench(
    "radix-tree-vector",
    "Persistent.RadixTreeVector push_100k, set_50k, clone+tail_set, pop_100k, values() iter",
    [2090],
    [
        "push_ms",
        "set_ms",
        "clone_tail_set_ms",
        "pop_ms",
        "values_iter_ms",
        "values_iter_ns_per_elem",
        "values_count",
    ],
    [
        "skiplang/prelude/src/stdlib/collections/persistent/PersistentRadixTreeVector.sk",
    ],
)
_make_prelude_bench(
    "iterator-pipeline",
    "Iterator concat/filter/map/foldl pipeline over 200k elements",
    [1993, 2040, 2048],
    ["time_ms"],
    [
        "skiplang/prelude/src/core/language/Iterator.sk",
        "skiplang/compiler/src/backend/Specialize.sk",
        "skiplang/compiler/src/backend/Emit.sk",
    ],
)
_make_prelude_bench(
    "closure-eta-wrapper",
    "Trivial wrapper closures (positional, named, pure->impure) vs direct closure pass-through",
    [181],
    ["wrapper_ms", "direct_ms", "wrapper_to_direct_ratio"],
    [
        "skiplang/compiler/src/frontend/skipMakeOuterIst.sk",
        "skiplang/compiler/src/backend/Convert.sk",
        "skiplang/compiler/src/backend/Inline.sk",
    ],
)


# skbigint benchmark (PR #1731, #1740)
def _prep_skbigint(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "prelude" / "bench_skbigint.sk",
        "bench_skbigint",
        deps={"skbigint": "skiplang/skbigint"},
        tag=tag,
    )


def _run_skbigint(
    bin_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    cmd = [str(bin_path)]
    if cfg.quick:
        cmd.append("--quick")
    res = run_timed_subprocess(cmd)
    out = parse_json_metrics(res["stdout"])
    if res["peak_rss_mb"] is not None:
        out["peak_rss_mb"] = MetricResult.single(
            res["peak_rss_mb"], "MB", better="lower", regression_pct=5.0
        )
    return out


register(
    BenchmarkDef(
        id="prelude/skbigint-arith",
        suite="prelude",
        description="skbigint multi-limb mul, Knuth D divMod, decimal roundtrip + peak RSS",
        source_paths=["skiplang/skbigint/src/*"],
        prs=[1731, 1740],
        metrics_desc=[
            "mul_ms",
            "divmod_ms",
            "decimal_roundtrip_ms",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_skbigint,
        run_once_fn=_run_skbigint,
        tags=["skip", "skbigint"],
    )
)


# skjson benchmark (PR #1980)
def _prep_skjson(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "prelude" / "bench_skjson.sk",
        "bench_skjson",
        deps={"skjson": "skiplang/skjson"},
        tag=tag,
    )


def _run_skjson(
    bin_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    cmd = [str(bin_path)]
    if cfg.quick:
        cmd.append("--quick")
    res = run_timed_subprocess(cmd)
    return parse_json_metrics(res["stdout"])


register(
    BenchmarkDef(
        id="prelude/skjson-parse-encode",
        suite="prelude",
        description="skjson CJFields::create + nested JSON decode/prettyPrint",
        source_paths=["skiplang/skjson/src/*"],
        prs=[1980],
        metrics_desc=["cjfields_create_ms", "decode_encode_ms"],
        prepare_fn=_prep_skjson,
        run_once_fn=_run_skjson,
        tags=["skip", "skjson"],
    )
)


# @tagged_int immediate vs boxed single-Int classes (PR #2103)
def _prep_tagged_int(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "prelude" / "bench_tagged_int.sk",
        "bench_tagged_int",
        tag=tag,
    )


def _run_tagged_int(
    bin_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    out: Dict[str, MetricResult] = {}
    for mode in ("boxed", "tagged"):
        cmd = [str(bin_path), mode]
        if cfg.quick:
            cmd.append("--quick")
        res = run_timed_subprocess(cmd, capture_gc_stats=True)
        parsed = parse_json_metrics(res["stdout"])
        for k, v in parsed.items():
            out[f"{mode}_{k}"] = v
        if res["peak_rss_mb"] is not None:
            out[f"{mode}_peak_rss_mb"] = MetricResult.single(
                res["peak_rss_mb"], "MB", better="lower", regression_pct=5.0
            )
        gc = res["gc_stats"]
        if "gc_peak_live_mb" in gc:
            out[f"{mode}_gc_peak_live_mb"] = MetricResult.single(
                gc["gc_peak_live_mb"], "MB", better="lower", regression_pct=5.0
            )
        if "gc_evac_objs" in gc:
            out[f"{mode}_gc_evac_objs"] = MetricResult.single(
                gc["gc_evac_objs"], "objs", better="lower", regression_pct=5.0
            )
    return out


register(
    BenchmarkDef(
        id="prelude/tagged-int",
        suite="prelude",
        description="@tagged_int 1-word immediates (63-bit single & 61-bit 4-variant) vs boxed single-Int classes",
        source_paths=[
            "skiplang/compiler/src/backend/Layout.sk",
            "skiplang/compiler/src/backend/Emit.sk",
            "skiplang/compiler/src/backend/Types.sk",
            "skiplang/compiler/src/frontend/skipNaming.sk",
            "skiplang/prelude/preamble/preamble64.ll",
            "skiplang/prelude/runtime/runtime.h",
            "skiplang/prelude/runtime/gc_heap.c",
            "skiplang/prelude/runtime/native_eq.c",
            "skiplang/prelude/runtime/copy.c",
        ],
        prs=[2103],
        metrics_desc=[
            "boxed_single_alloc_ms",
            "tagged_single_alloc_ms",
            "boxed_single_match_ms",
            "tagged_single_match_ms",
            "boxed_single_vcall_ms",
            "tagged_single_vcall_ms",
            "boxed_multi_alloc_ms",
            "tagged_multi_alloc_ms",
            "boxed_multi_match_ms",
            "tagged_multi_match_ms",
            "boxed_multi_mixed_match_ms",
            "tagged_multi_mixed_match_ms",
            "boxed_multi_random_match_ms",
            "tagged_multi_random_match_ms",
            "boxed_multi_vcall_ms",
            "tagged_multi_vcall_ms",
            "boxed_multi_map_ms",
            "tagged_multi_map_ms",
            "boxed_native_eq_ms",
            "tagged_native_eq_ms",
            "boxed_region_copy_ms",
            "tagged_region_copy_ms",
            "boxed_gc_pause_ms",
            "tagged_gc_pause_ms",
            "boxed_peak_rss_mb",
            "tagged_peak_rss_mb",
            "boxed_gc_peak_live_mb",
            "tagged_gc_peak_live_mb",
            "boxed_gc_evac_objs",
            "tagged_gc_evac_objs",
        ],
        prepare_fn=_prep_tagged_int,
        run_once_fn=_run_tagged_int,
        tags=["skip", "prelude", "tagged-int"],
    )
)


# Narrow KTaggedInt (i8/i16/i32 + integer Option sentinels) & closed all-tagged base (issue #154)
def _prep_tagged_int_narrow(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "prelude" / "bench_tagged_int_narrow.sk",
        "bench_tagged_int_narrow",
        tag=tag,
    )


def _run_tagged_int_narrow(
    bin_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    out: Dict[str, MetricResult] = {}
    for mode in ("boxed", "tagged64", "narrow"):
        cmd = [str(bin_path), mode]
        if cfg.quick:
            cmd.append("--quick")
        res = run_timed_subprocess(cmd, capture_gc_stats=True)
        parsed = parse_json_metrics(res["stdout"])
        for k, v in parsed.items():
            out[f"{mode}_{k}"] = v
        if res["peak_rss_mb"] is not None:
            out[f"{mode}_peak_rss_mb"] = MetricResult.single(
                res["peak_rss_mb"], "MB", better="lower", regression_pct=5.0
            )
        gc = res.get("gc_stats") or {}
        if "gc_peak_live_mb" in gc:
            out[f"{mode}_gc_peak_live_mb"] = MetricResult.single(
                gc["gc_peak_live_mb"], "MB", better="lower", regression_pct=5.0
            )
        if "gc_evac_objs" in gc:
            out[f"{mode}_gc_evac_objs"] = MetricResult.single(
                gc["gc_evac_objs"], "objs", better="lower", regression_pct=5.0
            )
    return out


register(
    BenchmarkDef(
        id="prelude/tagged-int-narrow",
        suite="prelude",
        description="Narrow KTaggedInt (i8/i16/i32 + integer Option sentinels) & closed all-tagged base vs 64-bit @tagged_int and boxed",
        source_paths=[
            "skiplang/compiler/src/backend/Generic.sk",
            "skiplang/compiler/src/backend/Convert.sk",
            "skiplang/compiler/src/backend/Shapes.sk",
            "skiplang/compiler/src/backend/Types.sk",
            "skiplang/compiler/src/backend/Bodies.sk",
            "skiplang/compiler/src/backend/Layout.sk",
            "skiplang/compiler/src/backend/Emit.sk",
            "skiplang/compiler/src/frontend/annotations.sk",
            "skiplang/compiler/src/frontend/skipNaming.sk",
        ],
        prs=[154],
        metrics_desc=[
            "boxed_opt_array_alloc_ms",
            "tagged64_opt_array_alloc_ms",
            "narrow_opt_array_alloc_ms",
            "boxed_opt_array_scan_ms",
            "tagged64_opt_array_scan_ms",
            "narrow_opt_array_scan_ms",
            "boxed_pair_opt_alloc_ms",
            "tagged64_pair_opt_alloc_ms",
            "narrow_pair_opt_alloc_ms",
            "boxed_pair_opt_scan_ms",
            "tagged64_pair_opt_scan_ms",
            "narrow_pair_opt_scan_ms",
            "boxed_closed_match_ms",
            "tagged64_closed_match_ms",
            "narrow_closed_match_ms",
            "boxed_closed_vcall_ms",
            "tagged64_closed_vcall_ms",
            "narrow_closed_vcall_ms",
            "boxed_peak_rss_mb",
            "tagged64_peak_rss_mb",
            "narrow_peak_rss_mb",
            "boxed_gc_peak_live_mb",
            "tagged64_gc_peak_live_mb",
            "narrow_gc_peak_live_mb",
        ],
        prepare_fn=_prep_tagged_int_narrow,
        run_once_fn=_run_tagged_int_narrow,
        tags=["skip", "prelude", "tagged-int"],
    )
)


# Realistic workloads (AST eval/rewrite, compact lexer tokens, SKStore reactive table)
def _prep_tagged_int_workloads(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "prelude" / "bench_tagged_int_workloads.sk",
        "bench_tagged_int_workloads",
        tag=tag,
    )


def _run_tagged_int_workloads(
    bin_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    out: Dict[str, MetricResult] = {}
    for mode in ("boxed", "tagged64", "narrow"):
        cmd = [str(bin_path), mode]
        if cfg.quick:
            cmd.append("--quick")
        res = run_timed_subprocess(cmd, capture_gc_stats=True)
        parsed = parse_json_metrics(res["stdout"])
        for k, v in parsed.items():
            out[f"{mode}_{k}"] = v
        if res["peak_rss_mb"] is not None:
            out[f"{mode}_peak_rss_mb"] = MetricResult.single(
                res["peak_rss_mb"], "MB", better="lower", regression_pct=5.0
            )
        gc = res.get("gc_stats") or {}
        if "gc_peak_live_mb" in gc:
            out[f"{mode}_gc_peak_live_mb"] = MetricResult.single(
                gc["gc_peak_live_mb"], "MB", better="lower", regression_pct=5.0
            )
        if "gc_evac_objs" in gc:
            out[f"{mode}_gc_evac_objs"] = MetricResult.single(
                gc["gc_evac_objs"], "objs", better="lower", regression_pct=5.0
            )
    return out


register(
    BenchmarkDef(
        id="prelude/tagged-int-workloads",
        suite="prelude",
        description="Realistic @tagged_int workloads: AST build/eval/rewrite, 8-byte NOSCAN lexer token stream, and SKStore reactive table (boxed vs tagged64 vs narrow)",
        source_paths=[
            "skiplang/compiler/src/backend/Generic.sk",
            "skiplang/compiler/src/backend/Convert.sk",
            "skiplang/compiler/src/backend/IR.sk",
            "skiplang/compiler/src/backend/Shapes.sk",
            "skiplang/compiler/src/backend/Types.sk",
            "skiplang/compiler/src/backend/Bodies.sk",
            "skiplang/compiler/src/backend/Layout.sk",
            "skiplang/compiler/src/backend/Emit.sk",
            "skiplang/compiler/src/frontend/annotations.sk",
            "skiplang/compiler/src/frontend/skipNaming.sk",
        ],
        prs=[154],
        metrics_desc=[
            "boxed_ast_build_ms",
            "tagged64_ast_build_ms",
            "narrow_ast_build_ms",
            "boxed_ast_eval_ms",
            "tagged64_ast_eval_ms",
            "narrow_ast_eval_ms",
            "boxed_ast_rewrite_ms",
            "tagged64_ast_rewrite_ms",
            "narrow_ast_rewrite_ms",
            "boxed_token_lex_ms",
            "tagged64_token_lex_ms",
            "narrow_token_lex_ms",
            "boxed_token_scan_ms",
            "tagged64_token_scan_ms",
            "narrow_token_scan_ms",
            "boxed_skstore_cold_ms",
            "tagged64_skstore_cold_ms",
            "narrow_skstore_cold_ms",
            "boxed_skstore_incr_ms",
            "tagged64_skstore_incr_ms",
            "narrow_skstore_incr_ms",
            "boxed_skstore_lookup_ms",
            "tagged64_skstore_lookup_ms",
            "narrow_skstore_lookup_ms",
            "boxed_peak_rss_mb",
            "tagged64_peak_rss_mb",
            "narrow_peak_rss_mb",
            "boxed_gc_peak_live_mb",
            "tagged64_gc_peak_live_mb",
            "narrow_gc_peak_live_mb",
        ],
        prepare_fn=_prep_tagged_int_workloads,
        run_once_fn=_run_tagged_int_workloads,
        tags=["skip", "prelude", "tagged-int"],
    )
)
