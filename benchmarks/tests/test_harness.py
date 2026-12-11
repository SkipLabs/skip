"""Unit tests for the benchmarks harness, stats, bisect, and catalog."""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

BENCH_ROOT = Path(__file__).resolve().parents[1]
if str(BENCH_ROOT) not in sys.path:
    sys.path.insert(0, str(BENCH_ROOT))

import run as bench_run  # noqa: E402
from lib.bench_harness import (  # noqa: E402
    MetricResult,
    bisect_commits,
    bootstrap_median_delta_ci,
    check_metadata_compatibility,
    compare_results,
    mann_whitney_u_pvalue,
    parse_json_metrics,
    parse_perf_stat_csv,
    parse_sk_gc_stats,
    render_compare_table,
)
from lib.catalog import (  # noqa: E402
    all_benchmarks,
    filter_benchmarks,
    load_all_suites,
)


def _make_result_doc(
    bench_id: str,
    metric_name: str,
    samples: list[float],
    *,
    unit: str = "ms",
    better: str = "lower",
    regression_pct: float = 5.0,
    metadata: dict | None = None,
) -> dict:
    m = MetricResult.from_samples(
        samples, unit=unit, better=better, regression_pct=regression_pct
    )
    return {
        "metadata": metadata or {},
        "benchmarks": {
            bench_id: {
                "status": "ok",
                "metrics": {metric_name: m.to_dict()},
            }
        },
    }


