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
from typing import Dict, Sequence

BENCH_DIR = Path(__file__).resolve().parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from lib import bench_harness as bh  # noqa: E402
from lib import catalog  # noqa: E402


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
            self.assertTrue(b.suite)
            self.assertTrue(b.description)
            self.assertTrue(b.source_paths)
            self.assertTrue(b.metrics_desc)
            self.assertTrue(callable(b.prepare_fn))
            self.assertTrue(callable(b.run_once_fn))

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


if __name__ == "__main__":
    unittest.main()
