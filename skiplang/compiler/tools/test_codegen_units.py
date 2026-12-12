"""Multi-module native codegen units (`--codegen-units`) must match monolithic output."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"), "Needs skc wrapper"
)
class CodegenUnitsTests(unittest.TestCase):
    SOURCE = """
base class CguBase {
  overridable fun score(): Int { 1 }
}
class CguAlpha(x: Int) extends CguBase {
  fun score(): Int { this.x * 2 }
}
class CguBeta(y: Int) extends CguBase {
  fun score(): Int { this.y + 5 }
}
class CguBoom(msg: String) extends Exception {
  fun getMessage(): String { this.msg }
}

const kSharedLabel: String = "cgu-shared-const";
const kBaseValue: Int = 13;

@no_inline fun makeBase(flag: Bool): CguBase {
  if (flag) CguAlpha(7) else CguBeta(9)
}

@no_inline fun maybeThrow(n: Int): Int {
  if (n < 0) throw CguBoom(kSharedLabel) else n * 3
}

@no_inline fun runCaught(n: Int): Int {
  try {
    maybeThrow(n)
  } catch {
  | CguBoom(m) -> m.length()
  | exn -> throw exn
  }
}

@no_inline fun sumSeq(limit: Int): Int {
  acc = 0;
  for (v in genSeq(limit)) {
    !acc = acc + v
  };
  acc
}

fun genSeq(limit: Int): mutable Iterator<Int> {
  for (i in Range(0, limit)) {
    yield i + 1
  }
}

@no_inline fun applyClosure(x: Int, f: Int -> Int): Int {
  f(x) + kBaseValue
}

@no_inline fun stringCheck(): String {
  s1 = kSharedLabel + ":" + "shard-local";
  if (s1 == "cgu-shared-const:shard-local") s1 else "mismatch"
}

