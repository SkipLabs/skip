"""Backend mode parity across multi-step structural edit trajectories.

Verifies identical runtime output (and `--verify` cleanliness) across:
- reactive incremental (`--init` + multi-step `--data` edits),
- fresh reactive cold (no DB),
- `--one-shot` (sequential disposable phases), and
- `--no-incremental-backend` (legacy sequential backend),
through structural edits adding/removing subclasses, toggling base-class method
finality (`final` <-> `overridable`), changing generic instantiations and
`is`/`as`/`match` arms, mutating class field layouts, and changing throw effects.
"""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"),
    "Set SKC_FUNCTION_TEST_COMPILER to a compiler wrapper",
)
class ReactiveModeParityTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(
            prefix="skip-reactive-parity-"
        )
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.compiler = os.environ["SKC_FUNCTION_TEST_COMPILER"]
        self.db = self.root / "state.db"
        self.inc_binary = self.root / "inc_prog"
        self.tick = 1

    def write(self, name, content):
        path = self.root / name
        path.write_text(content)
        stamp = 946684800 + self.tick
        self.tick += 1
        os.utime(path, (stamp, stamp))
        return path

    def compile_and_run(self, sources, binary, flags):
        cmd = [
            self.compiler,
            "--release",
            "-O2",
            "--export-function-as",
            "main=skip_main",
            "-o",
            str(binary),
            *flags,
            *(str(s) for s in sources),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
        self.assertEqual(
            res.returncode,
            0,
            f"flags={flags}\n{res.stdout}\n{res.stderr}".strip(),
        )
        return subprocess.check_output([binary], text=True, timeout=60)

    def build_incremental_and_run(self, sources):
        db_flag = "--data" if self.db.exists() else "--init"
        return self.compile_and_run(
            sources, self.inc_binary, ["--verify", db_flag, str(self.db)]
        )

    def test_parity_across_structural_edit_trajectory(self):
        # State 1: 1 concrete subclass, final base method, single generic
        # instantiation, non-throwing helper, generator.
        types_s1 = (
            "class ParityErr(code: Int) extends Exception {}\n"
            "base class Op {\n"
            "  fun baseVal(): Int;\n"
            "  @no_inline fun eval(): Int { this.baseVal() * 2 }\n"
            "}\n"
            "class AddOp(n: Int) extends Op {\n"
            "  fun baseVal(): Int { this.n + 1 }\n"
            "}\n"
            "base class AnyCell\n"
            "class Cell<+T>(v: T) extends AnyCell\n"
            "@no_inline fun checkHelper(x: Int): Int { x + 10 }\n"
        )
        main_s1 = (
            "fun genNums(k: Int): mutable Iterator<Int> {\n"
            "  yield k;\n"
            "  yield k + 1\n"
            "}\n"
            "@no_inline fun evalOp(op: Op): Int { op.eval() }\n"
            "fun describeCell(c: AnyCell): String {\n"
            "  c match {\n"
            '  | Cell<Int>(n) -> "i:" + n.toString()\n'
            '  | _ -> "other"\n'
            "  }\n"
            "}\n"
            "untracked fun main(): void {\n"
            "  ops: Array<Op> = Array[AddOp(3)];\n"
            "  s = ops.map(evalOp).foldl((a, b) -> a + b, 0);\n"
            "  g = genNums(2).foldl((a, b) -> a + b, 0);\n"
            "  h = try { checkHelper(5) } catch { | ParityErr(c) -> -c | e -> throw e };\n"
            "  print_raw(`${s}|${g}|${h}|${describeCell(Cell(9))}`)\n"
            "}\n"
        )
        types = self.write("types.sk", types_s1)
        main = self.write("main.sk", main_s1)
        sources = [types, main]

        inc_1 = self.build_incremental_and_run(sources)
        self.assertEqual(inc_1, "8|5|15|i:9")

        # State 2: add 2 more subclasses (1 -> 3 virtual dispatch), change
        # `Op::eval` from `final` -> `overridable` and override in `MulOp`,
        # add `Cell<String>` + `is`/`as`, make `checkHelper` throw.
        types_s2 = (
            "class ParityErr(code: Int) extends Exception {}\n"
            "base class Op {\n"
            "  fun baseVal(): Int;\n"
            "  @no_inline overridable fun eval(): Int { this.baseVal() * 2 }\n"
            "}\n"
            "class AddOp(n: Int) extends Op {\n"
            "  fun baseVal(): Int { this.n + 1 }\n"
            "}\n"
            "class MulOp(a: Int, b: Int) extends Op {\n"
            "  fun baseVal(): Int { this.a * this.b }\n"
            "  @no_inline fun eval(): Int { this.baseVal() + 100 }\n"
            "}\n"
            "class SubOp(a: Int, b: Int) extends Op {\n"
            "  fun baseVal(): Int { this.a - this.b }\n"
            "}\n"
            "base class AnyCell\n"
            "class Cell<+T>(v: T) extends AnyCell\n"
            "@no_inline fun checkHelper(x: Int): Int {\n"
            "  if (x > 0) throw ParityErr(x) else 0\n"
            "}\n"
        )
        main_s2 = (
            "fun genNums(k: Int): mutable Iterator<Int> {\n"
            "  yield k;\n"
            "  yield k * 2;\n"
            "  yield k * 3\n"
            "}\n"
            "@no_inline fun evalOp(op: Op): Int { op.eval() }\n"
            "fun describeCell(c: AnyCell): String {\n"
            "  flag = c is Cell<String> _;\n"
            "  cast = try {\n"
            "    (c as Cell<String> _).v\n"
            "  } catch {\n"
            '  | InvalidCast _ -> "no"\n'
            "  | e -> throw e\n"
            "  };\n"
            "  m = c match {\n"
            '  | Cell<Int>(n) -> "i:" + n.toString()\n'
            '  | Cell<String>(s) -> "s:" + s\n'
            '  | _ -> "other"\n'
            "  };\n"
            "  `${flag}/${cast}/${m}`\n"
            "}\n"
            "untracked fun main(): void {\n"
            "  ops: Array<Op> = Array[AddOp(3), MulOp(4, 5), SubOp(9, 2)];\n"
            "  s = ops.map(evalOp).foldl((a, b) -> a + b, 0);\n"
            "  g = genNums(2).foldl((a, b) -> a + b, 0);\n"
            "  h = try { checkHelper(5) } catch { | ParityErr(c) -> -c | e -> throw e };\n"
            '  cs = Array<AnyCell>[(Cell(9) : AnyCell), Cell("hi")].map(describeCell).join(",");\n'
            "  print_raw(`${s}|${g}|${h}|${cs}`)\n"
            "}\n"
        )
        self.write("types.sk", types_s2)
        self.write("main.sk", main_s2)

        inc_2 = self.build_incremental_and_run(sources)
        expected_2 = "142|12|-5|false/no/i:9,true/hi/s:hi"
        self.assertEqual(inc_2, expected_2)
        self.assertEqual(
            self.compile_and_run(
                sources, self.root / "oneshot_s2", ["--one-shot"]
            ),
            inc_2,
        )
        self.assertEqual(
            self.compile_and_run(
                sources,
                self.root / "seq_s2",
                ["--no-incremental-backend"],
            ),
            inc_2,
        )

        # State 3: revert `Op::eval` back to `final`, retract subclasses back
        # to 1 concrete live subtype, mutate `AddOp` layout with a GC-pointer
        # field + `with`, drop `Cell<Int>` match arm and add `Cell<Bool>`.
        types_s3 = (
            "class ParityErr(code: Int) extends Exception {}\n"
            "base class Op {\n"
            "  fun baseVal(): Int;\n"
            "  @no_inline fun eval(): Int { this.baseVal() * 2 }\n"
            "}\n"
            "class AddOp(tag: String, n: Int, extra: Int) extends Op {\n"
            "  fun baseVal(): Int { this.n + this.extra }\n"
            "}\n"
            "base class AnyCell\n"
            "class Cell<+T>(v: T) extends AnyCell\n"
            "@no_inline fun checkHelper(x: Int): Int { x * 4 }\n"
        )
        main_s3 = (
            "fun genNums(k: Int): mutable Iterator<Int> {\n"
            "  acc = k;\n"
            "  yield acc;\n"
            "  !acc = acc + 10;\n"
            "  yield acc\n"
            "}\n"
            "@no_inline fun evalOp(op: Op): Int { op.eval() }\n"
            "fun describeCell(c: AnyCell): String {\n"
            "  c match {\n"
            '  | Cell<String>(s) -> "s:" + s\n'
            '  | Cell<Bool>(b) -> "b:" + b.toString()\n'
            '  | _ -> "other"\n'
            "  }\n"
            "}\n"
            "untracked fun main(): void {\n"
            '  a = AddOp("k", 3, 4);\n'
            "  a2 = a with {extra => 10};\n"
            "  localGC();\n"
            "  s = evalOp(a2);\n"
            "  g = genNums(2).foldl((x, y) -> x + y, 0);\n"
            "  h = try { checkHelper(5) } catch { | ParityErr(c) -> -c | e -> throw e };\n"
            '  cs = Array<AnyCell>[(Cell(9) : AnyCell), Cell("hi"), Cell(true)].map(describeCell).join(",");\n'
            "  print_raw(`${a2.tag}:${s}|${g}|${h}|${cs}`)\n"
            "}\n"
        )
        self.write("types.sk", types_s3)
        self.write("main.sk", main_s3)

        inc_3 = self.build_incremental_and_run(sources)
        expected_3 = "k:26|14|20|other,s:hi,b:true"
        self.assertEqual(inc_3, expected_3)
        # Verify full 4-way parity: incremental reactive == cold reactive
        # (--verify) == --one-shot == --no-incremental-backend.
        for label, flags in (
            ("cold_reactive", ["--verify"]),
            ("oneshot", ["--one-shot"]),
            ("sequential", ["--no-incremental-backend"]),
        ):
            with self.subTest(backend=label):
                out = self.compile_and_run(
                    sources, self.root / f"{label}_s3", flags
                )
                self.assertEqual(out, inc_3)


if __name__ == "__main__":
    unittest.main()
