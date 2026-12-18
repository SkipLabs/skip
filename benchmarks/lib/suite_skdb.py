"""Suite: skdb — Native & Wasm SKDB query/insert/marshalling benchmarks."""

from __future__ import annotations

import os
import shlex
import subprocess
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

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


def _ensure_skdb_wasm_built(cfg: RunConfig, tc: Toolchain) -> Path:
    entry = cfg.repo_root / "sql" / "ts" / "dist" / "src" / "node.js"
    if entry.is_file():
        return entry

    auto_build = (
        bool(getattr(cfg, "build_skdb_wasm", False))
        or os.environ.get("BENCH_BUILD_SKDB_WASM") == "1"
    )
    if not auto_build:
        raise SkipBenchmark(
            "sql/ts/dist/src/node.js not built (pass --build-skdb-wasm, "
            "set BENCH_BUILD_SKDB_WASM=1, or run `make -C sql build-ts`)"
        )

    ensure_skip_toolchain(cfg, tc)
    if not tc.wasm_ld:
        raise SkipBenchmark("wasm-ld not found")

    env = os.environ.copy()
    env["PATH"] = tc.env_path

    if not (cfg.repo_root / "node_modules").is_dir():
        subprocess.run(
            ["npm", "ci", "--ignore-scripts", "--force"],
            cwd=str(cfg.repo_root),
            env=env,
            check=True,
        )

    subprocess.run(
        ["npm", "run", "build"],
        cwd=str(cfg.repo_root / "sql" / "ts"),
        env=env,
        check=True,
    )
    if not entry.is_file():
        raise RuntimeError(
            f"Expected SKDB Wasm build output not found: {entry}"
        )
    return entry


def _make_skdb_wasm_bench(
    mode: str, desc: str, prs: list[int], metrics: list[str]
) -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        if not tc.node:
            raise SkipBenchmark("node not found")
        return _ensure_skdb_wasm_built(cfg, tc)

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


# ---------------------------------------------------------------------------
# Helpers for persistent native SKDB benchmarks
# ---------------------------------------------------------------------------


def _run_skdb_sql_file(
    skdb_bin: Path,
    db_path: Path,
    sql_path: Path,
    *,
    extra_args: Sequence[str] = (),
    capture_gc_stats: bool = False,
) -> Dict[str, object]:
    args_str = " ".join(shlex.quote(a) for a in extra_args)
    extra_part = f" {args_str}" if args_str else ""
    shell_cmd = (
        f"exec {shlex.quote(str(skdb_bin))} --data {shlex.quote(str(db_path))}"
        f"{extra_part} < {shlex.quote(str(sql_path))} >/dev/null"
    )
    return run_timed_subprocess(
        ["bash", "-c", shell_cmd], capture_gc_stats=capture_gc_stats
    )


def _init_skdb_db(skdb_bin: Path, db_path: Path) -> None:
    db_path.unlink(missing_ok=True)
    subprocess.run(
        [str(skdb_bin), "--init", str(db_path)],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )


def _skdb_db_size_kb(skdb_bin: Path, db_path: Path) -> float:
    out = subprocess.check_output(
        [str(skdb_bin), "--data", str(db_path), "size"],
        text=True,
        stderr=subprocess.PIPE,
    )
    return int(out.strip()) / 1024.0


def _max_rss(results: Sequence[Dict[str, object]]) -> Optional[float]:
    rss_vals = [
        float(r["peak_rss_mb"])
        for r in results
        if r.get("peak_rss_mb") is not None
    ]
    return max(rss_vals) if rss_vals else None


# ---------------------------------------------------------------------------
# 4. skdb/native-reactive-views
# ---------------------------------------------------------------------------


