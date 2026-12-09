"""Verify final base-class methods devirtualize without vtable or subtype bloat."""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"), "Needs skc wrapper"
)
class FinalBaseDevirtTests(unittest.TestCase):
    SOURCE = """
base class Animal {
  fun sound(): String;
}

class Dog(name: String) extends Animal {
  fun sound(): String { "woof:" + this.name }
}

class Cat() extends Animal {
  fun sound(): String { "meow" }
}

base class InvariantBase {
  // Overridable with zero overrides across heterogeneous subclass tparam arities:
  // peepholeCallMethod should still devirtualize this.
  @no_inline
  overridable fun unoverriddenHint(): Int {
    42
  }
}

class InvSub0() extends InvariantBase
class InvSub1<A>(_a: A) extends InvariantBase
class InvSub2<A, B>(_a: A, _b: B) extends InvariantBase

base class DevirtBox<+T> {
  fun get(): T;

  @no_inline
  fun finalTransform<U>(f: T -> U): U {
    f(this.get())
  }

  // Overridable AND overridden: must remain virtual.
  @no_inline
  overridable fun kindTag(): String {
    "base"
  }

  @no_inline
  @cpp_virtual
  fun forcedVirtual(): String {
    "forced"
  }
}

class DogBox(d: Dog) extends DevirtBox<Dog> {
  fun get(): Dog { this.d }
  @no_inline
  fun kindTag(): String { "dog" }
}

class WrapBox<+T>(v: T) extends DevirtBox<T> {
  fun get(): T { this.v }
}

class PairBox<K, +T>(_k: K, v: T) extends DevirtBox<T> {
  fun get(): T { this.v }
}

// Polymorphically recursive nested ADT: specialization must terminate when
// `Nested<Array<Array<Int>>>` has zero concrete subtypes.
base class Nested<+T> {
  fun depth(): Int {
    this match {
    | Leaf _ -> 0
    | Wrap(inner) -> 1 + inner.depth()
    }
  }
}

class Leaf<+T>(_v: T) extends Nested<T>
class Wrap<+T>(inner: Nested<Array<T>>) extends Nested<T>

// Dead recursive generic base class with zero concrete subtypes.
base class DeadGen<+T> {
  fun nextDead(): DeadGen<Array<T>>;
  fun spin(): Int { 1 + this.nextDead().spin() }
}

@no_inline
fun hideInv(x: InvariantBase): InvariantBase { x }

@no_inline
fun hideBox(b: DevirtBox<Animal>): DevirtBox<Animal> { b }

@no_inline
fun hideIter(it: mutable Iterator<Animal>): mutable Iterator<Animal> { it }

@no_inline
fun hideDeadGen(d: ?DeadGen<Int>): Int {
  d match {
  | Some(x) -> x.spin()
  | None() -> 0
  }
}

fun genCat(): mutable Iterator<Animal> {
  yield Cat()
}

untracked fun main(): void {
  b1 = hideBox(DogBox(Dog("rex")));
  b2 = hideBox(WrapBox(Cat()));
  b3 = hideBox(PairBox("k", Dog("fido")));
  r1 = b1.finalTransform(a -> a.sound());
  r2 = b2.finalTransform(a -> a.sound());
  r3 = b3.finalTransform(a -> a.sound());
  h =
    hideInv(InvSub0()).unoverriddenHint() +
    hideInv(InvSub1(1)).unoverriddenHint() +
    hideInv(InvSub2(1, "x")).unoverriddenHint();
  k = b1.kindTag() + "," + b2.kindTag();
  v = b1.forcedVirtual();
  it1 = hideIter(Array<Animal>[Dog("a")].values());
  it2 = hideIter(genCat());
  xs = it1.concat(it2).values().map(a -> a.sound()).collect(Array);
  nested: Nested<Int> = Wrap(Leaf(Array[1, 2]));
  d = nested.depth() + hideDeadGen(None());
  print_raw(`${r1}|${r2}|${r3}|${h}|${k}|${v}|${xs.join(",")}|${d}`)
}
"""
    EXPECTED = "woof:rex|meow|woof:fido|126|dog,base|forced|woof:a,meow|1"

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-final-devirt-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / "input.sk"
        self.source.write_text(self.SOURCE)

    def run_skc(self, *args):
        result = subprocess.run(
            [os.environ["SKC_FUNCTION_TEST_COMPILER"], *args],
            text=True,
            capture_output=True,
            timeout=120,
        )
        output = (result.stdout + "\n" + result.stderr).strip()
        self.assertEqual(result.returncode, 0, output[-16000:])
        return result

    def test_oneshot_devirtualizes_final_base_and_iterator_methods(self):
        ll_path = self.root / "oneshot.ll"
        self.run_skc(
            "--release",
            "--one-shot",
            "--no-inline",
            "--emit",
            "llvm-ir",
            "--export-function-as",
            "main=skip_main",
            str(self.source),
            "-o",
            str(ll_path),
        )
        ll_text = ll_path.read_text()
        all_vtables_match = re.search(
            r"@\.allVTables\s*=\s*.*?\{(.*?)^\}",
            ll_text,
            re.DOTALL | re.MULTILINE,
        )
        self.assertIsNotNone(
            all_vtables_match, "Expected @.allVTables struct in vtable IR"
        )
        all_vtables = all_vtables_match.group(1)

        # Final base-class methods and devirtualized Iterator combinators must
        # not occupy vtable slots.
        for sym in (
            "DevirtBox__finalTransform",
            "Iterator__map",
            "Iterator__collect",
            "Iterator__values",
            "Iterator__concat",
        ):
            self.assertIsNone(
                re.search(
                    rf"@{sym}(?:\.\d+)?\b|@sk\.{sym}(?:\.\d+)?\b", all_vtables
                ),
                f"Unexpected vtable entry for {sym}",
            )

        # Covariant fan-out must not compile per-subtype copies of final methods.
        defined_final = re.findall(
            r"^define\b[^\n]*@[^\n]*DevirtBox__finalTransform\b[^\n]*",
            ll_text,
            re.MULTILINE,
        )
        self.assertEqual(
            len(defined_final),
            1,
            f"Expected single DevirtBox<Animal>::finalTransform, got: {defined_final}",
        )
        for sub in ("ValuesIterator", "genCat", "MapIterator", "concat"):
            self.assertIsNone(
                re.search(
                    rf"^define\b[^\n]*@[^\n]*{sub}[^\n]*__map\b",
                    ll_text,
                    re.MULTILINE,
                ),
                f"Unexpected per-subtype Iterator::map copy for {sub}",
            )

        # Unoverridden overridable method on a non-covariant call with
        # heterogeneous subclass tparam arities is devirtualized by peephole.
        self.assertNotIn("InvariantBase__unoverriddenHint", all_vtables)

        # Overridden overridable method and @cpp_virtual must remain in vtables.
        self.assertIn("DogBox__kindTag", all_vtables)
        self.assertIn("DevirtBox__kindTag", all_vtables)
        self.assertIn("DevirtBox__forcedVirtual", all_vtables)

    def test_reactive_devirtualizes_final_base_and_iterator_methods(self):
        ll_path = self.root / "reactive.ll"
        self.run_skc(
            "--release",
            "--no-inline",
            "--emit",
            "llvm-ir",
            "--export-function-as",
            "main=skip_main",
            str(self.source),
            "-o",
            str(ll_path),
        )
        ll_text = ll_path.read_text()
        # Final base-class methods and devirtualized Iterator combinators must
        # not appear as method slots in any of the DevirtBox / Iterator<Animal>
        # concrete subclass vtables (exclude generator class names like
        # `Iterator::concat::Generator` and direct-on-final-class entries like
        # String.StringIterator from prelude).
        vtable_lines = re.findall(
            r'^@"?sk\.vtable\.[^\n]+',
            ll_text,
            re.MULTILINE,
        )
        self.assertTrue(
            vtable_lines, "Expected sk.vtable globals in reactive IR"
        )
        target_vtables = "\n".join(
            line
            for line in vtable_lines
            if any(
                cls in line.split("=", 1)[0]
                for cls in (
                    "DogBox",
                    "WrapBox<Cat>",
                    "PairBox<String, Dog>",
                    "InvSub0",
                    "InvSub1<Int>",
                    "InvSub2<Int, String>",
                    "Array.ValuesIterator<Animal>",
                    "genCat::Generator",
                    "Iterator::concat::Generator<Animal, Animal>",
                    "Iterator.MapIterator<Animal, String>",
                )
            )
        )
        for cls in (
            "DogBox",
            "WrapBox<Cat>",
            "PairBox<String, Dog>",
            "InvSub0",
            "InvSub1<Int>",
            "InvSub2<Int, String>",
            "Array.ValuesIterator<Animal>",
            "Iterator::concat::Generator<Animal, Animal>",
            "Iterator.MapIterator<Animal, String>",
        ):
            self.assertIn(
                cls, target_vtables, f"Missing reactive vtable for {cls}"
            )
        for sym in (
            "DevirtBox::finalTransform",
            "InvariantBase::unoverriddenHint",
            "Iterator::map",
            "Iterator::collect",
            "Iterator::values",
            "Iterator::concat",
        ):
            self.assertIsNone(
                re.search(
                    rf'ptr @"sk\.{re.escape(sym)}(?:<|")', target_vtables
                ),
                f"Unexpected reactive vtable slot for {sym}",
            )

        # Only one DevirtBox::finalTransform specialization should be defined
        # (not one per covariant subclass).
        defined_final = re.findall(
            r'^define\b[^\n]*@"sk\.DevirtBox[^\n]*::finalTransform\b[^\n]*',
            ll_text,
            re.MULTILINE,
        )
        self.assertEqual(
            len(defined_final),
            1,
            f"Expected single reactive DevirtBox::finalTransform, got: {defined_final}",
        )

        # Overridden overridable method and @cpp_virtual must remain in vtables.
        self.assertIn("DogBox::kindTag", target_vtables)
        self.assertIn("DevirtBox::kindTag", target_vtables)
        self.assertIn("DevirtBox::forcedVirtual", target_vtables)

    def test_runtime_behavior_across_backends(self):
        for name, extra in (
            ("oneshot", ["--release", "--one-shot", "-O2"]),
            ("reactive", ["--release", "-O2"]),
        ):
            with self.subTest(backend=name):
                binary = self.root / f"bin-{name}"
                self.run_skc(
                    *extra,
                    "--export-function-as",
                    "main=skip_main",
                    str(self.source),
                    "-o",
                    str(binary),
                )
                self.assertEqual(
                    subprocess.check_output([binary], timeout=60).decode(),
                    self.EXPECTED,
                )

    def test_reactive_incremental_override_transition(self):
        # Adding an override to a previously-unoverridden `overridable` base
        # method must invalidate its effectively-final status and switch from
        # direct to virtual dispatch; removing the override must transition
        # cleanly back.
        inc_src = self.root / "inc.sk"
        db = self.root / "state.db"
        binary = self.root / "inc-bin"
        template = """
base class IncBase {
  @no_inline
  overridable fun tag(): String { "base" }
}

class IncSubA() extends IncBase
class IncSubB() extends IncBase {
  %s
}

@no_inline
fun hideInc(x: IncBase): IncBase { x }

untracked fun main(): void {
  print_raw(hideInc(IncSubA()).tag() + "," + hideInc(IncSubB()).tag())
}
"""
        steps = [
            ("--init", "", "base,base"),
            ("--data", 'fun tag(): String { "subB" }', "base,subB"),
            ("--data", "", "base,base"),
        ]
        for flag, override_body, expected in steps:
            inc_src.write_text(template % override_body)
            self.run_skc(
                flag,
                str(db),
                "--release",
                "--export-function-as",
                "main=skip_main",
                str(inc_src),
                "-o",
                str(binary),
            )
            self.assertEqual(
                subprocess.check_output([binary], timeout=60).decode(),
                expected,
            )

    def test_multilevel_and_trait_from_vtables(self):
        # Verify vtable elision for unoverridden intermediate overrides and
        # `from Base` conflict resolutions, while `from Trait` stays virtual.
        edge_src = self.root / "edge.sk"
        edge_src.write_text("""
trait TOverride {
  @no_inline
  overridable fun f(): Int { 100 }
}

base class FromVirt {
  @no_inline
  overridable fun f(): Int { 1 }
}

class FV1() extends FromVirt
class FV2() extends FromVirt uses TOverride {
  fun f from TOverride;
}

base class FromFinal {
  @no_inline
  overridable fun f(): Int { 2 }
}

class FF1() extends FromFinal uses TOverride {
  fun f from FromFinal;
}

class FF2() extends FromFinal

base class TopLvl {
  @no_inline
  overridable fun lvl(): Int { 10 }
}

base class MidLvl extends TopLvl {
  @no_inline
  overridable fun lvl(): Int { 20 }
}

class MidLeaf1() extends MidLvl
class MidLeaf2() extends MidLvl

@no_inline
fun callFV(x: FromVirt): Int { x.f() }

@no_inline
fun callFF(x: FromFinal): Int { x.f() }

@no_inline
fun callMid(x: MidLvl): Int { x.lvl() }

untracked fun main(): void {
  print_raw(
    `${callFV(FV1())},${callFV(FV2())},${callFF(FF1())},${callFF(FF2())},${callMid(MidLeaf1())},${callMid(MidLeaf2())}`
  )
}
""")
        for name, extra in (
            ("oneshot", ["--release", "--one-shot", "--no-inline"]),
            ("reactive", ["--release", "--no-inline"]),
        ):
            with self.subTest(backend=name):
                ll_path = self.root / f"edge-{name}.ll"
                self.run_skc(
                    *extra,
                    "--emit",
                    "llvm-ir",
                    "--export-function-as",
                    "main=skip_main",
                    str(edge_src),
                    "-o",
                    str(ll_path),
                )
                ll_text = ll_path.read_text()
                if name == "oneshot":
                    m = re.search(
                        r"@\.allVTables\s*=\s*.*?\{(.*?)^\}",
                        ll_text,
                        re.DOTALL | re.MULTILINE,
                    )
                    self.assertIsNotNone(m, "Missing @.allVTables")
                    vtable_text = m.group(1)
                    self.assertNotIn("FromFinal__f", vtable_text)
                    self.assertNotIn("MidLvl__lvl", vtable_text)
                    self.assertIn("FromVirt__f", vtable_text)
                    self.assertIn("FV2__f", vtable_text)
                else:
                    vtable_lines = re.findall(
                        r'^@"?sk\.vtable\.[^\n]+',
                        ll_text,
                        re.MULTILINE,
                    )
                    self.assertTrue(
                        vtable_lines,
                        "Expected sk.vtable globals in reactive IR",
                    )
                    target_vtables = "\n".join(
                        line
                        for line in vtable_lines
                        if any(
                            cls in line.split("=", 1)[0]
                            for cls in (
                                "FV1",
                                "FV2",
                                "FF1",
                                "FF2",
                                "MidLeaf1",
                                "MidLeaf2",
                            )
                        )
                    )
                    self.assertNotIn("FromFinal::f", target_vtables)
                    self.assertNotIn("MidLvl::lvl", target_vtables)
                    self.assertIn("FromVirt::f", target_vtables)
                    self.assertIn("FV2::f", target_vtables)

    def test_reactive_incremental_inhabitation_transitions(self):
        # Exercise RNodeInhabitedQuery / RNodeInhabited / RNodeFinalBaseCall
        # across uninhabited -> 1 subclass -> 2 subclasses -> 1 subclass ->
        # uninhabited transitions (verifying DRed retraction and deduplication).
        inc_src = self.root / "inhab.sk"
        db = self.root / "inhab.db"
        binary = self.root / "inhab-bin"
        template = """
base class InhabBase {
  @no_inline
  overridable fun ping(): String { "ok:" + this.tag() }

  fun tag(): String;
}

class InhabA() extends InhabBase {
  fun tag(): String { "A" }
}

class InhabB() extends InhabBase {
  fun tag(): String { "B" }
}

@no_inline
fun callPing(x: ?InhabBase): String {
  x match {
  | Some(v) -> v.ping()
  | None() -> "none"
  }
}

untracked fun main(): void {
  print_raw(%s)
}
"""
        steps = [
            ("--init", "callPing(None())", "none"),
            ("--data", "callPing(Some(InhabA()))", "ok:A"),
            (
                "--data",
                'callPing(Some(InhabA())) + "," + callPing(Some(InhabB()))',
                "ok:A,ok:B",
            ),
            ("--data", "callPing(Some(InhabB()))", "ok:B"),
            ("--data", "callPing(None())", "none"),
        ]
        for flag, expr, expected in steps:
            inc_src.write_text(template % expr)
            self.run_skc(
                flag,
                str(db),
                "--release",
                "--export-function-as",
                "main=skip_main",
                str(inc_src),
                "-o",
                str(binary),
            )
            self.assertEqual(
                subprocess.check_output([binary], timeout=60).decode(),
                expected,
            )

    def test_reactive_incremental_multilevel_and_trait_from(self):
        # Exercise incremental transitions for multi-level overrides and trait
        # `from` conflict resolution on `overridable` base methods.
        inc_src = self.root / "multi.sk"
        db = self.root / "multi.db"
        binary = self.root / "multi-bin"
        template = """
trait TAlt {
  @no_inline
  overridable fun tag(): String { "trait" }
}

base class GP {
  @no_inline
  overridable fun tag(): String { "gp" }
}

base class Mid extends GP {
  %s
}

class LeafGP() extends GP
class LeafMid() extends Mid uses TAlt {
  %s
}

@no_inline
fun hideGP(x: GP): GP { x }

@no_inline
fun hideMid(x: Mid): Mid { x }

untracked fun main(): void {
  print_raw(
    hideGP(LeafGP()).tag() + "," + hideGP(LeafMid()).tag() + "," + hideMid(LeafMid()).tag()
  )
}
"""
        steps = [
            ("--init", "", "fun tag from Mid;", "gp,gp,gp"),
            ("--data", "", "fun tag from TAlt;", "gp,trait,trait"),
            (
                "--data",
                'overridable fun tag(): String { "mid" }',
                "fun tag from Mid;",
                "gp,mid,mid",
            ),
            (
                "--data",
                'overridable fun tag(): String { "mid" }',
                'fun tag(): String { "leaf" }',
                "gp,leaf,leaf",
            ),
            ("--data", "", "fun tag from Mid;", "gp,gp,gp"),
        ]
        for flag, mid_body, leaf_body, expected in steps:
            inc_src.write_text(template % (mid_body, leaf_body))
            self.run_skc(
                flag,
                str(db),
                "--release",
                "--export-function-as",
                "main=skip_main",
                str(inc_src),
                "-o",
                str(binary),
            )
            self.assertEqual(
                subprocess.check_output([binary], timeout=60).decode(),
                expected,
            )


if __name__ == "__main__":
    unittest.main()
