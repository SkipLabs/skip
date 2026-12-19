"""Suite: compiler — skc, skfmt, skargo, codegen-units, IR/vtable metrics, Wasm LTO."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from .bench_harness import (
    BENCH_ROOT,
    MetricResult,
    RunConfig,
    SkipBenchmark,
    Toolchain,
    ensure_skip_toolchain,
    run_timed_subprocess,
)
from .catalog import BenchmarkDef, register
from .ir_metrics import (
    analyze_llvm_ir_files,
    analyze_llvm_ir_text,
    analyze_static_never,
    collect_target_ll_files,
)


def _dir_size_mb(path: Path) -> float:
    if path.is_file():
        return path.stat().st_size / (1024.0 * 1024.0)
    if not path.is_dir():
        return 0.0
    total = 0
    for p in path.rglob("*"):
        if p.is_file():
            total += p.stat().st_size
    return total / (1024.0 * 1024.0)


def _find_state_db_mb(target_dir: Path) -> float:
    total = 0
    for p in target_dir.rglob("state.db*"):
        if p.is_file():
            total += p.stat().st_size
    return total / (1024.0 * 1024.0)


def _rewrite_manifest_paths(
    src_pkg_dir: Path, dst_pkg_dir: Path, repo_root: Path
) -> None:
    """Copy a Skip package into dst_pkg_dir with absolute dependency paths."""
    if dst_pkg_dir.exists():
        shutil.rmtree(dst_pkg_dir)
    shutil.copytree(
        src_pkg_dir,
        dst_pkg_dir,
        ignore=shutil.ignore_patterns("target", "tests", ".git", "state.db*"),
    )
    manifest = dst_pkg_dir / "Skargo.toml"
    text = manifest.read_text()

    def repl(m: re.Match[str]) -> str:
        rel = m.group(1)
        resolved = (src_pkg_dir / rel).resolve()
        return f'path = "{resolved}"'

    new_text = re.sub(r'path\s*=\s*"([^"]+)"', repl, text)
    manifest.write_text(new_text)


def _edit_one_line(sk_file: Path, marker: str) -> None:
    """Append or update a harmless comment/const line to trigger a 1-line edit."""
    text = sk_file.read_text()
    sentinel = "// __bench_inc_edit__"
    if sentinel in text:
        new_text = re.sub(
            r"// __bench_inc_edit__.*",
            f"{sentinel} {marker}",
            text,
        )
    else:
        new_text = text + f"\n{sentinel} {marker}\n"
    sk_file.write_text(new_text)


def _edit_function_body(sk_file: Path, nonce: int) -> None:
    """Apply a real 1-line semantic edit to a helper function to force codegen."""
    text = sk_file.read_text()
    sentinel = "// __bench_semantic_fn__"
    fn_block = (
        f"{sentinel}\n"
        f"fun __benchIncTouch(): Int {{\n"
        f"  {nonce}\n"
        f"}}\n"
    )
    if sentinel in text:
        idx = text.index(sentinel)
        text = text[:idx] + fn_block
    else:
        text = text + "\n" + fn_block
    sk_file.write_text(text)


# ---------------------------------------------------------------------------
# 1. compiler/skfmt-repo (PR #2081, #2092 real-program GC & mutator benchmark)
# ---------------------------------------------------------------------------


def _prep_skfmt_repo(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, List[str]]:
    if not tc.skfmt:
        raise SkipBenchmark("skfmt not found in toolchain")
    dirs = [
        cfg.repo_root / "skiplang" / "compiler" / "src",
        cfg.repo_root / "skiplang" / "prelude" / "src",
        cfg.repo_root / "skiplang" / "skargo" / "src",
    ]
    files: List[str] = []
    for d in dirs:
        if d.is_dir():
            files.extend(sorted(str(p) for p in d.rglob("*.sk")))
    if cfg.quick:
        files = files[:80]
    return tc.skfmt, files


def _run_skfmt_repo(
    prep: Tuple[Path, List[str]], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skfmt, files = prep
    env = {"PATH": tc.env_path}
    res = run_timed_subprocess(
        [str(skfmt)] + files, env=env, capture_gc_stats=True
    )
    out: Dict[str, MetricResult] = {
        "wall_s": MetricResult.single(res["wall_s"], "s", "lower", 5.0),
    }
    if res["user_s"] is not None:
        out["user_s"] = MetricResult.single(res["user_s"], "s", "lower", 5.0)
    if res["peak_rss_mb"] is not None:
        out["peak_rss_mb"] = MetricResult.single(
            res["peak_rss_mb"], "MB", "lower", 5.0
        )
    gc = res["gc_stats"]
    for k, u, better in (
        ("gc_minor_ms", "ms", "lower"),
        ("gc_major_ms", "ms", "lower"),
        ("gc_total_ms", "ms", "lower"),
        ("gc_evac_objs", "objs", "info"),
    ):
        if k in gc:
            out[k] = MetricResult.single(gc[k], u, better, 5.0)
    return out


register(
    BenchmarkDef(
        id="compiler/skfmt-repo",
        suite="compiler",
        description="skfmt formatting all .sk files in compiler+prelude+skargo (wall, CPU, RSS, GC)",
        source_paths=[
            "skiplang/compiler/src/format/*",
            "skiplang/compiler/src/frontend/SkipParser.sk",
            "skiplang/compiler/src/frontend/SkipLexer.sk",
            "skiplang/prelude/runtime/gc_heap.c",
        ],
        prs=[2081, 2092],
        metrics_desc=[
            "wall_s",
            "user_s",
            "peak_rss_mb",
            "gc_minor_ms",
            "gc_major_ms",
            "gc_total_ms",
        ],
        prepare_fn=_prep_skfmt_repo,
        run_once_fn=_run_skfmt_repo,
        tags=["compiler", "gc"],
        default_runs=3,
        default_warmup=1,
    )
)


# ---------------------------------------------------------------------------
# Helper: prepare a scratch copy of skiplang/skargo with pre-warmed deps
# ---------------------------------------------------------------------------


def _prep_skargo_scratch(
    cfg: RunConfig, tc: Toolchain, tag: str, profile: str, one_shot: bool
) -> Dict[str, Any]:
    skc, skargo = ensure_skip_toolchain(cfg, tc)
    work_root = (
        cfg.build_dir / f"compiler-{tag}" / f"skargo-{profile}-{int(one_shot)}"
    )
    pkg_dir = work_root / "pkg"
    deps_target = work_root / "deps-target"
    _rewrite_manifest_paths(
        cfg.repo_root / "skiplang" / "skargo", pkg_dir, cfg.repo_root
    )
    # Warm dependencies once so timed runs isolate skargo compilation itself.
    env = os.environ.copy()
    env["PATH"] = tc.env_path
    warm_cmd = [
        str(skargo),
        "check",
        "--manifest-path",
        str(pkg_dir / "Skargo.toml"),
        "--target-dir",
        str(deps_target),
    ]
    if profile == "release":
        warm_cmd.append("--release")
    subprocess.run(
        warm_cmd,
        env=env,
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    return {
        "skc": skc,
        "skargo": skargo,
        "pkg_dir": pkg_dir,
        "deps_target": deps_target,
        "work_root": work_root,
        "profile": profile,
        "one_shot": one_shot,
    }


def _copy_deps_target(deps_target: Path, run_target: Path) -> None:
    if run_target.exists():
        shutil.rmtree(run_target)
    shutil.copytree(deps_target, run_target)
    # Remove skargo's own artifacts/fingerprints so skargo itself compiles cold
    # while dependencies (std, cli, toml, semver, arparser) stay Fresh.
    for pat in ("*skargo*",):
        for p in list(run_target.rglob(pat)):
            if p.is_dir():
                shutil.rmtree(p, ignore_errors=True)
            elif p.is_file():
                p.unlink(missing_ok=True)


# ---------------------------------------------------------------------------
# 2. compiler/skc-check-skargo (PR #1988, #2008)
# ---------------------------------------------------------------------------


def _prep_skc_check_skargo(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Dict[str, Any]:
    return _prep_skargo_scratch(cfg, tc, tag, profile="dev", one_shot=False)


def _run_skc_check_skargo(
    prep: Dict[str, Any], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo: Path = prep["skargo"]
    pkg_dir: Path = prep["pkg_dir"]
    run_target = prep["work_root"] / "run-check-target"
    _copy_deps_target(prep["deps_target"], run_target)

    env = {"PATH": tc.env_path}
    cmd = [
        str(skargo),
        "check",
        "--manifest-path",
        str(pkg_dir / "Skargo.toml"),
        "--target-dir",
        str(run_target),
    ]

    cold = run_timed_subprocess(cmd, env=env)
    state_mb = _find_state_db_mb(run_target)

    target_sk = pkg_dir / "src" / "main.sk"
    _edit_function_body(target_sk, int(cold["wall_s"] * 1e6) % 100000 + 1)
    edit = run_timed_subprocess(cmd, env=env)

    out: Dict[str, MetricResult] = {
        "cold_wall_s": MetricResult.single(cold["wall_s"], "s", "lower", 5.0),
        "edit_wall_s": MetricResult.single(edit["wall_s"], "s", "lower", 5.0),
        "state_db_mb": MetricResult.single(state_mb, "MB", "lower", 3.0),
    }
    if cold["peak_rss_mb"] is not None:
        out["cold_rss_mb"] = MetricResult.single(
            cold["peak_rss_mb"], "MB", "lower", 5.0
        )
    if edit["peak_rss_mb"] is not None:
        out["edit_rss_mb"] = MetricResult.single(
            edit["peak_rss_mb"], "MB", "lower", 5.0
        )
    return out


register(
    BenchmarkDef(
        id="compiler/skc-check-skargo",
        suite="compiler",
        description="skargo check on skiplang/skargo: cold --init vs 1-line incremental --data",
        source_paths=[
            "skiplang/compiler/src/*",
            "skiplang/prelude/src/skstore/*",
        ],
        prs=[1988, 2008],
        metrics_desc=[
            "cold_wall_s",
            "cold_rss_mb",
            "state_db_mb",
            "edit_wall_s",
            "edit_rss_mb",
        ],
        prepare_fn=_prep_skc_check_skargo,
        run_once_fn=_run_skc_check_skargo,
        tags=["compiler", "incremental"],
        default_runs=3,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 3 & 4. compiler/skc-compile-skargo-{dev,release} (PR #2008, #2017, #2035, #2036)
# ---------------------------------------------------------------------------


def _make_compile_skargo_bench(profile: str, prs: List[int]) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Dict[str, Any]:
        return _prep_skargo_scratch(
            cfg, tc, tag, profile=profile, one_shot=False
        )

    def run_once(
        prep: Dict[str, Any], cfg: RunConfig, tc: Toolchain
    ) -> Dict[str, MetricResult]:
        skargo: Path = prep["skargo"]
        pkg_dir: Path = prep["pkg_dir"]
        run_target = prep["work_root"] / f"run-compile-{profile}"
        _copy_deps_target(prep["deps_target"], run_target)

        env = {"PATH": tc.env_path}
        cmd = [
            str(skargo),
            "build",
            "--bin",
            "skargo",
            "--manifest-path",
            str(pkg_dir / "Skargo.toml"),
            "--target-dir",
            str(run_target),
        ]
        if profile == "release":
            cmd.append("--release")

        cold = run_timed_subprocess(cmd, env=env, capture_gc_stats=True)
        state_mb = _find_state_db_mb(run_target)
        bin_path = run_target / "host" / profile / "skargo"
        bin_kb = bin_path.stat().st_size / 1024.0 if bin_path.is_file() else 0.0

        target_sk = pkg_dir / "src" / "main.sk"
        _edit_function_body(target_sk, int(cold["wall_s"] * 1e6) % 100000 + 7)
        edit = run_timed_subprocess(cmd, env=env)

        out: Dict[str, MetricResult] = {
            "cold_wall_s": MetricResult.single(
                cold["wall_s"], "s", "lower", 5.0
            ),
            "edit_wall_s": MetricResult.single(
                edit["wall_s"], "s", "lower", 5.0
            ),
            "state_db_mb": MetricResult.single(state_mb, "MB", "lower", 3.0),
            "binary_kb": MetricResult.single(bin_kb, "KB", "lower", 2.0),
        }
        if cold["peak_rss_mb"] is not None:
            out["cold_rss_mb"] = MetricResult.single(
                cold["peak_rss_mb"], "MB", "lower", 5.0
            )
        if edit["peak_rss_mb"] is not None:
            out["edit_rss_mb"] = MetricResult.single(
                edit["peak_rss_mb"], "MB", "lower", 5.0
            )
        for k in ("gc_minor_ms", "gc_major_ms", "gc_total_ms"):
            if k in cold["gc_stats"]:
                out[k] = MetricResult.single(
                    cold["gc_stats"][k], "ms", "lower", 5.0
                )
        return out

    register(
        BenchmarkDef(
            id=f"compiler/skc-compile-skargo-{profile}",
            suite="compiler",
            description=(
                f"Compile skiplang/skargo ({profile}): cold --init + 1-line incremental edit "
                "(wall, RSS, state.db, binary size)"
            ),
            source_paths=[
                "skiplang/compiler/src/*",
                "skiplang/prelude/runtime/gc_heap.c",
                "skiplang/prelude/runtime/palloc.c",
            ],
            prs=prs,
            metrics_desc=[
                "cold_wall_s",
                "cold_rss_mb",
                "state_db_mb",
                "edit_wall_s",
                "edit_rss_mb",
                "binary_kb",
            ],
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["compiler", "incremental", profile],
            default_runs=3,
            default_warmup=0,
        )
    )


_make_compile_skargo_bench("dev", [2008])
_make_compile_skargo_bench("release", [2008, 2017, 2021, 2035, 2036])


# ---------------------------------------------------------------------------
# 5. compiler/skc-vtable-and-ir-metrics (PR #1730, #2040, #2048, #2060, #2101)
# Non-timing deterministic structural codegen metrics!
# ---------------------------------------------------------------------------


def _prep_vtable_ir(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path, Optional[Path]]:
    skc, skargo = ensure_skip_toolchain(cfg, tc)
    work = cfg.build_dir / f"ir-metrics-{tag}"
    work.mkdir(parents=True, exist_ok=True)

    # Locate libstd.sklib matching `cfg.repo_root`. When running `ab` against a
    # base worktree, the toolchain's adjacent `lib/libstd.sklib` belongs to the
    # HEAD checkout rather than the base repo, so rebuild `libstd.sklib` from
    # `cfg.repo_root/skiplang/prelude` into `work/lib`.
    adj_lib = skc.parent.parent / "lib"
    repo_resolved = cfg.repo_root.resolve()
    same_repo = repo_resolved in skc.resolve().parents
    if same_repo and (adj_lib / "libstd.sklib").is_file():
        return skc, work, adj_lib

    std_out_dir = work / "lib"
    std_out_dir.mkdir(parents=True, exist_ok=True)
    if not (std_out_dir / "libstd.sklib").is_file():
        env = os.environ.copy()
        env["PATH"] = tc.env_path
        subprocess.run(
            [
                str(skargo),
                "build",
                "--release",
                "--one-shot",
                "--lib",
                "--out-dir",
                str(std_out_dir),
                "--manifest-path",
                str(cfg.repo_root / "skiplang" / "prelude" / "Skargo.toml"),
                "--target-dir",
                str(work / "std-target"),
            ],
            env=env,
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    return skc, work, std_out_dir


def _run_vtable_ir(
    prep: Tuple[Path, Path, Optional[Path]], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skc, work, lib_dir = prep
    env = {"PATH": tc.env_path}
    # Compile bench_prelude.sk (exercises Iterator combinators, Array bounds
    # loops, String intrinsics, SortedMap/SortedSet, RadixTreeVector) with
    # --one-shot --release -O2 --emit=llvm-ir.
    ll_out = work / "prelude_bench.ll"
    ll_out.unlink(missing_ok=True)

    cmd = [
        str(skc),
        "--one-shot",
        "--release",
        "-O2",
        "--emit=llvm-ir",
        "-o",
        str(ll_out),
    ]
    if lib_dir is not None and (lib_dir / "libstd.sklib").is_file():
        cmd.extend(["--sysroot", str(lib_dir)])
    cmd.append(str(BENCH_ROOT / "prelude" / "bench_prelude.sk"))

    res = run_timed_subprocess(cmd, env=env)
    ll_text = ll_out.read_text(errors="replace") if ll_out.is_file() else ""

    vt_lines = re.findall(
        r'^@(?:"sk\.vtable\.[^"\n]+"|sk\.vtable\.[^\s=\n]+)'
        r"\s*=\s*(?!external\b)\S[^\n]*$",
        ll_text,
        re.M,
    )
    if vt_lines:
        vt_text = "\n".join(vt_lines)
    else:
        m_vt = re.search(r"^@\.allVTables\s*=.*?^\}", ll_text, re.M | re.S)
        vt_text = m_vt.group(0) if m_vt else ""

    ir_mb = (
        ll_out.stat().st_size / (1024.0 * 1024.0) if ll_out.is_file() else 0.0
    )
    vt_kb = len(vt_text.encode("utf-8")) / 1024.0

    ir_stats = analyze_llvm_ir_text(ll_text)
    sym_counts = ir_stats["symbol_counts"]
    vtable_slots = len(re.findall(r"\bptr @", vt_text))
    iter_vtable_slots = len(re.findall(r"\bptr @[^\s,]*Iterator", vt_text))
    iter_map_fns = len(
        re.findall(r"^define\b[^\n]*Iterator[^\n]*map", ll_text, re.M)
    )
    throw_oob = len(re.findall(r"throwOutOfBounds", ll_text))

    return {
        "emit_wall_s": MetricResult.single(res["wall_s"], "s", "lower", 5.0),
        "ir_mb": MetricResult.single(ir_mb, "MB", "lower", 1.0),
        "ir_lines": MetricResult.single(
            ir_stats["ir_lines"], "lines", "lower", 1.0
        ),
        "vtables_kb": MetricResult.single(vt_kb, "KB", "lower", 1.0),
        "defined_fns": MetricResult.single(
            ir_stats["define_count"], "fns", "lower", 0.5
        ),
        "generic_defined_fns": MetricResult.single(
            ir_stats["generic_define_count"], "fns", "lower", 0.5
        ),
        "noreturn_defined_fns": MetricResult.single(
            ir_stats["noreturn_define_count"], "fns", "lower", 0.5
        ),
        "closure_defined_fns": MetricResult.single(
            ir_stats["closure_define_count"], "fns", "lower", 0.5
        ),
        "invariant_violation_fns": MetricResult.single(
            sym_counts["invariant_violation"]["total"], "fns", "lower", 0.5
        ),
        "skip_exit_fns": MetricResult.single(
            sym_counts["skipExit"]["total"], "fns", "lower", 0.5
        ),
        "throw_key_not_found_fns": MetricResult.single(
            sym_counts["throwKeyNotFound"]["total"], "fns", "lower", 0.5
        ),
        "vtable_slots": MetricResult.single(
            vtable_slots, "slots", "lower", 0.5
        ),
        "iterator_vtable_slots": MetricResult.single(
            iter_vtable_slots, "slots", "lower", 0.5
        ),
        "iterator_map_fns": MetricResult.single(
            iter_map_fns, "fns", "lower", 0.5
        ),
        "throw_oob_calls": MetricResult.single(
            throw_oob, "count", "lower", 0.5
        ),
    }


register(
    BenchmarkDef(
        id="compiler/skc-vtable-and-ir-metrics",
        suite="compiler",
        description=(
            "Deterministic LLVM IR size, monomorphization, noreturn defines, "
            "vtable slots, Iterator slots, and OOB checks"
        ),
        source_paths=[
            "skiplang/compiler/src/backend/Specialize.sk",
            "skiplang/compiler/src/backend/CSE.sk",
            "skiplang/compiler/src/backend/Inline.sk",
            "skiplang/compiler/src/backend/Hierarchy.sk",
            "skiplang/compiler/src/backend/Emit.sk",
            "skiplang/compiler/src/frontend/skipNaming.sk",
            "skiplang/compiler/src/frontend/skipTyping.sk",
            "skiplang/compiler/src/frontend/skipMakeOuterIst.sk",
            "skiplang/prelude/src/core/*",
            "skiplang/prelude/src/core/language/Iterator.sk",
        ],
        prs=[181, 1730, 2010, 2040, 2048, 2060, 2101],
        metrics_desc=[
            "emit_wall_s",
            "ir_mb",
            "ir_lines",
            "vtables_kb",
            "defined_fns",
            "generic_defined_fns",
            "noreturn_defined_fns",
            "closure_defined_fns",
            "invariant_violation_fns",
            "skip_exit_fns",
            "throw_key_not_found_fns",
            "vtable_slots",
            "iterator_vtable_slots",
            "iterator_map_fns",
            "throw_oob_calls",
        ],
        prepare_fn=_prep_vtable_ir,
        run_once_fn=_run_vtable_ir,
        tags=["compiler", "size", "structural"],
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 7. compiler/skargo-shared-target-dir (PR #1992 build-script fingerprint)
# ---------------------------------------------------------------------------


def _prep_skargo_shared(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path]:
    _, skargo = ensure_skip_toolchain(cfg, tc)
    work = cfg.build_dir / f"skargo-shared-{tag}"
    work.mkdir(parents=True, exist_ok=True)
    return skargo, work


def _run_skargo_shared(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo, work = prep
    target_dir = work / "shared-target"
    out_dir = work / "exported-lib"
    if target_dir.exists():
        shutil.rmtree(target_dir)
    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True)

    env = {"PATH": tc.env_path}
    cli_manifest = cfg.repo_root / "skiplang" / "cli" / "Skargo.toml"
    std_manifest = cfg.repo_root / "skiplang" / "prelude" / "Skargo.toml"

    # Step 1: Cold build skiplang/cli (warms std as dependency).
    s1 = run_timed_subprocess(
        [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--lib",
            "--manifest-path",
            str(cli_manifest),
            "--target-dir",
            str(target_dir),
        ],
        env=env,
    )
    # Step 2: Build skiplang/prelude as root into SAME target-dir (must be Fresh!).
    s2 = run_timed_subprocess(
        [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--lib",
            "--out-dir",
            str(out_dir),
            "--manifest-path",
            str(std_manifest),
            "--target-dir",
            str(target_dir),
        ],
        env=env,
    )
    # Step 3: Rebuild skiplang/cli into SAME target-dir (ping-pong check!).
    s3 = run_timed_subprocess(
        [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--lib",
            "--manifest-path",
            str(cli_manifest),
            "--target-dir",
            str(target_dir),
        ],
        env=env,
    )
    return {
        "cold_cli_s": MetricResult.single(s1["wall_s"], "s", "lower", 5.0),
        "prelude_root_s": MetricResult.single(s2["wall_s"], "s", "lower", 10.0),
        "rebuild_cli_s": MetricResult.single(s3["wall_s"], "s", "lower", 10.0),
    }


register(
    BenchmarkDef(
        id="compiler/skargo-shared-target-dir",
        suite="compiler",
        description="Shared --target-dir build-script reuse across cli -> prelude -> cli (PR #1992)",
        source_paths=[
            "skiplang/skargo/src/build_runner.sk",
            "skiplang/skargo/src/build_context.sk",
            "skiplang/skargo/src/manifest.sk",
        ],
        prs=[1992, 2084],
        metrics_desc=["cold_cli_s", "prelude_root_s", "rebuild_cli_s"],
        prepare_fn=_prep_skargo_shared,
        run_once_fn=_run_skargo_shared,
        tags=["skargo", "incremental"],
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 8. compiler/wasm-lto-size-and-time (PR #1912)
# ---------------------------------------------------------------------------


def _prep_wasm_lto(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path]:
    _, skargo = ensure_skip_toolchain(cfg, tc)
    if not tc.wasm_ld:
        raise SkipBenchmark("wasm-ld not found")
    pkg_dir = cfg.build_dir / f"wasm-lto-{tag}" / "pkg"
    src_dir = pkg_dir / "src"
    src_dir.mkdir(parents=True, exist_ok=True)
    std_path = (cfg.repo_root / "skiplang" / "prelude").resolve()
    bigint_path = (cfg.repo_root / "skiplang" / "skbigint").resolve()
    (pkg_dir / "Skargo.toml").write_text(
        "[package]\n"
        'name = "bench_wasm_lto"\n'
        'version = "0.1.0"\n\n'
        "[dependencies]\n"
        f'std = {{ path = "{std_path}" }}\n'
        f'skbigint = {{ path = "{bigint_path}" }}\n\n'
        "[[bin]]\n"
        'name = "bench_wasm_lto"\n'
        'main = "main"\n'
    )
    shutil.copyfile(
        BENCH_ROOT / "prelude" / "bench_skbigint.sk", src_dir / "main.sk"
    )
    return skargo, pkg_dir


def _run_wasm_lto(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo, pkg_dir = prep
    env = {"PATH": tc.env_path}
    target_dir = pkg_dir.parent / "target"
    if target_dir.exists():
        shutil.rmtree(target_dir)

    dev = run_timed_subprocess(
        [
            str(skargo),
            "build",
            "--target",
            "wasm32-unknown-unknown",
            "--bin",
            "bench_wasm_lto",
            "--manifest-path",
            str(pkg_dir / "Skargo.toml"),
            "--target-dir",
            str(target_dir),
        ],
        env=env,
    )
    dev_dir = target_dir / "wasm32-unknown-unknown" / "dev"
    dev_wasm = (
        dev_dir / "bench_wasm_lto.wasm"
        if (dev_dir / "bench_wasm_lto.wasm").is_file()
        else dev_dir / "bench_wasm_lto"
    )
    dev_kb = dev_wasm.stat().st_size / 1024.0 if dev_wasm.is_file() else 0.0

    rel = run_timed_subprocess(
        [
            str(skargo),
            "build",
            "--release",
            "--target",
            "wasm32-unknown-unknown",
            "--bin",
            "bench_wasm_lto",
            "--manifest-path",
            str(pkg_dir / "Skargo.toml"),
            "--target-dir",
            str(target_dir),
        ],
        env=env,
    )
    rel_dir = target_dir / "wasm32-unknown-unknown" / "release"
    rel_wasm = (
        rel_dir / "bench_wasm_lto.wasm"
        if (rel_dir / "bench_wasm_lto.wasm").is_file()
        else rel_dir / "bench_wasm_lto"
    )
    rel_kb = rel_wasm.stat().st_size / 1024.0 if rel_wasm.is_file() else 0.0

    return {
        "dev_wall_s": MetricResult.single(dev["wall_s"], "s", "lower", 5.0),
        "dev_wasm_kb": MetricResult.single(dev_kb, "KB", "lower", 1.0),
        "rel_wall_s": MetricResult.single(rel["wall_s"], "s", "lower", 5.0),
        "rel_wasm_kb": MetricResult.single(rel_kb, "KB", "lower", 1.0),
    }


register(
    BenchmarkDef(
        id="compiler/wasm-lto-size-and-time",
        suite="compiler",
        description="Wasm32 dev & release build wall time + .wasm module size (cross-lang LTO)",
        source_paths=[
            "skiplang/compiler/src/driver/compile.sk",
            "skiplang/compiler/src/backend/Link.sk",
            "skiplang/prelude/Skargo.toml",
            "skiplang/prelude/profiles.toml",
            "skiplang/prelude/preamble/preamble32.ll",
        ],
        prs=[1731, 1912, 1918, 2039],
        metrics_desc=[
            "dev_wall_s",
            "dev_wasm_kb",
            "rel_wall_s",
            "rel_wasm_kb",
        ],
        prepare_fn=_prep_wasm_lto,
        run_once_fn=_run_wasm_lto,
        tags=["compiler", "wasm", "size"],
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 9. compiler/skc-self-compile (heavy — PR #1585, #2017, #2021, #2035, #2040,
# #2048, #2081, #2082, #2092)
# ---------------------------------------------------------------------------


def _prep_skc_self(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path]:
    _, skargo = ensure_skip_toolchain(cfg, tc)
    work = cfg.build_dir / f"skc-self-{tag}"
    work.mkdir(parents=True, exist_ok=True)
    return skargo, work


def _run_skc_self(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo, work = prep
    target_dir = work / "target"
    if target_dir.exists():
        shutil.rmtree(target_dir)
    env = {"PATH": tc.env_path}
    cmd = [
        str(skargo),
        "build",
        "--release",
        "--bin",
        "skc",
        "--manifest-path",
        str(cfg.repo_root / "skiplang" / "compiler" / "Skargo.toml"),
        "--target-dir",
        str(target_dir),
    ]
    if cfg.skip_mode == "one-shot":
        cmd.append("--one-shot")
    for opt in cfg.extra_skc_opts:
        cmd.append(f"--skcopt={opt}")

    res = run_timed_subprocess(cmd, env=env, capture_gc_stats=True)
    bin_path = target_dir / "host" / "release" / "skc"
    bin_mb = (
        bin_path.stat().st_size / (1024.0 * 1024.0)
        if bin_path.is_file()
        else 0.0
    )
    out: Dict[str, MetricResult] = {
        "wall_s": MetricResult.single(res["wall_s"], "s", "lower", 5.0),
        "binary_mb": MetricResult.single(bin_mb, "MB", "lower", 2.0),
        "state_db_mb": MetricResult.single(
            _find_state_db_mb(target_dir), "MB", "lower", 3.0
        ),
    }
    if res["user_s"] is not None:
        out["user_s"] = MetricResult.single(res["user_s"], "s", "lower", 5.0)
    if res["peak_rss_mb"] is not None:
        out["peak_rss_mb"] = MetricResult.single(
            res["peak_rss_mb"], "MB", "lower", 5.0
        )
    for k in ("gc_minor_ms", "gc_major_ms", "gc_total_ms"):
        if k in res["gc_stats"]:
            out[k] = MetricResult.single(res["gc_stats"][k], "ms", "lower", 5.0)
    return out


register(
    BenchmarkDef(
        id="compiler/skc-self-compile",
        suite="compiler",
        description="Full skc self-compilation (--release): wall, CPU, peak RSS, GC, binary & state.db size",
        source_paths=[
            "skiplang/compiler/src/*",
            "skiplang/prelude/runtime/gc_heap.c",
            "skiplang/prelude/src/skstore/*",
        ],
        prs=[1585, 2017, 2021, 2035, 2040, 2048, 2081, 2082, 2092],
        metrics_desc=[
            "wall_s",
            "user_s",
            "peak_rss_mb",
            "binary_mb",
            "state_db_mb",
            "gc_minor_ms",
            "gc_major_ms",
            "gc_total_ms",
        ],
        prepare_fn=_prep_skc_self,
        run_once_fn=_run_skc_self,
        tags=["compiler", "macro"],
        heavy=True,
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 10. compiler/static-never-audit (PR #1979, #2010)
# Fast deterministic static source audit of @no_return / unbound generics / never.
# ---------------------------------------------------------------------------


def _prep_static_never(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return cfg.repo_root


def _run_static_never(
    repo_root: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    stats = analyze_static_never(repo_root)
    return {
        "no_return_annotations": MetricResult.single(
            stats["no_return_annotations"], "count", "lower", 0.0
        ),
        "unbound_generic_diverging": MetricResult.single(
            stats["unbound_generic_diverging"], "count", "lower", 0.0
        ),
        "never_return_functions": MetricResult.single(
            stats["never_return_functions"], "count", "info"
        ),
        "never_statements": MetricResult.single(
            stats["never_statements"], "count", "info"
        ),
    }


register(
    BenchmarkDef(
        id="compiler/static-never-audit",
        suite="compiler",
        description=(
            "Static repo audit of @no_return annotations, unbound generic "
            "diverging workarounds, : never functions, and never statements"
        ),
        source_paths=[
            "skiplang/compiler/src/*",
            "skiplang/prelude/src/*",
            "skiplang/skargo/src/*",
            "skiplang/sktest/src/*",
            "skiplang/skjson/src/*",
            "skiplang/sqlparser/src/*",
            "sql/src/*",
            "skipruntime-ts/skiplang/ffi/src/*",
        ],
        prs=[1979, 2010],
        metrics_desc=[
            "no_return_annotations",
            "unbound_generic_diverging",
            "never_return_functions",
            "never_statements",
        ],
        prepare_fn=_prep_static_never,
        run_once_fn=_run_static_never,
        tags=["compiler", "structural"],
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 11. compiler/skc-package-ir-and-size (heavy — PR #2010)
# Clean-build LLVM IR monomorphization/noreturn counts, IR size, binary/Wasm
# size, wall time, and peak RSS across real workspace packages.
# ---------------------------------------------------------------------------

_PACKAGE_IR_TARGETS: List[Dict[str, Any]] = [
    {
        "key": "skargo_dev",
        "manifest_dir": "skiplang/skargo",
        "profile": "dev",
        "triple": "host",
        "target_flag": ["--bin", "skargo"],
        "artifact_rel": "host/dev/skargo",
        "artifact_stem": "skargo",
        "one_shot": False,
        "quick": True,
        "symbols": ("invariant_violation", "skipExit", "throwKeyNotFound"),
    },
    {
        "key": "skargo_rel",
        "manifest_dir": "skiplang/skargo",
        "profile": "release",
        "triple": "host",
        "target_flag": ["--bin", "skargo"],
        "artifact_rel": "host/release/skargo",
        "artifact_stem": "skargo",
        "one_shot": True,
        "quick": True,
        "symbols": ("invariant_violation", "skipExit", "throwKeyNotFound"),
    },
    {
        "key": "skdb_dev",
        "manifest_dir": "sql",
        "profile": "dev",
        "triple": "host",
        "target_flag": ["--bin", "skdb"],
        "artifact_rel": "host/dev/skdb",
        "artifact_stem": "skdb",
        "one_shot": False,
        "quick": False,
        "symbols": (
            "invariant_violation",
            "skipExit",
            "throwKeyNotFound",
            "SKDB.error",
            "SKDB.errorNbr",
        ),
    },
    {
        "key": "skdb_rel",
        "manifest_dir": "sql",
        "profile": "release",
        "triple": "host",
        "target_flag": ["--bin", "skdb"],
        "artifact_rel": "host/release/skdb",
        "artifact_stem": "skdb",
        "one_shot": True,
        "quick": False,
        "symbols": (
            "invariant_violation",
            "skipExit",
            "throwKeyNotFound",
            "SKDB.error",
            "SKDB.errorNbr",
        ),
    },
    {
        "key": "skdb_wasm",
        "manifest_dir": "sql",
        "profile": "release",
        "triple": "wasm32-unknown-unknown",
        "target_flag": ["--lib"],
        "artifact_rel": "wasm32-unknown-unknown/release/libskdb.wasm",
        "artifact_stem": "skdb",
        "one_shot": False,
        "quick": False,
        "symbols": (
            "invariant_violation",
            "skipExit",
            "throwKeyNotFound",
            "SKDB.error",
            "SKDB.errorNbr",
        ),
    },
    {
        "key": "skipruntime_wasm",
        "manifest_dir": "skipruntime-ts/skiplang/ffi",
        "profile": "release",
        "triple": "wasm32-unknown-unknown",
        "target_flag": ["--lib"],
        "artifact_rel": "wasm32-unknown-unknown/release/libskipruntime.wasm",
        "artifact_stem": "skipruntime",
        "one_shot": False,
        "quick": False,
        "symbols": ("invariant_violation", "skipExit", "throwKeyNotFound"),
    },
    {
        "key": "skc_rel",
        "manifest_dir": "skiplang/compiler",
        "profile": "release",
        "triple": "host",
        "target_flag": ["--bin", "skc"],
        "artifact_rel": "host/release/skc",
        "artifact_stem": "skc",
        "one_shot": True,
        "quick": False,
        "symbols": ("invariant_violation", "skipExit", "throwKeyNotFound"),
    },
]


def _sym_metric_suffix(family: str) -> str:
    return re.sub(r"[^a-z0-9]+", "_", family.lower()).strip("_")


def _prep_package_ir_and_size(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path]:
    _, skargo = ensure_skip_toolchain(cfg, tc)
    work = cfg.build_dir / f"pkg-ir-size-{tag}"
    work.mkdir(parents=True, exist_ok=True)
    return skargo, work


def _run_package_ir_and_size(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo, work = prep
    env = {"PATH": tc.env_path}
    out: Dict[str, MetricResult] = {}

    for spec in _PACKAGE_IR_TARGETS:
        if cfg.quick and not spec["quick"]:
            continue
        is_wasm = spec["triple"].startswith("wasm")
        if is_wasm and not tc.wasm_ld:
            continue

        key = spec["key"]
        manifest = cfg.repo_root / spec["manifest_dir"] / "Skargo.toml"
        if not manifest.is_file():
            continue

        target_dir = Path(
            tempfile.mkdtemp(prefix=f"pkg-ir-{key}-", dir=str(work))
        )
        try:
            cmd = [
                str(skargo),
                "build",
                "--jobs",
                "4",
                "--manifest-path",
                str(manifest),
                "--target-dir",
                str(target_dir),
            ]
            if spec["profile"] == "release":
                cmd.append("--release")
            if spec["one_shot"]:
                cmd.append("--one-shot")
            if is_wasm:
                cmd.extend(["--target", spec["triple"]])
            cmd.extend(spec["target_flag"])
            for opt in cfg.extra_skc_opts:
                cmd.append(f"--skcopt={opt}")

            res = run_timed_subprocess(cmd, env=env)
            artifact = target_dir / spec["artifact_rel"]
            if not artifact.is_file() and is_wasm:
                cands = sorted(
                    (target_dir / spec["triple"] / spec["profile"]).glob(
                        "*.wasm"
                    )
                )
                if cands:
                    artifact = cands[0]
            bin_kb = (
                artifact.stat().st_size / 1024.0 if artifact.is_file() else 0.0
            )

            ll_files = collect_target_ll_files(
                target_dir,
                spec["triple"],
                spec["profile"],
                spec["artifact_stem"],
            )
            ir = analyze_llvm_ir_files(ll_files)

            out[f"{key}_defined_fns"] = MetricResult.single(
                ir["define_count"], "fns", "lower", 0.5
            )
            out[f"{key}_generic_fns"] = MetricResult.single(
                ir["generic_define_count"], "fns", "lower", 0.5
            )
            out[f"{key}_noreturn_fns"] = MetricResult.single(
                ir["noreturn_define_count"], "fns", "lower", 0.5
            )
            out[f"{key}_closure_fns"] = MetricResult.single(
                ir["closure_define_count"], "fns", "lower", 0.5
            )
            out[f"{key}_ir_kb"] = MetricResult.single(
                ir["ir_bytes"] / 1024.0, "KB", "lower", 1.0
            )
            out[f"{key}_ir_lines"] = MetricResult.single(
                ir["ir_lines"], "lines", "lower", 1.0
            )
            out[f"{key}_binary_kb"] = MetricResult.single(
                bin_kb, "KB", "lower", 1.0
            )
            out[f"{key}_wall_s"] = MetricResult.single(
                res["wall_s"], "s", "lower", 5.0
            )
            if res["peak_rss_mb"] is not None:
                out[f"{key}_rss_mb"] = MetricResult.single(
                    res["peak_rss_mb"], "MB", "lower", 5.0
                )
            for fam in spec["symbols"]:
                sc = ir["symbol_counts"].get(fam, {"total": 0})
                out[f"{key}_{_sym_metric_suffix(fam)}_fns"] = (
                    MetricResult.single(sc["total"], "fns", "lower", 0.5)
                )
        finally:
            shutil.rmtree(target_dir, ignore_errors=True)

    return out


register(
    BenchmarkDef(
        id="compiler/skc-package-ir-and-size",
        suite="compiler",
        description=(
            "Multi-package LLVM IR monomorphization/noreturn defines, IR size, "
            "native/Wasm binary size, wall time, and peak RSS "
            "(skargo, skdb native/wasm, skipruntime wasm, skc)"
        ),
        source_paths=[
            "skiplang/compiler/src/*",
            "skiplang/prelude/src/*",
            "skiplang/skargo/src/*",
            "skiplang/skjson/src/*",
            "skiplang/sqlparser/src/*",
            "sql/src/*",
            "skipruntime-ts/skiplang/ffi/src/*",
        ],
        prs=[181, 2010],
        metrics_desc=[
            "skargo_dev_defined_fns",
            "skargo_dev_closure_fns",
            "skargo_rel_defined_fns",
            "skargo_rel_closure_fns",
            "skargo_rel_binary_kb",
            "skdb_dev_defined_fns",
            "skdb_rel_binary_kb",
            "skdb_wasm_binary_kb",
            "skipruntime_wasm_binary_kb",
            "skc_rel_defined_fns",
            "skc_rel_closure_fns",
            "skc_rel_binary_kb",
        ],
        prepare_fn=_prep_package_ir_and_size,
        run_once_fn=_run_package_ir_and_size,
        tags=["compiler", "size", "structural", "macro"],
        heavy=True,
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 12. compiler/skc-phase-timings (fine-grained per-phase compiler profiling)
# ---------------------------------------------------------------------------


def _parse_skc_phase_timings(stderr: str) -> Dict[str, float]:
    """Parse ##TIME## and ##SPAN## lines emitted by skc with SKC_TIME_PHASES/SKSTORE_PROFILE."""
    phases_ns: Dict[str, int] = {}
    for m in re.finditer(r"^##TIME##\s+(\S+)\s+(\d+)\s*$", stderr, re.M):
        name = m.group(1)
        phases_ns[name] = phases_ns.get(name, 0) + int(m.group(2))

    arrows_ns: Dict[str, int] = {}
    for m in re.finditer(
        r"^##SPAN##\s+(\d+)\s+(\d+)\s+arrow\s+(\S+)\s*$", stderr, re.M
    ):
        dur = max(0, int(m.group(2)) - int(m.group(1)))
        name = m.group(3)
        arrows_ns[name] = arrows_ns.get(name, 0) + dur

    out: Dict[str, float] = {}

    def add_ms(metric: str, ns: int) -> None:
        if ns > 0:
            out[metric] = ns / 1e6

    # Frontend sub-phases from SKSTORE_PROFILE arrows
    parse_ns = arrows_ns.get("/astandaccessedenvvarscache/", 0) + arrows_ns.get(
        "/astcache/", 0
    )
    add_ms("parse_ms", parse_ns)

    naming_ns = sum(v for k, v in arrows_ns.items() if k.startswith("/naming"))
    add_ms("naming_ms", naming_ns)

    add_ms("typecheck_ms", arrows_ns.get("/typing/", 0))

    # Top-level compiler phases from SKC_TIME_PHASES, falling back to reactive
    # SKStore arrows when running on the unified reactive backend.
    add_ms(
        "frontend_ms",
        phases_ns.get("release/frontend", phases_ns.get("next/frontend", 0)),
    )

    outer_ns = phases_ns.get("release/outer", 0)
    if outer_ns == 0:
        outer_ns = (
            arrows_ns.get("/outerdefs/", 0)
            + arrows_ns.get("/outerdeclarations/", 0)
            + arrows_ns.get("/funsdefsproj/", 0)
            + arrows_ns.get("/constsdefsproj/", 0)
        )
    if outer_ns == 0:
        outer_ns = phases_ns.get("outer/makeOuter", 0)
    add_ms("outer_ms", outer_ns)

    spec_ns = phases_ns.get("release/specialize", 0)
    if spec_ns == 0:
        spec_ns = sum(
            v
            for k, v in arrows_ns.items()
            if k.startswith("/reactive/specialize/")
            or k.startswith("/reactive/roots/")
        )
    add_ms("specialize_ms", spec_ns)

    assemble_ns = phases_ns.get("release/assemble", 0)
    if assemble_ns == 0:
        assemble_ns = sum(
            v
            for k, v in arrows_ns.items()
            if k.startswith("/reactive/layout/")
            or k.startswith("/reactive/bodies/")
        )
    add_ms("assemble_ms", assemble_ns)

    opt_ns = sum(
        v for k, v in phases_ns.items() if k.startswith("release/optimize-")
    )
    if opt_ns == 0:
        opt_prefixes = (
            "/reactive/effects/",
            "/reactive/inline/",
            "/reactive/cse/",
            "/reactive/escape/",
            "/reactive/alloc/",
        )
        opt_ns = sum(
            v for k, v in arrows_ns.items() if k.startswith(opt_prefixes)
        )
    add_ms("optimize_ms", opt_ns)

    lower_ns = phases_ns.get("native/lower_functions", 0) + phases_ns.get(
        "native/layout_vtables", 0
    )
    if lower_ns == 0:
        lower_ns = sum(
            v for k, v in arrows_ns.items() if k.startswith("/reactive/emit/")
        )
    add_ms("lower_ms", lower_ns)

    codegen_ns = (
        phases_ns.get("native/create_asm_graph", 0)
        + phases_ns.get("native/merge_asm_graph", 0)
        + phases_ns.get("native/create_asm_symbols", 0)
        + phases_ns.get("native/write_asm_files", 0)
        + phases_ns.get("native/compile_asm_files", 0)
    )
    if codegen_ns == 0:
        codegen_ns = sum(
            v for k, v in arrows_ns.items() if k.startswith("/reactive/link/")
        )
    add_ms("codegen_ms", codegen_ns)

    add_ms(
        "link_ms",
        phases_ns.get("native/link", phases_ns.get("next/link", 0)),
    )
    return out


