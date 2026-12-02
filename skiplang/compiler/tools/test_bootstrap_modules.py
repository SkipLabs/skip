"""Bootstrap promotion must preserve paired LLVM modules and old bootstraps."""

import gzip
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(shutil.which("make"), "make is required")
class BootstrapModuleTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-bootstrap-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        shutil.copyfile(
            Path(__file__).resolve().parents[1] / "Makefile",
            self.root / "Makefile",
        )
        self.bootstrap = self.root / "bootstrap"
        self.bootstrap.mkdir()
        self.deps = self.root / "stage1/target/host/release/deps"
        self.deps.mkdir(parents=True)
        for name in ("skc", "skargo", "skfmt"):
            (self.deps / f"{name}-123.ll").write_text(f"; {name} functions\n")

    def make(self, *args):
        return subprocess.run(
            ["make", *args],
            cwd=self.root,
            capture_output=True,
            text=True,
            timeout=30,
        )

    def promote(self):
        # Promotion itself is under test; the compiler build has its own guard.
        return self.make("-o", "stage1", "promote", "STAGE=1")

    def test_split_promotion_preserves_each_module(self):
        for name in ("skc", "skargo", "skfmt"):
            (self.deps / f"{name}-123.vtables.ll").write_text(
                f"; {name} tables\n"
            )
        result = self.promote()
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in ("skc", "skargo", "skfmt"):
            for suffix, contents in [
                ("out64", f"; {name} functions\n"),
                ("vtables64", f"; {name} tables\n"),
            ]:
                with gzip.open(
                    self.bootstrap / f"{name}_{suffix}.ll.gz", "rt"
                ) as promoted:
                    self.assertEqual(promoted.read(), contents)

    def test_monolithic_promotion_removes_old_table_images(self):
        for name in ("skc", "skargo", "skfmt"):
            (self.bootstrap / f"{name}_vtables64.ll.gz").write_bytes(b"stale")
        result = self.promote()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(list(self.bootstrap.glob("*.gz"))), 3)
        self.assertFalse(list(self.bootstrap.glob("*_vtables64.ll.gz")))

    def test_ambiguous_or_missing_primary_module_is_rejected(self):
        other = self.deps / "skc-456.ll"
        other.write_text("; stale compiler\n")
        self.assertNotEqual(self.promote().returncode, 0)
        other.unlink()
        (self.deps / "skc-123.ll").unlink()
        self.assertNotEqual(self.promote().returncode, 0)

    def test_stage_skargo_builds_are_isolated_under_j(self):
        # #1581: concurrent skargo processes sharing a target dir race on the
        # per-unit state.db files. stage1/bin/skc+skfmt build in stage1/target
        # and stage1/lib/libstd.sklib copies libstd-*.sklib from there once
        # stage1/bin/skc finishes. stage1/bin/skargo builds in its own
        # stage1/target-skargo so it can overlap with stage1/bin/skc under -j
        # without sharing a target dir. Every stage skargo invocation passes
        # --jobs.
        database = self.make("-pRrq", "-n", "STAGE=1").stdout

        def prereqs(target):
            match = re.search(
                rf"^{re.escape(target)}: (.*)$", database, re.MULTILINE
            )
            self.assertIsNotNone(
                match, f"no rule for {target} in make database"
            )
            return match.group(1).split()

        def recipe(target):
            rule = re.search(
                rf"^{re.escape(target)}: .*$", database, re.MULTILINE
            )
            self.assertIsNotNone(rule, f"no rule for {target} in make database")
            marked = re.search(
                r"^#  recipe to execute.*$\n((?:\t[^\n]*\n?)+)",
                database[rule.end() :],
                re.MULTILINE,
            )
            self.assertIsNotNone(
                marked, f"no recipe for {target} in make database"
            )
            return marked.group(1)

        self.assertEqual(prereqs("stage1/bin/skargo"), ["stage0"])
        self.assertIn("stage1/bin/skc", prereqs("stage1/lib/libstd.sklib"))
        self.assertIn(
            "--target-dir stage1/target-skargo ", recipe("stage1/bin/skargo")
        )
        self.assertNotIn("target-lib", recipe("stage1/lib/libstd.sklib"))
        self.assertIn(
            "copy_stage_libstd,stage1", recipe("stage1/lib/libstd.sklib")
        )
        for target in (
            "stage1/bin/skc",
            "stage1/bin/skargo",
        ):
            self.assertIn("--jobs", recipe(target))

    def test_promote_reads_skargo_from_target_skargo(self):
        (self.deps / "skargo-123.ll").unlink()
        skargo_deps = self.root / "stage1/target-skargo/host/release/deps"
        skargo_deps.mkdir(parents=True)
        (skargo_deps / "skargo-456.ll").write_text(
            "; skargo from target-skargo\n"
        )
        (skargo_deps / "skargo-456.vtables.ll").write_text("; skargo tables\n")
        result = self.promote()
        self.assertEqual(result.returncode, 0, result.stderr)
        with gzip.open(self.bootstrap / "skargo_out64.ll.gz", "rt") as promoted:
            self.assertEqual(promoted.read(), "; skargo from target-skargo\n")
        with gzip.open(
            self.bootstrap / "skargo_vtables64.ll.gz", "rt"
        ) as promoted:
            self.assertEqual(promoted.read(), "; skargo tables\n")

    def test_stage_libstd_copies_newest_dep_archive(self):
        old_sklib = self.deps / "libstd-old.sklib"
        new_sklib = self.deps / "libstd-new.sklib"
        old_sklib.write_bytes(b"old-std")
        new_sklib.write_bytes(b"new-std")
        os.utime(old_sklib, (1000, 1000))
        os.utime(new_sklib, (2000, 2000))
        result = self.make("-o", "stage1/bin/skc", "stage1/lib/libstd.sklib")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            (self.root / "stage1/lib/libstd.sklib").read_bytes(), b"new-std"
        )

    def test_stage_libstd_fails_when_missing_from_deps(self):
        result = self.make("-o", "stage1/bin/skc", "stage1/lib/libstd.sklib")
        self.assertNotEqual(result.returncode, 0)

    def test_stage0_links_optional_table_and_preserves_legacy_build(self):
        build = self.root / "build"
        build.mkdir()
        (build / "skc_out64.ll").write_text("; functions\n")
        args = [
            "-n",
            "-o",
            "check-bootstrap",
            "-o",
            "build/libskip_runtime64.a",
            "-o",
            "build/libbacktrace.a",
            "stage0/bin/skc",
        ]
        legacy = self.make(*args)
        self.assertEqual(legacy.returncode, 0, legacy.stderr)
        self.assertNotIn("skc_vtables64.ll", legacy.stdout)
        (self.bootstrap / "skc_vtables64.ll.gz").write_bytes(b"image marker")
        (build / "skc_vtables64.ll").write_text("; tables\n")
        split = self.make(*args)
        self.assertEqual(split.returncode, 0, split.stderr)
        link = next(
            line
            for line in split.stdout.splitlines()
            if line.startswith("clang++ ")
        )
        self.assertIn("build/skc_out64.ll", link)
        self.assertIn("build/skc_vtables64.ll", link)


if __name__ == "__main__":
    unittest.main()
