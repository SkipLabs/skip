"""Checks for run_backend_tests.py's sharding and unit discovery (no compiler needed)."""

import argparse
import contextlib
import io
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

import run_backend_tests as runner
import test_reactive_backend as reactive_o0
import test_reactive_backend_opt as reactive_o2
import test_ir_verification as irv_test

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

    def test_expected_seconds_has_no_stale_modules(self):
        stale = set(runner.EXPECTED_SECONDS) - set(self.modules)
        self.assertEqual(stale, set(), "Stale entries in EXPECTED_SECONDS")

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

    def test_order_units_lpt_starts_heavy_single_unit_first(self):
        expected = {"test_multi": 500.0, "test_single": 165.0, "test_fast": 5.0}
        module_units = {
            "test_multi": [("test_multi", f"u{i}") for i in range(12)],
            "test_single": [("test_single", "u0")],
            "test_fast": [("test_fast", "u0")],
        }
        ordered = runner.order_units_lpt(module_units, expected)
        self.assertEqual(ordered[0], ("test_single", "u0"))
        self.assertEqual(ordered[1][0], "test_multi")
        self.assertEqual(ordered[-1], ("test_fast", "u0"))


class DiscoveryTests(unittest.TestCase):
    def _discover_temp_module(self, name, source, split_methods=True):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            (tmp_path / f"{name}.py").write_text(source)
            sys.modules.pop(name, None)
            try:
                return runner.discover_module_units(
                    name, tmp_path, split_methods=split_methods
                )
            finally:
                sys.modules.pop(name, None)

    def test_splits_plain_test_case_methods(self):
        units = self._discover_temp_module(
            "tmp_plain_split_mod",
            """
import unittest

class PlainTests(unittest.TestCase):
    def test_a(self):
        pass
    def test_b(self):
        pass
""",
        )
        self.assertEqual(
            units,
            [
                (
                    "tmp_plain_split_mod",
                    "tmp_plain_split_mod.PlainTests.test_a",
                ),
                (
                    "tmp_plain_split_mod",
                    "tmp_plain_split_mod.PlainTests.test_b",
                ),
            ],
        )

    def test_preserves_setup_class_and_splits_sibling_class(self):
        units = self._discover_temp_module(
            "tmp_mixed_fixture_mod",
            """
import unittest

class SharedFixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        pass
    def test_one(self):
        pass
    def test_two(self):
        pass

class IndependentTests(unittest.TestCase):
    def test_alpha(self):
        pass
    def test_beta(self):
        pass
""",
        )
        self.assertEqual(
            units,
            [
                (
                    "tmp_mixed_fixture_mod",
                    "tmp_mixed_fixture_mod.IndependentTests.test_alpha",
                ),
                (
                    "tmp_mixed_fixture_mod",
                    "tmp_mixed_fixture_mod.IndependentTests.test_beta",
                ),
                (
                    "tmp_mixed_fixture_mod",
                    "tmp_mixed_fixture_mod.SharedFixture",
                ),
            ],
        )

    def test_preserves_setup_module(self):
        units = self._discover_temp_module(
            "tmp_setup_module_mod",
            """
import unittest

def setUpModule():
    pass

class ModTests(unittest.TestCase):
    def test_a(self):
        pass
    def test_b(self):
        pass
""",
        )
        self.assertEqual(
            units, [("tmp_setup_module_mod", "tmp_setup_module_mod")]
        )

    def test_split_disabled_returns_single_module_unit(self):
        units = self._discover_temp_module(
            "tmp_no_split_mod",
            """
import unittest

class PlainTests(unittest.TestCase):
    def test_a(self):
        pass
    def test_b(self):
        pass
""",
            split_methods=False,
        )
        self.assertEqual(units, [("tmp_no_split_mod", "tmp_no_split_mod")])

    def test_import_failure_falls_back_to_module(self):
        units = self._discover_temp_module(
            "tmp_broken_import_mod",
            "raise RuntimeError('boom')\n",
        )
        self.assertEqual(
            units, [("tmp_broken_import_mod", "tmp_broken_import_mod")]
        )

    def test_real_slow_module_splits_into_methods(self):
        units = runner.discover_module_units(
            "test_archive_metadata_cache", TOOLS
        )
        self.assertGreater(len(units), 1)
        for mod, target in units:
            self.assertEqual(mod, "test_archive_metadata_cache")
            self.assertTrue(
                target.startswith(
                    "test_archive_metadata_cache.ArchiveMetadataCacheTests.test_"
                ),
                target,
            )

    def test_real_setup_class_module_stays_grouped(self):
        units = runner.discover_module_units("test_persistent_census", TOOLS)
        self.assertEqual(
            units,
            [
                (
                    "test_persistent_census",
                    "test_persistent_census.PersistentCensusTests",
                )
            ],
        )

    def test_run_unit_executes_single_method_in_isolated_tmpdir(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            tools_dir = tmp_path / "tools"
            tools_dir.mkdir()
            (tools_dir / "tmp_run_unit_mod.py").write_text("""
import os, pathlib, unittest

class RunTests(unittest.TestCase):
    def test_ok(self):
        tmpdir = pathlib.Path(os.environ["TMPDIR"])
        self.assertTrue(tmpdir.is_dir())
        (tmpdir / "leftover.tmp").write_text("data")
    def test_fail(self):
        tmpdir = pathlib.Path(os.environ["TMPDIR"])
        (tmpdir / "leftover.tmp").write_text("data")
        self.fail("boom")
""")
            mod, target, rc, out, elapsed = runner.run_unit(
                0,
                "tmp_run_unit_mod",
                "tmp_run_unit_mod.RunTests.test_ok",
                tools_dir,
                dict(PYTHONDONTWRITEBYTECODE="1"),
                tmp_path,
            )
            self.assertEqual(mod, "tmp_run_unit_mod")
            self.assertEqual(target, "tmp_run_unit_mod.RunTests.test_ok")
            self.assertEqual(rc, 0, out)
            self.assertGreaterEqual(elapsed, 0.0)
            self.assertFalse(
                (tmp_path / "0000-tmp_run_unit_mod.RunTests.test_ok").exists()
            )

            _, _, fail_rc, _, _ = runner.run_unit(
                1,
                "tmp_run_unit_mod",
                "tmp_run_unit_mod.RunTests.test_fail",
                tools_dir,
                dict(PYTHONDONTWRITEBYTECODE="1"),
                tmp_path,
            )
            self.assertNotEqual(fail_rc, 0)
            self.assertFalse(
                (tmp_path / "0001-tmp_run_unit_mod.RunTests.test_fail").exists()
            )

    def test_dedupe_modules_preserves_order(self):
        self.assertEqual(
            runner.dedupe_modules(["test_b", "test_a", "test_b", "test_c"]),
            ["test_b", "test_a", "test_c"],
        )

    def test_module_returncode_preserves_signal_failures(self):
        self.assertEqual(runner.module_returncode([0, 0]), 0)
        self.assertEqual(runner.module_returncode([0, 1, 0]), 1)
        self.assertEqual(runner.module_returncode([0, -9, 0]), -9)
        self.assertEqual(runner.module_returncode([-11]), -11)


class UnitEnvTests(unittest.TestCase):
    def _build(self, base_env, jobs, legacy_compiler=None):
        return runner.build_unit_env(
            base_env,
            jobs=jobs,
            compiler="/tmp/wrapper-skc",
            compiler_bin=Path("/tmp/bin/skc"),
            sysroot=Path("/tmp/deps"),
            legacy_compiler=legacy_compiler,
        )

    def test_concurrent_jobs_defaults_compile_workers_to_two(self):
        for jobs in (2, 16):
            env = self._build({"PATH": "/usr/bin"}, jobs=jobs)
            self.assertEqual(
                env["SKC_COMPILE_WORKERS"],
                runner.DEFAULT_CONCURRENT_COMPILE_WORKERS,
            )
            self.assertEqual(env["SKC_COMPILE_WORKERS"], "2")
            self.assertEqual(env["PYTHONDONTWRITEBYTECODE"], "1")
            self.assertEqual(env["SKC_COMPILER_BIN"], "/tmp/bin/skc")
            self.assertEqual(env["SKC_SYSROOT_DIR"], "/tmp/deps")
            for selector in runner.COMPILER_SELECTORS:
                self.assertEqual(env[selector], "/tmp/wrapper-skc")
            self.assertNotIn("SKC_ARCHIVE_LEGACY_COMPILER", env)

    def test_concurrent_jobs_preserves_explicit_compile_workers(self):
        for explicit in ("1", "4", "8"):
            env = self._build(
                {"PATH": "/usr/bin", "SKC_COMPILE_WORKERS": explicit}, jobs=16
            )
            self.assertEqual(env["SKC_COMPILE_WORKERS"], explicit)

    def test_single_job_leaves_compile_workers_unset_by_default(self):
        env = self._build(
            {"PATH": "/usr/bin"}, jobs=1, legacy_compiler="/tmp/legacy-skc"
        )
        self.assertNotIn("SKC_COMPILE_WORKERS", env)
        self.assertEqual(env["SKC_ARCHIVE_LEGACY_COMPILER"], "/tmp/legacy-skc")

        explicit_env = self._build(
            {"PATH": "/usr/bin", "SKC_COMPILE_WORKERS": "3"}, jobs=1
        )
        self.assertEqual(explicit_env["SKC_COMPILE_WORKERS"], "3")

    def test_main_wires_compile_workers_for_concurrent_and_single_job(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            compiler = root / "skc"
            compiler.write_text("#!/bin/sh\nexit 0\n")
            compiler.chmod(0o755)
            sysroot = root / "sysroot"
            sysroot.mkdir()
            (sysroot / "libstd.sklib").write_bytes(b"!<arch>\n")
            scratch = root / "scratch"

            def run_main_capture(jobs, explicit_workers=None):
                captured = {}

                def fake_run_unit(index, module, target, tools, env, unit_root):
                    captured["workers"] = env.get("SKC_COMPILE_WORKERS")
                    return (
                        module,
                        target,
                        0,
                        "Ran 1 test in 0.001s\nOK\n",
                        0.0,
                    )

                base_env = dict(os.environ)
                base_env.pop("SKC_COMPILE_WORKERS", None)
                if explicit_workers is not None:
                    base_env["SKC_COMPILE_WORKERS"] = explicit_workers
                argv = [
                    "run_backend_tests.py",
                    "--compiler",
                    str(compiler),
                    "--sysroot",
                    str(sysroot),
                    "--scratch",
                    str(scratch),
                    "--jobs",
                    str(jobs),
                    "test_llvm_artifact_diff",
                ]
                with (
                    mock.patch.dict(os.environ, base_env, clear=True),
                    mock.patch.object(sys, "argv", argv),
                    mock.patch.object(
                        runner, "run_unit", side_effect=fake_run_unit
                    ),
                    contextlib.redirect_stdout(io.StringIO()),
                ):
                    rc = runner.main()
                self.assertEqual(rc, 0)
                return captured["workers"]

            self.assertEqual(run_main_capture(jobs=16), "2")
            self.assertEqual(
                run_main_capture(jobs=16, explicit_workers="5"), "5"
            )
            self.assertIsNone(run_main_capture(jobs=1))
            self.assertEqual(
                run_main_capture(jobs=1, explicit_workers="3"), "3"
            )


class ReactiveBackendSplitTests(unittest.TestCase):
    def test_discover_splits_reactive_o0_and_o2_modules(self):
        o0_units = runner.discover_module_units("test_reactive_backend", TOOLS)
        self.assertGreater(len(o0_units), 1)
        for mod, target in o0_units:
            self.assertEqual(mod, "test_reactive_backend")
            self.assertTrue(
                target.startswith(
                    "test_reactive_backend.ReactiveBackendTests.test_"
                ),
                target,
            )

        o2_units = runner.discover_module_units(
            "test_reactive_backend_opt", TOOLS
        )
        self.assertGreater(len(o2_units), 1)
        for mod, target in o2_units:
            self.assertEqual(mod, "test_reactive_backend_opt")
            self.assertTrue(
                target.startswith(
                    "test_reactive_backend_opt.ReactiveBackendOptTests.test_"
                ),
                target,
            )

    def test_o0_split_methods_cover_all_run_sh_cases_without_drift(self):
        expected = reactive_o0.list_reactive_cases("o0")
        expected_cli = [c for c in expected if c.startswith("cli:")]
        configured_cli = [
            case for _, cases in reactive_o0.CLI_GROUPS for case in cases
        ]
        self.assertEqual(
            len(configured_cli),
            len(set(configured_cli)),
            "Duplicate CLI case in CLI_GROUPS",
        )
        self.assertEqual(
            set(configured_cli),
            set(expected_cli),
            "CLI_GROUPS drifted from run.sh --list",
        )

        cls = reactive_o0.ReactiveBackendTests
        discovered_methods = unittest.TestLoader().getTestCaseNames(cls)
        self.assertEqual(set(discovered_methods), set(cls._case_groups.keys()))
        covered = [
            case
            for method in discovered_methods
            for case in cls._case_groups[method]
        ]
        self.assertEqual(
            len(covered),
            len(set(covered)),
            "Duplicate case across ReactiveBackendTests methods",
        )
        self.assertEqual(
            set(covered),
            set(expected),
            "ReactiveBackendTests methods drifted from run.sh --list (o0)",
        )

    def test_o2_split_methods_cover_all_run_sh_cases_without_drift(self):
        expected = reactive_o0.list_reactive_cases("o2")
        self.assertTrue(
            all(case.startswith("fixture:") for case in expected), expected
        )
        cls = reactive_o2.ReactiveBackendOptTests
        discovered_methods = unittest.TestLoader().getTestCaseNames(cls)
        self.assertEqual(set(discovered_methods), set(cls._case_groups.keys()))
        covered = [
            case
            for method in discovered_methods
            for case in cls._case_groups[method]
        ]
        self.assertEqual(
            len(covered),
            len(set(covered)),
            "Duplicate case across ReactiveBackendOptTests methods",
        )
        self.assertEqual(
            set(covered),
            set(expected),
            "ReactiveBackendOptTests methods drifted from run.sh --list (o2)",
        )

    def test_run_sh_list_matches_fixtures_and_cli_functions(self):
        codegen_dir = reactive_o0.RUN_SH.parent
        on_disk_fixtures = {
            f"fixture:{path.name[:-len('.sk.in')]}"
            for path in codegen_dir.glob("*.sk.in")
        }
        all_cases = reactive_o0.list_reactive_cases("all")
        o0_cases = reactive_o0.list_reactive_cases("o0")
        o2_cases = reactive_o0.list_reactive_cases("o2")
        self.assertEqual(all_cases, o0_cases)
        self.assertEqual(set(o2_cases), on_disk_fixtures)
        self.assertEqual(
            {c for c in o0_cases if c.startswith("fixture:")},
            on_disk_fixtures,
        )

        script = reactive_o0.RUN_SH.read_text()
        cli_funcs = set(re.findall(r"^run_cli_([a-z0-9_]+)\(\)", script, re.M))
        cli_funcs.discard("case")
        listed_cli_funcs = {
            c[len("cli:") :].replace("-", "_")
            for c in o0_cases
            if c.startswith("cli:")
        }
        self.assertEqual(
            listed_cli_funcs,
            cli_funcs,
            "run_cli_* functions in run.sh drifted from CLI_CASES",
        )

    def test_run_sh_rejects_invalid_mode_and_tests(self):
        cases = (
            ({"REACTIVE_MODE": "bogus"}, ["--list"], "Unknown REACTIVE_MODE"),
            (
                {"REACTIVE_TESTS": "does_not_exist"},
                ["/nonexistent"],
                "Unknown test case",
            ),
            (
                {"REACTIVE_TESTS": ""},
                ["/nonexistent"],
                "contains no test names",
            ),
            (
                {"REACTIVE_TESTS": "  , \n "},
                ["/nonexistent"],
                "contains no test names",
            ),
            (
                {"REACTIVE_MODE": "o2", "REACTIVE_TESTS": "cli:verify"},
                ["/nonexistent"],
                "not applicable in REACTIVE_MODE=o2",
            ),
            (
                {"REACTIVE_MODE": "o2", "REACTIVE_TESTS": "verify"},
                ["/nonexistent"],
                "not applicable in REACTIVE_MODE=o2",
            ),
            ({}, ["--list", "extra"], "Unexpected argument"),
            ({}, ["--bogus-flag"], "Unknown option"),
            (
                {"REACTIVE_TESTS": "fixture:min"},
                ["/nonexistent-skc-dir-for-test"],
                "SKC_DIR not found",
            ),
        )
        for overrides, args, expected_err in cases:
            env = dict(os.environ)
            env.pop("REACTIVE_MODE", None)
            env.pop("REACTIVE_TESTS", None)
            env.update(overrides)
            result = subprocess.run(
                ["bash", str(reactive_o0.RUN_SH), *args],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            self.assertEqual(
                result.returncode,
                2,
                f"Expected exit 2 for env={overrides}, args={args}, "
                f"stderr={result.stderr!r}",
            )
            self.assertIn(expected_err, result.stderr)

    def test_run_sh_help_exits_zero(self):
        for flag in ("-h", "--help"):
            result = subprocess.run(
                ["bash", str(reactive_o0.RUN_SH), flag],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("REACTIVE_TESTS", result.stdout)

    def test_run_sh_parses_multiline_and_deduplicates_reactive_tests(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            skc_dir = root / "skc_dir"
            (skc_dir / "deps").mkdir(parents=True)
            log_file = root / "calls.log"
            mock_skc = skc_dir / "skc"
            mock_skc.write_text(
                "#!/bin/sh\n"
                f'printf "%s\\n" "$*" >> "{log_file}"\n'
                "exit 1\n"
            )
            mock_skc.chmod(0o755)
            out_dir = root / "out"
            env = dict(
                os.environ,
                REACTIVE_MODE="o0",
                REACTIVE_TESTS="fixture:min\nmin,cli:verify\nverify",
            )
            result = subprocess.run(
                ["bash", str(reactive_o0.RUN_SH), str(skc_dir), str(out_dir)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            self.assertEqual(result.returncode, 1, result.stdout)
            calls = log_file.read_text().splitlines()
            self.assertEqual(len(calls), 2, calls)
            self.assertIn("-o min.bin", calls[0])
            self.assertIn("-o generators-verify.bin", calls[1])

    def test_partition_fixtures_edge_cases(self):
        self.assertEqual(reactive_o0.partition_fixtures([], 7), [])
        self.assertEqual(
            reactive_o0.partition_fixtures(["a", "b"], 7),
            [("a",), ("b",)],
        )
        self.assertEqual(
            reactive_o0.partition_fixtures(["a", "b", "c", "d", "e"], 2),
            [("a", "c", "e"), ("b", "d")],
        )

    def test_attach_case_tests_rejects_empty_and_duplicate_groups(self):
        class Dummy(unittest.TestCase):
            pass

        with self.assertRaises(ValueError):
            reactive_o0.attach_case_tests(Dummy, "o0", [("empty", ())])
        with self.assertRaises(ValueError):
            reactive_o0.attach_case_tests(
                Dummy,
                "o0",
                [("dup", ("fixture:min",)), ("dup", ("fixture:arith",))],
            )

    def test_run_reactive_codegen_rejects_empty_cases(self):
        with self.assertRaises(ValueError):
            reactive_o0.run_reactive_codegen(self, "o0", ())

    def test_run_reactive_codegen_resolves_relative_paths_and_labels_failure(
        self,
    ):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "deps").mkdir()
            mock_skc = root / "mock-skc"
            mock_skc.write_text("#!/bin/sh\necho mock-skc-ran\nexit 1\n")
            mock_skc.chmod(0o755)
            prev_cwd = os.getcwd()
            try:
                os.chdir(root)
                with mock.patch.dict(
                    os.environ,
                    {
                        "SKC_COMPILER_BIN": "./mock-skc",
                        "SKC_SYSROOT_DIR": "./deps",
                    },
                ):
                    with self.assertRaises(AssertionError) as ctx:
                        reactive_o0.run_reactive_codegen(
                            self, "o0", ("fixture:min",)
                        )
            finally:
                os.chdir(prev_cwd)
            msg = str(ctx.exception)
            self.assertIn("REACTIVE_MODE=o0", msg)
            self.assertIn("REACTIVE_TESTS=fixture:min", msg)
            self.assertIn("FAIL min: compilation", msg)

    def test_codegen_fixtures_have_matching_expectations_and_ll_must(self):
        codegen_dir = reactive_o0.RUN_SH.parent
        fixtures = {
            p.name[: -len(".sk.in")] for p in codegen_dir.glob("*.sk.in")
        }
        expected = {
            p.name[: -len(".expected")]
            for p in codegen_dir.glob("*.expected")
            if not p.name.endswith((".gdb.expected", ".lldb.expected"))
        }
        o0_must = {
            p.name[: -len(".ll-must")]
            for p in codegen_dir.glob("*.ll-must")
            if not p.name.endswith("-O2.ll-must")
        }
        o2_must = {
            p.name[: -len("-O2.ll-must")]
            for p in codegen_dir.glob("*-O2.ll-must")
        }
        self.assertEqual(
            fixtures,
            expected,
            "Mismatch between *.sk.in fixtures and *.expected files",
        )
        self.assertEqual(
            o0_must - fixtures,
            set(),
            "Orphan *.ll-must files without matching *.sk.in",
        )
        self.assertEqual(
            o2_must - fixtures,
            set(),
            "Orphan *-O2.ll-must files without matching *.sk.in",
        )

    def test_discover_splits_hot_reload_scenarios(self):
        units = runner.discover_module_units("test_hot_reload", TOOLS)
        self.assertEqual(
            [target for _, target in units],
            [
                "test_hot_reload.HotReloadE2ETests.test_hot_reload_advanced_o0_chain",
                "test_hot_reload.HotReloadE2ETests.test_hot_reload_advanced_o0_concurrent",
                "test_hot_reload.HotReloadE2ETests.test_hot_reload_advanced_o0_scc",
                "test_hot_reload.HotReloadE2ETests.test_hot_reload_advanced_o2",
                "test_hot_reload.HotReloadE2ETests.test_hot_reload_core",
            ],
        )

    def test_hot_reload_script_rejects_invalid_scenario(self):
        script = (
            TOOLS.parent
            / "tests"
            / "reactive"
            / "codegen"
            / "test-hot-reload.sh"
        )
        result = subprocess.run(
            ["bash", str(script), "--scenario", "bogus"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("adv-o0-chain", result.stderr)
        self.assertIn("adv-o0-conc", result.stderr)
        self.assertIn("adv-o0-scc", result.stderr)


class CorpusBatchSplitTests(unittest.TestCase):
    """Pins the Native corpus batch split that removes the CI serial tail.

    The corpus determinism check used to run as one monolithic method inside
    a setUpClass-grouped class, forming a ~220s serial unit on one
    backend-regressions shard (mistralai/skip#107). It is now split into
    round-robin batch methods the runner fans across its workers.
    """

    def test_discover_splits_corpus_determinism_into_batch_methods(self):
        units = runner.discover_module_units("test_ir_verification", TOOLS)
        prefix = "test_ir_verification.CorpusDeterminismTests.test_"
        corpus = [target for _, target in units if target.startswith(prefix)]
        # One method per corpus batch plus the scale-program proxy, each an
        # independent unit (the class no longer groups via setUpClass).
        self.assertEqual(len(corpus), len(irv_test.corpus_batches()) + 1)
        self.assertGreater(len(corpus), 2)

    def test_corpus_batches_cover_all_native_files_without_drift(self):
        on_disk = {p.stem for p in irv_test.NATIVE_TESTS_DIR.glob("*.sk")}
        cls = irv_test.CorpusDeterminismTests
        discovered = unittest.TestLoader().getTestCaseNames(cls)
        batch_methods = [m for m in discovered if m in cls._corpus_batches]
        self.assertEqual(len(batch_methods), len(irv_test.corpus_batches()))
        covered = [
            p.stem
            for method in batch_methods
            for p in cls._corpus_batches[method]
        ]
        self.assertEqual(
            len(covered),
            len(set(covered)),
            "Duplicate corpus file across batches",
        )
        self.assertEqual(
            set(covered),
            on_disk,
            "Corpus batches drifted from tests/Native/*.sk",
        )

    def test_corpus_batches_are_balanced(self):
        sizes = [len(files) for _, files in irv_test.corpus_batches()]
        self.assertLessEqual(max(sizes) - min(sizes), 1)

    def test_corpus_batches_honor_limit_without_duplicates(self):
        with mock.patch.dict(os.environ, {"SKC_IR_CORPUS_LIMIT": "3"}):
            batches = irv_test.corpus_batches()
        covered = [p.stem for _, files in batches for p in files]
        self.assertEqual(len(covered), 3)
        self.assertEqual(len(covered), len(set(covered)))

    def test_empty_corpus_yields_single_empty_batch(self):
        # Keeps the "no corpus files" assertion reachable instead of silently
        # attaching no batch methods at all.
        with mock.patch.object(
            irv_test, "NATIVE_TESTS_DIR", Path("/nonexistent-corpus-dir")
        ):
            batches = irv_test.corpus_batches()
        self.assertEqual(batches, [("batch_0", ())])


if __name__ == "__main__":
    unittest.main()
