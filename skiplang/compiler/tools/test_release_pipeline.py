"""One-shot release compilation must preserve codegen and phase ownership."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"), "Needs skc wrapper"
)
class ReleasePipelineTests(unittest.TestCase):
    SOURCE = """
base class ReleaseBase { overridable fun value(): Int { 0 } }
class ReleaseBox<+T>(value: T)
class ReleaseChild() extends ReleaseBase { fun value(): Int { 7 } }
@no_inline fun choose(): ReleaseBase { ReleaseChild() }
const releaseConstant: Int = 11;
fun releaseValues(): mutable Iterator<Int> { yield 2; yield 3; }
untracked fun main(): void {
  box = ReleaseBox(choose());
  total = box.value.value() + releaseConstant;
  for (v in releaseValues()) { !total = total + v };
  print_raw(total.toString())
}
"""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-release-pipeline-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / "input.sk"
        self.source.write_text(self.SOURCE)
        self.iteration = 0

    def compile(self, name, *flags, success=True, extra_env=None):
        stamp = 946684800 + self.iteration
        os.utime(self.source, (stamp, stamp))
        self.iteration += 1
        binary = self.root / name
        env = dict(os.environ, SKC_TIME_PHASES="1", SKSTORE_PROFILE="1")
        if extra_env:
            env.update(extra_env)
        result = subprocess.run(
            [
                os.environ["SKC_FUNCTION_TEST_COMPILER"],
                "--release",
                "-O2",
                "--export-function-as",
                "main=skip_main",
                str(self.source),
                "-o",
                str(binary),
                *flags,
            ],
            text=True,
            capture_output=True,
            timeout=180,
            env=env,
        )
        if success:
            self.assertEqual(result.returncode, 0, result.stderr[-16000:])
        else:
            self.assertNotEqual(result.returncode, 0)
        return binary, result

    def test_oneshot_codegen_modes(self):
        # Reactive --one-shot matches cold non-one-shot output.
        control, _ = self.compile("control")
        self.assertEqual(subprocess.check_output([control]), b"23")
        for flags in (
            [],
            ["--no-inline", "--no-ipa"],
        ):
            with self.subTest(mode="reactive", flags=flags):
                binary, result = self.compile(
                    "reactive-os", "--one-shot", *flags
                )
                self.assertEqual(subprocess.check_output([binary]), b"23")
                self.assertIn("frontend/config_and_archives", result.stderr)
                self.assertIn("outer/makeOuter", result.stderr)

    def test_errors_then_repair_and_missing_output(self):
        self.source.write_text(self.SOURCE.replace("yield 3", "yield true"))
        _, result = self.compile("broken", "--one-shot", success=False)
        self.assertIn("input.sk", result.stderr)
        self.source.write_text(self.SOURCE)
        binary, _ = self.compile("repaired", "--one-shot")
        self.assertEqual(subprocess.check_output([binary]), b"23")
        binary.unlink()
        binary, _ = self.compile("repaired", "--one-shot")
        self.assertEqual(subprocess.check_output([binary]), b"23")

    def test_no_link_emits_usable_plan(self):
        binary, result = self.compile("no-link", "--one-shot", "--no-link")
        lines = result.stdout.splitlines()
        command = lines[
            lines.index("---LINK_ARGS_BEGIN---")
            + 1 : lines.index("---LINK_ARGS_END---")
        ]
        self.assertFalse(binary.exists())
        subprocess.run(command, check=True, capture_output=True, timeout=180)
        self.assertEqual(subprocess.check_output([binary]), b"23")

    def test_compile_workers_bounds_lld_threads_and_thinlto(self):
        if sys.platform == "darwin":
            self.skipTest("ELF ld.lld thread/ThinLTO flags are Linux-only")
        binary, result = self.compile(
            "workers-plan",
            "--one-shot",
            "--thinlto",
            "--no-link",
            extra_env={"SKC_COMPILE_WORKERS": "4"},
        )
        lines = result.stdout.splitlines()
        command = lines[
            lines.index("---LINK_ARGS_BEGIN---")
            + 1 : lines.index("---LINK_ARGS_END---")
        ]
        self.assertIn("-Wl,--threads=4", command)
        self.assertIn("-Wl,--thinlto-jobs=4", command)
        subprocess.run(command, check=True, capture_output=True, timeout=180)
        self.assertEqual(subprocess.check_output([binary]), b"23")

    def test_no_thinlto_skips_lto_flags_and_links(self):
        binary, result = self.compile(
            "no-thinlto-plan", "--one-shot", "--no-thinlto", "--no-link"
        )
        lines = result.stdout.splitlines()
        command = lines[
            lines.index("---LINK_ARGS_BEGIN---")
            + 1 : lines.index("---LINK_ARGS_END---")
        ]
        self.assertNotIn("-flto=thin", command)
        self.assertFalse(
            any(
                arg.startswith("-Wl,--thinlto") or arg.startswith("--thinlto")
                for arg in command
            ),
            command,
        )
        subprocess.run(command, check=True, capture_output=True, timeout=180)
        self.assertEqual(subprocess.check_output([binary]), b"23")

    def test_archive_handoff_preserves_package_environment(self):
        self.source.write_text(
            self.SOURCE.replace(
                "total.toString()", "total.toString() + releaseEnv"
            )
            + '\nconst releaseEnv: String = #env("RELEASE_PIPELINE_ENV");\n'
        )
        archive = self.root / "libphase.sklib"
        compiler = os.environ["SKC_FUNCTION_TEST_COMPILER"]
        result = subprocess.run(
            [
                compiler,
                "--release",
                "--one-shot",
                "--sklib-name=phase",
                str(self.source),
                "-o",
                str(archive),
            ],
            text=True,
            capture_output=True,
            timeout=180,
            env=dict(
                os.environ, SKC_TIME_PHASES="1", RELEASE_PIPELINE_ENV="saved"
            ),
        )
        self.assertEqual(result.returncode, 0, result.stderr[-16000:])
        self.assertIn("native/write_sklib", result.stderr)
        self.assertNotIn("release/outer", result.stderr)
        self.assertNotIn("release/assemble", result.stderr)
        binary = self.root / "from-archive"
        result = subprocess.run(
            [
                compiler,
                "--release",
                "--one-shot",
                "-O2",
                "-l",
                f"phase={archive}",
                "--export-function-as",
                "main=skip_main",
                "-o",
                str(binary),
            ],
            text=True,
            capture_output=True,
            timeout=180,
            env=dict(os.environ, RELEASE_PIPELINE_ENV="changed"),
        )
        self.assertEqual(result.returncode, 0, result.stderr[-16000:])
        self.assertEqual(subprocess.check_output([binary]), b"23saved")

    def test_check_retains_incremental_mode(self):
        database = self.root / "check.db"
        _, rejected = self.compile(
            "invalid",
            "--one-shot",
            "--init",
            str(self.root / "rejected.db"),
            success=False,
        )
        self.assertIn("cannot be combined", rejected.stderr)
        for idx, removed_flag in enumerate(
            (
                "--gc",
                "--no-gc",
                "--local-gc",
                "--no-incremental-backend",
                "--autogc",
                "--no-autogc",
            )
        ):
            with self.subTest(removed_flag=removed_flag):
                _, res = self.compile(
                    f"removed_flag_{idx}", removed_flag, success=False
                )
                self.assertNotEqual(res.returncode, 0)
                self.assertIn(removed_flag, res.stderr)
        binary, checked = self.compile(
            "checked", "--one-shot", "--check", "--init", str(database)
        )
        self.assertFalse(binary.exists())
        self.assertNotIn("release/frontend", checked.stderr)
        self.source.write_text(self.SOURCE.replace("yield 3", "yield true"))
        _, checked = self.compile(
            "checked",
            "--one-shot",
            "--check",
            "--data",
            str(database),
            success=False,
        )
        self.assertIn("input.sk", checked.stderr)
        self.source.write_text(self.SOURCE)
        self.compile(
            "checked", "--one-shot", "--check", "--data", str(database)
        )

    def test_region_pipeline_exception_and_nested_regions(self):
        self.source.write_text("""