untracked fun main(): void {
  a = makeBase(true).score();
  b = makeBase(false).score();
  c = runCaught(-1) + runCaught(4);
  d = sumSeq(6);
  e = applyClosure(5, v -> v * v);
  print_raw(`${a},${b},${c},${d},${e},${stringCheck()}`)
}
"""

    EXPECTED = b"14,14,28,21,38,cgu-shared-const:shard-local"

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-codegen-units-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / "input.sk"
        self.source.write_text(self.SOURCE)

    def compile(
        self,
        name,
        *flags,
        success=True,
        extra_env=None,
        emit_export=True,
    ):
        binary = self.root / name
        cmd = [
            os.environ["SKC_FUNCTION_TEST_COMPILER"],
            "--release",
            "-O2",
        ]
        if emit_export:
            cmd.extend(["--export-function-as", "main=skip_main"])
        cmd.extend([str(self.source), "-o", str(binary), *flags])
        env = dict(os.environ, SKC_TIME_PHASES="1")
        if extra_env:
            env.update(extra_env)
        result = subprocess.run(
            cmd,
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

    def test_parity_across_codegen_unit_counts_and_backends(self):
        for mode in (["--one-shot"], ["--no-incremental-backend"]):
            for flags in (
                ["--codegen-units=1"],
                ["--codegen-units=1", "--split-support-module"],
                ["--codegen-units=4"],
                ["--codegen-units=8"],
            ):
                with self.subTest(mode=mode, flags=flags):
                    binary, result = self.compile(
                        f"bin_{mode[0].lstrip('-')}_{flags[0].split('=')[1]}",
                        *mode,
                        *flags,
                    )
                    self.assertEqual(
                        subprocess.check_output([binary]), self.EXPECTED
                    )
                    if mode == ["--no-incremental-backend"] and flags[0] in (
                        "--codegen-units=4",
                        "--codegen-units=8",
                    ):
                        self.assertIn("native/compile_asm_files", result.stderr)

    def test_ir_determinism_linkage_and_preamble_inlining(self):
        first, _ = self.compile(
            "det1", "--no-incremental-backend", "--codegen-units=4"
        )
        second, _ = self.compile(
            "det2", "--no-incremental-backend", "--codegen-units=4"
        )
        dir1 = Path(f"{first}.objs")
        dir2 = Path(f"{second}.objs")
        self.assertTrue(dir1.is_dir())
        self.assertFalse(Path(f"{first}.ll").exists())
        self.assertFalse(Path(f"{first}.vtables.ll").exists())

        ll1 = sorted(p.name for p in dir1.glob("*.ll"))
        ll2 = sorted(p.name for p in dir2.glob("*.ll"))
        self.assertEqual(ll1, ll2)
        self.assertIn("cgu_0.ll", ll1)
        self.assertIn("cgu_3.ll", ll1)
        self.assertIn("vtables.ll", ll1)
        # No leftover temporary worker logs.
        self.assertEqual(list(dir1.glob("*.log")), [])

        for name in ll1:
            self.assertEqual(
                (dir1 / name).read_text(),
                (dir2 / name).read_text(),
                f"{name} must be byte-identical across runs",
            )

        # Secondary function shards must preserve inlinable preamble helpers via
        # `available_externally` so LLVM still inlines `@SKIP_Obstack_store`.
        cgu0 = (dir1 / "cgu_0.ll").read_text()
        cgu1 = (dir1 / "cgu_1.ll").read_text()
        vtables = (dir1 / "vtables.ll").read_text()
        self.assertIn("define void @SKIP_Obstack_store(", cgu0)
        self.assertIn(
            "define available_externally void @SKIP_Obstack_store(", cgu1
        )
        self.assertIn("declare void @SKIP_Obstack_store(", vtables)
        self.assertIn("@.allVTables = hidden ", vtables)
        self.assertIn("@.allVTables = external ", cgu0)
        self.assertTrue(
            any(
                "define hidden " in (dir1 / n).read_text()
                for n in ll1
                if n.startswith("cgu_")
            ),
            "Cross-module function definitions must use hidden visibility",
        )

    def test_stale_artifacts_cleaned_on_unit_count_change(self):
        binary, _ = self.compile(
            "shrink", "--no-incremental-backend", "--codegen-units=4"
        )
        objs = Path(f"{binary}.objs")
        self.assertTrue((objs / "cgu_3.ll").exists())
        self.assertTrue((objs / "cgu_3.o").exists())

        # Shrinking to 2 units removes stale shards 2..3.
        self.compile("shrink", "--no-incremental-backend", "--codegen-units=2")
        self.assertTrue((objs / "cgu_0.ll").exists())
        self.assertTrue((objs / "cgu_1.ll").exists())
        self.assertFalse((objs / "cgu_2.ll").exists())
        self.assertFalse((objs / "cgu_3.ll").exists())
        self.assertFalse((objs / "cgu_3.o").exists())

        # Switching back to monolithic removes `.objs/` completely.
        self.compile("shrink", "--no-incremental-backend", "--codegen-units=1")
        self.assertFalse(objs.exists())
        self.assertTrue(Path(f"{binary}.ll").exists())

    def test_no_link_emits_precompiled_objects_and_links_cleanly(self):
        binary, result = self.compile(
            "nolink",
            "--no-incremental-backend",
            "--no-link",
            "--codegen-units=4",
        )
        lines = result.stdout.splitlines()
        command = lines[
            lines.index("---LINK_ARGS_BEGIN---")
            + 1 : lines.index("---LINK_ARGS_END---")
        ]
        self.assertFalse(binary.exists())
        obj_args = [arg for arg in command if arg.endswith(".o")]
        self.assertGreaterEqual(len(obj_args), 4, command)
        self.assertTrue(all(Path(p).exists() for p in obj_args))
        self.assertFalse(any(arg.endswith(".ll") for arg in command))
        subprocess.run(command, check=True, capture_output=True, timeout=180)
        self.assertEqual(subprocess.check_output([binary]), self.EXPECTED)

    @unittest.skipUnless(shutil.which("llvm-link"), "llvm-link is required")
    def test_llvm_link_promotion_of_cgu_shards_compiles_and_runs(self):
        binary, result = self.compile(
            "promo",
            "--no-incremental-backend",
            "--no-link",
            "--codegen-units=4",
        )
        lines = result.stdout.splitlines()
        command = lines[
            lines.index("---LINK_ARGS_BEGIN---")
            + 1 : lines.index("---LINK_ARGS_END---")
        ]
        objs = Path(f"{binary}.objs")
        linked_ir = self.root / "promoted_out64.ll"
        cgu_lls = sorted(str(p) for p in objs.glob("cgu_*.ll"))
        subprocess.run(
            ["llvm-link", "-S", *cgu_lls, "-o", str(linked_ir)],
            check=True,
            capture_output=True,
            timeout=120,
        )
        promoted_bin = self.root / "promoted_bin"
        # Replace `.o` inputs in the link plan with promoted IR + vtables IR.
        relinked = []
        inserted = False
        for i, arg in enumerate(command):
            if i > 0 and command[i - 1] == "-o":
                relinked.append(str(promoted_bin))
            elif arg.endswith(".o"):
                if not inserted:
                    relinked.append(str(linked_ir))
                    if (objs / "vtables.ll").exists():
                        relinked.append(str(objs / "vtables.ll"))
                    inserted = True
            else:
                relinked.append(arg)
        subprocess.run(relinked, check=True, capture_output=True, timeout=180)
        self.assertEqual(subprocess.check_output([promoted_bin]), self.EXPECTED)

    def test_cdylib_and_llvm_ir_emission(self):
        cdylib_src = self.root / "cdylib.sk"
        cdylib_src.write_text(
            '@cpp_export("cgu_exported_add")\n'
            "fun add(a: Int, b: Int): Int { a + b }\n"
            '@cpp_export("skip_main")\n'
            "fun skipMainStub(): void { void }\n"
        )
        lib = self.root / "libcgu.so"
        # Use `--no-link` so this test works when the stage1 sysroot `libstd`
        # archive is compiled without `-fPIC` (as on Linux x86_64).
        result = subprocess.run(
            [
                os.environ["SKC_FUNCTION_TEST_COMPILER"],
                "--release",
                "-O2",
                "--no-incremental-backend",
                "--emit=cdylib",
                "--no-link",
                "--verbose",
                "--codegen-units=4",
                str(cdylib_src),
                "-o",
                str(lib),
            ],
            text=True,
            capture_output=True,
            timeout=180,
        )
        self.assertEqual(result.returncode, 0, result.stderr[-16000:])
        lines = result.stdout.splitlines()
        command = lines[
            lines.index("---LINK_ARGS_BEGIN---")
            + 1 : lines.index("---LINK_ARGS_END---")
        ]
        self.assertIn("-shared", command)
        self.assertIn("-fPIC", command)
        obj_args = [arg for arg in command if arg.endswith(".o")]
        self.assertGreaterEqual(len(obj_args), 2, command)
        self.assertTrue(all(Path(p).exists() for p in obj_args))
        self.assertFalse(any(arg.endswith(".ll") for arg in command))
        clang_cmds = [
            line
            for line in result.stderr.splitlines()
            if line.startswith(">> clang++ ")
        ]
        self.assertEqual(len(clang_cmds), len(obj_args), clang_cmds)
        for cmd in clang_cmds:
            self.assertIn(" -fPIC ", cmd)

        ir_out, _ = self.compile(
            "single.ll",
            "--no-incremental-backend",
            "--emit=llvm-ir",
            "--codegen-units=4",
        )
        self.assertTrue(ir_out.is_file())
        self.assertFalse(Path(f"{ir_out}.objs").exists())
        self.assertIn("define ", ir_out.read_text())

    def test_env_var_precedence_last_wins_and_validation(self):
        binary, result = self.compile(
            "env_only",
            "--no-incremental-backend",
            extra_env={"SKC_CODEGEN_UNITS": "3"},
        )
        self.assertEqual(subprocess.check_output([binary]), self.EXPECTED)
        self.assertIn("native/compile_asm_files", result.stderr)
        self.assertTrue((Path(f"{binary}.objs") / "cgu_2.ll").exists())
        self.assertFalse((Path(f"{binary}.objs") / "cgu_3.ll").exists())

        # CLI flag overrides env var; last CLI flag wins when repeated.
        binary2, result2 = self.compile(
            "cli_override",
            "--no-incremental-backend",
            "--codegen-units=4",
            "--codegen-units",
            "1",
            extra_env={"SKC_CODEGEN_UNITS": "4"},
        )
        self.assertEqual(subprocess.check_output([binary2]), self.EXPECTED)
        self.assertNotIn("native/compile_asm_files", result2.stderr)
        self.assertTrue(Path(f"{binary2}.ll").exists())

        for bad in ("0", "-2", "abc", "257"):
            with self.subTest(bad=bad):
                _, res = self.compile(
                    f"bad_{bad}",
                    "--no-incremental-backend",
                    f"--codegen-units={bad}",
                    success=False,
                )
                self.assertEqual(res.returncode, 2)
                self.assertIn("Invalid --codegen-units", res.stderr)

        _, bad_workers = self.compile(
            "bad_workers",
            "--no-incremental-backend",
            "--codegen-units=2",
            success=False,
            extra_env={"SKC_CODEGEN_WORKERS": "0"},
        )
        self.assertEqual(bad_workers.returncode, 2)
        self.assertIn("Invalid SKC_CODEGEN_WORKERS", bad_workers.stderr)

    def test_opaque_user_preamble_and_module_asm_fallback(self):
        for label, snippet in (
            ("global_def", "@cgu_opaque_global = global i64 0\n"),
            ("module_asm", 'module asm ""\n'),
        ):
            with self.subTest(preamble=label):
                preamble = self.root / f"preamble_{label}.ll"
                preamble.write_text(snippet)
                binary, result = self.compile(
                    f"opaque_{label}",
                    "--no-incremental-backend",
                    "--codegen-units=4",
                    extra_env={"SKC_PREAMBLE": str(preamble)},
                )
                self.assertEqual(
                    subprocess.check_output([binary]), self.EXPECTED
                )
                self.assertTrue(Path(f"{binary}.ll").exists())
                self.assertFalse(Path(f"{binary}.objs").exists())
                self.assertFalse(Path(f"{binary}.o").exists())
                self.assertNotIn("native/compile_asm_files", result.stderr)

    def test_reactive_artifacts_cleaned_and_debug_info_supported(self):
        binary = self.root / "from_reactive"
        objs = Path(f"{binary}.objs")
        (objs / "thinlto-cache").mkdir(parents=True)
        (objs / "thinlto-cache" / "cached").write_bytes(b"x")
        (objs / "unit-1234.stamp").write_text("stamp")
        (objs / "unit-1234.ll").write_text("; old")
        (objs / "unit-1234.o").write_bytes(b"old")

        binary, _ = self.compile(
            "from_reactive",
            "--no-incremental-backend",
            "--debug-info",
            "--codegen-units=4",
        )
        self.assertEqual(subprocess.check_output([binary]), self.EXPECTED)
        entries = {p.name for p in objs.iterdir()}
        self.assertNotIn("thinlto-cache", entries)
        self.assertNotIn("unit-1234.stamp", entries)
        self.assertNotIn("unit-1234.ll", entries)
        self.assertNotIn("unit-1234.o", entries)
        self.assertIn("cgu_0.ll", entries)
        self.assertIn("cgu_3.ll", entries)

    def test_parallel_worker_failure_aborts_siblings_and_cleans_temp_files(
        self,
    ):
        fake_bin = self.root / "fake_bin"
        fake_bin.mkdir()
        fake_clang = fake_bin / "clang++"
        fake_clang.write_text(
            "#!/bin/sh\n"
            "out=''\n"
            "src=''\n"
            'for arg in "$@"; do\n'
            '  if [ "$prev" = "-o" ]; then out="$arg"; fi\n'
            '  case "$arg" in *.ll) src="$arg" ;; esac\n'
            '  prev="$arg"\n'
            "done\n"
            'case "$src" in\n'
            "  *cgu_0.ll)\n"
            '    : > "$out"\n'
            "    exit 0\n"
            "    ;;\n"
            "  *cgu_1.ll)\n"
            '    : > "$out"\n'
            "    sleep 0.15\n"
            '    echo "synthetic clang boom" >&2\n'
            "    exit 1\n"
            "    ;;\n"
            "  *)\n"
            '    : > "$out"\n'
            "    sleep 30\n"
            "    exit 0\n"
            "    ;;\n"
            "esac\n"
        )
        fake_clang.chmod(0o755)

        start = time.monotonic()
        binary, result = self.compile(
            "worker_fail",
            "--no-incremental-backend",
            "--codegen-units=4",
            success=False,
            extra_env={
                "PATH": f"{fake_bin}:{os.environ['PATH']}",
                "SKC_CODEGEN_WORKERS": "4",
            },
        )
        elapsed = time.monotonic() - start
        self.assertEqual(result.returncode, 1)
        self.assertLess(elapsed, 20.0, "sibling clang++ worker was not aborted")
        self.assertIn("Native command failed:", result.stderr)
        self.assertIn("synthetic clang boom", result.stderr)
        objs = Path(f"{binary}.objs")
        self.assertEqual(list(objs.glob("*.log")), [])
        self.assertFalse((objs / "cgu_1.o").exists())
        self.assertFalse((objs / "cgu_2.o").exists())
        self.assertFalse((objs / "cgu_3.o").exists())


if __name__ == "__main__":
    unittest.main()