def _prep_skc_phase_timings(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path]:
    skc, _ = ensure_skip_toolchain(cfg, tc)
    work = cfg.build_dir / f"phase-timings-{tag}"
    work.mkdir(parents=True, exist_ok=True)
    return skc, work


def _run_skc_phase_timings(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skc, work = prep
    out_bin = work / "bench_prelude"
    out_bin.unlink(missing_ok=True)

    lib_dir = skc.parent.parent / "lib"
    cmd = [
        str(skc),
        "--one-shot",
        "--release",
        "-O2",
        "--profile",
        "-o",
        str(out_bin),
    ]
    if (lib_dir / "libstd.sklib").is_file():
        cmd.extend(["--sysroot", str(lib_dir)])
    cmd.append(str(BENCH_ROOT / "prelude" / "bench_prelude.sk"))

    env = {
        "PATH": tc.env_path,
        "SKC_TIME_PHASES": "1",
        "SKSTORE_PROFILE": "1",
    }
    res = run_timed_subprocess(cmd, env=env, capture_gc_stats=True)
    phases = _parse_skc_phase_timings(res["stderr"])

    out: Dict[str, MetricResult] = {
        "wall_s": MetricResult.single(res["wall_s"], "s", "lower", 5.0),
    }
    for k, val in phases.items():
        out[k] = MetricResult.single(val, "ms", "lower", 5.0)
    if res["peak_rss_mb"] is not None:
        out["peak_rss_mb"] = MetricResult.single(
            res["peak_rss_mb"], "MB", "lower", 5.0
        )
    for k in ("gc_minor_ms", "gc_major_ms", "gc_total_ms"):
        if k in res["gc_stats"]:
            out[k] = MetricResult.single(res["gc_stats"][k], "ms", "lower", 5.0)
    return out


register(
    BenchmarkDef(
        id="compiler/skc-phase-timings",
        suite="compiler",
        description="Per-phase skc --profile timings (parse, naming, typecheck, outer, specialize, optimize, lower, codegen, link)",
        source_paths=[
            "skiplang/compiler/src/*",
            "skiplang/prelude/src/skstore/*",
        ],
        prs=[2017, 2035, 2036, 2082],
        metrics_desc=[
            "wall_s",
            "parse_ms",
            "naming_ms",
            "typecheck_ms",
            "frontend_ms",
            "outer_ms",
            "specialize_ms",
            "assemble_ms",
            "optimize_ms",
            "lower_ms",
            "codegen_ms",
            "link_ms",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_skc_phase_timings,
        run_once_fn=_run_skc_phase_timings,
        tags=["compiler", "profiling"],
        default_runs=3,
        default_warmup=1,
    )
)


# ---------------------------------------------------------------------------
# 13. compiler/skc-compiler-incremental-edit (heavy — 1-line edit inside skc)
# ---------------------------------------------------------------------------


def _edit_compiler_main_body(sk_file: Path, nonce: int) -> None:
    """Apply a 1-line body edit inside fun main() of the scratch compiler copy."""
    text = sk_file.read_text()
    pattern = r'\.about\("Skip compiler[^"]*"\)'
    replacement = f'.about("Skip compiler (bench {nonce})")'
    new_text, count = re.subn(pattern, replacement, text, count=1)
    if count == 1:
        sk_file.write_text(new_text)
    else:
        _edit_function_body(sk_file, nonce)


def _find_compiler_main_sk(pkg_dir: Path) -> Path:
    """Locate compiler entry main.sk across both reorganized and legacy layouts."""
    for rel in (Path("src") / "driver" / "main.sk", Path("src") / "main.sk"):
        cand = pkg_dir / rel
        if cand.is_file():
            return cand
    raise RuntimeError(f"Could not find compiler main.sk under {pkg_dir}")


def _prep_skc_compiler_inc(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Dict[str, Any]:
    skc, skargo = ensure_skip_toolchain(cfg, tc)
    work_root = cfg.build_dir / f"compiler-{tag}" / "skc-incremental-edit"
    pkg_dir = work_root / "pkg"
    deps_target = work_root / "deps-target"

    if pkg_dir.exists():
        shutil.rmtree(pkg_dir)
    src_pkg_dir = cfg.repo_root / "skiplang" / "compiler"
    shutil.copytree(
        src_pkg_dir,
        pkg_dir,
        ignore=shutil.ignore_patterns(
            "target",
            "tests",
            "invalid_tests",
            "bootstrap",
            "stage*",
            "build",
            "runs",
            "tools",
            ".git",
            "state.db*",
        ),
    )

    manifest = pkg_dir / "Skargo.toml"
    text = manifest.read_text()

    def repl(m: re.Match[str]) -> str:
        resolved = (src_pkg_dir / m.group(1)).resolve()
        return f'path = "{resolved}"'

    text = re.sub(r'path\s*=\s*"([^"]+)"', repl, text)
    text = re.sub(r"^test-harness\s*=.*\n", "", text, flags=re.M)
    manifest.write_text(text)

    # Stub build.sk in the scratch copy so compiler_inputs.sh relative paths
    # aren't needed and hashing the repo doesn't skew incremental edit timings.
    (pkg_dir / "build.sk").write_text(
        "fun main(): void {\n"
        '  print_string("skargo:skc-env=GIT_COMMIT_HASH=bench0000");\n'
        '  print_string("skargo:skc-env=SKC_SRC_HASH=0000000000000000");\n'
        "}\n"
    )

    main_sk = _find_compiler_main_sk(pkg_dir)
    orig_main_text = main_sk.read_text()

    # Warm transitive dependencies once into deps_target.
    env = os.environ.copy()
    env["PATH"] = tc.env_path
    for dep in ("cli", "arparser", "toml"):
        dep_manifest = cfg.repo_root / "skiplang" / dep / "Skargo.toml"
        if not dep_manifest.is_file() or f"{dep} =" not in text:
            continue
        subprocess.run(
            [
                str(skargo),
                "build",
                "--lib",
                "--manifest-path",
                str(dep_manifest),
                "--target-dir",
                str(deps_target),
            ],
            env=env,
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )

    return {
        "skc": skc,
        "skargo": skargo,
        "pkg_dir": pkg_dir,
        "main_sk": main_sk,
        "deps_target": deps_target,
        "work_root": work_root,
        "orig_main_text": orig_main_text,
    }


def _run_skc_compiler_inc(
    prep: Dict[str, Any], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo: Path = prep["skargo"]
    pkg_dir: Path = prep["pkg_dir"]
    run_target = prep["work_root"] / "run-target"
    if run_target.exists():
        shutil.rmtree(run_target)
    shutil.copytree(prep["deps_target"], run_target)

    main_sk: Path = prep["main_sk"]
    main_sk.write_text(prep["orig_main_text"])

    env = {"PATH": tc.env_path}
    cmd = [
        str(skargo),
        "build",
        "--bin",
        "skc",
        "--manifest-path",
        str(pkg_dir / "Skargo.toml"),
        "--target-dir",
        str(run_target),
    ]

    cold = run_timed_subprocess(cmd, env=env, capture_gc_stats=True)
    state_mb = _find_state_db_mb(run_target)
    bin_path = run_target / "host" / "dev" / "skc"
    bin_mb = (
        bin_path.stat().st_size / (1024.0 * 1024.0)
        if bin_path.is_file()
        else 0.0
    )

    nonce = int(cold["wall_s"] * 1e6) % 100000 + 13
    _edit_compiler_main_body(main_sk, nonce)
    edit = run_timed_subprocess(cmd, env=env, capture_gc_stats=True)

    # Restore scratch main.sk so the copy remains clean between runs.
    main_sk.write_text(prep["orig_main_text"])

    out: Dict[str, MetricResult] = {
        "cold_wall_s": MetricResult.single(cold["wall_s"], "s", "lower", 5.0),
        "edit_wall_s": MetricResult.single(edit["wall_s"], "s", "lower", 5.0),
        "state_db_mb": MetricResult.single(state_mb, "MB", "lower", 3.0),
        "binary_mb": MetricResult.single(bin_mb, "MB", "lower", 2.0),
    }
    if cold["peak_rss_mb"] is not None:
        out["cold_rss_mb"] = MetricResult.single(
            cold["peak_rss_mb"], "MB", "lower", 5.0
        )
    if edit["peak_rss_mb"] is not None:
        out["edit_rss_mb"] = MetricResult.single(
            edit["peak_rss_mb"], "MB", "lower", 5.0
        )
    for k in ("gc_minor_ms", "gc_major_ms", "gc_total_ms"):
        if k in edit["gc_stats"]:
            out[f"edit_{k}"] = MetricResult.single(
                edit["gc_stats"][k], "ms", "lower", 5.0
            )
    return out


register(
    BenchmarkDef(
        id="compiler/skc-compiler-incremental-edit",
        suite="compiler",
        description="1-line body edit inside skiplang/compiler/src/ (cold --init + incremental --data rebuild)",
        source_paths=[
            "skiplang/compiler/src/*",
            "skiplang/compiler/src/backend/*",
            "skiplang/compiler/src/driver/*",
            "skiplang/prelude/src/skstore/*",
            "skiplang/prelude/runtime/palloc.c",
            "skiplang/prelude/runtime/gc_heap.c",
        ],
        prs=[2008, 2098],
        metrics_desc=[
            "cold_wall_s",
            "cold_rss_mb",
            "edit_wall_s",
            "edit_rss_mb",
            "state_db_mb",
            "binary_mb",
        ],
        prepare_fn=_prep_skc_compiler_inc,
        run_once_fn=_run_skc_compiler_inc,
        tags=["compiler", "incremental", "macro"],
        heavy=True,
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 16. compiler/skargo-no-link (faster bump-bootstrap: --no-thinlto & --no-link)
# ---------------------------------------------------------------------------


def _prep_skargo_no_link(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Dict[str, Any]:
    skc, skargo = ensure_skip_toolchain(cfg, tc)
    help_res = subprocess.run(
        [str(skargo), "build", "--help"],
        capture_output=True,
        text=True,
        env={"PATH": tc.env_path},
    )
    if "--no-link" not in (help_res.stdout + help_res.stderr):
        raise SkipBenchmark(f"{skargo} does not support --no-link")

    skc_help = subprocess.run(
        [str(skc), "--help"],
        capture_output=True,
        text=True,
        env={"PATH": tc.env_path},
    )
    skc_help_text = skc_help.stdout + skc_help.stderr
    has_no_thinlto = "--thinlto" in skc_help_text
    has_ir_units = "llvm-ir-units" in skc_help_text

    work_root = cfg.build_dir / f"skargo-no-link-{tag}"
    deps_target = work_root / "deps-target"
    manifest = cfg.repo_root / "skiplang" / "compiler" / "Skargo.toml"
    env = os.environ.copy()
    env["PATH"] = tc.env_path

    # Pre-warm --release --one-shot --lib deps so timed runs isolate the
    # skfmt binary build itself without rebuilding std/skc-lib.
    subprocess.run(
        [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--lib",
            "--manifest-path",
            str(manifest),
            "--target-dir",
            str(deps_target),
        ],
        env=env,
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    deps_no_thinlto: Optional[Path] = None
    if has_no_thinlto:
        deps_no_thinlto = work_root / "deps-target-no-thinlto"
        subprocess.run(
            [
                str(skargo),
                "build",
                "--release",
                "--one-shot",
                "--lib",
                "--skcopt=--no-thinlto",
                "--manifest-path",
                str(manifest),
                "--target-dir",
                str(deps_no_thinlto),
            ],
            env=env,
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    return {
        "skc": skc,
        "skargo": skargo,
        "manifest": manifest,
        "deps_target": deps_target,
        "deps_no_thinlto": deps_no_thinlto,
        "work_root": work_root,
        "has_no_thinlto": has_no_thinlto,
        "has_ir_units": has_ir_units,
    }


def _copy_prewarmed_target(deps_target: Path, run_target: Path) -> None:
    if run_target.exists():
        shutil.rmtree(run_target)
    shutil.copytree(deps_target, run_target)


def _run_skargo_no_link(
    prep: Dict[str, Any], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo: Path = prep["skargo"]
    manifest: Path = prep["manifest"]
    env = {"PATH": tc.env_path}

    full_target = prep["work_root"] / "run-full-link"
    _copy_prewarmed_target(prep["deps_target"], full_target)
    full_res = run_timed_subprocess(
        [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--bin",
            "skfmt",
            "--manifest-path",
            str(manifest),
            "--target-dir",
            str(full_target),
        ],
        env=env,
    )

    nolink_target = prep["work_root"] / "run-no-link"
    _copy_prewarmed_target(prep["deps_target"], nolink_target)
    nolink_res = run_timed_subprocess(
        [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--no-link",
            "--bin",
            "skfmt",
            "--manifest-path",
            str(manifest),
            "--target-dir",
            str(nolink_target),
        ],
        env=env,
    )

    if (nolink_target / "host" / "release" / "skfmt").is_file():
        raise RuntimeError(
            "skargo build --no-link unexpectedly produced a linked binary"
        )
    deps_dir = nolink_target / "host" / "release" / "deps"
    ll_files = list(deps_dir.rglob("*.ll"))
    if not ll_files:
        raise RuntimeError("skargo build --no-link emitted no .ll IR files")
    if prep["has_ir_units"]:
        o_files = list(deps_dir.glob("skfmt-*.objs/*.o"))
        if o_files:
            raise RuntimeError(
                "skargo build --no-link with --emit=llvm-ir-units produced .o files"
            )

    full_s = full_res["wall_s"]
    nolink_s = nolink_res["wall_s"]
    nolink_saved_pct = (
        ((full_s - nolink_s) / full_s * 100.0) if full_s > 0.0 else 0.0
    )

    out: Dict[str, MetricResult] = {
        "full_link_s": MetricResult.single(full_s, "s", "lower", 5.0),
        "no_link_s": MetricResult.single(nolink_s, "s", "lower", 5.0),
        "no_link_saved_pct": MetricResult.single(
            nolink_saved_pct, "%", "higher", 5.0
        ),
    }

    if prep["has_no_thinlto"] and prep["deps_no_thinlto"] is not None:
        nt_target = prep["work_root"] / "run-no-thinlto"
        _copy_prewarmed_target(prep["deps_no_thinlto"], nt_target)
        nt_res = run_timed_subprocess(
            [
                str(skargo),
                "build",
                "--release",
                "--one-shot",
                "--skcopt=--no-thinlto",
                "--bin",
                "skfmt",
                "--manifest-path",
                str(manifest),
                "--target-dir",
                str(nt_target),
            ],
            env=env,
        )
        nt_s = nt_res["wall_s"]
        nt_saved_pct = (
            ((full_s - nt_s) / full_s * 100.0) if full_s > 0.0 else 0.0
        )
        out["no_thinlto_s"] = MetricResult.single(nt_s, "s", "lower", 5.0)
        out["no_thinlto_saved_pct"] = MetricResult.single(
            nt_saved_pct, "%", "higher", 5.0
        )

    if full_res["peak_rss_mb"] is not None:
        out["full_link_rss_mb"] = MetricResult.single(
            full_res["peak_rss_mb"], "MB", "lower", 5.0
        )
    if nolink_res["peak_rss_mb"] is not None:
        out["no_link_rss_mb"] = MetricResult.single(
            nolink_res["peak_rss_mb"], "MB", "lower", 5.0
        )
    return out


register(
    BenchmarkDef(
        id="compiler/skargo-no-link",
        suite="compiler",
        description=(
            "skargo build --release --one-shot --bin skfmt: full ThinLTO link "
            "vs --no-thinlto vs --no-link (--emit=llvm-ir-units)"
        ),
        source_paths=[
            "skiplang/compiler/src/backend/Link.sk",
            "skiplang/compiler/src/backend/Pipeline.sk",
            "skiplang/compiler/src/backend/ContextGraphPipeline.sk",
            "skiplang/skargo/src/build_runner.sk",
            "skiplang/skargo/src/commands/build.sk",
            "skiplang/skargo/src/compile_options.sk",
            "skiplang/compiler/Makefile",
            "bin/bump_bootstrap.sh",
        ],
        prs=[],
        metrics_desc=[
            "full_link_s",
            "no_thinlto_s",
            "no_link_s",
            "no_thinlto_saved_pct",
            "no_link_saved_pct",
            "full_link_rss_mb",
            "no_link_rss_mb",
        ],
        prepare_fn=_prep_skargo_no_link,
        run_once_fn=_run_skargo_no_link,
        tags=["skargo", "compiler", "bootstrap"],
        default_runs=3,
        default_warmup=0,
    )
)