class PipelineError(value: Array<Int>) extends Exception {
  fun toString(): String { this.value.size().toString() }
}
@gc
fun allocValues(n: Int): Array<Int> {
  Array::fill(10000, n)
}
untracked fun main(): void {
  for (_ in Range(0, 3)) {
    try {
      SKStore.withRegionPipeline((0, Array<Int>[]), state ~> {
        (n, previous) = state;
        if (n > 0) invariant(previous[123] == n - 1);
        if (n == 12) throw PipelineError(previous);
        values = allocValues(n);
        Some((n + 1, values))
      })
    } catch {
    | PipelineError(values) -> invariant(values[123] == 11)
    | exn -> throw exn
    };
  };
  SKStore.withRegionPipeline((0, Array<Int>[]), state ~> {
    (n, previous) = state;
    if (n > 0) invariant(previous[123] == n - 1);
    if (n == 12) None() else Some((n + 1, Array::fill(10000, n)))
  });
  print_raw("ok")
}
""")
        binary, _ = self.compile("regions", "--one-shot")
        self.assertEqual(subprocess.check_output([binary]), b"ok")

    def test_nontrivial_package_oneshot_matches_persistent(self):
        skiplang_dir = Path(__file__).resolve().parents[2]
        pkg_sources = sorted(
            str(p)
            for pkg in ("semver", "toml", "cli")
            for p in (skiplang_dir / pkg / "src").glob("*.sk")
        )
        self.assertGreaterEqual(len(pkg_sources), 10)
        driver = self.root / "driver.sk"
        driver.write_text("""
