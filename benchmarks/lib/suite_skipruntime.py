"""Suite: skipruntime — Reactive TypeScript runtime (Wasm, N-API native addon, Bun)."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Dict, Optional, Tuple

from .bench_harness import (
    BENCH_ROOT,
    MetricResult,
    RunConfig,
    SkipBenchmark,
    Toolchain,
    parse_json_metrics,
    run_timed_subprocess,
)
from .catalog import BenchmarkDef, register

_SKIPRUNTIME_TS_BUILT: set[Path] = set()


def _should_auto_build(cfg: RunConfig) -> bool:
    return (
        bool(getattr(cfg, "build_skipruntime", False))
        or os.environ.get("BENCH_BUILD_SKIPRUNTIME") == "1"
    )


def _auto_build_skipruntime(cfg: RunConfig, tc: Toolchain) -> None:
    """Build skipruntime-ts workspaces via Make (never bare npm per AGENTS.md)."""
    repo_root = cfg.repo_root.resolve()
    if repo_root in _SKIPRUNTIME_TS_BUILT:
        return
    env = os.environ.copy()
    env["PATH"] = tc.env_path
    cmd = ["make", "-C", str(repo_root / "skipruntime-ts"), "build"]
    if cfg.verbose:
        print(f"[build] {' '.join(cmd)}", file=sys.stderr)
    proc = subprocess.run(
        cmd,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"make -C skipruntime-ts build failed (exit {proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout[-2000:]}\nSTDERR:\n{proc.stderr[-2000:]}"
        )
    _SKIPRUNTIME_TS_BUILT.add(repo_root)


def _wasm_artifacts(repo_root: Path) -> Tuple[Path, Path, Path, Path]:
    base = repo_root / "skipruntime-ts"
    return (
        base / "wasm" / "dist" / "src" / "node.js",
        base / "wasm" / "dist" / "src" / "libskipruntime.wasm",
        base / "core" / "dist" / "src" / "index.js",
        base / "helpers" / "dist" / "src" / "index.js",
    )


def _native_artifacts(repo_root: Path) -> Tuple[Path, Path, Path, Path]:
    base = repo_root / "skipruntime-ts"
    return (
        base / "addon" / "dist" / "index.js",
        base / "addon" / "build" / "Release" / "skip_runtime.node",
        base / "core" / "dist" / "src" / "index.js",
        base / "helpers" / "dist" / "src" / "index.js",
    )


def _native_lib_env(repo_root: Path, tc: Toolchain) -> Dict[str, str]:
    env: Dict[str, str] = {"PATH": tc.env_path}
    lib_dir = str((repo_root / "build" / "skipruntime").resolve())
    for var in ("LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH"):
        prev = os.environ.get(var, "")
        env[var] = f"{lib_dir}{os.pathsep}{prev}" if prev else lib_dir
    return env


def _run_js_driver(
    runner_bin: str,
    runtime_kind: str,
    runtime_entry: Path,
    core_entry: Path,
    helpers_entry: Optional[Path],
    cfg: RunConfig,
    tc: Toolchain,
) -> Dict[str, MetricResult]:
    cmd = [
        runner_bin,
        str(BENCH_ROOT / "skipruntime" / "bench_skipruntime.mjs"),
        runtime_kind,
        str(runtime_entry),
        str(core_entry),
    ]
    if helpers_entry is not None and helpers_entry.is_file():
        cmd.append(str(helpers_entry))
    if cfg.quick:
        cmd.append("--quick")
    env = (
        _native_lib_env(cfg.repo_root, tc)
        if runtime_kind == "native"
        else {"PATH": tc.env_path}
    )
    res = run_timed_subprocess(cmd, env=env)
    out = parse_json_metrics(res["stdout"])
    if res["peak_rss_mb"] is not None:
        out["peak_rss_mb"] = MetricResult.single(
            res["peak_rss_mb"], "MB", better="lower", regression_pct=5.0
        )
    return out


# ---------------------------------------------------------------------------
# 1. skipruntime/wasm-roundtrip-and-fanout
# ---------------------------------------------------------------------------


def _prep_wasm(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[str, Path, Path, Path]:
    if not tc.node:
        raise SkipBenchmark("node not found in PATH")
    node_entry, wasm_bin, core_entry, helpers_entry = _wasm_artifacts(
        cfg.repo_root
    )
    if not (
        node_entry.is_file() and wasm_bin.is_file() and core_entry.is_file()
    ):
        if _should_auto_build(cfg):
            _auto_build_skipruntime(cfg, tc)
        else:
            raise SkipBenchmark(
                "skipruntime-ts Wasm dist not built "
                "(run `make test-skipruntime-ts` or pass --build-skipruntime "
                "/ BENCH_BUILD_SKIPRUNTIME=1)"
            )
    if not (
        node_entry.is_file() and wasm_bin.is_file() and core_entry.is_file()
    ):
        raise SkipBenchmark(
            "skipruntime-ts Wasm artifacts still missing after build "
            f"({node_entry})"
        )
    return tc.node, node_entry, core_entry, helpers_entry


def _run_wasm(
    prep: Tuple[str, Path, Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    node_bin, node_entry, core_entry, helpers_entry = prep
    return _run_js_driver(
        node_bin, "wasm", node_entry, core_entry, helpers_entry, cfg, tc
    )


register(
    BenchmarkDef(
        id="skipruntime/wasm-roundtrip-and-fanout",
        suite="skipruntime",
        description=(
            "@skipruntime/wasm: batch ingest, reactive map/mapReduce fanout "
            "reads, and incremental single/batch updates in Node"
        ),
        source_paths=[
            "skipruntime-ts/wasm/src/*",
            "skipruntime-ts/core/src/*",
            "skipruntime-ts/helpers/src/*",
            "skipruntime-ts/skiplang/core/src/*",
            "skipruntime-ts/skiplang/ffi/src/*",
            "skiplang/prelude/ts/*",
            "skiplang/skjson/ts/*",
        ],
        prs=[],
        metrics_desc=[
            "ingest_ms",
            "fanout_query_ms",
            "incremental_update_ms",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_wasm,
        run_once_fn=_run_wasm,
        tags=["skipruntime", "wasm", "js"],
        default_runs=3,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 2. skipruntime/native-addon-roundtrip-and-fanout
# ---------------------------------------------------------------------------


def _prep_native(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[str, Path, Path, Path]:
    if not tc.node:
        raise SkipBenchmark("node not found in PATH")
    addon_entry, addon_node, core_entry, helpers_entry = _native_artifacts(
        cfg.repo_root
    )
    if not (
        addon_entry.is_file() and addon_node.is_file() and core_entry.is_file()
    ):
        if _should_auto_build(cfg):
            _auto_build_skipruntime(cfg, tc)
        else:
            raise SkipBenchmark(
                "skipruntime-ts native addon not built "
                "(run `make test-skipruntime-ts` or pass --build-skipruntime "
                "/ BENCH_BUILD_SKIPRUNTIME=1)"
            )
    if not (
        addon_entry.is_file() and addon_node.is_file() and core_entry.is_file()
    ):
        raise SkipBenchmark(
            "skipruntime-ts native addon artifacts missing "
            f"(expected {addon_entry} and {addon_node})"
        )
    return tc.node, addon_entry, core_entry, helpers_entry


def _run_native(
    prep: Tuple[str, Path, Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    node_bin, addon_entry, core_entry, helpers_entry = prep
    return _run_js_driver(
        node_bin, "native", addon_entry, core_entry, helpers_entry, cfg, tc
    )


register(
    BenchmarkDef(
        id="skipruntime/native-addon-roundtrip-and-fanout",
        suite="skipruntime",
        description=(
            "@skipruntime/native (N-API addon): batch ingest, reactive "
            "map/mapReduce fanout reads, and incremental updates in Node"
        ),
        source_paths=[
            "skipruntime-ts/addon/src/*",
            "skipruntime-ts/core/src/*",
            "skipruntime-ts/helpers/src/*",
            "skipruntime-ts/skiplang/core/src/*",
            "skipruntime-ts/skiplang/ffi/src/*",
        ],
        prs=[],
        metrics_desc=[
            "ingest_ms",
            "fanout_query_ms",
            "incremental_update_ms",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_native,
        run_once_fn=_run_native,
        tags=["skipruntime", "native", "js"],
        default_runs=3,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 3. skipruntime/bun-roundtrip
# ---------------------------------------------------------------------------


def _prep_bun(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[str, str, Path, Path, Path]:
    bun_bin = shutil.which("bun")
    if not bun_bin:
        raise SkipBenchmark("bun not found in PATH")

    wasm_entry, wasm_bin, core_entry, helpers_entry = _wasm_artifacts(
        cfg.repo_root
    )
    addon_entry, addon_node, _, _ = _native_artifacts(cfg.repo_root)

    wasm_ready = (
        wasm_entry.is_file() and wasm_bin.is_file() and core_entry.is_file()
    )
    native_ready = (
        addon_entry.is_file() and addon_node.is_file() and core_entry.is_file()
    )

    if not (wasm_ready or native_ready):
        if _should_auto_build(cfg):
            _auto_build_skipruntime(cfg, tc)
            wasm_ready = (
                wasm_entry.is_file()
                and wasm_bin.is_file()
                and core_entry.is_file()
            )
            native_ready = (
                addon_entry.is_file()
                and addon_node.is_file()
                and core_entry.is_file()
            )
        else:
            raise SkipBenchmark(
                "skipruntime-ts dist not built for bun "
                "(run `make test-skipruntime-ts-bun` or pass "
                "--build-skipruntime / BENCH_BUILD_SKIPRUNTIME=1)"
            )

    if wasm_ready:
        return bun_bin, "wasm", wasm_entry, core_entry, helpers_entry
    if native_ready:
        return bun_bin, "native", addon_entry, core_entry, helpers_entry
    raise SkipBenchmark("skipruntime-ts dist artifacts missing after build")


def _run_bun(
    prep: Tuple[str, str, Path, Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    bun_bin, runtime_kind, runtime_entry, core_entry, helpers_entry = prep
    return _run_js_driver(
        bun_bin,
        runtime_kind,
        runtime_entry,
        core_entry,
        helpers_entry,
        cfg,
        tc,
    )


register(
    BenchmarkDef(
        id="skipruntime/bun-roundtrip",
        suite="skipruntime",
        description=(
            "@skipruntime under Bun: batch ingest, reactive fanout reads, "
            "and incremental updates"
        ),
        source_paths=[
            "skipruntime-ts/wasm/src/*",
            "skipruntime-ts/addon/src/*",
            "skipruntime-ts/core/src/*",
            "skipruntime-ts/helpers/src/*",
            "skipruntime-ts/skiplang/core/src/*",
            "skipruntime-ts/skiplang/ffi/src/*",
        ],
        prs=[],
        metrics_desc=[
            "ingest_ms",
            "fanout_query_ms",
            "incremental_update_ms",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_bun,
        run_once_fn=_run_bun,
        tags=["skipruntime", "bun", "js"],
        default_runs=3,
        default_warmup=0,
    )
)
