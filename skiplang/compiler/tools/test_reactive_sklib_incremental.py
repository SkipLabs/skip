"""Incremental `--emit=sklib` cache and dependent `--data` rebuild regressions.

Exercises a transitive library chain (`libbase` -> `libmid` -> `app`) where
each build persists its own `--init`/`--data` database:
- library private helper body-only edits,
- library exported inlinable body edits at `-O2`,
- library exported signature, class field layout, and base-class override edits,
- library compile error and clean recovery,
verifying both output correctness (`--verify`) and untouched-unit `.o` reuse
in the dependent binary.
"""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"),
    "Set SKC_FUNCTION_TEST_COMPILER to a compiler wrapper",
)
class ReactiveSklibIncrementalTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(
            prefix="skip-reactive-sklib-inc-"
        )
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.libs = self.root / "libs"
        self.libs.mkdir()
        self.compiler = os.environ["SKC_FUNCTION_TEST_COMPILER"]
        self.tick = 1

    def write(self, name, content):
        path = self.root / name
        path.write_text(content)
        stamp = 946684800 + self.tick
        self.tick += 1
        os.utime(path, (stamp, stamp))
        return path

    def build_sklib(self, name, sources, deps=(), expect_ok=True):
        db = self.root / f"{name}.db"
        out = self.libs / f"lib{name}.sklib"
        db_flag = "--data" if db.exists() else "--init"
        cmd = [
            self.compiler,
            "--emit=sklib",
            f"--sklib-name={name}",
            "-L",
            str(self.libs),
            db_flag,
            str(db),
            "-o",
            str(out),
        ]
        for dep in deps:
            cmd.extend(["-l", dep])
        cmd.extend(str(s) for s in sources)
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        if expect_ok:
            self.assertEqual(
                res.returncode, 0, f"{res.stdout}\n{res.stderr}".strip()
            )
        else:
            self.assertNotEqual(res.returncode, 0, "expected sklib error")
        return res

    def build_app(self, sources, deps=(), extra=(), expect_ok=True):
        db = self.root / "app.db"
        binary = self.root / "app"
        db_flag = "--data" if db.exists() else "--init"
        cmd = [
            self.compiler,
            "--export-function-as",
            "main=skip_main",
            "-L",
            str(self.libs),
            db_flag,
            str(db),
            "-o",
            str(binary),
            *extra,
        ]
        for dep in deps:
            cmd.extend(["-l", dep])
        cmd.extend(str(s) for s in sources)
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        if expect_ok:
            self.assertEqual(
                res.returncode, 0, f"{res.stdout}\n{res.stderr}".strip()
            )
        else:
            self.assertNotEqual(res.returncode, 0, "expected app error")
        return binary, res

    def snapshot_obj_mtimes(self, binary, pattern):
        objs_dir = Path(str(binary) + ".objs")
        mtimes = {
            p.name: p.stat().st_mtime_ns for p in sorted(objs_dir.glob(pattern))
        }
        self.assertTrue(mtimes, f"expected object matching {pattern}")
        return mtimes

    def run_binary(self, binary):
        return subprocess.check_output([binary], text=True, timeout=60)

    def test_sklib_incremental_body_signature_layout_and_error_recovery(self):
        app_flags = ["--release", "-O2", "--verify"]
        base_v1 = (
            "module BaseLib;\n"
            "private fun factor(): Int { 2 }\n"
            "@no_inline fun scale(x: Int): Int { x * factor() }\n"
            "class Entry(id: Int, name: String)\n"
            "base class Metric {\n"
            "  fun weight(): Int;\n"
            "  @no_inline fun total(): Int { this.weight() + 1 }\n"
            "}\n"
            "class Flat(w: Int) extends Metric {\n"
            "  fun weight(): Int { this.w }\n"
            "}\n"
            "module end;\n"
        )
        mid_v1 = (
            "module MidLib;\n"
            "fun bonus(x: Int): Int { x + 5 }\n"
            "fun describe(x: Int): String {\n"
            '  e = BaseLib.Entry(x, "e-" + x.toString());\n'
            "  m: BaseLib.Metric = BaseLib.Flat(BaseLib.scale(e.id));\n"
            "  `${e.name}:${m.total()}:${bonus(x)}`\n"
            "}\n"
            "module end;\n"
        )
        unrelated = self.write(
            "unrelated.sk",
            '@no_inline fun untouchedTag(): String { "steady" }\n',
        )
        main_v1 = (
            "untracked fun main(): void {\n"
            "  print_raw(`${untouchedTag()}|${MidLib.describe(4)}|${MidLib.bonus(3)}`)\n"
            "}\n"
        )
        base_src = self.write("base.sk", base_v1)
        mid_src = self.write("mid.sk", mid_v1)
        main_src = self.write("main.sk", main_v1)

        # 1. Cold --init builds for libbase, libmid, and app.
        self.build_sklib("base", [base_src])
        self.build_sklib("mid", [mid_src], deps=["base"])
        binary, _ = self.build_app(
            [unrelated, main_src], deps=["mid"], extra=app_flags
        )
        self.assertEqual(self.run_binary(binary), "steady|e-4:9:9|8")
        unrelated_before = self.snapshot_obj_mtimes(binary, "unrelated*.o")

        # 2. Private helper body-only edit in libbase: rebuild base -> mid ->
        # app incrementally; `unrelated.o` in app must remain untouched.
        base_v2 = base_v1.replace(
            "fun factor(): Int { 2 }", "fun factor(): Int { 3 }"
        )
        self.write("base.sk", base_v2)
        self.build_sklib("base", [base_src])
        self.build_sklib("mid", [mid_src], deps=["base"])
        binary, _ = self.build_app(
            [unrelated, main_src], deps=["mid"], extra=app_flags
        )
        self.assertEqual(self.run_binary(binary), "steady|e-4:13:9|8")
        self.assertEqual(
            self.snapshot_obj_mtimes(binary, "unrelated*.o"), unrelated_before
        )

        # 3. Exported inlinable function body edit in libmid: app at -O2 must
        # pick up the new inlined body while keeping `unrelated.o` untouched.
        mid_v2 = mid_v1.replace(
            "fun bonus(x: Int): Int { x + 5 }",
            "fun bonus(x: Int): Int { x * 10 }",
        )
        self.write("mid.sk", mid_v2)
        self.build_sklib("mid", [mid_src], deps=["base"])
        binary, _ = self.build_app(
            [unrelated, main_src], deps=["mid"], extra=app_flags
        )
        self.assertEqual(self.run_binary(binary), "steady|e-4:13:40|30")
        self.assertEqual(
            self.snapshot_obj_mtimes(binary, "unrelated*.o"), unrelated_before
        )

        # 4. Exported signature, class field layout + refMask, and base-class
        # `final` -> `overridable` override edit in libbase, propagating across
        # libmid into app.
        base_v3 = (
            "module BaseLib;\n"
            "private fun factor(): Int { 3 }\n"
            "@no_inline fun scale(x: Int, bias: Int): Int { x * factor() + bias }\n"
            "class Entry(tag: String, id: Int, active: Bool, name: String)\n"
            "base class Metric {\n"
            "  fun weight(): Int;\n"
            "  @no_inline overridable fun total(): Int { this.weight() + 1 }\n"
            "}\n"
            "class Flat(w: Int) extends Metric {\n"
            "  fun weight(): Int { this.w }\n"
            "}\n"
            "class Boosted(w: Int) extends Metric {\n"
            "  fun weight(): Int { this.w }\n"
            "  @no_inline fun total(): Int { this.weight() * 2 }\n"
            "}\n"
            "module end;\n"
        )
        mid_v3 = (
            "module MidLib;\n"
            "fun bonus(x: Int): Int { x * 10 }\n"
            "fun describe(x: Int): String {\n"
            '  e = BaseLib.Entry("t", x, true, "e-" + x.toString());\n'
            "  e2 = e with {id => e.id + 1};\n"
            "  localGC();\n"
            "  ms: Array<BaseLib.Metric> = Array[\n"
            "    BaseLib.Flat(BaseLib.scale(e2.id, 1)),\n"
            "    BaseLib.Boosted(BaseLib.scale(e2.id, 2)),\n"
            "  ];\n"
            "  `${e2.tag}:${e2.name}:${e2.active}:${ms[0].total()}/${ms[1].total()}:${bonus(x)}`\n"
            "}\n"
            "module end;\n"
        )
        self.write("base.sk", base_v3)
        self.write("mid.sk", mid_v3)
        self.build_sklib("base", [base_src])
        self.build_sklib("mid", [mid_src], deps=["base"])
        binary, _ = self.build_app(
            [unrelated, main_src], deps=["mid"], extra=app_flags
        )
        # e2.id = 5 -> Flat(5*3+1=16).total()=17, Boosted(5*3+2=17).total()=34
        self.assertEqual(
            self.run_binary(binary), "steady|t:e-4:true:17/34:40|30"
        )
        self.assertEqual(
            self.snapshot_obj_mtimes(binary, "unrelated*.o"), unrelated_before
        )

        # 5. Library compile error on --emit=sklib --data followed by recovery.
        self.write(
            "mid.sk",
            mid_v3.replace(
                "fun bonus(x: Int): Int { x * 10 }",
                'fun bonus(x: Int): Int { "bad" }',
            ),
        )
        err_res = self.build_sklib(
            "mid", [mid_src], deps=["base"], expect_ok=False
        )
        self.assertIn("incompatible", err_res.stderr)
        self.assertNotIn("Invariant violation", err_res.stderr)

        self.write(
            "mid.sk",
            mid_v3.replace(
                "fun bonus(x: Int): Int { x * 10 }",
                "fun bonus(x: Int): Int { x * 100 }",
            ),
        )
        self.build_sklib("mid", [mid_src], deps=["base"])
        binary, _ = self.build_app(
            [unrelated, main_src], deps=["mid"], extra=app_flags
        )
        self.assertEqual(
            self.run_binary(binary), "steady|t:e-4:true:17/34:400|300"
        )
        self.assertEqual(
            self.snapshot_obj_mtimes(binary, "unrelated*.o"), unrelated_before
        )

    def test_native_archive_sklib_edits_do_not_reemit_all_functions(self):
        """Editing `.sk` in a `.sklib` that bundles native `.a` object code
        must NOT invalidate `computeFunctionChunk` across unrelated units, while
        editing the bundled native `.c`/`.a` archive still triggers relinking.
        """
        app_flags = ["--release", "-O2", "--verify", "--debug-skstore"]

        def build_native_archive(c_val):
            c_src = self.write(
                "nathelper.c",
                f"#include <stdint.h>\nint64_t sk_test_nathelper(void) {{ return {c_val}; }}\n",
            )
            obj = self.root / "nathelper.o"
            arc = self.root / "libnathelper.a"
            subprocess.run(
                ["clang", "-O0", "-c", str(c_src), "-o", str(obj)],
                check=True,
                capture_output=True,
                text=True,
                timeout=60,
            )
            if arc.exists():
                arc.unlink()
            ar_bin = shutil.which("llvm-ar") or "ar"
            subprocess.run(
                [ar_bin, "crs", str(arc), str(obj)],
                check=True,
                capture_output=True,
                text=True,
                timeout=60,
            )
            return arc

        def build_natlib(nat_src, arc):
            db = self.root / "natlib.db"
            out = self.libs / "libnatlib.sklib"
            db_flag = "--data" if db.exists() else "--init"
            res = subprocess.run(
                [
                    self.compiler,
                    "--emit=sklib",
                    "--sklib-name=natlib",
                    "-L",
                    str(self.libs),
                    db_flag,
                    str(db),
                    "-o",
                    str(out),
                    str(arc),
                    str(nat_src),
                ],
                capture_output=True,
                text=True,
                timeout=300,
            )
            self.assertEqual(
                res.returncode, 0, f"{res.stdout}\n{res.stderr}".strip()
            )

        nat_v1 = (
            "module NatLib;\n"
            '@debug\n@cpp_extern("sk_test_nathelper")\n'
            "@no_alloc\n"
            "native fun nativeVal(): Int;\n"
            "@no_inline fun compute(x: Int): Int { x + nativeVal() }\n"
            "module end;\n"
        )
        unrelated_src = self.write(
            "untouched.sk",
            'module Untouched;\n@no_inline fun label(): String { "steady" }\nmodule end;\n',
        )
        main_src = self.write(
            "main_nat.sk",
            "fun main(): void {\n"
            "  print_raw(`${Untouched.label()}:${NatLib.compute(1)}`);\n"
            "}\n",
        )
        nat_src = self.write("natlib.sk", nat_v1)
        arc = build_native_archive(41)
        build_natlib(nat_src, arc)

        binary, _ = self.build_app(
            [unrelated_src, main_src], deps=["natlib"], extra=app_flags
        )
        self.assertEqual(self.run_binary(binary), "steady:42")
        all_objs_before = self.snapshot_obj_mtimes(binary, "*.o")
        self.assertTrue(
            all_objs_before,
            "expected compiled .o files before incremental edits",
        )

        # 1. Comment-only edit in the `.sklib` with bundled C object code:
        #    ZERO functions may be re-emitted and ZERO `.o` files recompiled!
        self.write("natlib.sk", "// harmless comment edit\n" + nat_v1)
        build_natlib(nat_src, arc)
        binary, res_comment = self.build_app(
            [unrelated_src, main_src], deps=["natlib"], extra=app_flags
        )
        self.assertEqual(self.run_binary(binary), "steady:42")
        combined_log = res_comment.stdout + "\n" + res_comment.stderr
        self.assertNotIn(
            "WRITTEN:  /reactive/emit/functions/",
            combined_log,
            "comment-only edit in native-archive .sklib must not re-emit functions",
        )
        self.assertEqual(
            self.snapshot_obj_mtimes(binary, "*.o"), all_objs_before
        )

        # 2. 1-line body edit in `NatLib.compute`: `NatLib.compute` IS re-emitted
        #    (positive control for the log format), while the untouched unit is
        #    neither re-emitted nor recompiled.
        nat_v2 = nat_v1.replace("x + nativeVal()", "x + nativeVal() + 10")
        self.write("natlib.sk", nat_v2)
        build_natlib(nat_src, arc)
        binary, res_body = self.build_app(
            [unrelated_src, main_src], deps=["natlib"], extra=app_flags
        )
        self.assertEqual(self.run_binary(binary), "steady:52")
        untouched_before = {
            k: v
            for k, v in all_objs_before.items()
            if k.startswith("untouched")
        }
        self.assertTrue(
            untouched_before, "expected untouched*.o in initial object snapshot"
        )
        self.assertEqual(
            self.snapshot_obj_mtimes(binary, "untouched*.o"), untouched_before
        )
        body_log = res_body.stdout + "\n" + res_body.stderr
        self.assertIn("WRITTEN:  /reactive/emit/functions/", body_log)
        self.assertIn("NatLib.compute", body_log)
        self.assertNotIn("Untouched.label", body_log)

        # 3. Native-only C edit in the bundled `.a` archive (41 -> 99):
        #    ZERO Skip functions re-emitted, ZERO `.o` recompiled, binary relinks!
        objs_before_c = self.snapshot_obj_mtimes(binary, "*.o")
        arc2 = build_native_archive(99)
        build_natlib(nat_src, arc2)
        binary, res_c = self.build_app(
            [unrelated_src, main_src], deps=["natlib"], extra=app_flags
        )
        self.assertEqual(self.run_binary(binary), "steady:110")
        c_log = res_c.stdout + "\n" + res_c.stderr
        self.assertNotIn(
            "WRITTEN:  /reactive/emit/functions/",
            c_log,
            "native-only archive edit must not re-emit Skip functions",
        )
        self.assertEqual(self.snapshot_obj_mtimes(binary, "*.o"), objs_before_c)


if __name__ == "__main__":
    unittest.main()