class TestCatalogIntegrity(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        load_all_suites()

    def test_unique_ids_and_valid_metadata(self) -> None:
        benches = all_benchmarks()
        self.assertGreater(len(benches), 50)
        seen: set[str] = set()
        for b in benches:
            self.assertNotIn(b.id, seen, f"Duplicate benchmark ID: {b.id}")
            seen.add(b.id)
            self.assertTrue(
                b.id.startswith(f"{b.suite}/"),
                f"{b.id} must start with suite prefix '{b.suite}/'",
            )
            self.assertTrue(
                b.description.strip(), f"{b.id} missing description"
            )
            self.assertTrue(b.source_paths, f"{b.id} missing source_paths")
            self.assertTrue(b.metrics_desc, f"{b.id} missing metrics_desc")
            self.assertTrue(callable(b.prepare_fn))
            self.assertTrue(callable(b.run_once_fn))

    def test_for_diff_path_matching(self) -> None:
        gc_matches = filter_benchmarks(
            paths=["skiplang/prelude/runtime/gc_heap.c"]
        )
        gc_ids = {b.id for b in gc_matches}
        self.assertIn("runtime-gc/minor-evac-dag", gc_ids)
        self.assertIn("runtime-gc/major-serial-dag", gc_ids)

        ob_matches = filter_benchmarks(
            paths=["skiplang/prelude/runtime/obstack.c"]
        )
        self.assertIn(
            "runtime-obstack/alloc-small-16", {b.id for b in ob_matches}
        )

        skstore_matches = filter_benchmarks(
            paths=["skiplang/prelude/src/skstore/EagerDir.sk"]
        )
        self.assertIn(
            "skstore/eager-init-point-reads", {b.id for b in skstore_matches}
        )

    def test_pr_and_heavy_filtering(self) -> None:
        pr_matches = filter_benchmarks(pr=2092, include_heavy=True)
        self.assertTrue(any(b.suite == "runtime-gc" for b in pr_matches))

        default_comp = filter_benchmarks(suite="compiler", include_heavy=False)
        self.assertNotIn(
            "compiler/skc-self-compile", {b.id for b in default_comp}
        )

        explicit = filter_benchmarks(
            ids_or_globs=["compiler/skc-self-compile"], include_heavy=False
        )
        self.assertEqual(
            [b.id for b in explicit], ["compiler/skc-self-compile"]
        )


class TestParsers(unittest.TestCase):
    def test_parse_json_metrics(self) -> None:
        stdout = (
            "ignored banner line\n"
            'METRIC {"name":"time_ms","value":12.5,"unit":"ms","better":"lower"}\n'
            'METRIC {"name":"time_ms","value":10.0,"unit":"ms","better":"lower"}\n'
            'METRIC {"name":"mops","samples":[100.0,110.0,105.0],"unit":"Mops/s","better":"higher"}\n'
        )
        parsed = parse_json_metrics(stdout)
        self.assertEqual(set(parsed.keys()), {"time_ms", "mops"})
        self.assertAlmostEqual(parsed["time_ms"].value, 11.25)
        self.assertEqual(parsed["time_ms"].samples, [12.5, 10.0])
        self.assertAlmostEqual(parsed["mops"].value, 105.0)
        self.assertEqual(parsed["mops"].better, "higher")

    def test_parse_sk_gc_stats(self) -> None:
        stderr = (
            "##GC_STATS## minor=13 (117.9ms) major=2 (13.0ms) blocks=1680 "
            "(peak=1610, 100.6MB) large=15.1MB (peak=17.4MB) live=102.8MB "
            "(peak=64.2MB) promoted=110.5MB evac_objs=2383298 pinned_blks=90/6162 "
            "alloc_slow=7410 remset_peak=7 reg_freed=1468 reg_evac=4 reg_merge=0 "
            "reg_coll=0 (24.0ms)\n"
        )
        stats = parse_sk_gc_stats(stderr)
        self.assertEqual(stats["gc_minor_count"], 13.0)
        self.assertAlmostEqual(stats["gc_minor_ms"], 117.9)
        self.assertEqual(stats["gc_major_count"], 2.0)
        self.assertAlmostEqual(stats["gc_major_ms"], 13.0)
        self.assertAlmostEqual(stats["gc_reg_ms"], 24.0)
        self.assertAlmostEqual(stats["gc_total_ms"], 154.9)
        self.assertAlmostEqual(stats["gc_peak_live_mb"], 64.2)
        self.assertEqual(stats["gc_evac_objs"], 2383298.0)

    def test_parse_perf_stat_csv(self) -> None:
        stderr = (
            "1234567,,instructions:u,100000,100.00,1.50,insn per cycle\n"
            "820000,,cycles:u,100000,100.00,,\n"
            "<not counted>,,branch-misses:u,0,0.00,,\n"
            "4200,,cache-misses,100000,100.00,,\n"
        )
        stats = parse_perf_stat_csv(stderr)
        self.assertEqual(stats["perf_instructions"], 1234567.0)
        self.assertEqual(stats["perf_cycles"], 820000.0)
        self.assertEqual(stats["perf_cache_misses"], 4200.0)
        self.assertNotIn("perf_branch_misses", stats)


class TestStatisticsAndCompare(unittest.TestCase):
    def test_mann_whitney_u(self) -> None:
        self.assertIsNone(mann_whitney_u_pvalue([1.0, 2.0], [3.0, 4.0]))
        p_sep = mann_whitney_u_pvalue(
            [10.0, 10.1, 10.2, 10.3, 10.4],
            [20.0, 20.1, 20.2, 20.3, 20.4],
        )
        self.assertIsNotNone(p_sep)
        assert p_sep is not None
        self.assertLess(p_sep, 0.01)

        p_same = mann_whitney_u_pvalue(
            [10.0, 10.0, 10.0, 10.0],
            [10.0, 10.0, 10.0, 10.0],
        )
        self.assertEqual(p_same, 1.0)

    def test_bootstrap_ci_deterministic_and_accurate(self) -> None:
        self.assertIsNone(bootstrap_median_delta_ci([1.0, 2.0], [3.0, 4.0]))
        xs = [100.0, 101.0, 99.0, 100.5, 99.5]
        ys = [80.0, 81.0, 79.0, 80.5, 79.5]
        ci1 = bootstrap_median_delta_ci(xs, ys)
        ci2 = bootstrap_median_delta_ci(xs, ys)
        self.assertEqual(ci1, ci2)
        self.assertIsNotNone(ci1)
        assert ci1 is not None
        self.assertLess(ci1[1], -15.0)
        self.assertGreater(ci1[0], -25.0)

    def test_compare_significant_regression_and_improvement(self) -> None:
        before = _make_result_doc(
            "runtime-gc/minor-evac-dag",
            "us_per_gc",
            [100.0, 101.0, 99.0, 100.5, 99.5],
        )
        after_fast = _make_result_doc(
            "runtime-gc/minor-evac-dag",
            "us_per_gc",
            [70.0, 71.0, 69.0, 70.5, 69.5],
        )
        rows = compare_results(before, after_fast)
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["status"], "IMPROVED")
        self.assertTrue(rows[0]["significant"])
        self.assertLess(rows[0]["pct"], -25.0)

        md = render_compare_table(rows, markdown=True)
        self.assertIn("95% CI", md)
        self.assertIn("**IMPROVED**", md)

    def test_compare_noisy_samples_not_flagged_as_regression(self) -> None:
        before = _make_result_doc(
            "suite/noisy",
            "time_ms",
            [80.0, 100.0, 140.0, 95.0, 130.0],
        )
        after = _make_result_doc(
            "suite/noisy",
            "time_ms",
            [85.0, 115.0, 145.0, 90.0, 135.0],
        )
        rows = compare_results(before, after, threshold_override=5.0)
        self.assertEqual(rows[0]["status"], "noisy")
        self.assertFalse(rows[0]["significant"])

    def test_compare_min_effect_floor(self) -> None:
        before = _make_result_doc(
            "suite/tight",
            "time_ms",
            [100.0, 100.1, 99.9, 100.0, 100.0],
            regression_pct=1.0,
        )
        after = _make_result_doc(
            "suite/tight",
            "time_ms",
            [103.0, 103.1, 102.9, 103.0, 103.0],
            regression_pct=1.0,
        )
        r_no_floor = compare_results(before, after, min_effect=0.0)
        self.assertEqual(r_no_floor[0]["status"], "REGRESSION")
        r_floor = compare_results(before, after, min_effect=5.0)
        self.assertEqual(r_floor[0]["status"], "same")

    def test_compare_single_sample_quick_mode(self) -> None:
        before = _make_result_doc("suite/quick", "time_ms", [100.0])
        after = _make_result_doc("suite/quick", "time_ms", [120.0])
        rows = compare_results(before, after)
        self.assertEqual(rows[0]["status"], "REGRESSION")
        self.assertIsNone(rows[0]["p_value"])
        md = render_compare_table(rows, markdown=True)
        self.assertNotIn("95% CI", md)


