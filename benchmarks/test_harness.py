#!/usr/bin/env python3
"""Fast unit tests for benchmark harness, catalog, and A/B worktree helpers.

Runs in <1s with stdlib only (no compiler, Docker, network, or benchmark runs).
Invoked by `make check-sh` (`fast-checks` on CI).
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Dict, List, Optional, Sequence

BENCH_DIR = Path(__file__).resolve().parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

import run as bench_run  # noqa: E402
from lib import bench_harness as bh  # noqa: E402
from lib import catalog  # noqa: E402
from lib import ir_metrics  # noqa: E402


def _make_result_doc(
    bench_id: str,
    metric_name: str,
    samples: List[float],
    *,
    unit: str = "ms",
    better: str = "lower",
    regression_pct: float = 5.0,
    metadata: Optional[Dict[str, object]] = None,
) -> Dict[str, object]:
    m = bh.MetricResult.from_samples(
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


class TestCatalog(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        catalog.load_all_suites()

    def test_all_suites_register_valid_benchmarks(self) -> None:
        items = catalog.all_benchmarks()
        self.assertGreater(len(items), 0)
        seen = set()
        for b in items:
            self.assertTrue(b.id)
            self.assertNotIn(b.id, seen)
            seen.add(b.id)
            self.assertTrue(
                b.id.startswith(f"{b.suite}/"),
                f"{b.id} must start with suite prefix '{b.suite}/'",
            )
            self.assertTrue(b.suite)
            self.assertTrue(b.description.strip())
            self.assertTrue(b.source_paths)
            self.assertTrue(b.metrics_desc)
            self.assertTrue(callable(b.prepare_fn))
            self.assertTrue(callable(b.run_once_fn))

    def test_for_diff_path_matching(self) -> None:
        gc_matches = catalog.filter_benchmarks(
            paths=["skiplang/prelude/runtime/gc_heap.c"]
        )
        gc_ids = {b.id for b in gc_matches}
        self.assertIn("runtime-gc/minor-evac-dag", gc_ids)
        self.assertIn("runtime-gc/major-serial-dag", gc_ids)

        ob_matches = catalog.filter_benchmarks(
            paths=["skiplang/prelude/runtime/obstack.c"]
        )
        self.assertIn(
            "runtime-obstack/alloc-small-16", {b.id for b in ob_matches}
        )

        skstore_matches = catalog.filter_benchmarks(
            paths=["skiplang/prelude/src/skstore/EagerDir.sk"]
        )
        self.assertIn(
            "skstore/eager-init-point-reads", {b.id for b in skstore_matches}
        )

    def test_pr_filtering(self) -> None:
        pr_matches = catalog.filter_benchmarks(pr=2092, include_heavy=True)
        self.assertTrue(any(b.suite == "runtime-gc" for b in pr_matches))

    def test_heavy_filtering_and_explicit_id_override(self) -> None:
        default_items = catalog.filter_benchmarks()
        all_items = catalog.filter_benchmarks(include_heavy=True)
        heavy_ids = {b.id for b in all_items if b.heavy}
        self.assertGreater(len(heavy_ids), 0)
        self.assertTrue(all(not b.heavy for b in default_items))

        one_heavy = next(iter(sorted(heavy_ids)))
        matched = catalog.filter_benchmarks(ids_or_globs=[one_heavy])
        self.assertEqual([b.id for b in matched], [one_heavy])

    def test_path_matching(self) -> None:
        b = catalog.BenchmarkDef(
            id="test/path-match",
            suite="test",
            description="desc",
            source_paths=[
                "skiplang/prelude/runtime/gc_heap.c",
                "skiplang/prelude/src/skstore/",
                "sql/ts/src/*.ts",
            ],
            prs=[1],
            metrics_desc=["time_ms"],
            prepare_fn=lambda cfg, tc, tag: None,
            run_once_fn=lambda prep, cfg, tc: {},
        )
        self.assertTrue(b.matches_path("./skiplang/prelude/runtime/gc_heap.c"))
        self.assertTrue(
            b.matches_path("skiplang/prelude/src/skstore/EagerDir.sk")
        )
        self.assertTrue(b.matches_path("sql/ts/src/skdb_skdb.ts"))
        self.assertFalse(b.matches_path("skiplang/compiler/src/Main.sk"))


class TestMetricsAndCompare(unittest.TestCase):
    def test_from_samples_stats(self) -> None:
        m = bh.MetricResult.from_samples([10.0, 20.0, 30.0, 40.0], "ms")
        self.assertAlmostEqual(m.value, 25.0)
        self.assertAlmostEqual(m.mean, 25.0)
        self.assertEqual(m.min, 10.0)
        self.assertEqual(m.max, 40.0)
        self.assertGreater(m.stddev, 0.0)

        empty = bh.MetricResult.from_samples([], "ms")
        self.assertEqual(empty.value, 0.0)

    def test_compare_results_directions_and_thresholds(self) -> None:
        before = {
            "benchmarks": {
                "suite/b1": {
                    "status": "ok",
                    "metrics": {
                        "lat_ms": bh.MetricResult.single(
                            100.0, "ms", "lower", 5.0
                        ).to_dict(),
                        "slow_ms": bh.MetricResult.single(
                            100.0, "ms", "lower", 5.0
                        ).to_dict(),
                        "ops_s": bh.MetricResult.single(
                            100.0, "ops/s", "higher", 5.0
                        ).to_dict(),
                        "noise_ms": bh.MetricResult.single(
                            100.0, "ms", "lower", 5.0
                        ).to_dict(),
                        "count": bh.MetricResult.single(
                            10.0, "count", "info", 5.0
                        ).to_dict(),
                    },
                }
            }
        }
        after = {
            "benchmarks": {
                "suite/b1": {
                    "status": "ok",
                    "metrics": {
                        "lat_ms": bh.MetricResult.single(
                            80.0, "ms", "lower", 5.0
                        ).to_dict(),
                        "slow_ms": bh.MetricResult.single(
                            120.0, "ms", "lower", 5.0
                        ).to_dict(),
                        "ops_s": bh.MetricResult.single(
                            125.0, "ops/s", "higher", 5.0
                        ).to_dict(),
                        "noise_ms": bh.MetricResult.single(
                            102.0, "ms", "lower", 5.0
                        ).to_dict(),
                        "count": bh.MetricResult.single(
                            20.0, "count", "info", 5.0
                        ).to_dict(),
                    },
                }
            }
        }
        rows = {r["metric"]: r for r in bh.compare_results(before, after)}
        self.assertEqual(rows["lat_ms"]["status"], "IMPROVED")
        self.assertEqual(rows["slow_ms"]["status"], "REGRESSION")
        self.assertEqual(rows["ops_s"]["status"], "IMPROVED")
        self.assertEqual(rows["noise_ms"]["status"], "same")
        self.assertEqual(rows["count"]["status"], "info")

        # Tight threshold override turns a +2% delta into a REGRESSION.
        strict = {
            r["metric"]: r
            for r in bh.compare_results(before, after, threshold_override=1.0)
        }
        self.assertEqual(strict["noise_ms"]["status"], "REGRESSION")

        # Renderers handle both terminal and markdown formats.
        md = bh.render_compare_table(list(rows.values()), markdown=True)
        self.assertIn("**IMPROVED**", md)
        self.assertIn("**REGRESSION**", md)
        term = bh.render_run_table(after, markdown=False)
        self.assertIn("suite/b1", term)

    def test_json_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory(prefix="skip-bench-json-") as td:
            p = Path(td) / "sub" / "out.json"
            payload = {"a": 1, "b": ["x", "y"]}
            bh.save_json(p, payload)
            self.assertEqual(bh.load_json(p), payload)


class TestParsers(unittest.TestCase):
    def test_parse_json_metrics(self) -> None:
        stdout = (
            "ignored banner line\n"
            'METRIC {"name":"time_ms","value":12.5,"unit":"ms","better":"lower"}\n'
            'METRIC {"name":"time_ms","value":10.0,"unit":"ms","better":"lower"}\n'
            'METRIC {"name":"mops","samples":[100.0,110.0,105.0],"unit":"Mops/s","better":"higher"}\n'
        )
        parsed = bh.parse_json_metrics(stdout)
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
        stats = bh.parse_sk_gc_stats(stderr)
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
        stats = bh.parse_perf_stat_csv(stderr)
        self.assertEqual(stats["perf_instructions"], 1234567.0)
        self.assertEqual(stats["perf_cycles"], 820000.0)
        self.assertEqual(stats["perf_cache_misses"], 4200.0)
        self.assertNotIn("perf_branch_misses", stats)


class TestStatisticsAndCompare(unittest.TestCase):
    def test_mann_whitney_u(self) -> None:
        self.assertIsNone(bh.mann_whitney_u_pvalue([1.0, 2.0], [3.0, 4.0]))
        p_sep = bh.mann_whitney_u_pvalue(
            [10.0, 10.1, 10.2, 10.3, 10.4],
            [20.0, 20.1, 20.2, 20.3, 20.4],
        )
        self.assertIsNotNone(p_sep)
        assert p_sep is not None
        self.assertLess(p_sep, 0.01)

        p_same = bh.mann_whitney_u_pvalue(
            [10.0, 10.0, 10.0, 10.0],
            [10.0, 10.0, 10.0, 10.0],
        )
        self.assertEqual(p_same, 1.0)

    def test_bootstrap_ci_deterministic_and_accurate(self) -> None:
        self.assertIsNone(bh.bootstrap_median_delta_ci([1.0, 2.0], [3.0, 4.0]))
        xs = [100.0, 101.0, 99.0, 100.5, 99.5]
        ys = [80.0, 81.0, 79.0, 80.5, 79.5]
        ci1 = bh.bootstrap_median_delta_ci(xs, ys)
        ci2 = bh.bootstrap_median_delta_ci(xs, ys)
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
        rows = bh.compare_results(before, after_fast)
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["status"], "IMPROVED")
        self.assertTrue(rows[0]["significant"])
        self.assertLess(rows[0]["pct"], -25.0)

        md = bh.render_compare_table(rows, markdown=True)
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
        rows = bh.compare_results(before, after, threshold_override=5.0)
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
        r_no_floor = bh.compare_results(before, after, min_effect=0.0)
        self.assertEqual(r_no_floor[0]["status"], "REGRESSION")
        r_floor = bh.compare_results(before, after, min_effect=5.0)
        self.assertEqual(r_floor[0]["status"], "same")

    def test_compare_single_sample_quick_mode(self) -> None:
        before = _make_result_doc("suite/quick", "time_ms", [100.0])
        after = _make_result_doc("suite/quick", "time_ms", [120.0])
        rows = bh.compare_results(before, after)
        self.assertEqual(rows[0]["status"], "REGRESSION")
        self.assertIsNone(rows[0]["p_value"])
        md = bh.render_compare_table(rows, markdown=True)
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
            bh.check_metadata_compatibility(
                {"metadata": meta}, {"metadata": meta}
            ),
            [],
        )

    def test_mismatched_metadata_warns(self) -> None:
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
        warns = bh.check_metadata_compatibility(b, a)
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
        probed: List[str] = []

        def measure(sha: str) -> float:
            probed.append(sha)
            return values[sha]

        res = bh.bisect_commits(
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
        res = bh.bisect_commits(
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
        res = bh.bisect_commits(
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


class TestTempWorktreeSubmodules(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._base = Path(tempfile.mkdtemp(prefix="skip-bench-wt-test-"))
        cls._orig_env = {
            k: os.environ.get(k)
            for k in (
                "GIT_CONFIG_COUNT",
                "GIT_CONFIG_KEY_0",
                "GIT_CONFIG_VALUE_0",
            )
        }
        os.environ["GIT_CONFIG_COUNT"] = "1"
        os.environ["GIT_CONFIG_KEY_0"] = "protocol.file.allow"
        os.environ["GIT_CONFIG_VALUE_0"] = "always"

        cls.sub_origin = cls._base / "sub-origin"
        cls.sub_origin.mkdir()
        cls._init_repo(cls.sub_origin)
        (cls.sub_origin / "backtrace.h").write_text("v1\n")
        cls._git(["add", "."], cwd=cls.sub_origin)
        cls._git(["commit", "-m", "v1"], cwd=cls.sub_origin)
        cls.sub_v1 = cls._git(["rev-parse", "HEAD"], cwd=cls.sub_origin)

        (cls.sub_origin / "backtrace.h").write_text("v2\n")
        cls._git(["add", "."], cwd=cls.sub_origin)
        cls._git(["commit", "-m", "v2"], cwd=cls.sub_origin)
        cls.sub_v2 = cls._git(["rev-parse", "HEAD"], cwd=cls.sub_origin)

        cls.repo = cls._base / "main-repo"
        cls.repo.mkdir()
        cls._init_repo(cls.repo)
        cls._git(
            [
                "submodule",
                "add",
                str(cls.sub_origin),
                "skiplang/prelude/libbacktrace",
            ],
            cwd=cls.repo,
        )
        cls._git(
            ["checkout", cls.sub_v1],
            cwd=cls.repo / "skiplang/prelude/libbacktrace",
        )
        cls._git(["add", "."], cwd=cls.repo)
        cls._git(["commit", "-m", "c1"], cwd=cls.repo)
        cls.c1 = cls._git(["rev-parse", "HEAD"], cwd=cls.repo)

        cls._git(
            ["checkout", cls.sub_v2],
            cwd=cls.repo / "skiplang/prelude/libbacktrace",
        )
        cls._git(["add", "skiplang/prelude/libbacktrace"], cwd=cls.repo)
        cls._git(["commit", "-m", "c2"], cwd=cls.repo)
        cls.c2 = cls._git(["rev-parse", "HEAD"], cwd=cls.repo)

    @classmethod
    def tearDownClass(cls) -> None:
        for k, v in cls._orig_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        shutil.rmtree(cls._base, ignore_errors=True)

    @staticmethod
    def _git(args: Sequence[str], cwd: Path) -> str:
        proc = subprocess.run(
            ["git", *args],
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if proc.returncode != 0:
            raise AssertionError(
                f"git {' '.join(args)} failed ({proc.returncode}): "
                f"{proc.stderr.strip() or proc.stdout.strip()}"
            )
        return proc.stdout.strip()

    @classmethod
    def _init_repo(cls, path: Path) -> None:
        cls._git(["init"], cwd=path)
        cls._git(["config", "user.email", "test@example.com"], cwd=path)
        cls._git(["config", "user.name", "Test"], cwd=path)
        cls._git(["config", "commit.gpgsign", "false"], cwd=path)

    def _worktree_entries(self, repo: Path) -> Dict[str, Path]:
        wt_dir = repo / ".git" / "worktrees"
        if not wt_dir.is_dir():
            return {}
        return {p.name: p for p in wt_dir.iterdir()}

    def test_matching_sha_symlinks_with_relative_repo_root(self) -> None:
        orig_cwd = os.getcwd()
        os.chdir(self._base)
        try:
            wt = bh.create_temp_worktree(Path("main-repo"), self.c2)
            try:
                lbt = wt / "skiplang/prelude/libbacktrace"
                self.assertTrue(lbt.is_symlink())
                self.assertEqual((lbt / "backtrace.h").read_text(), "v2\n")
                self.assertEqual(
                    self._git(["status", "--porcelain"], cwd=wt), ""
                )
            finally:
                bh.remove_temp_worktree(Path("main-repo"), wt)
        finally:
            os.chdir(orig_cwd)

        self.assertFalse(wt.parent.exists())
        self.assertEqual(self._worktree_entries(self.repo), {})

    def test_mismatched_sha_falls_back_to_submodule_update(self) -> None:
        wt = bh.create_temp_worktree(self.repo, self.c1)
        try:
            lbt = wt / "skiplang/prelude/libbacktrace"
            self.assertFalse(lbt.is_symlink())
            self.assertEqual((lbt / "backtrace.h").read_text(), "v1\n")
            self.assertEqual(self._git(["status", "--porcelain"], cwd=wt), "")
        finally:
            bh.remove_temp_worktree(self.repo, wt)

        self.assertFalse(wt.parent.exists())
        self.assertEqual(self._worktree_entries(self.repo), {})

    def test_failed_worktree_add_cleans_up(self) -> None:
        with self.assertRaises(RuntimeError):
            bh.create_temp_worktree(self.repo, "nonexistent-ref-xyz")
        self.assertEqual(self._worktree_entries(self.repo), {})

    def test_checkout_temp_worktree_switches_submodule_commits(self) -> None:
        wt = bh.create_temp_worktree(self.repo, self.c2)
        try:
            lbt = wt / "skiplang/prelude/libbacktrace"
            self.assertTrue(lbt.is_symlink())
            self.assertEqual((lbt / "backtrace.h").read_text(), "v2\n")

            bh.checkout_temp_worktree(self.repo, wt, self.c1)
            self.assertFalse(lbt.is_symlink())
            self.assertEqual((lbt / "backtrace.h").read_text(), "v1\n")

            bh.checkout_temp_worktree(self.repo, wt, self.c2)
            self.assertEqual((lbt / "backtrace.h").read_text(), "v2\n")
        finally:
            bh.remove_temp_worktree(self.repo, wt)

        self.assertFalse(wt.parent.exists())
        self.assertEqual(self._worktree_entries(self.repo), {})


class TestIrMetrics(unittest.TestCase):
    def test_analyze_llvm_ir_text_counts_closure_defines(self) -> None:
        sample = (
            'define hidden i64 @"sk.foo"(i64 %x) {\n  ret i64 %x\n}\n'
            'define hidden i64 @"sk.foo::Closure0::call"(ptr %c, i64 %x) {\n'
            "  ret i64 %x\n}\n"
            'define hidden void @"sk.bar::Closure1::call<Int>"(ptr %c, i64 %x) #0 {\n'
            "  ret void\n}\n"
            "attributes #0 = { noreturn }\n"
        )
        stats = ir_metrics.analyze_llvm_ir_text(sample)
        self.assertEqual(stats["define_count"], 3)
        self.assertEqual(stats["generic_define_count"], 1)
        self.assertEqual(stats["noreturn_define_count"], 1)
        self.assertEqual(stats["closure_define_count"], 2)


if __name__ == "__main__":
    unittest.main()