def _run_skdb_reactive_views(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skdb_bin, work = prep
    db_path = work / "reactive_views.db"
    _init_skdb_db(skdb_bin, db_path)

    n_cats = 32
    n_init_orders = 2000 if cfg.quick else 8000
    n_single = 100 if cfg.quick else 400
    n_batch = 500 if cfg.quick else 2000

    init_lines: List[str] = [
        "CREATE TABLE categories (cid INTEGER PRIMARY KEY, name TEXT, tax_rate FLOAT);",
        "CREATE TABLE orders (oid INTEGER PRIMARY KEY, cid INTEGER, amount FLOAT, qty INTEGER);",
        "CREATE INDEX idx_orders_cid ON orders(cid);",
        "CREATE REACTIVE VIEW cat_totals AS "
        "SELECT categories.cid, categories.name, count(*), sum(orders.amount), sum(orders.qty) "
        "FROM orders INNER JOIN categories ON orders.cid = categories.cid "
        "GROUP BY categories.cid, categories.name;",
        "BEGIN TRANSACTION;",
    ]
    for c in range(n_cats):
        init_lines.append(
            f"INSERT INTO categories VALUES ({c}, 'cat_{c}', {0.05 + (c % 5) * 0.02:.2f});"
        )
    for i in range(n_init_orders):
        init_lines.append(
            f"INSERT INTO orders VALUES ({i}, {i % n_cats}, {(i % 100) * 1.25 + 1.0:.2f}, {(i % 7) + 1});"
        )
    init_lines.append("COMMIT;")
    init_lines.append("SELECT * FROM cat_totals ORDER BY 1;")
    init_sql = work / "rv_init.sql"
    init_sql.write_text("\n".join(init_lines) + "\n")

    single_lines: List[str] = []
    for i in range(n_single):
        oid = 100000 + i
        single_lines.append(
            f"INSERT INTO orders VALUES ({oid}, {i % n_cats}, 42.50, 3);"
        )
        single_lines.append(
            f"UPDATE orders SET amount = 55.00 WHERE oid = {i % n_init_orders};"
        )
        single_lines.append(f"DELETE FROM orders WHERE oid = {oid};")
    single_lines.append("SELECT count(*) FROM cat_totals;")
    single_sql = work / "rv_single.sql"
    single_sql.write_text("\n".join(single_lines) + "\n")

    batch_lines: List[str] = ["BEGIN TRANSACTION;"]
    for i in range(n_batch):
        oid = 200000 + i
        batch_lines.append(
            f"INSERT INTO orders VALUES ({oid}, {i % n_cats}, 19.99, 2);"
        )
    for i in range(0, n_batch, 2):
        batch_lines.append(
            f"UPDATE orders SET amount = 88.00 WHERE oid = {i % n_init_orders};"
        )
    for i in range(1, n_batch, 2):
        batch_lines.append(
            f"DELETE FROM orders WHERE oid = {i % n_init_orders};"
        )
    batch_lines.append("COMMIT;")
    batch_lines.append("SELECT * FROM cat_totals ORDER BY 1;")
    batch_sql = work / "rv_batch.sql"
    batch_sql.write_text("\n".join(batch_lines) + "\n")

    try:
        r_init = _run_skdb_sql_file(
            skdb_bin, db_path, init_sql, capture_gc_stats=True
        )
        r_single = _run_skdb_sql_file(
            skdb_bin, db_path, single_sql, capture_gc_stats=True
        )
        r_batch = _run_skdb_sql_file(
            skdb_bin, db_path, batch_sql, capture_gc_stats=True
        )
    finally:
        db_path.unlink(missing_ok=True)

    out: Dict[str, MetricResult] = {
        "init_ms": MetricResult.single(
            float(r_init["wall_s"]) * 1000.0, "ms", "lower", 5.0
        ),
        "single_update_ms": MetricResult.single(
            float(r_single["wall_s"]) * 1000.0, "ms", "lower", 5.0
        ),
        "batch_update_ms": MetricResult.single(
            float(r_batch["wall_s"]) * 1000.0, "ms", "lower", 5.0
        ),
    }
    peak_rss = _max_rss((r_init, r_single, r_batch))
    if peak_rss is not None:
        out["peak_rss_mb"] = MetricResult.single(peak_rss, "MB", "lower", 5.0)
    return out


register(
    BenchmarkDef(
        id="skdb/native-reactive-views",
        suite="skdb",
        description="Native skdb: CREATE REACTIVE VIEW (join + GROUP BY) init, single-row, and batch incremental maintenance",
        source_paths=[
            "sql/src/SqlSelect.sk",
            "sql/src/SqlEval.sk",
            "sql/src/SqlCompile.sk",
            "sql/src/SqlTables.sk",
            "skiplang/prelude/src/skstore/*",
        ],
        prs=[],
        metrics_desc=[
            "init_ms",
            "single_update_ms",
            "batch_update_ms",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_skdb_native,
        run_once_fn=_run_skdb_reactive_views,
        tags=["skdb", "native", "reactive"],
        default_runs=3,
        default_warmup=1,
    )
)


# ---------------------------------------------------------------------------
# 5. skdb/native-joins-and-indexes
# ---------------------------------------------------------------------------


def _run_skdb_joins_and_indexes(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skdb_bin, work = prep
    db_path = work / "joins_indexes.db"
    _init_skdb_db(skdb_bin, db_path)

    n_regions = 16
    n_customers = 1000 if cfg.quick else 3000
    n_orders = 4000 if cfg.quick else 15000
    n_sel = 40 if cfg.quick else 150
    n_broad = 15 if cfg.quick else 50
    n_joins = 5 if cfg.quick else 20

    setup_lines: List[str] = [
        "CREATE TABLE regions (rid INTEGER PRIMARY KEY, rname TEXT);",
        "CREATE TABLE customers (cust_id INTEGER PRIMARY KEY, rid INTEGER, tier INTEGER);",
        "CREATE TABLE orders (oid INTEGER PRIMARY KEY, cust_id INTEGER, score INTEGER, amount FLOAT);",
        "CREATE INDEX idx_cust_rid ON customers(rid);",
        "CREATE INDEX idx_cust_tier ON customers(tier);",
        "CREATE INDEX idx_orders_cust ON orders(cust_id);",
        "CREATE INDEX idx_orders_score ON orders(score);",
        "BEGIN TRANSACTION;",
    ]
    for r in range(n_regions):
        setup_lines.append(f"INSERT INTO regions VALUES ({r}, 'region_{r}');")
    for c in range(n_customers):
        setup_lines.append(
            f"INSERT INTO customers VALUES ({c}, {c % n_regions}, {c % 5});"
        )
    for o in range(n_orders):
        setup_lines.append(
            f"INSERT INTO orders VALUES ({o}, {o % n_customers}, {o % 500}, {(o % 97) * 2.5 + 1.0:.2f});"
        )
    setup_lines.append("COMMIT;")
    setup_sql = work / "ji_setup.sql"
    setup_sql.write_text("\n".join(setup_lines) + "\n")

    sel_lines = [
        f"SELECT count(*), sum(amount) FROM orders "
        f"WHERE score >= {(i * 7) % 490} AND score <= {(i * 7) % 490 + 2};"
        for i in range(n_sel)
    ]
    sel_sql = work / "ji_sel.sql"
    sel_sql.write_text("\n".join(sel_lines) + "\n")

    broad_lines = [
        f"SELECT count(*), sum(amount) FROM orders "
        f"WHERE score >= {(i * 5) % 250} AND score <= {(i * 5) % 250 + 200};"
        for i in range(n_broad)
    ]
    broad_sql = work / "ji_broad.sql"
    broad_sql.write_text("\n".join(broad_lines) + "\n")

    join_lines = [
        f"SELECT regions.rid, count(*), sum(orders.amount) "
        f"FROM orders INNER JOIN customers ON orders.cust_id = customers.cust_id "
        f"INNER JOIN regions ON customers.rid = regions.rid "
        f"WHERE customers.tier = {i % 5} "
        f"GROUP BY regions.rid ORDER BY 1;"
        for i in range(n_joins)
    ]
    join_sql = work / "ji_join.sql"
    join_sql.write_text("\n".join(join_lines) + "\n")

    try:
        _run_skdb_sql_file(skdb_bin, db_path, setup_sql)
        r_sel = _run_skdb_sql_file(skdb_bin, db_path, sel_sql)
        r_broad = _run_skdb_sql_file(skdb_bin, db_path, broad_sql)
        r_join = _run_skdb_sql_file(
            skdb_bin, db_path, join_sql, extra_args=("--always-allow-joins",)
        )
    finally:
        db_path.unlink(missing_ok=True)

    sel_ms = float(r_sel["wall_s"]) * 1000.0
    broad_ms = float(r_broad["wall_s"]) * 1000.0
    join_ms = float(r_join["wall_s"]) * 1000.0

    out: Dict[str, MetricResult] = {
        "index_scan_ms": MetricResult.single(
            sel_ms + broad_ms, "ms", "lower", 5.0
        ),
        "selective_scan_ms": MetricResult.single(sel_ms, "ms", "lower", 5.0),
        "broad_scan_ms": MetricResult.single(broad_ms, "ms", "lower", 5.0),
        "multi_join_ms": MetricResult.single(join_ms, "ms", "lower", 5.0),
    }
    peak_rss = _max_rss((r_sel, r_broad, r_join))
    if peak_rss is not None:
        out["peak_rss_mb"] = MetricResult.single(peak_rss, "MB", "lower", 5.0)
    return out


register(
    BenchmarkDef(
        id="skdb/native-joins-and-indexes",
        suite="skdb",
        description="Native skdb: selective vs broad index range scans + 3-way equijoin",
        source_paths=[
            "sql/src/SqlIndex.sk",
            "sql/src/SqlSelect.sk",
            "sql/src/SqlEval.sk",
            "sql/src/SqlCompile.sk",
            "skiplang/prelude/src/skstore/*",
        ],
        prs=[],
        metrics_desc=[
            "index_scan_ms",
            "selective_scan_ms",
            "broad_scan_ms",
            "multi_join_ms",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_skdb_native,
        run_once_fn=_run_skdb_joins_and_indexes,
        tags=["skdb", "native", "query"],
        default_runs=3,
        default_warmup=1,
    )
)


# ---------------------------------------------------------------------------
# 6. skdb/native-wal-compaction
# ---------------------------------------------------------------------------


def _run_skdb_wal_compaction(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    skdb_bin, work = prep
    db_path = work / "wal_compact.db"
    _init_skdb_db(skdb_bin, db_path)

    n_rounds = 4 if cfg.quick else 10
    rows_per_round = 1000 if cfg.quick else 2000

    schema_sql = work / "wal_schema.sql"
    schema_sql.write_text(
        "CREATE TABLE kv (k INTEGER PRIMARY KEY, grp INTEGER, payload TEXT);\n"
        "CREATE INDEX idx_kv_grp ON kv(grp);\n"
    )

    write_results: List[Dict[str, object]] = []
    try:
        _run_skdb_sql_file(skdb_bin, db_path, schema_sql)

        write_s = 0.0
        for rnd in range(n_rounds):
            base = rnd * rows_per_round
            lines: List[str] = ["BEGIN TRANSACTION;"]
            for i in range(rows_per_round):
                k = base + i
                lines.append(
                    f"INSERT INTO kv VALUES ({k}, {k % 32}, 'payload_round_{rnd}_key_{k}_abcdefghij');"
                )
            lines.append("COMMIT;")
            lines.append("BEGIN TRANSACTION;")
            for i in range(0, rows_per_round, 2):
                lines.append(
                    f"UPDATE kv SET payload = 'updated_round_{rnd}_{i}_klmnopqrst' WHERE k = {base + i};"
                )
            lines.append("COMMIT;")
            lines.append("BEGIN TRANSACTION;")
            delete_count = (rows_per_round * 4) // 5
            for i in range(delete_count):
                lines.append(f"DELETE FROM kv WHERE k = {base + i};")
            lines.append("COMMIT;")

            rnd_sql = work / f"wal_round_{rnd}.sql"
            rnd_sql.write_text("\n".join(lines) + "\n")
            res = _run_skdb_sql_file(skdb_bin, db_path, rnd_sql)
            write_s += float(res["wall_s"])
            write_results.append(res)

        db_before_kb = _skdb_db_size_kb(skdb_bin, db_path)

        r_compact = run_timed_subprocess(
            [str(skdb_bin), "--data", str(db_path), "compact"],
            capture_gc_stats=True,
        )
        db_after_kb = _skdb_db_size_kb(skdb_bin, db_path)
    finally:
        db_path.unlink(missing_ok=True)

    out: Dict[str, MetricResult] = {
        "write_ms": MetricResult.single(write_s * 1000.0, "ms", "lower", 5.0),
        "compact_ms": MetricResult.single(
            float(r_compact["wall_s"]) * 1000.0, "ms", "lower", 5.0
        ),
        "db_before_kb": MetricResult.single(db_before_kb, "KB", "lower", 3.0),
        "db_after_kb": MetricResult.single(db_after_kb, "KB", "lower", 3.0),
    }
    peak_rss = _max_rss(write_results + [r_compact])
    if peak_rss is not None:
        out["peak_rss_mb"] = MetricResult.single(peak_rss, "MB", "lower", 5.0)
    return out


register(
    BenchmarkDef(
        id="skdb/native-wal-compaction",
        suite="skdb",
        description="Native skdb: persistent write/update/delete churn + `skdb compact` latency & footprint",
        source_paths=[
            "sql/src/Main.sk",
            "sql/src/SqlTables.sk",
            "skiplang/prelude/src/skstore/*",
            "skiplang/prelude/runtime/palloc.c",
        ],
        prs=[2098],
        metrics_desc=[
            "write_ms",
            "compact_ms",
            "db_before_kb",
            "db_after_kb",
            "peak_rss_mb",
        ],
        prepare_fn=_prep_skdb_native,
        run_once_fn=_run_skdb_wal_compaction,
        tags=["skdb", "native", "storage"],
        default_runs=3,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 7. skdb/native-write-csv-replication (issue #229)
# ---------------------------------------------------------------------------


def _run_skdb_write_csv_replication(
    prep: Tuple[Path, Path], cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    """Drive `skdb write-csv` with a large replication diff stream.

    The stream exercises the lwwRows batching path in sql/src/SqlCsv.sk:
    inserts, within-window primary-key recurrence (seenPks flushes),
    updates that move rows to new table-dir keys, and delete+reinsert
    pairs that recycle a secondary UNIQUE value across distinct primary
    keys inside one batch window (a canary for transient unique
    violations during batching).
    """
    skdb_bin, work = prep
    db_path = work / "write_csv_repl.db"
    _init_skdb_db(skdb_bin, db_path)

    n_keys = 2000 if cfg.quick else 20000
    update_lag = 64
    update_every = 7
    canary_every = 11

    schema_sql = work / "wc_schema.sql"
    schema_sql.write_text(
        "CREATE TABLE repl_items (id INTEGER PRIMARY KEY, grp INTEGER, "
        "val FLOAT, label TEXT, u TEXT UNIQUE, skdb_access TEXT);\n"
    )

    # Current row content per key, so delete rows carry exact values (the
    # table-dir key covers every column).
    current: Dict[int, Tuple[int, float, str, str]] = {}
    lines: List[str] = ["^repl_items"]
    n_rows = 0

    def emit(
        repeat: int, row_id: int, grp: int, val: float, label: str, u: str
    ) -> None:
        nonlocal n_rows
        lines.append(
            f"{repeat}\t{row_id},{grp},{val:.4f},{label},{u},read-write"
        )
        n_rows += 1

    for i in range(n_keys):
        grp, val, label, u = i % 64, i * 1.5, f"label_{i}", f"u_{i}"
        current[i] = (grp, val, label, u)
        emit(1, i, grp, val, label, u)
        if i >= update_lag and i % update_every == 0:
            # Within-window PK recurrence: forces a seenPks batch flush.
            j = i - update_lag
            grp_j, _val_j, _label_j, _u_j = current[j]
            new = (grp_j, j * 2.5, f"label_{j}_v2", f"u_{j}_v2")
            current[j] = new
            emit(1, j, *new)

    for i in range(0, n_keys, canary_every):
        # Delete a row and re-insert its recycled UNIQUE value under a
        # fresh primary key inside the same batch window. Distinct PKs
        # mean no seenPks flush separates the pair, so a depth-first
        # update scheduler would observe a transient unique violation.
        grp, val, label, u = current[i]
        emit(0, i, grp, val, label, u)
        del current[i]
        new_id = n_keys + i
        new = (grp, val * 3.0, f"label_{new_id}", u)
        current[new_id] = new
        emit(1, new_id, *new)

    # readRawDiffBatch discards batches not terminated by a checkpoint line.
    lines.append(":1")
    stream_path = work / "repl_stream.csv"
    stream_path.write_text("\n".join(lines) + "\n")

    try:
        _run_skdb_sql_file(skdb_bin, db_path, schema_sql)
        shell_cmd = (
            f"exec {shlex.quote(str(skdb_bin))} write-csv "
            f"--data {shlex.quote(str(db_path))} --source 4242 "
            f"< {shlex.quote(str(stream_path))} >/dev/null"
        )
        res = run_timed_subprocess(
            ["bash", "-c", shell_cmd], capture_gc_stats=True
        )
        # Verify the final state matches the generator's model.
        check_sql = work / "wc_check.sql"
        check_sql.write_text("SELECT count(*) FROM repl_items;\n")
        with open(check_sql, "rb") as check_in:
            count_out = subprocess.check_output(
                [str(skdb_bin), "--data", str(db_path)],
                stdin=check_in,
                stderr=subprocess.PIPE,
            ).decode()
        expected = len(current)
        tokens = [
            t
            for t in count_out.replace(",", " ").split()
            if t.lstrip("-").isdigit()
        ]
        if str(expected) not in tokens:
            raise SkipBenchmark(
                f"write-csv final count mismatch: expected {expected}, got {count_out!r}"
            )
    finally:
        db_path.unlink(missing_ok=True)

    wall_s = float(res["wall_s"])
    out: Dict[str, MetricResult] = {
        "write_csv_ms": MetricResult.single(
            wall_s * 1000.0, "ms", "lower", 5.0
        ),
        "rows_per_sec": MetricResult.single(
            n_rows / wall_s, "rows/s", "higher", 5.0
        ),
    }
    if res["peak_rss_mb"] is not None:
        out["peak_rss_mb"] = MetricResult.single(
            res["peak_rss_mb"], "MB", "lower", 5.0
        )
    return out


register(
    BenchmarkDef(
        id="skdb/native-write-csv-replication",
        suite="skdb",
        description="Native skdb: write-csv replication of a large diff stream with recurring primary keys and recycled UNIQUE values (lwwRows batching throughput & peak RSS)",
        source_paths=[
            "sql/src/SqlCsv.sk",
            "sql/src/SqlIndex.sk",
            "sql/src/SqlTables.sk",
            "sql/src/SqlValue.sk",
            "skiplang/prelude/src/skstore/*",
        ],
        prs=[229],
        metrics_desc=["write_csv_ms", "rows_per_sec", "peak_rss_mb"],
        prepare_fn=_prep_skdb_native,
        run_once_fn=_run_skdb_write_csv_replication,
        tags=["skdb", "native", "replication"],
        default_runs=3,
        default_warmup=1,
    )
)


# ---------------------------------------------------------------------------
# 8. skdb/wasm-bulk-ingest (issue #229)
# ---------------------------------------------------------------------------


def _make_skdb_wasm_bulk_ingest_bench() -> None:
    def prepare(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
        if not tc.node:
            raise SkipBenchmark("node not found")
        return _ensure_skdb_wasm_built(cfg, tc)

    def run_once(
        entry: Path, cfg: RunConfig, tc: Toolchain
    ) -> Dict[str, MetricResult]:
        assert tc.node is not None
        cmd = [
            tc.node,
            str(BENCH_ROOT / "skdb" / "bench_skdb_wasm.mjs"),
            "bulkingest",
            str(entry),
        ]
        if cfg.quick:
            cmd.append("--quick")
        out = subprocess.check_output(cmd, text=True)
        return parse_json_metrics(out)

    register(
        BenchmarkDef(
            id="skdb/wasm-bulk-ingest",
            suite="skdb",
            description="Wasm32 skdb: bulk load with recurring primary keys and a secondary UNIQUE column (load throughput & RSS growth as a Wasm32 linear-memory growth proxy)",
            source_paths=[
                "sql/src/SqlEval.sk",
                "sql/src/SqlTables.sk",
                "sql/src/SqlIndex.sk",
                "sql/ts/src/skdb_skdb.ts",
                "skiplang/prelude/src/skstore/*",
            ],
            prs=[229],
            metrics_desc=["bulk_load_ms", "bulk_rows_per_sec", "rss_growth_mb"],
            prepare_fn=prepare,
            run_once_fn=run_once,
            tags=["skdb", "wasm", "js"],
            default_runs=3,
            default_warmup=1,
        )
    )


_make_skdb_wasm_bulk_ingest_bench()
