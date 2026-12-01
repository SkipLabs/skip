"""Checks for run_backend_tests.py's sharding, discovery and execution (no compiler needed)."""

import argparse
import os
from pathlib import Path
import sys
import tempfile
import unittest

import run_backend_tests as runner

TOOLS = Path(__file__).resolve().parent


def partition(modules, total, expected=None):
    return [
        runner.shard_modules(modules, index, total, expected)
        for index in range(total)
    ]


def load(shard, expected=None):
    return sum(runner.expected_seconds(m, expected) for m in shard)


class ShardTests(unittest.TestCase):
    def setUp(self):
        self.modules = sorted(p.stem for p in TOOLS.glob("test_*.py"))

    def test_every_module_runs_in_exactly_one_shard(self):
        for total in range(1, len(self.modules) + 3):
            shards = partition(self.modules, total)
            flat = [module for shard in shards for module in shard]
            self.assertEqual(sorted(flat), self.modules, total)

    def test_one_shard_runs_everything(self):
        self.assertEqual(runner.shard_modules(self.modules, 0, 1), self.modules)

    def test_partition_is_deterministic(self):
        first = partition(self.modules, 3)
        self.assertEqual(partition(list(reversed(self.modules)), 3), first)
        self.assertEqual(partition(self.modules + self.modules[:4], 3), first)

    def test_shards_are_balanced(self):
        longest = max(map(runner.expected_seconds, self.modules))
        for total in (2, 3, 4):
            loads = [load(s) for s in partition(self.modules, total)]
            # Greedy longest-first is within one module of the best split.
            self.assertLessEqual(max(loads) - min(loads), longest, total)

    def test_two_shards_split_the_table_evenly(self):
        loads = [load(s) for s in partition(runner.EXPECTED_SECONDS, 2)]
        self.assertLess(max(loads) - min(loads), 0.02 * sum(loads))

    def test_unknown_modules_get_the_default_and_still_run(self):
        expected = {"test_slow": 100.0, "test_fast": 1.0}
        modules = ["test_new_b", "test_slow", "test_new_a", "test_fast"]
        shards = partition(modules, 2, expected)
        self.assertEqual(sorted(m for s in shards for m in s), sorted(modules))
        self.assertEqual(
            runner.expected_seconds("test_new_a", expected),
            runner.DEFAULT_SECONDS,
        )
        self.assertGreater(runner.DEFAULT_SECONDS, 0)

    def test_more_shards_than_modules_leaves_some_empty(self):
        shards = partition(["test_a", "test_b"], 4, {})
        self.assertEqual(sorted(map(len, shards)), [0, 0, 1, 1])

    def test_out_of_range_index_is_rejected(self):
        with self.assertRaises(ValueError):
            runner.shard_modules(self.modules, 2, 2)

    def test_parse_shard(self):
        self.assertEqual(runner.parse_shard("1/2"), (1, 2))
        for bad in ("2/2", "-1/2", "0/0", "1", "a/b", "1/2/3"):
            with self.assertRaises(argparse.ArgumentTypeError, msg=bad):
                runner.parse_shard(bad)


class DiscoveryAndOrderingTests(unittest.TestCase):
    def setUp(self):
        self.modules = sorted(p.stem for p in TOOLS.glob("test_*.py"))

    def test_discover_all_tool_modules_matches_unittest_discovery(self):
        suite = unittest.TestLoader().discover(str(TOOLS), pattern="test_*.py")
        expected = sorted(case.id() for case in runner._iter_tests(suite))
        discovered = runner.discover_tests(self.modules, TOOLS)
        self.assertEqual(sorted(discovered), expected)
        self.assertEqual(len(discovered), len(set(discovered)))

    def test_discover_single_method_target(self):
        target = "test_run_backend_tests.ShardTests.test_parse_shard"
        self.assertEqual(runner.discover_tests([target], TOOLS), [target])

    def test_discover_deduplicates_overlapping_targets(self):
        method = "test_run_backend_tests.ShardTests.test_parse_shard"
        discovered = runner.discover_tests(
            ["test_run_backend_tests", method], TOOLS
        )
        self.assertEqual(discovered.count(method), 1)

    def test_discover_keeps_unimportable_target_and_restores_sys_path(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            (tmp_path / "test_broken_syntax.py").write_text("def broken(:\n")
            path_before = list(sys.path)
            result = runner.discover_tests(
                ["test_broken_syntax", "test_nonexistent_module"], tmp_path
            )
            self.assertEqual(
                result, ["test_broken_syntax", "test_nonexistent_module"]
            )
            self.assertEqual(sys.path, path_before)

    def test_order_tests_puts_heavier_per_test_modules_first(self):
        expected = {
            "test_heavy_few": 100.0,  # 50s/test
            "test_heavy_many": 120.0,  # 30s/test
            "test_fast": 1.0,  # 0.5s/test
        }
        tests = [
            "test_fast.C.test_1",
            "test_fast.C.test_2",
            "test_heavy_many.C.test_1",
            "test_heavy_many.C.test_2",
            "test_heavy_many.C.test_3",
            "test_heavy_many.C.test_4",
            "test_heavy_few.C.test_2",
            "test_heavy_few.C.test_1",
        ]
        ordered = runner.order_tests(tests, expected)
        self.assertEqual(
            ordered,
            [
                "test_heavy_few.C.test_1",
                "test_heavy_few.C.test_2",
                "test_heavy_many.C.test_1",
                "test_heavy_many.C.test_2",
                "test_heavy_many.C.test_3",
                "test_heavy_many.C.test_4",
                "test_fast.C.test_1",
                "test_fast.C.test_2",
            ],
        )


class RunTestIsolationTests(unittest.TestCase):
    def test_run_test_runs_single_method_with_isolated_tmpdir(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            mod_dir = root / "mods"
            mod_dir.mkdir()
            (mod_dir / "test_sample_unit.py").write_text(
                "import os, unittest\n"
                "class SampleTests(unittest.TestCase):\n"
                "    def test_ok(self):\n"
                "        print('TMPDIR=' + os.environ['TMPDIR'])\n"
                "    def test_fail(self):\n"
                "        print('TMPDIR=' + os.environ['TMPDIR'])\n"
                "        self.fail('boom')\n"
            )
            self.addCleanup(sys.modules.pop, "test_sample_unit", None)
            tests = runner.discover_tests(["test_sample_unit"], mod_dir)
            self.assertEqual(
                sorted(tests),
                [
                    "test_sample_unit.SampleTests.test_fail",
                    "test_sample_unit.SampleTests.test_ok",
                ],
            )
            env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
            ok_tmp = root / "t0"
            fail_tmp = root / "t1"
            _, rc_ok, out_ok, _ = runner.run_test(
                "test_sample_unit.SampleTests.test_ok", ok_tmp, mod_dir, env
            )
            _, rc_fail, out_fail, _ = runner.run_test(
                "test_sample_unit.SampleTests.test_fail",
                fail_tmp,
                mod_dir,
                env,
            )
            self.assertEqual(rc_ok, 0)
            self.assertIn("Ran 1 test", out_ok)
            self.assertIn(f"TMPDIR={ok_tmp}", out_ok)
            self.assertTrue(runner.parse_durations(out_ok))

            self.assertNotEqual(rc_fail, 0)
            self.assertIn("Ran 1 test", out_fail)
            self.assertIn(f"TMPDIR={fail_tmp}", out_fail)


if __name__ == "__main__":
    unittest.main()