untracked fun main(): void {
  doc = TOML.decode("[pkg]\\nname = \\"skip\\"\\nver = \\"1.2.3\\"\\n");
  pkg = doc.getTable("pkg");
  v1 = Semver.Version::fromString(pkg.getString("ver"));
  v2 = Semver.Version::fromString("1.4.0-alpha.1");
  req = Semver.VersionReq::fromString("^1.2");
  cmd = Cli.Command(pkg.getString("name"));
  print_raw(`${cmd.name}:${v1}:${req.matches(v1)}:${req.matches(v2)}:${v1 < v2}`)
}
""")
        compiler = os.environ["SKC_FUNCTION_TEST_COMPILER"]
        outputs = {}
        for mode, extra in (
            ("oneshot", ["--one-shot"]),
            ("persistent", ["--init", str(self.root / "pkg.db")]),
        ):
            binary = self.root / f"pkg-{mode}"
            result = subprocess.run(
                [
                    compiler,
                    "--release",
                    "-O2",
                    "--export-function-as",
                    "main=skip_main",
                    *pkg_sources,
                    str(driver),
                    "-o",
                    str(binary),
                    *extra,
                ],
                text=True,
                capture_output=True,
                timeout=240,
            )
            self.assertEqual(result.returncode, 0, result.stderr[-16000:])
            outputs[mode] = subprocess.check_output([binary])
        self.assertEqual(outputs["oneshot"], b"skip:1.2.3:true:false:true")
        self.assertEqual(outputs["oneshot"], outputs["persistent"])

    def test_emit_llvm_ir_units_matches_full_build_and_skips_objects(self):
        full_bin, _ = self.compile("ir-units-full", "--one-shot")
        self.assertEqual(subprocess.check_output([full_bin]), b"23")

        ir_out, _ = self.compile(
            "ir-units-only", "--one-shot", "--emit=llvm-ir-units"
        )
        self.assertFalse(
            ir_out.exists(),
            "--emit=llvm-ir-units must not produce a linked binary",
        )
        full_objs = Path(f"{full_bin}.objs")
        ir_objs = Path(f"{ir_out}.objs")
        self.assertTrue(ir_objs.is_dir())
        self.assertEqual(
            list(ir_objs.glob("*.o")),
            [],
            "--emit=llvm-ir-units must skip clang++ object compilation",
        )
        full_lls = sorted(p.name for p in full_objs.glob("*.ll"))
        ir_lls = sorted(p.name for p in ir_objs.glob("*.ll"))
        self.assertGreater(len(ir_lls), 0)
        self.assertEqual(ir_lls, full_lls)
        for name in ir_lls:
            self.assertEqual(
                (ir_objs / name).read_bytes(),
                (full_objs / name).read_bytes(),
                f"IR unit mismatch for {name}",
            )

        # Incremental --init/--data with --emit=llvm-ir-units refreshes a
        # deleted .ll unit without invoking clang++ or the linker.
        db = self.root / "ir-units.db"
        inc_out, _ = self.compile(
            "ir-units-inc", "--init", str(db), "--emit=llvm-ir-units"
        )
        inc_objs = Path(f"{inc_out}.objs")
        first_ll = sorted(inc_objs.glob("*.ll"))[0]
        expected_bytes = first_ll.read_bytes()
        first_ll.unlink()
        self.compile("ir-units-inc", "--data", str(db), "--emit=llvm-ir-units")
        self.assertTrue(first_ll.is_file())
        self.assertEqual(first_ll.read_bytes(), expected_bytes)
        self.assertEqual(list(inc_objs.glob("*.o")), [])
        self.assertFalse(inc_out.exists())


if __name__ == "__main__":
    unittest.main()