class TestMetadataCompatibility(unittest.TestCase):
    def test_matching_metadata_produces_no_warnings(self) -> None:
        meta = {
            "os": "Darwin 25.0",
            "arch": "arm64",
            "cpu": "Apple M4",
            "opt_level": "O2",
            "skip_mode": "default",
            "quick": False,
            "skcopt": [],
            "clang": "clang 20.1",
            "cpu_governor": "",
            "git_dirty": False,
        }
        self.assertEqual(
            check_metadata_compatibility(
                {"metadata": meta}, {"metadata": meta}
            ),
            [],
        )

    def test_mismatched_metadata_reports_warnings(self) -> None:
        b = {
            "metadata": {
                "cpu": "Apple M3",
                "opt_level": "O2",
                "quick": False,
                "git_dirty": True,
            }
        }
        a = {
            "metadata": {
                "cpu": "Apple M4",
                "opt_level": "O3",
                "quick": True,
                "git_dirty": False,
            }
        }
        warns = check_metadata_compatibility(b, a)
        joined = "\n".join(warns)
        self.assertIn("CPU", joined)
        self.assertIn("opt_level", joined)
        self.assertIn("--quick", joined)
        self.assertIn("git_dirty", joined)


class TestBisect(unittest.TestCase):
    def test_bisect_finds_exact_culprit_lower_is_better(self) -> None:
        commits = [f"c{i:02d}" for i in range(16)]
        # Regression introduced at c09 (100 -> 130)
        values = {c: (100.0 if i < 9 else 130.0) for i, c in enumerate(commits)}
        probed: list[str] = []

        def measure(sha: str) -> float:
            probed.append(sha)
            return values[sha]

        res = bisect_commits(
            commits,
            measure,
            values[commits[0]],
            values[commits[-1]],
            threshold_pct=10.0,
            better="lower",
        )
        self.assertTrue(res["found"])
        self.assertEqual(res["culprit"], "c09")
        self.assertEqual(res["last_good"], "c08")
        self.assertLessEqual(len(probed), 5)

    def test_bisect_higher_is_better(self) -> None:
        commits = ["g", "m1", "m2", "b"]
        values = {"g": 200.0, "m1": 150.0, "m2": 148.0, "b": 145.0}
        res = bisect_commits(
            commits,
            lambda sha: values[sha],
            values["g"],
            values["b"],
            threshold_pct=15.0,
            better="higher",
        )
        self.assertTrue(res["found"])
        self.assertEqual(res["culprit"], "m1")
        self.assertEqual(res["last_good"], "g")

    def test_bisect_inconclusive_when_no_regression(self) -> None:
        commits = ["g", "m1", "b"]
        res = bisect_commits(
            commits,
            lambda _: 100.0,
            100.0,
            102.0,
            threshold_pct=5.0,
            better="lower",
        )
        self.assertFalse(res["found"])
        self.assertIsNone(res["culprit"])


class TestCliParser(unittest.TestCase):
    def test_cli_subcommands_parse(self) -> None:
        parser = bench_run.build_parser()
        ns_ab = parser.parse_args(
            [
                "ab",
                "--base",
                "origin/main",
                "--for-diff",
                "--ab-build-stage1",
                "--min-effect",
                "2.5",
                "--rusage",
                "--markdown",
            ]
        )
        self.assertEqual(ns_ab.command, "ab")
        self.assertTrue(ns_ab.ab_build_stage1)
        self.assertEqual(ns_ab.min_effect, 2.5)
        self.assertTrue(ns_ab.rusage)

        ns_bi = parser.parse_args(
            [
                "bisect",
                "--good",
                "HEAD~5",
                "--bad",
                "HEAD",
                "runtime-gc/minor-evac-dag",
                "--metric",
                "us_per_gc",
                "--threshold",
                "10",
            ]
        )
        self.assertEqual(ns_bi.command, "bisect")
        self.assertEqual(ns_bi.metric, "us_per_gc")
        self.assertEqual(ns_bi.threshold, 10.0)


if __name__ == "__main__":
    unittest.main()
