"""Bootstrap promotion must preserve paired LLVM modules and old bootstraps."""

import gzip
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
        # per-unit state.db files. stage1/bin/skc+skfmt build in stage1/target,
        # and stage1/lib/libstd.sklib runs after stage1/bin/skc against the
        # same stage1/target (hitting Fresh on std [lib], #1985).
        # stage1/bin/skargo builds in its own stage1/target-skargo so it can
        # overlap with stage1/bin/skc under -j without sharing a target dir.
        # Every stage skargo invocation passes --jobs.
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
        self.assertIn(
            "--target-dir stage1/target ", recipe("stage1/lib/libstd.sklib")
        )
        self.assertNotIn("target-lib", recipe("stage1/lib/libstd.sklib"))
        for target in (
            "stage1/bin/skc",
            "stage1/bin/skargo",
            "stage1/lib/libstd.sklib",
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

    @unittest.skipUnless(shutil.which("llvm-link"), "llvm-link is required")
    def test_promote_objs_with_vtables_preserves_split_bootstrap(self):
        for name in ("skc", "skargo", "skfmt"):
            (self.deps / f"{name}-123.ll").unlink()
            objs = self.deps / f"{name}-123.objs"
            objs.mkdir()
            (objs / "cgu_0.ll").write_text(
                f"define void @{name}_a() {{\n  ret void\n}}\n"
            )
            (objs / "cgu_1.ll").write_text(
                f"define void @{name}_b() {{\n  ret void\n}}\n"
            )
            (objs / "vtables.ll").write_text(f"; {name} vtables\n")
        result = self.promote()
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in ("skc", "skargo", "skfmt"):
            with gzip.open(
                self.bootstrap / f"{name}_out64.ll.gz", "rt"
            ) as promoted:
                ir = promoted.read()
                self.assertIn(f"@{name}_a", ir)
                self.assertIn(f"@{name}_b", ir)
            with gzip.open(
                self.bootstrap / f"{name}_vtables64.ll.gz", "rt"
            ) as promoted:
                self.assertEqual(promoted.read(), f"; {name} vtables\n")

    def test_stage_recipes_gate_codegen_units_on_compiler_help(self):
        database = self.make("-pRrq", "-n", "STAGE=1").stdout
        self.assertIn("skc_codegen_units =", database)
        self.assertIn("--codegen-units", database)
        for target in (
            "stage1/bin/skc",
            "stage1/bin/skargo",
            "stage1/lib/libstd.sklib",
            "stage2/bin/skc",
            "stage3/bin/skc",
        ):
            rule = re.search(
                rf"^{re.escape(target)}: .*$", database, re.MULTILINE
            )
            self.assertIsNotNone(rule, f"no rule for {target}")
            marked = re.search(
                r"^#  recipe to execute.*$\n((?:\t[^\n]*\n?)+)",
                database[rule.end() :],
                re.MULTILINE,
            )
            self.assertIsNotNone(marked, f"no recipe for {target}")
            self.assertIn("skc_codegen_units", marked.group(1))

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
        self.assertNotIn("skc_vtables64", legacy.stdout)
        (self.bootstrap / "skc_vtables64.ll.gz").write_bytes(b"image marker")
        (build / "skc_vtables64.ll").write_text("; tables\n")
        split = self.make(*args)
        self.assertEqual(split.returncode, 0, split.stderr)
        commands = [
            line
            for line in split.stdout.splitlines()
            if line.startswith("clang++ ")
        ]
        self.assertTrue(
            any(
                "-c -o build/skc_out64.o build/skc_out64.ll" in c
                for c in commands
            ),
            commands,
        )
        self.assertTrue(
            any(
                "-c -o build/skc_vtables64.o build/skc_vtables64.ll" in c
                for c in commands
            ),
            commands,
        )
        link = next(c for c in commands if "-o stage0/bin/skc " in c)
        self.assertIn("build/skc_out64.o", link)
        self.assertIn("build/skc_vtables64.o", link)
        self.assertIn("-fuse-ld=lld", link)
        self.assertNotIn("-g3", link)

    def test_fixpoint_stages_decouple_skc_from_skfmt_and_respect_stage_deps(
        self,
    ):
        database = self.make("-pRrq", "-n", "STAGE=1").stdout

        def prereqs(db, target):
            match = re.search(rf"^{re.escape(target)}:(.*)$", db, re.MULTILINE)
            self.assertIsNotNone(
                match, f"no rule for {target} in make database"
            )
            return match.group(1).split()

        def recipe(db, target):
            rule = re.search(rf"^{re.escape(target)}: .*$", db, re.MULTILINE)
            self.assertIsNotNone(rule, f"no rule for {target} in make database")
            marked = re.search(
                r"^#  recipe to execute.*$\n((?:\t[^\n]*\n?)+)",
                db[rule.end() :],
                re.MULTILINE,
            )
            self.assertIsNotNone(
                marked, f"no recipe for {target} in make database"
            )
            return marked.group(1)

        for n, prev in ((1, "stage0"), (2, "stage1"), (3, "stage2")):
            self.assertEqual(prereqs(database, f"stage{n}/bin/skc"), [prev])
            self.assertIn("--bin skc ", recipe(database, f"stage{n}/bin/skc"))
            self.assertNotIn("--bins", recipe(database, f"stage{n}/bin/skc"))
            # skfmt is serialized after libstd.sklib (which waits on skc) so
            # nothing shares stageN/target concurrently under -j (#1581).
            self.assertIn(
                f"stage{n}/bin/skc",
                prereqs(database, f"stage{n}/lib/libstd.sklib"),
            )
            self.assertIn(
                f"stage{n}/lib/libstd.sklib",
                prereqs(database, f"stage{n}/bin/skfmt"),
            )
            self.assertIn(
                "--bin skfmt ", recipe(database, f"stage{n}/bin/skfmt")
            )

        no_deps = self.make("-pRrq", "-n", "STAGE_DEPS=0").stdout
        self.assertEqual(prereqs(no_deps, "stage1/bin/skc"), [])
        self.assertEqual(prereqs(no_deps, "stage1/bin/skfmt"), [])
        self.assertEqual(prereqs(no_deps, "stage1/bin/skargo"), [])
        self.assertEqual(prereqs(no_deps, "stage2/bin/skc"), [])
        self.assertEqual(prereqs(no_deps, "stage2/bin/skargo"), [])
        self.assertEqual(
            prereqs(no_deps, "stage2/lib/libstd.sklib"), ["stage2/bin/skc"]
        )
        self.assertEqual(prereqs(no_deps, "stage3/bin/skc"), [])

    def test_selective_promote_bins(self):
        result = self.make(
            "STAGE_DEPS=0", "PROMOTE_BINS=skc", "promote", "STAGE=1"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            sorted(p.name for p in self.bootstrap.glob("*.gz")),
            ["skc_out64.ll.gz"],
        )

    def test_clean_stages_preserves_prelude_archives(self):
        build = self.root / "build"
        build.mkdir()
        (build / "skc_out64.ll").write_text("; ir\n")
        (build / "skc_out64.o").write_bytes(b"obj")
        (build / "libskip_runtime64.a").write_bytes(b"rt")
        (build / "libbacktrace.a").write_bytes(b"bt")
        (self.root / "stage0/bin").mkdir(parents=True)
        (self.root / "stage0/bin/skc").write_bytes(b"bin")
        result = self.make("clean-stages")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.root / "stage0").exists())
        self.assertFalse((self.root / "stage1").exists())
        self.assertFalse((build / "skc_out64.ll").exists())
        self.assertFalse((build / "skc_out64.o").exists())
        self.assertTrue((build / "libskip_runtime64.a").exists())
        self.assertTrue((build / "libbacktrace.a").exists())

    @unittest.skipUnless(shutil.which("llvm-link"), "llvm-link is required")
    def test_same_ir_with_promoted_supports_cgu_objs(self):
        script = (
            Path(__file__).resolve().parents[3] / "bin" / "bump_bootstrap.sh"
        ).read_text()
        match = re.search(
            r"^same_ir_with_promoted\(\) \{\n.*?\n\}\n",
            script,
            re.MULTILINE | re.DOTALL,
        )
        self.assertIsNotNone(match)
        fn_def = match.group(0)

        # Replace monolithic skc IR with multi-module cgu_*.ll + vtables.ll.
        for old in self.deps.glob("skc-*"):
            old.unlink()
        objs = self.deps / "skc-1.objs"
        objs.mkdir()
        (objs / "cgu_0.ll").write_text(
            "define void @skc_a() {\n  ret void\n}\n"
        )
        (objs / "cgu_1.ll").write_text(
            "define void @skc_b() {\n  ret void\n}\n"
        )
        (objs / "vtables.ll").write_text("; vtables\n")
        promoted = self.make(
            "STAGE_DEPS=0", "PROMOTE_BINS=skc", "promote", "STAGE=1"
        )
        self.assertEqual(promoted.returncode, 0, promoted.stderr)

        build = self.root / "build"
        build.mkdir()
        (build / "skc_out64.ll").write_text(
            gzip.decompress(
                (self.bootstrap / "skc_out64.ll.gz").read_bytes()
            ).decode()
        )
        (build / "skc_vtables64.ll").write_text(
            gzip.decompress(
                (self.bootstrap / "skc_vtables64.ll.gz").read_bytes()
            ).decode()
        )

        def run_check():
            return subprocess.run(
                [
                    "bash",
                    "-c",
                    f"shopt -s nullglob\n{fn_def}\nsame_ir_with_promoted stage1",
                ],
                cwd=self.root,
                capture_output=True,
                text=True,
            )

        self.assertEqual(run_check().returncode, 0)

        # Mutating a cgu shard or vtables.ll must fail the promoted check.
        (objs / "cgu_1.ll").write_text(
            "define void @skc_b_changed() {\n  ret void\n}\n"
        )
        self.assertNotEqual(run_check().returncode, 0)
        (objs / "cgu_1.ll").write_text(
            "define void @skc_b() {\n  ret void\n}\n"
        )
        (objs / "vtables.ll").write_text("; vtables changed\n")
        self.assertNotEqual(run_check().returncode, 0)

    def test_skargo_no_link_probe_and_codegen_units_override(self):
        default = self.make(
            "-n", "STAGE_DEPS=0", "SKC_CODEGEN_UNITS=8", "stage1/bin/skc"
        )
        self.assertEqual(default.returncode, 0, default.stderr)
        self.assertNotIn("--no-link", default.stdout)
        self.assertIn("--codegen-units=8", default.stdout)

        for stage, prev in ((1, 0), (2, 1), (3, 2)):
            for target in (
                f"stage{stage}/bin/skc",
                f"stage{stage}/bin/skfmt",
                f"stage{stage}/bin/skargo",
            ):
                res = self.make(
                    "-n",
                    "STAGE_DEPS=0",
                    "SKC_CODEGEN_UNITS=8",
                    "SKARGO_NO_LINK=1",
                    target,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertIn(
                    f"stage{prev}/bin/skargo build --help", res.stdout
                )
                self.assertIn("echo --no-link", res.stdout)
                self.assertIn("--codegen-units=1", res.stdout)
                self.assertNotIn("--codegen-units=8", res.stdout)

    def test_save_stage_ir_preserves_fixpoint_comparison_across_cgu_link(self):
        script = (
            Path(__file__).resolve().parents[3] / "bin" / "bump_bootstrap.sh"
        ).read_text()
        fns = []
        for name in ("stage_ll_file", "save_stage_ir", "same_ir"):
            match = re.search(
                rf"(?ms)^{name}\(\) \{{.*?\n\}}$",
                script,
            )
            self.assertIsNotNone(
                match, f"{name} not found in bump_bootstrap.sh"
            )
            fns.append(match.group(0))
        preamble = "shopt -s nullglob\n" + "\n".join(fns)

        # Stage 1 starts with monolithic .ll + .vtables.ll (from SKARGO_NO_LINK=1).
        (self.deps / "skc-123.vtables.ll").write_text("; skc tables\n")
        stage2_deps = self.root / "stage2/target/host/release/deps"
        stage2_deps.mkdir(parents=True)
        (stage2_deps / "skc-999.ll").write_text("; skc functions\n")
        (stage2_deps / "skc-999.vtables.ll").write_text("; skc tables\n")

        # Snapshot stage1 IR, then simulate stage1 being relinked with
        # --codegen-units=8 (replacing skc-*.ll with skc-*.objs/).
        res = subprocess.run(
            ["bash", "-c", f"{preamble}\nsave_stage_ir stage1"],
            cwd=self.root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        (self.deps / "skc-123.ll").unlink()
        (self.deps / "skc-123.vtables.ll").unlink()
        objs = self.deps / "skc-123.objs"
        objs.mkdir()
        (objs / "cgu_0.ll").write_text("; cgu0\n")

        # same_ir stage1 stage2 must still compare apples-to-apples via fixpoint-ir.
        match_res = subprocess.run(
            ["bash", "-c", f"{preamble}\nsame_ir stage1 stage2"],
            cwd=self.root,
            capture_output=True,
            text=True,
        )
        self.assertEqual(match_res.returncode, 0, match_res.stderr)

        (stage2_deps / "skc-999.vtables.ll").write_text("; changed tables\n")
        mismatch_res = subprocess.run(
            ["bash", "-c", f"{preamble}\nsame_ir stage1 stage2"],
            cwd=self.root,
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(mismatch_res.returncode, 0)


if __name__ == "__main__":
    unittest.main()
