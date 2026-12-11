"""Suite: packages — Supporting Skiplang packages (sqlparser, skdate, toml, sktest)."""

from __future__ import annotations

from pathlib import Path
from typing import Dict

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

# ---------------------------------------------------------------------------
# 1. packages/sqlparser-parse
# ---------------------------------------------------------------------------


def _prep_sqlparser(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "packages" / "bench_sqlparser.sk",
        "bench_sqlparser",
        deps={"sqlparser": "skiplang/sqlparser"},
        tag=tag,
    )


def _run_sqlparser(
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
        id="packages/sqlparser-parse",
        suite="packages",
        description=(
            "sqlparser: parse DDL, multi-way JOINs, derived subqueries, "
            "CASE expressions, and batch INSERTs"
        ),
        source_paths=["skiplang/sqlparser/src/*"],
        prs=[],
        metrics_desc=["parse_ms", "queries_per_s", "peak_rss_mb"],
        prepare_fn=_prep_sqlparser,
        run_once_fn=_run_sqlparser,
        tags=["skip", "packages", "sqlparser"],
    )
)


# ---------------------------------------------------------------------------
# 2. packages/skdate-parse-format
# ---------------------------------------------------------------------------


def _prep_skdate(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "packages" / "bench_skdate.sk",
        "bench_skdate",
        deps={"skdate": "skiplang/skdate"},
        tag=tag,
    )


def _run_skdate(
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
        id="packages/skdate-parse-format",
        suite="packages",
        description=(
            "skdate: ISO-8601 date/timestamp parse, calendar arithmetic, "
            "and formatted rendering"
        ),
        source_paths=["skiplang/skdate/src/*"],
        prs=[1346, 1489],
        metrics_desc=["parse_ms", "arith_ms", "format_ms", "peak_rss_mb"],
        prepare_fn=_prep_skdate,
        run_once_fn=_run_skdate,
        tags=["skip", "packages", "skdate"],
    )
)


# ---------------------------------------------------------------------------
# 3. packages/toml-parse
# ---------------------------------------------------------------------------


def _prep_toml(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    return build_skip_bench_binary(
        cfg,
        tc,
        BENCH_ROOT / "packages" / "bench_toml.sk",
        "bench_toml",
        deps={"toml": "skiplang/toml"},
        tag=tag,
    )


def _run_toml(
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
        id="packages/toml-parse",
        suite="packages",
        description=(
            "toml: parse multi-section manifest with tables, inline tables, "
            "arrays of tables, dates, strings, and numbers"
        ),
        source_paths=["skiplang/toml/src/*"],
        prs=[],
        metrics_desc=["parse_ms", "mb_per_s", "peak_rss_mb"],
        prepare_fn=_prep_toml,
        run_once_fn=_run_toml,
        tags=["skip", "packages", "toml"],
    )
)


# ---------------------------------------------------------------------------
# 4. packages/sktest-runner-overhead
# ---------------------------------------------------------------------------


def _generate_synthetic_sktest_source(
    dest: Path, *, suites: int = 10, tests_per_suite: int = 20
) -> Path:
    """Generate a synthetic multi-suite @test binary source in benchmarks/.build/."""
    lines = [
        "// Auto-generated synthetic test binary for packages/sktest-runner-overhead.",
        "untracked fun main(): void {",
        "  SKTest.main()",
        "}",
        "",
    ]
    for s in range(suites):
        lines.append(f"module BenchSuite{s};")
        for t in range(tests_per_suite):
            expected = (s * 31 + t * 17) + (s + t)
            lines.append("@test")
            lines.append(f"fun test_{s}_{t}(): void {{")
            lines.append(f"  lhs = ({s} * 31 + {t} * 17) + ({s} + {t});")
            lines.append(f"  SKTest.expectEq(lhs, {expected})")
            lines.append("}")
        lines.append("module end;")
        lines.append("")

    content = "\n".join(lines)
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not dest.is_file() or dest.read_text() != content:
        dest.write_text(content)
    return dest


def _prep_sktest_overhead(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    gen_src = cfg.build_dir / f"sktest-gen-{tag}" / "bench_sktest_200.sk"
    _generate_synthetic_sktest_source(gen_src, suites=10, tests_per_suite=20)
    return build_skip_bench_binary(
        cfg,
        tc,
        gen_src,
        "bench_sktest_overhead",
        deps={"sktest": "skiplang/sktest"},
        tag=tag,
    )


def _run_sktest_overhead(
    bin_path: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    # Serial (--jobs 1) vs parallel (--jobs 4) execution across 200 tiny tests.
    serial = run_timed_subprocess([str(bin_path), "--jobs", "1"])
    parallel = run_timed_subprocess([str(bin_path), "--jobs", "4"])

    out: Dict[str, MetricResult] = {
        "serial_ms": MetricResult.single(
            serial["wall_s"] * 1000.0, "ms", better="lower", regression_pct=5.0
        ),
        "parallel_ms": MetricResult.single(
            parallel["wall_s"] * 1000.0,
            "ms",
            better="lower",
            regression_pct=5.0,
        ),
    }
    rss_vals = [
        v
        for v in (serial["peak_rss_mb"], parallel["peak_rss_mb"])
        if v is not None
    ]
    if rss_vals:
        out["peak_rss_mb"] = MetricResult.single(
            max(rss_vals), "MB", better="lower", regression_pct=5.0
        )
    return out


register(
    BenchmarkDef(
        id="packages/sktest-runner-overhead",
        suite="packages",
        description=(
            "sktest: serial (--jobs 1) vs parallel (--jobs 4) runner overhead "
            "across 200 synthetic @test cases"
        ),
        source_paths=[
            "skiplang/sktest/src/*",
            "skiplang/sktest/extra/src/*",
        ],
        prs=[],
        metrics_desc=["serial_ms", "parallel_ms", "peak_rss_mb"],
        prepare_fn=_prep_sktest_overhead,
        run_once_fn=_run_sktest_overhead,
        tags=["skip", "packages", "sktest"],
        default_runs=3,
        default_warmup=1,
    )
)
