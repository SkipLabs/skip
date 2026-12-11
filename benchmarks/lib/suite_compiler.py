"""Suite: compiler — skc, skfmt, skargo, codegen-units, IR/vtable metrics, Wasm LTO."""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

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
            "skiplang/compiler/src/skfmt.sk",
            "skiplang/compiler/src/SkipParser.sk",
            "skiplang/compiler/src/SkipLexer.sk",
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
                "skiplang/compiler/src/reactive/*",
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
# 5. compiler/skc-codegen-units (PR #2082)
# ---------------------------------------------------------------------------


def _prep_codegen_units(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Dict[str, Any]:
    return _prep_skargo_scratch(cfg, tc, tag, profile="release", one_shot=True)


def _run_codegen_units(
    prep: Dict[str, Any], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skargo: Path = prep["skargo"]
    pkg_dir: Path = prep["pkg_dir"]
    env = {"PATH": tc.env_path}
    out: Dict[str, MetricResult] = {}
    cgus = (1, 4) if cfg.quick else (1, 4, 8)
    for cgu in cgus:
        run_target = prep["work_root"] / f"run-cgu-{cgu}"
        _copy_deps_target(prep["deps_target"], run_target)
        cmd = [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--bin",
            "skargo",
            f"--skcopt=--codegen-units={cgu}",
            "--manifest-path",
            str(pkg_dir / "Skargo.toml"),
            "--target-dir",
            str(run_target),
        ]
        res = run_timed_subprocess(cmd, env=env)
        out[f"cgu{cgu}_wall_s"] = MetricResult.single(
            res["wall_s"], "s", "lower", 5.0
        )
        if cgu == cgus[-1]:
            if res["peak_rss_mb"] is not None:
                out[f"cgu{cgu}_rss_mb"] = MetricResult.single(
                    res["peak_rss_mb"], "MB", "lower", 5.0
                )
            bin_path = run_target / "host" / "release" / "skargo"
            if bin_path.is_file():
                out["binary_kb"] = MetricResult.single(
                    bin_path.stat().st_size / 1024.0, "KB", "lower", 2.0
                )
    return out


register(
    BenchmarkDef(
        id="compiler/skc-codegen-units",
        suite="compiler",
        description="Native --one-shot --release build comparing --codegen-units=1, 4, 8",
        source_paths=[
            "skiplang/compiler/src/AsmOutput.sk",
            "skiplang/compiler/src/AsmEmit.sk",
            "skiplang/compiler/src/compile.sk",
            "skiplang/compiler/src/ReleaseBuild.sk",
        ],
        prs=[2082],
        metrics_desc=[
            "cgu1_wall_s",
            "cgu4_wall_s",
            "cgu8_wall_s",
            "cgu8_rss_mb",
            "binary_kb",
        ],
        prepare_fn=_prep_codegen_units,
        run_once_fn=_run_codegen_units,
        tags=["compiler", "codegen"],
        default_runs=3,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 6. compiler/skc-vtable-and-ir-metrics (PR #1730, #2040, #2048, #2060, #2101)
# Non-timing deterministic structural codegen metrics!
# ---------------------------------------------------------------------------


def _prep_vtable_ir(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path]:
    skc, _ = ensure_skip_toolchain(cfg, tc)
    work = cfg.build_dir / f"ir-metrics-{tag}"
    work.mkdir(parents=True, exist_ok=True)
    return skc, work


def _run_vtable_ir(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skc, work = prep
    env = {"PATH": tc.env_path}
    # Compile bench_prelude.sk (exercises Iterator combinators, Array bounds
    # loops, String intrinsics, SortedMap/SortedSet, RadixTreeVector) with
    # --one-shot --release -O2 --split-support-module --emit=llvm-ir.
    ll_out = work / "prelude_bench.ll"
    vt_out = work / "prelude_bench.vtables.ll"
    for p in (ll_out, vt_out):
        p.unlink(missing_ok=True)

    # Locate libstd.sklib adjacent to skc (stage0/lib or stage1/lib).
    lib_dir = skc.parent.parent / "lib"
    cmd = [
        str(skc),
        "--one-shot",
        "--no-incremental-backend",
        "--release",
        "-O2",
        "--split-support-module",
        "--emit=llvm-ir",
        "-o",
        str(ll_out),
    ]
    if (lib_dir / "libstd.sklib").is_file():
        cmd.extend(["--sysroot", str(lib_dir)])
    cmd.append(str(BENCH_ROOT / "prelude" / "bench_prelude.sk"))

    res = run_timed_subprocess(cmd, env=env)
    ll_text = ll_out.read_text(errors="replace") if ll_out.is_file() else ""
    vt_text = vt_out.read_text(errors="replace") if vt_out.is_file() else ""

    if not vt_text:
        m_vt = re.search(r"^@\.allVTables\s*=.*?^\}", ll_text, re.M | re.S)
        if m_vt:
            vt_text = m_vt.group(0)

    ir_mb = (
        ll_out.stat().st_size / (1024.0 * 1024.0) if ll_out.is_file() else 0.0
    )
    vt_kb = len(vt_text.encode("utf-8")) / 1024.0

    defined_fns = len(re.findall(r"^define\b", ll_text, re.M))
    vtable_slots = len(re.findall(r"\bptr @", vt_text))
    iter_vtable_slots = len(re.findall(r"\bptr @[^\s,]*Iterator", vt_text))
    iter_map_fns = len(
        re.findall(r"^define\b[^\n]*Iterator[^\n]*map", ll_text, re.M)
    )
    throw_oob = len(re.findall(r"throwOutOfBounds", ll_text))

    return {
        "emit_wall_s": MetricResult.single(res["wall_s"], "s", "lower", 5.0),
        "ir_mb": MetricResult.single(ir_mb, "MB", "lower", 1.0),
        "vtables_kb": MetricResult.single(vt_kb, "KB", "lower", 1.0),
        "defined_fns": MetricResult.single(defined_fns, "fns", "lower", 0.5),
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
        description="Deterministic LLVM IR size, vtable slots, Iterator slots, defined fns, OOB checks",
        source_paths=[
            "skiplang/compiler/src/specialize.sk",
            "skiplang/compiler/src/optinfo.sk",
            "skiplang/compiler/src/bounds.sk",
            "skiplang/compiler/src/skipNaming.sk",
            "skiplang/compiler/src/skipTyping.sk",
            "skiplang/compiler/src/AsmOutput.sk",
            "skiplang/prelude/src/core/language/Iterator.sk",
        ],
        prs=[1730, 2040, 2048, 2060, 2101],
        metrics_desc=[
            "emit_wall_s",
            "ir_mb",
            "vtables_kb",
            "defined_fns",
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
            "skiplang/compiler/src/compile.sk",
            "skiplang/compiler/src/reactive/Link.sk",
            "skiplang/prelude/build.sk",
            "skiplang/prelude/preamble/preamble32.ll",
        ],
        prs=[1731, 1912, 1918, 2039],
        metrics_desc=["dev_wall_s", "dev_wasm_kb", "rel_wall_s", "rel_wasm_kb"],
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
    elif cfg.skip_mode == "no-gc":
        cmd.append("--skcopt=--no-gc")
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
            "skiplang/compiler/src/reactive/*",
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
# 10. compiler/skc-phase-timings (fine-grained per-phase compiler profiling)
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

    # Top-level compiler phases from SKC_TIME_PHASES
    add_ms(
        "frontend_ms",
        phases_ns.get("release/frontend", phases_ns.get("next/frontend", 0)),
    )
    add_ms(
        "outer_ms",
        phases_ns.get("release/outer", phases_ns.get("outer/makeOuter", 0)),
    )
    add_ms("specialize_ms", phases_ns.get("release/specialize", 0))
    add_ms("assemble_ms", phases_ns.get("release/assemble", 0))

    opt_ns = sum(
        v for k, v in phases_ns.items() if k.startswith("release/optimize-")
    )
    add_ms("optimize_ms", opt_ns)

    lower_ns = phases_ns.get("native/lower_functions", 0) + phases_ns.get(
        "native/layout_vtables", 0
    )
    add_ms("lower_ms", lower_ns)

    codegen_ns = (
        phases_ns.get("native/create_asm_graph", 0)
        + phases_ns.get("native/merge_asm_graph", 0)
        + phases_ns.get("native/create_asm_symbols", 0)
        + phases_ns.get("native/write_asm_files", 0)
        + phases_ns.get("native/compile_asm_files", 0)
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
# 11. compiler/skc-compiler-incremental-edit (heavy — 1-line edit inside skc)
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

    orig_main_text = (pkg_dir / "src" / "main.sk").read_text()

    # Warm transitive dependencies (std, cli, arparser) once into deps_target.
    env = os.environ.copy()
    env["PATH"] = tc.env_path
    for dep in ("cli", "arparser"):
        subprocess.run(
            [
                str(skargo),
                "build",
                "--lib",
                "--manifest-path",
                str(cfg.repo_root / "skiplang" / dep / "Skargo.toml"),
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

    main_sk = pkg_dir / "src" / "main.sk"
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
            "skiplang/compiler/src/reactive/*",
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
