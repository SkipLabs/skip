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
        # per-unit state.db files. stage1/bin/skc builds in stage1/target,
        # and stage1/lib/libstd.sklib runs after stage1/bin/skc against the
        # same stage1/target (hitting Fresh on std [lib], #1985).
        # stage1/bin/skfmt and stage1/bin/skargo build in their own isolated
        # target dirs (stage1/target-skfmt, stage1/target-skargo) so they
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
        self.assertEqual(prereqs("stage1/bin/skfmt"), ["stage0"])
        self.assertIn("stage1/bin/skc", prereqs("stage1/lib/libstd.sklib"))
        self.assertIn(
            "--target-dir stage1/target-skargo ", recipe("stage1/bin/skargo")
        )
        self.assertIn(
            "--target-dir stage1/target-skfmt", recipe("stage1/bin/skfmt")
        )
        self.assertIn(
            "--target-dir stage1/target ", recipe("stage1/lib/libstd.sklib")
        )
        self.assertNotIn("target-lib", recipe("stage1/lib/libstd.sklib"))
        for target in (
            "stage1/bin/skc",
            "stage1/bin/skfmt",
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

    def test_promote_reads_skfmt_from_target_skfmt(self):
        (self.deps / "skfmt-123.ll").unlink()
        skfmt_deps = self.root / "stage1/target-skfmt/host/release/deps"
        skfmt_deps.mkdir(parents=True)
        (skfmt_deps / "skfmt-456.ll").write_text("; skfmt from target-skfmt\n")
        (skfmt_deps / "skfmt-456.vtables.ll").write_text("; skfmt tables\n")
        result = self.promote()
        self.assertEqual(result.returncode, 0, result.stderr)
        with gzip.open(self.bootstrap / "skfmt_out64.ll.gz", "rt") as promoted:
            self.assertEqual(promoted.read(), "; skfmt from target-skfmt\n")
        with gzip.open(
            self.bootstrap / "skfmt_vtables64.ll.gz", "rt"
        ) as promoted:
            self.assertEqual(promoted.read(), "; skfmt tables\n")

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
            # libstd.sklib waits on skc so nothing shares stageN/target
            # concurrently under -j (#1581); skfmt uses stageN/target-skfmt so
            # it runs concurrently with skc.
            self.assertIn(
                f"stage{n}/bin/skc",
                prereqs(database, f"stage{n}/lib/libstd.sklib"),
            )
            self.assertEqual(prereqs(database, f"stage{n}/bin/skfmt"), [prev])
            self.assertIn(
                "--bin skfmt ", recipe(database, f"stage{n}/bin/skfmt")
            )
            self.assertIn(
                f"--target-dir stage{n}/target-skfmt",
                recipe(database, f"stage{n}/bin/skfmt"),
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

    def test_skargo_no_link_and_no_thinlto_probes(self):
        stage0_bin = self.root / "stage0/bin"
        stage0_bin.mkdir(parents=True)
        log = self.root / "skargo.log"

        def write_stubs(*, supports_no_link, supports_no_thinlto):
            skc_help = "--thinlto" if supports_no_thinlto else "--release"
            skargo_help = (
                "--link  Link final binaries (use --no-link)"
                if supports_no_link
                else "--one-shot"
            )
            skc_stub = stage0_bin / "skc"
            skc_stub.write_text(f"#!/bin/sh\necho '{skc_help}'\n")
            skc_stub.chmod(0o755)
            skargo_stub = stage0_bin / "skargo"
            skargo_stub.write_text(
                "#!/bin/sh\n"
                'if [ "$2" = "--help" ]; then\n'
                f"  echo '{skargo_help}'\n"
                "  exit 0\n"
                "fi\n"
                f'printf "%s\\n" "$*" > "{log}"\n'
            )
            skargo_stub.chmod(0o755)

        write_stubs(supports_no_link=True, supports_no_thinlto=True)
        res = self.make(
            "STAGE_DEPS=0",
            "SKARGO_NO_LINK=1",
            "SKC_NO_THINLTO=1",
            "stage1/bin/skc",
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        args = log.read_text().split()
        self.assertIn("--no-link", args)
        self.assertIn("--no-thinlto", args)

        # Older stage0 without either flag omits both cleanly.
        write_stubs(supports_no_link=False, supports_no_thinlto=False)
        res = self.make(
            "STAGE_DEPS=0",
            "SKARGO_NO_LINK=1",
            "SKC_NO_THINLTO=1",
            "stage1/bin/skc",
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        args = log.read_text().split()
        self.assertNotIn("--no-link", args)
        self.assertNotIn("--no-thinlto", args)

        # Default (flags = 0) never passes either even when stubs support them.
        write_stubs(supports_no_link=True, supports_no_thinlto=True)
        res = self.make("STAGE_DEPS=0", "stage1/bin/skc")
        self.assertEqual(res.returncode, 0, res.stderr)
        args = log.read_text().split()
        self.assertNotIn("--no-link", args)
        self.assertNotIn("--no-thinlto", args)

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

    @unittest.skipUnless(
        shutil.which(os.environ.get("SKIP_LLVM_LINK", "llvm-link"))
        and shutil.which(os.environ.get("SKIP_OPT", "opt")),
        "llvm-link and opt are required",
    )
    def test_same_ir_with_promoted_supports_reactive_cgu_shards(self):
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

        tools_dir = self.root / "tools"
        tools_dir.mkdir(exist_ok=True)
        shutil.copyfile(
            Path(__file__).resolve().parent / "promote_cgus.py",
            tools_dir / "promote_cgus.py",
        )

        # Replace monolithic skc IR with reactive .objs/*.ll shards (no vtables.ll).
        for old in self.deps.glob("skc-*"):
            old.unlink()
        objs = self.deps / "skc-1.objs"
        objs.mkdir()
        (objs / "mod_a.ll").write_text(
            "define i64 @skc_a() {\n  ret i64 1\n}\n"
        )
        (objs / "mod_b.ll").write_text(
            "define i64 @skc_b() {\n  ret i64 2\n}\n"
        )
        (objs / "mod_c.ll").write_text(
            "define i64 @skc_c() {\n  ret i64 3\n}\n"
        )

        # Seed a stale shard that promote must remove.
        (self.bootstrap / "skc_cgu_9.ll.gz").write_bytes(
            gzip.compress(b"; stale\n")
        )
        promoted = self.make(
            "STAGE_DEPS=0",
            "PROMOTE_BINS=skc",
            "BOOTSTRAP_CGUS=2",
            "promote",
            "STAGE=1",
        )
        self.assertEqual(promoted.returncode, 0, promoted.stderr)
        self.assertFalse((self.bootstrap / "skc_cgu_9.ll.gz").exists())
        self.assertTrue((self.bootstrap / "skc_out64.ll.gz").exists())
        self.assertTrue((self.bootstrap / "skc_cgu_1.ll.gz").exists())

        build = self.root / "build"
        build.mkdir()
        for gz in self.bootstrap.glob("skc_*.ll.gz"):
            (build / gz.name[:-3]).write_text(
                gzip.decompress(gz.read_bytes()).decode()
            )

        def run_check(extra_env=None):
            env = os.environ.copy()
            if extra_env:
                env.update(extra_env)
            return subprocess.run(
                [
                    "bash",
                    "-c",
                    f"shopt -s nullglob\n{fn_def}\nsame_ir_with_promoted stage1",
                ],
                cwd=self.root,
                env=env,
                capture_output=True,
                text=True,
            )

        res = run_check()
        self.assertEqual(res.returncode, 0, res.stderr)

        # Invalid TMPDIR must fail cleanly without writing into $PWD.
        bad_tmp = run_check({"TMPDIR": str(self.root / "no-such-tmpdir")})
        self.assertNotEqual(bad_tmp.returncode, 0)
        self.assertFalse((self.root / "skc_out64.ll").exists())

        # Unexpected bootstrap/skc_vtables64.ll.gz must fail the check.
        vt_gz = self.bootstrap / "skc_vtables64.ll.gz"
        vt_gz.write_bytes(gzip.compress(b"; stray vtables\n"))
        self.assertNotEqual(run_check().returncode, 0)
        vt_gz.unlink()

        # Stray out-of-range build/skc_cgu_9.ll must fail the check.
        (build / "skc_cgu_9.ll").write_text("; stray\n")
        self.assertNotEqual(run_check().returncode, 0)
        (build / "skc_cgu_9.ll").unlink()

        # Simulate verify-fixpoint CI job where stage0-toolchain.tar.gz omits
        # unpacked build/skc_*.ll files and bootstrap/skc_*.ll.gz comes solely
        # from the bootstrap-ir artifact.
        (build / "skc_cgu_1.ll").unlink()
        (build / "skc_out64.ll").unlink()
        res_gz = run_check()
        self.assertEqual(res_gz.returncode, 0, res_gz.stderr)

        # Mutating one reactive module must fail the promoted check even when
        # all shards are read from bootstrap/skc_*.ll.gz.
        (objs / "mod_c.ll").write_text(
            "define i64 @skc_c() {\n  ret i64 42\n}\n"
        )
        self.assertNotEqual(run_check().returncode, 0)

        # Invalid BOOTSTRAP_CGUS must fail promote cleanly (once, before loop).
        bad = self.make(
            "STAGE_DEPS=0",
            "PROMOTE_BINS=skc skargo",
            "BOOTSTRAP_CGUS=0",
            "promote",
            "STAGE=1",
        )
        self.assertNotEqual(bad.returncode, 0)
        self.assertEqual(
            bad.stderr.count("BOOTSTRAP_CGUS must be a positive"), 1
        )

    def test_monolithic_promotion_removes_stale_cgu_shards(self):
        (self.bootstrap / "skc_cgu_1.ll.gz").write_bytes(
            gzip.compress(b"; stale shard\n")
        )
        result = self.promote()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.bootstrap / "skc_cgu_1.ll.gz").exists())


@unittest.skipUnless(shutil.which("git"), "git is required")
class BootstrapCheckChangedTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-bootstrap-chg-")
        self.addCleanup(temporary.cleanup)
        self.repo = Path(temporary.name) / "repo"
        self.repo.mkdir()
        self.bootstrap = self.repo / "skiplang/compiler/bootstrap"
        self.bootstrap.mkdir(parents=True)
        self.script = (
            Path(__file__).resolve().parents[3] / "bin" / "bump_bootstrap.sh"
        )
        self._git(self.repo, "init")
        self._git(self.repo, "config", "user.name", "Test")
        self._git(self.repo, "config", "user.email", "test@example.com")
        self._git(self.bootstrap, "init")
        self._git(self.bootstrap, "config", "user.name", "Test")
        self._git(self.bootstrap, "config", "user.email", "test@example.com")
        self.base_commit = self._commit_repo(
            {
                "README.md": "init\n",
                "skiplang/compiler/src/main.sk": "fun main(): void { void }\n",
                "skiplang/compiler/Makefile": "all:\n",
                "skiplang/skargo/src/main.sk": "fun main(): void { void }\n",
                "skiplang/prelude/src/Runtime.sk": "module Runtime;\n",
                "skiplang/prelude/runtime/gc_heap.c": "int gc = 0;\n",
                "skiplang/prelude/runtime/tests/t.c": "int t = 0;\n",
                "skiplang/toml/src/toml.sk": "module TOML;\n",
                "bin/apt-install.sh": "#!/bin/sh\n",
            },
            "Initial commit",
        )
        self._commit_bootstrap(f"Update to {self.base_commit}")

    def _git(self, cwd, *args):
        res = subprocess.run(
            [
                "git",
                "-c",
                "commit.gpgsign=false",
                "-c",
                "core.fsync=none",
                *args,
            ],
            cwd=cwd,
            capture_output=True,
            text=True,
            check=True,
        )
        return res.stdout.strip()

    def _commit_repo(self, files, message):
        for rel, content in files.items():
            path = self.repo / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
            self._git(self.repo, "add", rel)
        self._git(self.repo, "commit", "-m", message)
        return self._git(self.repo, "rev-parse", "--short", "HEAD")

    def _commit_bootstrap(self, message):
        (self.bootstrap / "skc_out64.ll.gz").write_bytes(message.encode())
        self._git(self.bootstrap, "add", "skc_out64.ll.gz")
        self._git(self.bootstrap, "commit", "-m", message)

    def _run_check(self):
        env = os.environ.copy()
        env["BUMP_BOOTSTRAP_REPO_ROOT"] = str(self.repo)
        res = subprocess.run(
            ["bash", str(self.script), "--phase", "check-changed"],
            capture_output=True,
            text=True,
            env=env,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        return res.stdout.strip()

    def test_unchanged_at_exact_pinned_commit(self):
        self.assertEqual(self._run_check(), "changed=false")

    def test_unchanged_for_non_bootstrap_paths(self):
        self._commit_repo(
            {
                "README.md": "updated\n",
                "www/index.ts": "export {};\n",
                "skiplang/compiler/tests/Foo.sk": "fun main(): void { void }\n",
                "skiplang/compiler/src/README.md": "# notes\n",
                "skiplang/prelude/runtime/tests/t.c": "int t = 1;\n",
            },
            "Unrelated changes",
        )
        self.assertEqual(self._run_check(), "changed=false")

    def test_changed_for_compiler_skargo_prelude_and_deps(self):
        for path in (
            "skiplang/compiler/src/main.sk",
            "skiplang/compiler/Makefile",
            "skiplang/skargo/src/main.sk",
            "skiplang/prelude/src/Runtime.sk",
            "skiplang/prelude/runtime/gc_heap.c",
            "skiplang/toml/src/toml.sk",
            "bin/apt-install.sh",
        ):
            with self.subTest(path=path):
                head = self._commit_repo({path: f"// {path}\n"}, f"Edit {path}")
                self.assertEqual(self._run_check(), "changed=true")
                self._commit_bootstrap(f"Update to {head}")
                self.assertEqual(self._run_check(), "changed=false")

    def test_unparseable_or_unknown_commit_defaults_to_changed(self):
        self._commit_bootstrap("Manual bootstrap snapshot")
        self.assertEqual(self._run_check(), "changed=true")

        self._commit_bootstrap("Update to deadbeef0")
        self.assertEqual(self._run_check(), "changed=true")


if __name__ == "__main__":
    unittest.main()
