"""End-to-end incremental edit regressions for the reactive backend.

Exercises structural and body edits across persisted `--init` / `--data`
databases at both -O0 and --release -O2:
- virtual dispatch / devirtualization transitions (1 <-> 2+ implementations),
- multi-parent inheritance & field layout changes,
- covariant generic variance & method resolution,
- closure body edits and captured-field renumbering/additions,
- -O2 inlining propagation and untouched-unit `.o` reuse,
- compile error recovery, missing `.o`/binary recovery, and flag transitions.
"""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"),
    "Set SKC_FUNCTION_TEST_COMPILER to a compiler wrapper",
)
class ReactiveIncrementalTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(
            prefix="skip-reactive-inc-"
        )
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.compiler = os.environ["SKC_FUNCTION_TEST_COMPILER"]
        self.db = self.root / "state.db"
        self.binary = self.root / "program"
        self.tick = 1

    def write(self, name, content):
        path = self.root / name
        path.write_text(content)
        stamp = 946684800 + self.tick
        self.tick += 1
        os.utime(path, (stamp, stamp))
        return path

    def build(self, sources, extra=(), expect_ok=True, env_extra=None):
        db_flag = "--data" if self.db.exists() else "--init"
        cmd = [
            self.compiler,
            "--export-function-as",
            "main=skip_main",
            db_flag,
            str(self.db),
            "-o",
            str(self.binary),
            *extra,
            *(str(s) for s in sources),
        ]
        env = dict(os.environ, **env_extra) if env_extra else None
        res = subprocess.run(
            cmd, capture_output=True, text=True, timeout=300, env=env
        )
        if expect_ok:
            self.assertEqual(
                res.returncode, 0, f"{res.stdout}\n{res.stderr}".strip()
            )
        else:
            self.assertNotEqual(res.returncode, 0, "expected compile failure")
        return res

    def snapshot_obj_mtimes(self, pattern):
        objs_dir = Path(str(self.binary) + ".objs")
        mtimes = {
            p.name: p.stat().st_mtime_ns for p in sorted(objs_dir.glob(pattern))
        }
        self.assertTrue(mtimes, f"expected object matching {pattern}")
        return mtimes

    def read_unit_ll(self, pattern):
        objs_dir = Path(str(self.binary) + ".objs")
        files = sorted(objs_dir.glob(pattern))
        self.assertTrue(files, f"expected .ll matching {pattern}")
        return "\n".join(p.read_text() for p in files)

    def run_binary(self):
        return subprocess.check_output([self.binary], text=True, timeout=60)

    def test_devirtualization_and_vtable_transitions(self):
        # 1 concrete subclass (devirtualized) -> 2 subclasses (virtual vtable)
        # -> new virtual method added -> back to 1 subclass.
        types = self.write(
            "types.sk",
            (
                "base class Shape {\n"
                "  fun area(): Int;\n"
                "}\n"
                "class Rect(w: Int, h: Int) extends Shape {\n"
                "  fun area(): Int { this.w * this.h }\n"
                "}\n"
                "class Tri(b: Int, h: Int) extends Shape {\n"
                "  fun area(): Int { (this.b * this.h) / 2 }\n"
                "}\n"
            ),
        )
        main = self.write(
            "main.sk",
            (
                "@no_inline fun measure(s: Shape): Int { s.area() }\n"
                "untracked fun main(): void {\n"
                "  print_raw(measure(Rect(3, 4)).toString())\n"
                "}\n"
            ),
        )
        self.build([types, main], ["--release", "-O2"])
        self.assertEqual(self.run_binary(), "12")

        # Introduce second live concrete subtype: `measure` must switch from
        # devirtualized direct call to virtual dispatch.
        self.write(
            "main.sk",
            (
                "@no_inline fun measure(s: Shape): Int { s.area() }\n"
                "untracked fun main(): void {\n"
                "  xs: Array<Shape> = Array[Rect(3, 4), Tri(6, 5)];\n"
                "  print_raw((measure(xs[0]) + measure(xs[1])).toString())\n"
                "}\n"
            ),
        )
        self.build([types, main], ["--release", "-O2"])
        self.assertEqual(self.run_binary(), "27")

        # Add a second virtual method and shift field layout.
        self.write(
            "types.sk",
            (
                "base class Shape {\n"
                "  fun area(): Int;\n"
                "  overridable fun bonus(): Int { 1 }\n"
                "}\n"
                "class Rect(tag: Int, w: Int, h: Int) extends Shape {\n"
                "  fun area(): Int { this.w * this.h }\n"
                "  fun bonus(): Int { this.tag }\n"
                "}\n"
                "class Tri(b: Int, h: Int) extends Shape {\n"
                "  fun area(): Int { (this.b * this.h) / 2 }\n"
                "}\n"
            ),
        )
        self.write(
            "main.sk",
            (
                "@no_inline fun measure(s: Shape): Int {\n"
                "  s.area() + s.bonus()\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  xs: Array<Shape> = Array[Rect(10, 3, 4), Tri(6, 5)];\n"
                "  print_raw((measure(xs[0]) + measure(xs[1])).toString())\n"
                "}\n"
            ),
        )
        self.build([types, main], ["--release", "-O2"])
        self.assertEqual(self.run_binary(), "38")

        # Retract Tri: back to single live implementation.
        self.write(
            "main.sk",
            (
                "@no_inline fun measure(s: Shape): Int {\n"
                "  s.area() + s.bonus()\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  print_raw(measure(Rect(5, 3, 4)).toString())\n"
                "}\n"
            ),
        )
        self.build([types, main], ["--release", "-O2"])
        self.assertEqual(self.run_binary(), "17")

    def test_multiparent_layout_and_generic_variance(self):
        src = self.write(
            "prog.sk",
            (
                "base class HasA{a: Int}\n"
                "base class HasB{b: Int}\n"
                "class BothAB{c: Int} extends HasA, HasB\n"
                "class Holder<+T>(item: T) { fun get(): T { this.item } }\n"
                "@no_inline fun readA(h: Holder<HasA>): Int { h.get().a }\n"
                "@no_inline fun readB(h: Holder<HasB>): Int { h.get().b }\n"
                "untracked fun main(): void {\n"
                "  x = BothAB{a => 10, b => 20, c => 30};\n"
                "  h = Holder(x);\n"
                "  print_raw((readA(h) + readB(h) + x.c).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "60")

        # Add another multi-parent class with extra fields to force re-coloring
        # of the multi-parent field-layout connected component.
        self.write(
            "prog.sk",
            (
                "base class HasA{a: Int, a2: Int}\n"
                "base class HasB{b: Int}\n"
                "class BothAB{c: Int} extends HasA, HasB\n"
                "class OtherBA{} extends HasB, HasA\n"
                "class Holder<+T>(item: T) { fun get(): T { this.item } }\n"
                "@no_inline fun readA(h: Holder<HasA>): Int {\n"
                "  h.get().a + h.get().a2\n"
                "}\n"
                "@no_inline fun readB(h: Holder<HasB>): Int { h.get().b }\n"
                "untracked fun main(): void {\n"
                "  h1 = Holder(BothAB{a => 1, a2 => 2, b => 3, c => 4});\n"
                "  h2 = Holder(OtherBA{b => 5, a => 6, a2 => 7});\n"
                "  s = readA(h1) + readB(h1) + readA(h2) + readB(h2);\n"
                "  print_raw(s.toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "24")

    def test_closure_body_and_capture_renumbering(self):
        src = self.write(
            "closures.sk",
            (
                "fun makeSum(base: Int): Int -> Int {\n"
                "  xs = mutable Vector[base];\n"
                "  x -> {\n"
                "    xs.push(x);\n"
                "    xs.foldl((a, b) -> a + b, 0)\n"
                "  }\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  f = makeSum(10);\n"
                "  print_raw((f(5) + f(7)).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "37")

        # Body-only edit inside the closure.
        self.write(
            "closures.sk",
            (
                "fun makeSum(base: Int): Int -> Int {\n"
                "  xs = mutable Vector[base];\n"
                "  x -> {\n"
                "    xs.push(x * 2);\n"
                "    xs.foldl((a, b) -> a + b, 0)\n"
                "  }\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  f = makeSum(10);\n"
                "  print_raw((f(5) + f(7)).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "54")

        # Insert locals before the closure and add a new capture, shifting
        # `!N` variable suffixes inside the LiteralLazyGClass fields.
        self.write(
            "closures.sk",
            (
                "fun makeSum(base: Int): Int -> Int {\n"
                "  bonus = base + 1;\n"
                "  xs = mutable Vector[bonus];\n"
                "  x -> {\n"
                "    xs.push(x + bonus);\n"
                "    xs.foldl((a, b) -> a + b, 0)\n"
                "  }\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  f = makeSum(10);\n"
                "  print_raw((f(5) + f(7)).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "72")

    def test_o2_inlining_propagation_and_untouched_unit_reuse(self):
        helper = self.write(
            "helper.sk",
            "fun scale(x: Int): Int { x * 2 + 1 }\n",
        )
        untouched = self.write(
            "untouched.sk",
            "@no_inline fun steady(x: Int): Int { x + 100 }\n",
        )
        main = self.write(
            "main.sk",
            (
                "untracked fun main(): void {\n"
                "  print_raw((scale(7) + steady(3)).toString())\n"
                "}\n"
            ),
        )
        self.build([helper, untouched, main], ["--release", "-O2"])
        self.assertEqual(self.run_binary(), "118")

        objs_dir = Path(str(self.binary) + ".objs")
        untouched_objs = list(objs_dir.glob("untouched-*.o"))
        self.assertEqual(len(untouched_objs), 1)
        untouched_obj = untouched_objs[0]
        os.utime(untouched_obj, (946684800, 946684800))
        before_mtime = untouched_obj.stat().st_mtime

        # Edit the inlined helper: `main` must pick up the new body, while
        # `untouched`'s `.o` must remain untouched.
        self.write("helper.sk", "fun scale(x: Int): Int { x * 3 + 2 }\n")
        self.build([helper, untouched, main], ["--release", "-O2"])
        self.assertEqual(self.run_binary(), "126")
        self.assertEqual(untouched_obj.stat().st_mtime, before_mtime)

        # Delete `untouched`'s `.o` and rebuild: the reactive refresh path must
        # recreate the missing object and relink cleanly.
        untouched_obj.unlink()
        self.build([helper, untouched, main], ["--release", "-O2"])
        self.assertTrue(untouched_obj.exists())
        self.assertEqual(self.run_binary(), "126")

    def test_error_recovery_and_option_transitions(self):
        src = self.write(
            "app.sk",
            (
                "fun compute(n: Int): Int { n + 1 }\n"
                "untracked fun main(): void {\n"
                "  print_raw(compute(41).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "42")

        # Introduce a type error; persisted DB must survive cleanly.
        self.write(
            "app.sk",
            (
                'fun compute(n: Int): Int { "bad" }\n'
                "untracked fun main(): void {\n"
                "  print_raw(compute(41).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"], expect_ok=False)

        # Recover with a different valid body, then switch flags to --release
        # -O2 -g on the same database.
        self.write(
            "app.sk",
            (
                "fun compute(n: Int): Int { n + 10 }\n"
                "untracked fun main(): void {\n"
                "  print_raw(compute(41).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "51")

        self.build([src], ["--release", "-O2", "-g"])
        self.assertEqual(self.run_binary(), "51")
        objs_dir = Path(str(self.binary) + ".objs")
        self.assertTrue(
            any("!llvm.dbg.cu" in p.read_text() for p in objs_dir.glob("*.ll"))
        )

    def test_const_generator_and_typearg_hierarchy_edits(self):
        # Exercises incremental invalidation of:
        # 1. `const` initializers (and closures inside `const`),
        # 2. generator `next` body edits + promoted-box snapshot across yield,
        # 3. covariant type-argument hierarchy edits (`Cat` -> `Animal`).
        src = self.write(
            "prog.sk",
            (
                "const kOffset: Int = 10;\n"
                "const kAdder: Int ~> Int = x ~> x + kOffset;\n"
                "base class Animal { overridable fun sound(): Int { 1 } }\n"
                "class Cat() {\n"
                "  fun sound(): Int { 7 }\n"
                "}\n"
                "base class Cage<+T>{item: T} {\n"
                "  overridable fun score(): Int { 100 }\n"
                "}\n"
                "class CatCage{} extends Cage<Cat> {\n"
                "  fun score(): Int { this.item.sound() }\n"
                "}\n"
                "@no_inline fun checkCage(c: Cage<Animal>): Int { c.score() }\n"
                "fun gen(n: Int): mutable Iterator<Int> {\n"
                "  acc = n;\n"
                "  snap = acc;\n"
                "  yield snap;\n"
                "  !acc = acc + 5;\n"
                "  yield snap + acc\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  _ = CatCage{item => Cat()};\n"
                "  s = gen(3).foldl((a, b) -> a + b, 0);\n"
                "  print_raw((kAdder(s)).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        # snap=3, acc=8 -> yields 3, 11 -> sum=14 -> kAdder(14)=24
        self.assertEqual(self.run_binary(), "24")

        # Edit const, generator body, and make Cat extend Animal so
        # Cage<Animal>::score() must dispatch to CatCage::score().
        # Also add an unused non-trivial const initializer to verify it
        # becomes a link root in SKIP_initializeSkip incrementally.
        self.write(
            "prog.sk",
            (
                "const kOffset: Int = 100;\n"
                "const kAdder: Int ~> Int = x ~> x * 2 + kOffset;\n"
                'const _side: void = print_raw("init:");\n'
                "base class Animal { overridable fun sound(): Int { 1 } }\n"
                "class Cat() extends Animal {\n"
                "  fun sound(): Int { 7 }\n"
                "}\n"
                "base class Cage<+T>{item: T} {\n"
                "  overridable fun score(): Int { 100 }\n"
                "}\n"
                "class CatCage{} extends Cage<Cat> {\n"
                "  fun score(): Int { this.item.sound() }\n"
                "}\n"
                "@no_inline fun checkCage(c: Cage<Animal>): Int { c.score() }\n"
                "fun gen(n: Int): mutable Iterator<Int> {\n"
                "  acc = n;\n"
                "  snap = acc;\n"
                "  yield snap;\n"
                "  !acc = acc + 10;\n"
                "  yield snap + acc\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  c: Cage<Animal> = CatCage{item => Cat()};\n"
                "  s = gen(3).foldl((a, b) -> a + b, 0);\n"
                "  print_raw((kAdder(s) + checkCage(c)).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        # _side prints "init:"; snap=3, acc=13 -> sum=19 -> kAdder(19)=138 -> +7=145
        self.assertEqual(self.run_binary(), "init:145")

        # Turn `_side` back into a trivial pure const: it must leave
        # SKIP_initializeSkip cleanly on the incremental update.
        self.write(
            "prog.sk",
            (
                "const kOffset: Int = 100;\n"
                "const kAdder: Int ~> Int = x ~> x * 2 + kOffset;\n"
                "const _side: void = void;\n"
                "base class Animal { overridable fun sound(): Int { 1 } }\n"
                "class Cat() extends Animal {\n"
                "  fun sound(): Int { 7 }\n"
                "}\n"
                "base class Cage<+T>{item: T} {\n"
                "  overridable fun score(): Int { 100 }\n"
                "}\n"
                "class CatCage{} extends Cage<Cat> {\n"
                "  fun score(): Int { this.item.sound() }\n"
                "}\n"
                "@no_inline fun checkCage(c: Cage<Animal>): Int { c.score() }\n"
                "fun gen(n: Int): mutable Iterator<Int> {\n"
                "  acc = n;\n"
                "  snap = acc;\n"
                "  yield snap;\n"
                "  !acc = acc + 10;\n"
                "  yield snap + acc\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  c: Cage<Animal> = CatCage{item => Cat()};\n"
                "  s = gen(3).foldl((a, b) -> a + b, 0);\n"
                "  print_raw((kAdder(s) + checkCage(c)).toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "145")

    def test_cyclic_class_typeswitch_void_array_and_source_positions(self):
        # Covers cyclic reference class (`canInstantiate`), generic match on
        # final scalar/String types, 0-slot Array[void, void, void].size(),
        # and updated DWARF line numbers after shifting lines.
        src = self.write(
            "edge.sk",
            (
                "mutable class Node(val: Int, mutable next: ?mutable Node)\n"
                "fun tagInt(x: Int): Int {\n"
                "  x match {\n"
                "  | Int _ -> 10\n"
                "  }\n"
                "}\n"
                "fun tagStr(x: String): Int {\n"
                "  x match {\n"
                "  | String _ -> 20\n"
                "  }\n"
                "}\n"
                "fun probe(): Int {\n"
                "  n = mutable Node(5, None());\n"
                "  n.!next = Some(n);\n"
                "  vs = Array[void, void, void];\n"
                '  tagInt(1) + tagStr("hi") + vs.size() + n.val\n'
                "}\n"
                "untracked fun main(): void {\n"
                "  print_raw(probe().toString())\n"
                "}\n"
            ),
        )
        self.build([src], ["-O0", "-g", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "38")
        objs_dir = Path(str(self.binary) + ".objs")
        ll1 = "\n".join(p.read_text() for p in objs_dir.glob("edge-*.ll"))
        self.assertIn('name: "probe"', ll1)
        self.assertIn("line: 12,", ll1)

        # Shift declarations down by 3 lines and verify DWARF line updates.
        self.write(
            "edge.sk",
            "\n\n\n" + src.read_text(),
        )
        self.build([src], ["-O0", "-g", "--no-inline", "--no-ipa"])
        self.assertEqual(self.run_binary(), "38")
        ll2 = "\n".join(p.read_text() for p in objs_dir.glob("edge-*.ll"))
        self.assertIn("line: 15,", ll2)

    def test_stale_object_recompiled_after_failed_build_and_revert(self):
        # Build A succeeds, build B compiles helper.o for B then fails at link
        # (before committing state.db), then source reverts to A: build C must
        # detect the mismatched `.o.stamp` and recompile helper.o instead of
        # linking stale B code.
        helper = self.write("helper.sk", 'fun msg(): String { "version-A" }\n')
        main = self.write(
            "main.sk", "untracked fun main(): void { print_raw(msg()) }\n"
        )
        self.build([helper, main], ["-O0"])
        self.assertEqual(self.run_binary(), "version-A")

        self.write("helper.sk", 'fun msg(): String { "version-B" }\n')
        self.write(
            "main.sk",
            (
                '@debug\n@cpp_extern("nonexistent_link_symbol_review_2008")\n'
                "@no_alloc\n"
                "native fun missing_link_sym(): void;\n"
                "untracked fun main(): void {\n"
                "  missing_link_sym();\n"
                "  print_raw(msg())\n"
                "}\n"
            ),
        )
        self.build([helper, main], ["-O0"], expect_ok=False)

        self.write("helper.sk", 'fun msg(): String { "version-A" }\n')
        self.write(
            "main.sk", "untracked fun main(): void { print_raw(msg()) }\n"
        )
        self.build([helper, main], ["-O0"])
        self.assertEqual(self.run_binary(), "version-A")

    def test_multi_function_edit_only_recompiles_touched_unit(self):
        # Incremental performance guard: editing two non-root functions in one
        # unit must keep every untouched unit's `.o` file untouched (no
        # cascading invalidation or unnecessary recompilation).
        untouched = []
        for i in range(6):
            untouched.append(
                self.write(
                    f"mod_{i}.sk",
                    f"fun mod_{i}(x: Int): Int {{ x + {i + 1} }}\n",
                )
            )
        edited = self.write(
            "edited.sk",
            (
                "fun partA(x: Int): Int { x + 10 }\n"
                "fun partB(x: Int): Int { x + 20 }\n"
            ),
        )
        calls = " + ".join(f"mod_{i}(1)" for i in range(6))
        main = self.write(
            "main.sk",
            (
                "untracked fun main(): void {\n"
                f"  print_raw(({calls} + partA(1) + partB(1)).toString())\n"
                "}\n"
            ),
        )
        files = untouched + [edited, main]
        self.build(files, ["-O0"])
        self.assertEqual(
            self.run_binary(), str(sum(i + 2 for i in range(6)) + 32)
        )

        objs_dir = Path(str(self.binary) + ".objs")
        before = {
            p.name: p.stat().st_mtime_ns for p in objs_dir.glob("mod_*.o")
        }
        self.assertEqual(len(before), 6)

        self.write(
            "edited.sk",
            (
                "fun partA(x: Int): Int { x + 100 }\n"
                "fun partB(x: Int): Int { x + 200 }\n"
            ),
        )
        self.build(files, ["-O0"])
        self.assertEqual(
            self.run_binary(), str(sum(i + 2 for i in range(6)) + 302)
        )
        after = {p.name: p.stat().st_mtime_ns for p in objs_dir.glob("mod_*.o")}
        self.assertEqual(before, after)

    def test_generic_typeswitch_targets_incremental_update(self):
        # Adding/removing specialized generic TypeSwitch cases must invalidate
        # matching class ancestor tables incrementally without recompiling
        # unrelated units.
        unrelated = self.write("unrelated.sk", 'fun tag(): String { "ok" }\n')
        src = self.write(
            "main.sk",
            (
                "base class R\n"
                "class B<+T>(v: T) extends R\n"
                "fun check(r: R): String {\n"
                "  r match {\n"
                '  | B<Int>(n) -> "int:" + n\n'
                '  | _ -> "other"\n'
                "  }\n"
                "}\n"
                "untracked fun main(): void {\n"
                '  print_raw(tag() + ":" + check(B(1)) + "," + check(B("hi")))\n'
                "}\n"
            ),
        )
        self.build([unrelated, src], ["-O0"])
        self.assertEqual(self.run_binary(), "ok:int:1,other")

        objs_dir = Path(str(self.binary) + ".objs")
        before = {
            p.name: p.stat().st_mtime_ns for p in objs_dir.glob("unrelated*.o")
        }
        self.assertEqual(len(before), 1)

        # Add B<String>(s) arm: B<String>'s ancestors table must update.
        self.write(
            "main.sk",
            (
                "base class R\n"
                "class B<+T>(v: T) extends R\n"
                "fun check(r: R): String {\n"
                "  r match {\n"
                '  | B<Int>(n) -> "int:" + n\n'
                '  | B<String>(s) -> "str:" + s\n'
                '  | _ -> "other"\n'
                "  }\n"
                "}\n"
                "untracked fun main(): void {\n"
                '  print_raw(tag() + ":" + check(B(1)) + "," + check(B("hi")))\n'
                "}\n"
            ),
        )
        self.build([unrelated, src], ["-O0"])
        self.assertEqual(self.run_binary(), "ok:int:1,str:hi")
        after = {
            p.name: p.stat().st_mtime_ns for p in objs_dir.glob("unrelated*.o")
        }
        self.assertEqual(before, after)

        # Remove B<Int>(n) arm: B<Int> must fall through to wildcard.
        self.write(
            "main.sk",
            (
                "base class R\n"
                "class B<+T>(v: T) extends R\n"
                "fun check(r: R): String {\n"
                "  r match {\n"
                '  | B<String>(s) -> "str:" + s\n'
                '  | _ -> "other"\n'
                "  }\n"
                "}\n"
                "untracked fun main(): void {\n"
                '  print_raw(tag() + ":" + check(B(1)) + "," + check(B("hi")))\n'
                "}\n"
            ),
        )
        self.build([unrelated, src], ["-O0"])
        self.assertEqual(self.run_binary(), "ok:other,str:hi")

    def test_foreach_concrete_child_and_open_incremental_update(self):
        # Adding a subclass of an open base class must incrementally re-expand
        # #forEachConcreteChild without recompiling unrelated units.
        unrelated = self.write("unrelated.sk", 'fun tag(): String { "ok" }\n')
        base = self.write(
            "base.sk",
            (
                "open base class Ev {\n"
                "  static fun label(): String;\n"
                "}\n"
                "class EvA() extends Ev {\n"
                '  static fun label(): String { "A" }\n'
                "}\n"
            ),
        )
        main = self.write(
            "main.sk",
            (
                "macro fun listEv(): String {\n"
                "  out = mutable Vector<String>[];\n"
                "  #forEachConcreteChild(Ev, #Child) {\n"
                "    out.push(#Child::label())\n"
                "  };\n"
                '  out.join(",")\n'
                "}\n"
                "untracked fun main(): void {\n"
                '  print_raw(tag() + ":" + listEv())\n'
                "}\n"
            ),
        )
        self.build([unrelated, base, main], ["-O0"])
        self.assertEqual(self.run_binary(), "ok:A")

        objs_dir = Path(str(self.binary) + ".objs")
        before = {
            p.name: p.stat().st_mtime_ns for p in objs_dir.glob("unrelated*.o")
        }
        self.assertEqual(len(before), 1)

        self.write(
            "base.sk",
            (
                "open base class Ev {\n"
                "  static fun label(): String;\n"
                "}\n"
                "class EvA() extends Ev {\n"
                '  static fun label(): String { "A" }\n'
                "}\n"
                "class EvB() extends Ev {\n"
                '  static fun label(): String { "B" }\n'
                "}\n"
            ),
        )
        self.build([unrelated, base, main], ["-O0"])
        self.assertEqual(self.run_binary(), "ok:A,B")
        after = {
            p.name: p.stat().st_mtime_ns for p in objs_dir.glob("unrelated*.o")
        }
        self.assertEqual(before, after)

    def test_cross_module_edit_granularity_and_final_method_transitions(self):
        # Exercises cross-module edit invalidation granularity & O(|dirty|)
        # `.o` reuse across:
        # 1. private helper body edit (neither `caller` nor `untouched`
        #    recompiles),
        # 2. class field/layout + GC refMask edit with `with` shallow-clone,
        # 3. trait default override + base-class `final` -> `overridable`
        #    method transition,
        # 4. `overridable` -> `final` revert + exported signature change.
        flags = ["--release", "-O2", "--verify"]
        untouched = self.write(
            "untouched.sk",
            (
                "class UnrelatedBox(v: Int)\n"
                "@no_inline fun steady(): Int { UnrelatedBox(1000).v }\n"
            ),
        )
        api_v1 = (
            "module Api;\n"
            "private fun secretScale(x: Int): Int { x * 2 }\n"
            "@no_inline fun compute(x: Int): Int { secretScale(x) + 1 }\n"
            "class Record(a: Int, label: String)\n"
            "trait Describable {\n"
            "  fun tag(): String;\n"
            '  overridable fun prefix(): String { "D" }\n'
            "}\n"
            "base class Item uses Describable {\n"
            "  fun id(): Int;\n"
            "  @no_inline fun score(): Int { this.id() * 10 }\n"
            "}\n"
            "class Widget(n: Int) extends Item {\n"
            "  fun id(): Int { this.n }\n"
            '  fun tag(): String { "W" }\n'
            "}\n"
            "class Gadget(n: Int) extends Item {\n"
            "  fun id(): Int { this.n + 1 }\n"
            '  fun tag(): String { "G" }\n'
            "}\n"
            "module end;\n"
        )
        caller_v1 = (
            "@no_inline fun runApi(x: Int): String {\n"
            '  r = Api.Record(x, "init-" + x.toString());\n'
            "  r2 = r with {a => r.a + 1};\n"
            "  localGC();\n"
            "  items: Array<Api.Item> = Array[Api.Widget(2), Api.Gadget(3)];\n"
            "  parts = items.map(it ->\n"
            "    `${it.prefix()}:${it.tag()}:${it.score()}`\n"
            "  );\n"
            '  `${Api.compute(x)}|${r2.a}:${r2.label}|${parts.join(",")}`\n'
            "}\n"
        )
        main = self.write(
            "main.sk",
            (
                "untracked fun main(): void {\n"
                "  print_raw(`${steady()}|${runApi(5)}`)\n"
                "}\n"
            ),
        )
        api = self.write("api.sk", api_v1)
        caller = self.write("caller.sk", caller_v1)
        files = [untouched, api, caller, main]

        self.build(files, flags)
        self.assertEqual(self.run_binary(), "1000|11|6:init-5|D:W:20,D:G:40")
        untouched_before = self.snapshot_obj_mtimes("untouched*.o")
        caller_before = self.snapshot_obj_mtimes("caller*.o")
        # Final base-class method `Api.Item::score` must not occupy a vtable slot.
        vtables_v1 = "\n".join(
            re.findall(
                r'^@"?sk\.vtable\.[^\n]+', self.read_unit_ll("*.ll"), re.M
            )
        )
        self.assertNotIn("Api.Item::score", vtables_v1)

        # 1. Private helper body-only edit in `api.sk`: neither `untouched` nor
        # `@no_inline` caller should need recompilation.
        self.write("api.sk", api_v1.replace("x * 2", "x * 3"))
        self.build(files, flags)
        self.assertEqual(self.run_binary(), "1000|16|6:init-5|D:W:20,D:G:40")
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )
        self.assertEqual(self.snapshot_obj_mtimes("caller*.o"), caller_before)

        # 2. Class field layout + GC refMask change (add String & Bool fields,
        # reorder fields) + `with` clone; `untouched` must stay untouched.
        api_v2 = api_v1.replace("x * 2", "x * 3").replace(
            "class Record(a: Int, label: String)",
            "class Record(extra: String, a: Int, flag: Bool, label: String)",
        )
        caller_v2 = (
            "@no_inline fun runApi(x: Int): String {\n"
            '  r = Api.Record("ex-" + x.toString(), x, true, "init-" + x.toString());\n'
            '  r2 = r with {a => r.a + 2, extra => "up-" + x.toString()};\n'
            "  localGC();\n"
            "  items: Array<Api.Item> = Array[Api.Widget(2), Api.Gadget(3)];\n"
            "  parts = items.map(it ->\n"
            "    `${it.prefix()}:${it.tag()}:${it.score()}`\n"
            "  );\n"
            '  `${Api.compute(x)}|${r2.extra}:${r2.a}:${r2.flag}:${r2.label}|${parts.join(",")}`\n'
            "}\n"
        )
        self.write("api.sk", api_v2)
        self.write("caller.sk", caller_v2)
        self.build(files, flags)
        self.assertEqual(
            self.run_binary(),
            "1000|16|up-5:7:true:init-5|D:W:20,D:G:40",
        )
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )

        # 3. Base-class `final` -> `overridable` transition (`Item::score`) +
        # subclass override + trait default override (`Describable::prefix`).
        api_v3 = (
            api_v2.replace(
                "  @no_inline fun score(): Int { this.id() * 10 }\n",
                "  @no_inline overridable fun score(): Int { this.id() * 10 }\n",
            )
            .replace(
                '  fun tag(): String { "W" }\n',
                '  fun tag(): String { "W" }\n'
                '  fun prefix(): String { "PW" }\n',
            )
            .replace(
                '  fun tag(): String { "G" }\n',
                '  fun tag(): String { "G" }\n'
                "  @no_inline fun score(): Int { this.id() * 100 }\n",
            )
        )
        self.write("api.sk", api_v3)
        self.build(files, flags)
        self.assertEqual(
            self.run_binary(),
            "1000|16|up-5:7:true:init-5|PW:W:20,D:G:400",
        )
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )
        vtables_v3 = "\n".join(
            re.findall(
                r'^@"?sk\.vtable\.[^\n]+', self.read_unit_ll("*.ll"), re.M
            )
        )
        self.assertIn("Api.Item::score", vtables_v3)
        self.assertIn("Api.Gadget::score", vtables_v3)

        # 4. Revert `Item::score` back to `final` (removing `Gadget::score`)
        # and change exported signature of `Api.compute`.
        api_v4 = api_v2.replace(
            "@no_inline fun compute(x: Int): Int { secretScale(x) + 1 }",
            "@no_inline fun compute(x: Int, y: Int): (Int, Int) { (secretScale(x) + y, y * 2) }",
        ).replace(
            '  fun tag(): String { "W" }\n',
            '  fun tag(): String { "W" }\n' '  fun prefix(): String { "PW" }\n',
        )
        caller_v4 = caller_v2.replace(
            "${Api.compute(x)}",
            "${Api.compute(x, 4).i0}/${Api.compute(x, 4).i1}",
        )
        self.write("api.sk", api_v4)
        self.write("caller.sk", caller_v4)
        self.build(files, flags)
        self.assertEqual(
            self.run_binary(),
            "1000|19/8|up-5:7:true:init-5|PW:W:20,D:G:40",
        )
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )
        vtables_v4 = "\n".join(
            re.findall(
                r'^@"?sk\.vtable\.[^\n]+', self.read_unit_ll("*.ll"), re.M
            )
        )
        self.assertNotIn("Api.Item::score", vtables_v4)
        self.assertNotIn("Api.Gadget::score", vtables_v4)

    def test_open_base_removal_and_generic_is_as_match_invalidation(self):
        # Exercises incremental invalidation for:
        # 1. `#forEachConcreteChild` on an `open base class` when subclasses in
        #    another file are removed and replaced,
        # 2. generic `is` / `as` (including `InvalidCast`) / `match` patterns
        #    as type-switch targets are added and removed,
        # while keeping an unrelated unit's `.o` untouched.
        flags = ["-O0", "--verify"]
        untouched = self.write("untouched.sk", 'fun tag(): String { "ok" }\n')
        base = self.write(
            "base.sk",
            (
                "open base class Plugin {\n"
                "  static fun label(): String;\n"
                "}\n"
                "class CoreA() extends Plugin {\n"
                '  static fun label(): String { "A" }\n'
                "}\n"
                "base class AnyBox\n"
                "class Wrap<+T>(v: T) extends AnyBox\n"
            ),
        )
        ext = self.write(
            "ext.sk",
            (
                "class ExtB() extends Plugin {\n"
                '  static fun label(): String { "B" }\n'
                "}\n"
                "class ExtC() extends Plugin {\n"
                '  static fun label(): String { "C" }\n'
                "}\n"
            ),
        )
        main = self.write(
            "main.sk",
            (
                "macro fun plugins(): String {\n"
                "  out = mutable Vector<String>[];\n"
                "  #forEachConcreteChild(Plugin, #P) {\n"
                "    out.push(#P::label())\n"
                "  };\n"
                '  out.sorted().join(",")\n'
                "}\n"
                "fun inspectBox(b: AnyBox): String {\n"
                "  isInt = b is Wrap<Int> _;\n"
                "  castRes = try {\n"
                '    "asInt:" + (b as Wrap<Int> _).v.toString()\n'
                "  } catch {\n"
                '  | InvalidCast _ -> "noInt"\n'
                "  | exn -> throw exn\n"
                "  };\n"
                "  matched = b match {\n"
                '  | Wrap<Int>(n) -> "mInt:" + n.toString()\n'
                '  | Wrap<String>(s) -> "mStr:" + s\n'
                '  | _ -> "mOther"\n'
                "  };\n"
                "  `${isInt}/${castRes}/${matched}`\n"
                "}\n"
                "untracked fun main(): void {\n"
                '  xs = Array<AnyBox>[(Wrap(7) : AnyBox), Wrap("hi"), Wrap(true)];\n'
                '  res = xs.map(inspectBox).join(";");\n'
                "  print_raw(`${tag()}|${plugins()}|${res}`)\n"
                "}\n"
            ),
        )
        files = [untouched, base, ext, main]
        self.build(files, flags)
        self.assertEqual(
            self.run_binary(),
            "ok|A,B,C|true/asInt:7/mInt:7;false/noInt/mStr:hi;false/noInt/mOther",
        )
        untouched_before = self.snapshot_obj_mtimes("untouched*.o")

        # Remove ExtC from `ext.sk` and add Wrap<Bool> to `is`/`as`/`match`.
        self.write(
            "ext.sk",
            (
                "class ExtB() extends Plugin {\n"
                '  static fun label(): String { "B" }\n'
                "}\n"
            ),
        )
        self.write(
            "main.sk",
            (
                "macro fun plugins(): String {\n"
                "  out = mutable Vector<String>[];\n"
                "  #forEachConcreteChild(Plugin, #P) {\n"
                "    out.push(#P::label())\n"
                "  };\n"
                '  out.sorted().join(",")\n'
                "}\n"
                "fun inspectBox(b: AnyBox): String {\n"
                "  isBool = b is Wrap<Bool> _;\n"
                "  castRes = try {\n"
                '    "asBool:" + (b as Wrap<Bool> _).v.toString()\n'
                "  } catch {\n"
                '  | InvalidCast _ -> "noBool"\n'
                "  | exn -> throw exn\n"
                "  };\n"
                "  matched = b match {\n"
                '  | Wrap<Int>(n) -> "mInt:" + n.toString()\n'
                '  | Wrap<String>(s) -> "mStr:" + s\n'
                '  | Wrap<Bool>(f) -> "mBool:" + f.toString()\n'
                '  | _ -> "mOther"\n'
                "  };\n"
                "  `${isBool}/${castRes}/${matched}`\n"
                "}\n"
                "untracked fun main(): void {\n"
                '  xs = Array<AnyBox>[(Wrap(7) : AnyBox), Wrap("hi"), Wrap(true)];\n'
                '  res = xs.map(inspectBox).join(";");\n'
                "  print_raw(`${tag()}|${plugins()}|${res}`)\n"
                "}\n"
            ),
        )
        self.build(files, flags)
        self.assertEqual(
            self.run_binary(),
            "ok|A,B|false/noBool/mInt:7;false/noBool/mStr:hi;true/asBool:true/mBool:true",
        )
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )

        # Replace ExtB with ExtD and drop Wrap<Int> from `match`.
        self.write(
            "ext.sk",
            (
                "class ExtD() extends Plugin {\n"
                '  static fun label(): String { "D" }\n'
                "}\n"
            ),
        )
        self.write(
            "main.sk",
            (
                "macro fun plugins(): String {\n"
                "  out = mutable Vector<String>[];\n"
                "  #forEachConcreteChild(Plugin, #P) {\n"
                "    out.push(#P::label())\n"
                "  };\n"
                '  out.sorted().join(",")\n'
                "}\n"
                "fun inspectBox(b: AnyBox): String {\n"
                "  isStr = b is Wrap<String> _;\n"
                "  castRes = try {\n"
                '    "asStr:" + (b as Wrap<String> _).v\n'
                "  } catch {\n"
                '  | InvalidCast _ -> "noStr"\n'
                "  | exn -> throw exn\n"
                "  };\n"
                "  matched = b match {\n"
                '  | Wrap<String>(s) -> "mStr:" + s\n'
                '  | Wrap<Bool>(f) -> "mBool:" + f.toString()\n'
                '  | _ -> "mOther"\n'
                "  };\n"
                "  `${isStr}/${castRes}/${matched}`\n"
                "}\n"
                "untracked fun main(): void {\n"
                '  xs = Array<AnyBox>[(Wrap(7) : AnyBox), Wrap("hi"), Wrap(true)];\n'
                '  res = xs.map(inspectBox).join(";");\n'
                "  print_raw(`${tag()}|${plugins()}|${res}`)\n"
                "}\n"
            ),
        )
        self.build(files, flags)
        self.assertEqual(
            self.run_binary(),
            "ok|A,D|false/noStr/mOther;true/asStr:hi/mStr:hi;false/noStr/mBool:true",
        )
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )

    def test_effects_cse_and_inline_scc_invalidation(self):
        # Exercises incremental invalidation of reactive optimizer passes at
        # `--release -O2 --verify`:
        # - `ReactiveEffects`: callee `nothrow` <-> `throws` (an invoke lowered
        #   to a non-throwing call must be restored when the callee starts
        #   throwing, or `try/catch` will abort instead of catching),
        # - `ReactiveCSE`: callee tracked pure <-> `@debug` side-effecting
        #   (duplicate calls must stop/resume coalescing),
        # - `ReactiveInline`: callee non-recursive small <-> recursive SCC.
        flags = ["--release", "-O2", "--verify"]
        untouched = self.write(
            "untouched.sk", "@no_inline fun steady(): Int { 7 }\n"
        )
        callees = self.write(
            "callees.sk",
            (
                "class Boom() extends Exception {}\n"
                "@no_inline fun maybeFail(flag: Bool): Int {\n"
                "  if (flag) 10 else 20\n"
                "}\n"
                "@no_inline fun observed(x: Int): Int {\n"
                "  x + 1\n"
                "}\n"
                "fun step(n: Int): Int {\n"
                "  n + 5\n"
                "}\n"
            ),
        )
        main = self.write(
            "main.sk",
            (
                "@no_inline fun wrapCall(flag: Bool): Int {\n"
                "  maybeFail(flag)\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  a = try {\n"
                "    wrapCall(true)\n"
                "  } catch {\n"
                "  | Boom _ -> -1\n"
                "  | exn -> throw exn\n"
                "  };\n"
                "  b = observed(4) + observed(4);\n"
                "  c = step(4);\n"
                "  print_raw(`${steady()}|${a}|${b}|${c}`)\n"
                "}\n"
            ),
        )
        files = [untouched, callees, main]
        self.build(files, flags)
        self.assertEqual(self.run_binary(), "7|10|10|9")
        untouched_before = self.snapshot_obj_mtimes("untouched*.o")
        callees_ll_1 = self.read_unit_ll("callees-*.ll")
        main_ll_1 = self.read_unit_ll("main-*.ll")
        self.assertIsNotNone(
            re.search(
                r'define\b[^\n]*@"sk\.maybeFail"\([^\n]*\bnounwind\b',
                callees_ll_1,
            )
        )
        self.assertIsNotNone(
            re.search(
                r'define\b[^\n]*@"sk\.wrapCall"\([^\n]*\bnounwind\b',
                main_ll_1,
            )
        )
        self.assertEqual(
            len(re.findall(r'\bcall\b[^\n]*@"sk\.observed"', main_ll_1)), 1
        )
        self.assertIsNone(
            re.search(r'\b(?:call|invoke)\b[^\n]*@"sk\.step"', main_ll_1)
        )

        # Transition: maybeFail starts throwing, observed becomes @debug with
        # observable side effect (must run twice, not CSE), step enters a
        # recursive SCC.
        self.write(
            "callees.sk",
            (
                "class Boom() extends Exception {}\n"
                "@no_inline fun maybeFail(flag: Bool): Int {\n"
                "  if (flag) throw Boom() else 20\n"
                "}\n"
                "@no_inline\n"
                "@debug\n"
                "fun observed(x: Int): Int {\n"
                '  print_raw("hit:");\n'
                "  x + 2\n"
                "}\n"
                "fun step(n: Int): Int {\n"
                "  if (n <= 0) 0 else n + step(n - 1)\n"
                "}\n"
            ),
        )
        self.build(files, flags)
        self.assertEqual(self.run_binary(), "hit:hit:7|-1|12|10")
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )
        callees_ll_2 = self.read_unit_ll("callees-*.ll")
        main_ll_2 = self.read_unit_ll("main-*.ll")
        self.assertIsNone(
            re.search(
                r'define\b[^\n]*@"sk\.maybeFail"\([^\n]*\bnounwind\b',
                callees_ll_2,
            )
        )
        self.assertIsNone(
            re.search(
                r'define\b[^\n]*@"sk\.wrapCall"\([^\n]*\bnounwind\b',
                main_ll_2,
            )
        )
        self.assertEqual(
            len(
                re.findall(
                    r'\b(?:call|invoke)\b[^\n]*@"sk\.observed"', main_ll_2
                )
            ),
            2,
        )
        self.assertIsNotNone(
            re.search(r'\b(?:call|invoke)\b[^\n]*@"sk\.step"', main_ll_2)
        )

        # Transition back: maybeFail becomes nothrow again, observed becomes
        # pure again, step leaves recursive SCC and becomes small inlinable.
        self.write(
            "callees.sk",
            (
                "class Boom() extends Exception {}\n"
                "@no_inline fun maybeFail(flag: Bool): Int {\n"
                "  if (flag) 30 else 20\n"
                "}\n"
                "@no_inline fun observed(x: Int): Int {\n"
                "  x + 3\n"
                "}\n"
                "fun step(n: Int): Int {\n"
                "  n * 3\n"
                "}\n"
            ),
        )
        self.build(files, flags)
        self.assertEqual(self.run_binary(), "7|30|14|12")
        self.assertEqual(
            self.snapshot_obj_mtimes("untouched*.o"), untouched_before
        )
        callees_ll_3 = self.read_unit_ll("callees-*.ll")
        main_ll_3 = self.read_unit_ll("main-*.ll")
        self.assertIsNotNone(
            re.search(
                r'define\b[^\n]*@"sk\.maybeFail"\([^\n]*\bnounwind\b',
                callees_ll_3,
            )
        )
        self.assertIsNotNone(
            re.search(
                r'define\b[^\n]*@"sk\.wrapCall"\([^\n]*\bnounwind\b',
                main_ll_3,
            )
        )
        self.assertEqual(
            len(re.findall(r'\bcall\b[^\n]*@"sk\.observed"', main_ll_3)), 1
        )
        self.assertIsNone(
            re.search(r'\b(?:call|invoke)\b[^\n]*@"sk\.step"', main_ll_3)
        )

    def test_multi_stage_error_recovery_and_sliced_db_integrity(self):
        # Exercises multi-step error-then-recovery on `--init`/`--data` under
        # `SKC_STEP_SLICE_BYTES=1` (committing every pipeline slice):
        # syntax error, module-visibility error, inheritance error, repeated
        # typing error, and mid-pipeline specialization error (polymorphic
        # recursion > kMaxTypeDepth), verifying clean diagnostics, no stale
        # binary output, and full recovery without corrupting `state.db`.
        flags = ["-O0", "--verify"]
        env_extra = {"SKC_STEP_SLICE_BYTES": "1"}
        untouched = self.write("untouched.sk", 'fun tag(): String { "ok" }\n')
        lib_ok = (
            "module Lib;\n"
            "private fun secret(): Int { 1 }\n"
            "fun pubVal(): Int { secret() + 9 }\n"
            "base class Base {\n"
            "  fun required(): Int;\n"
            "  fun locked(): Int { 5 }\n"
            "}\n"
            "class Impl() extends Base {\n"
            "  fun required(): Int { 2 }\n"
            "}\n"
            "module end;\n"
        )
        main_ok = (
            "untracked fun main(): void {\n"
            "  print_raw(`${tag()}:${Lib.pubVal() + Lib.Impl().required()}`)\n"
            "}\n"
        )
        lib = self.write("lib.sk", lib_ok)
        main = self.write("main.sk", main_ok)
        files = [untouched, lib, main]

        self.build(files, flags, env_extra=env_extra)
        self.assertEqual(self.run_binary(), "ok:12")

        # Remove binary before introducing errors so we assert no stale/leaked
        # output is emitted on any failed stage.
        self.binary.unlink()

        # 1. Syntax error.
        self.write("main.sk", "untracked fun main(): void {\n  print_raw(\n")
        res = self.build(files, flags, expect_ok=False, env_extra=env_extra)
        self.assertIn("main.sk", res.stderr)
        self.assertNotIn("Invariant violation", res.stderr)
        self.assertFalse(self.binary.exists())

        # 2. Visibility error (accessing private module function).
        self.write(
            "main.sk",
            "untracked fun main(): void { print_raw(Lib.secret().toString()) }\n",
        )
        res = self.build(files, flags, expect_ok=False, env_extra=env_extra)
        self.assertIn("private", res.stderr)
        self.assertNotIn("Invariant violation", res.stderr)
        self.assertFalse(self.binary.exists())

        # 3. Inheritance error (overriding final method).
        self.write("main.sk", main_ok)
        self.write(
            "lib.sk",
            lib_ok.replace(
                "  fun required(): Int { 2 }\n",
                "  fun required(): Int { 2 }\n  fun locked(): Int { 9 }\n",
            ),
        )
        res = self.build(files, flags, expect_ok=False, env_extra=env_extra)
        self.assertIn("overridable", res.stderr)
        self.assertNotIn("Invariant violation", res.stderr)
        self.assertFalse(self.binary.exists())

        # 4. Typing error, retried unchanged to confirm failed slice was not
        # committed as clean.
        self.write("lib.sk", lib_ok)
        self.write(
            "main.sk",
            (
                'fun bad(): Int { "nope" }\n'
                "untracked fun main(): void { print_raw(bad().toString()) }\n"
            ),
        )
        for _ in range(2):
            res = self.build(files, flags, expect_ok=False, env_extra=env_extra)
            self.assertIn("incompatible", res.stderr)
            self.assertNotIn("Invariant violation", res.stderr)
            self.assertFalse(self.binary.exists())

        # 5. Mid-pipeline backend specialization error (unbounded polymorphic
        # recursion), retried unchanged to confirm backend failure does not
        # corrupt or falsely commit `state.db`.
        self.write(
            "main.sk",
            (
                "fun blowup<T>(x: T, n: Int): Int {\n"
                "  if (n <= 0) 0 else blowup(Array[x], n - 1)\n"
                "}\n"
                "untracked fun main(): void {\n"
                "  print_raw(blowup(1, 5).toString())\n"
                "}\n"
            ),
        )
        for _ in range(2):
            res = self.build(files, flags, expect_ok=False, env_extra=env_extra)
            self.assertIn("Polymorphic recursion", res.stderr)
            self.assertNotIn("Invariant violation", res.stderr)
            self.assertFalse(self.binary.exists())

        # 6. Clean recovery with a new valid edit.
        self.write(
            "lib.sk",
            lib_ok.replace(
                "fun pubVal(): Int { secret() + 9 }",
                "fun pubVal(): Int { secret() + 90 }",
            ),
        )
        self.write("main.sk", main_ok)
        self.build(files, flags, env_extra=env_extra)
        self.assertEqual(self.run_binary(), "ok:93")

    def test_statedb_compaction_on_incremental_data_runs(self):
        # Repeated incremental --data builds with churn across a large module
        # followed by compaction must reclaim fragmented 64 KiB persistent
        # segments and keep state.db healthy for further incremental edits.
        def make_churn_module(round_idx, count):
            lines = [f"class Churn{round_idx}(v: Int)"]
            for i in range(count):
                lines.append(
                    f"fun helper_{round_idx}_{i}(x: Int): Int {{ x + {i + round_idx} }}"
                )
            terms = " + ".join(
                f"helper_{round_idx}_{i}(1)" for i in range(min(count, 20))
            )
            lines.append(f"fun churnTotal(): Int {{ {terms} }}")
            return "\n".join(lines) + "\n"

        def parse_breakdown(stderr, prefix):
            pattern = re.compile(rf"^{re.escape(prefix)}\s+(.*)$", re.MULTILINE)
            match = pattern.search(stderr)
            self.assertIsNotNone(match, f"missing {prefix} in:\n{stderr}")
            out = {}
            for tok in match.group(1).split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    if v.isdigit():
                        out[k] = int(v)
            return out

        main = self.write(
            "main.sk",
            (
                "untracked fun main(): void {\n"
                "  print_raw(churnTotal().toString())\n"
                "}\n"
            ),
        )
        churn = self.write("churn.sk", make_churn_module(0, 120))
        files = [churn, main]

        # Cold --init build.
        self.build(files, ["-O0"])
        expected0 = sum(1 + i for i in range(20))
        self.assertEqual(self.run_binary(), str(expected0))

        # Several incremental --data edits with default env (no
        # SKC_COMPACT_THRESHOLD set): default compaction is off (0.0) so
        # incremental builds incur 0 ms compaction pause while partial-segment
        # churn accumulates.
        res_uncompacted = None
        for r in range(1, 4):
            self.write("churn.sk", make_churn_module(r, 120 if r < 3 else 20))
            env_step = {"SKC_STATE_BREAKDOWN": "1"} if r == 3 else None
            res_uncompacted = self.build(files, ["-O0"], env_extra=env_step)
            expected = sum(1 + i + r for i in range(20))
            self.assertEqual(self.run_binary(), str(expected))

        heap_before = parse_breakdown(
            res_uncompacted.stderr, "##BREAKDOWN_HEAP##"
        )
        total_before = parse_breakdown(
            res_uncompacted.stderr, "##BREAKDOWN_TOTAL##"
        )
        self.assertGreater(
            heap_before["partial_free"], 0, res_uncompacted.stderr
        )

        # Now opt in to compaction via SKC_COMPACT_THRESHOLD=1.0 and inspect
        # the persistent heap stats.
        self.write("churn.sk", make_churn_module(4, 20))
        res_compact = self.build(
            files,
            ["-O0"],
            env_extra={
                "SKC_COMPACT_THRESHOLD": "1.0",
                "SKC_STATE_BREAKDOWN": "1",
            },
        )
        expected4 = sum(1 + i + 4 for i in range(20))
        self.assertEqual(self.run_binary(), str(expected4))

        heap_after = parse_breakdown(res_compact.stderr, "##BREAKDOWN_HEAP##")
        total_after = parse_breakdown(res_compact.stderr, "##BREAKDOWN_TOTAL##")
        self.assertGreater(
            heap_after["free_segs"],
            heap_before["free_segs"],
            res_compact.stderr,
        )
        self.assertGreater(
            heap_after["punched"], heap_before["punched"], res_compact.stderr
        )
        self.assertLess(
            heap_after["partial_free"],
            heap_before["partial_free"],
            res_compact.stderr,
        )
        # Immutable noscan leaf deduplication shrinks live persistent bytes.
        self.assertLess(
            total_after["total_palloc"],
            total_before["total_palloc"],
            res_compact.stderr,
        )

        # Follow up with consecutive small incremental --data edits in fresh
        # CLI processes: opt-in aggressive threshold (0.75) must not re-trigger
        # fruitless compactions thanks to the persisted unreclaimable baseline
        # and str_partial isolation, and unsetting SKC_COMPACT_THRESHOLD resets
        # persisted compactThreshold back to 0.0 (opt-in off).
        prev_punched = heap_after["punched"]
        for r, extra_env in [
            (5, {"SKC_COMPACT_THRESHOLD": "0.75", "SKC_STATE_BREAKDOWN": "1"}),
            (6, {"SKC_COMPACT_THRESHOLD": "0.75", "SKC_STATE_BREAKDOWN": "1"}),
            (7, {"SKC_STATE_BREAKDOWN": "1"}),
        ]:
            self.write("churn.sk", make_churn_module(r, 20))
            res_follow = self.build(files, ["-O0"], env_extra=extra_env)
            expected = sum(1 + i + r for i in range(20))
            self.assertEqual(self.run_binary(), str(expected))
            follow_heap = parse_breakdown(
                res_follow.stderr, "##BREAKDOWN_HEAP##"
            )
            # No fruitless full-heap re-compaction burst on small edits.
            # Normal refcount segment reclamation can punch a handful of 64 KiB
            # segments (~5 segments = 307 KiB), still ~200x below a ~237 MiB
            # full-heap compaction.
            self.assertLessEqual(
                follow_heap["punched"],
                prev_punched + 16 * 65536,
                res_follow.stderr,
            )
            prev_punched = follow_heap["punched"]


if __name__ == "__main__":
    unittest.main()
