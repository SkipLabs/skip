"""Suite: skdb — Native & Wasm SKDB query/insert/marshalling benchmarks."""

from __future__ import annotations

import os
import subprocess
from pathlib import Path
from typing import Dict, Tuple

from .bench_harness import (
    BENCH_ROOT,
    MetricResult,
    RunConfig,
    SkipBenchmark,
    Toolchain,
    ensure_skip_toolchain,
    parse_json_metrics,
    run_timed_subprocess,
)
from .catalog import BenchmarkDef, register

# ---------------------------------------------------------------------------
# 1 & 2. skdb/wasm-ojs-float & skdb/wasm-ojs-int64 (PR #1720, #1722)
# ---------------------------------------------------------------------------


def _make_skdb_wasm_bench(
    mode: str, desc: str, prs: list[int], metrics: list[str]
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        if not tc.node:
            raise SkipBenchmark("node not found")
        entry = cfg.repo_root / "sql" / "ts" / "dist" / "src" / "node.js"
        if not entry.is_file():
            raise SkipBenchmark(
                "sql/ts/dist/src/node.js not built (run `cd sql/ts && npm run build` first)"
            )
        return entry

    def run_once(
        entry: Path, cfg: RunConfig, tc: Toolchain
    ) -> Dict[str, MetricResult]:
        assert tc.node is not None
        cmd = [
            tc.node,
            str(BENCH_ROOT / "skdb" / "bench_skdb_wasm.mjs"),
            mode,
            str(entry),
        ]
        if cfg.quick:
            cmd.append("--quick")
        out = subprocess.check_output(cmd, text=True)
        return parse_json_metrics(out)

    register(
        BenchmarkDef(
            id=f"skdb/wasm-ojs-{mode}",
            suite="skdb",
            description=desc,
            source_paths=[
                "sql/src/SqlValue.sk",
                "sql/ts/src/skdb_skdb.ts",
                "skiplang/prelude/runtime/string.c",
                "skiplang/prelude/runtime/ryu/*",
            ],
            prs=prs,
            metrics_desc=metrics,
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["skdb", "wasm", "js"],
            default_runs=3,
            default_warmup=0,
        )
    )


_make_skdb_wasm_bench(
    "float",
    "Wasm SKDB -> JS object marshalling of 8192 17-digit FLOAT rows (raw f64)",
    [1288, 1720],
    ["select_float_ms", "us_per_row", "count_control_ms"],
)
_make_skdb_wasm_bench(
    "int64",
    "Wasm SKDB -> JS object marshalling of 8192 out-of-int32 INT64 rows (raw i64)",
    [1722],
    ["select_int64_ms", "us_per_row"],
)


# ---------------------------------------------------------------------------
# 3. skdb/native-query-and-insert (PR #2035, #2039)
# ---------------------------------------------------------------------------


def _prep_skdb_native(
    cfg: RunConfig, tc: Toolchain, tag: str
) -> Tuple[Path, Path]:
    # Prefer prebuilt release skdb if present, else build into benchmarks/.build.
    for cand in (
        cfg.repo_root / "sql" / "target" / "host" / "release" / "skdb",
        cfg.repo_root / "build" / "skdb",
    ):
        if cand.is_file() and os.access(cand, os.X_OK):
            work = cfg.build_dir / f"skdb-native-{tag}"
            work.mkdir(parents=True, exist_ok=True)
            return cand, work

    _, skargo = ensure_skip_toolchain(cfg, tc)
    work = cfg.build_dir / f"skdb-native-{tag}"
    target_dir = work / "target"
    skdb_bin = target_dir / "host" / "release" / "skdb"
    if not skdb_bin.is_file():
        env = os.environ.copy()
        env["PATH"] = tc.env_path
        cmd = [
            str(skargo),
            "build",
            "--release",
            "--one-shot",
            "--bin",
            "skdb",
            "--manifest-path",
            str(cfg.repo_root / "sql" / "Skargo.toml"),
            "--target-dir",
            str(target_dir),
        ]
        subprocess.run(
            cmd,
            env=env,
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    return skdb_bin, work


def _run_skdb_native(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skdb_bin, work = prep
    n_rows = 4000 if cfg.quick else 20000
    sql_lines = [
        "CREATE TABLE items (id INTEGER PRIMARY KEY, grp INTEGER, val FLOAT, label TEXT);",
        "CREATE INDEX idx_grp ON items(grp);",
        "CREATE REACTIVE VIEW grp_sums AS SELECT grp, count(*), sum(val) FROM items GROUP BY grp;",
        "BEGIN TRANSACTION;",
    ]
    for i in range(n_rows):
        sql_lines.append(
            f"INSERT INTO items VALUES ({i}, {i % 64}, {(i * 1.375):.6f}, 'item_{i % 256}');"
        )
    sql_lines.append("COMMIT;")
    sql_lines.append(
        "SELECT grp, count(*), sum(val) FROM items GROUP BY grp ORDER BY grp;"
    )
    sql_lines.append("SELECT count(*) FROM grp_sums;")
    sql_path = work / "workload.sql"
    sql_path.write_text("\n".join(sql_lines) + "\n")

    # Run against an anonymous in-memory heap (no persistent file leftovers).
    cmd = [
        "bash",
        "-c",
        f'"{skdb_bin}" < "{sql_path}" >/dev/null',
    ]
    res = run_timed_subprocess(cmd, capture_gc_stats=True)
    out: Dict[str, MetricResult] = {
        "wall_ms": MetricResult.single(
            res["wall_s"] * 1000.0, "ms", "lower", 5.0
        ),
    }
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
        id="skdb/native-query-and-insert",
        suite="skdb",
        description="Native skdb: 20k bulk insert + indexed GROUP BY + reactive view (wall, RSS, GC)",
        source_paths=[
            "sql/src/*",
            "skiplang/prelude/src/skstore/*",
            "skiplang/prelude/runtime/gc_heap.c",
        ],
        prs=[2035, 2036, 2039],
        metrics_desc=["wall_ms", "peak_rss_mb", "gc_total_ms"],
        prepare_fn=_prep_skdb_native,
        run_once_fn=_run_skdb_native,
        tags=["skdb", "native"],
        default_runs=3,
        default_warmup=1,
    )
)
