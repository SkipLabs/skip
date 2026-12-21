"""Verify per-method copydown omission for self-parameterized base classes.

Issue #358: a single type-level `: this` annotation on any method of a base
class used to set is_self_parameterized=true for the whole class, disabling
copydown omission for ALL methods and forcing each to be copied into every
generic subclass specialization (the EagerDir/TEagerDir pattern from PR #316).

The fix tracks `this` usage per-method during naming (via a `uses_this_type`
field on Callable_def, set by snapshotting ClassAcc.seen_this_type around
each method_def call). Only methods that reference `this` at the type level
(signature or body) are copied down; the rest stay on the non-generic base
class and are shared via methodSources.

Test structure mirrors PR #316: a NON-GENERIC self-parameterized base class
(CopyBase, like EagerDir) with GENERIC subclasses (SubA<T>, SubB<K,T>, like
TEagerDir<K,V>). This ensures copydown omission has a measurable effect:
without it, base class methods are copied into each generic subclass
specialization; with it, they stay on the non-generic base class.

This test verifies:
1. Methods WITHOUT type-level `this` are defined exactly ONCE in the
   emitted IR (on the non-generic base class, not per subclass).
2. Methods WITH type-level `this` still work correctly at runtime.
3. Runtime behavior is identical across backends.
"""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"), "Needs skc wrapper"
)
class CopydownOmissionThisTests(unittest.TestCase):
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

// NON-GENERIC self-parameterized base class (like EagerDir).
// selfCopy/selfPair reference `this` at type level.
// describe/describeTwice/soundTag only use value-level `this`.
base class CopyBase {
  fun tag(): String;

  @no_inline
  fun describe(): String {
    "base:" + this.tag()
  }

  @no_inline
  fun describeTwice(): String {
    this.describe() + "|" + this.describe()
  }

  @no_inline
  fun soundTag(): String {
    this.tag() + ":" + this.animalSound()
  }

  fun animalSound(): String;

  @no_inline
  fun selfCopy(): this {
    this
  }
}

// GENERIC subclasses (like TEagerDir<K,V>).
class SubA<+T>(v: T, a: Animal) extends CopyBase {
  fun tag(): String { "A" }
  fun animalSound(): String { this.a.sound() }
}

class SubB<K, +T>(_k: K, v: T, a: Animal) extends CopyBase {
  fun tag(): String { "B" }
  fun animalSound(): String { this.a.sound() }
}

class SubC(a: Animal) extends CopyBase {
  fun tag(): String { "C" }
  fun animalSound(): String { this.a.sound() }
}

@no_inline
fun hideCopyBase(b: CopyBase): CopyBase { b }

untracked fun main(): void {
  a = hideCopyBase(SubA(1, Dog("rex")));
  b = hideCopyBase(SubB("k", "hello", Cat()));
  c = hideCopyBase(SubC(Dog("fido")));
  r1 = a.describe() + "," + b.describe() + "," + c.describe();
  r2 = a.describeTwice() + "," + b.describeTwice();
  r3 = a.soundTag() + "," + b.soundTag() + "," + c.soundTag();
  r4 = a.selfCopy().tag() + "," + b.selfCopy().tag() + "," + c.selfCopy().tag();
  print_raw(`${r1}|${r2}|${r3}|${r4}`)
}
"""
    EXPECTED = (
        "base:A,base:B,base:C"
        "|base:A|base:A,base:B|base:B"
        "|A:woof:rex,B:meow,C:woof:fido"
        "|A,B,C"
    )

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-copydown-this-")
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

    def _assert_shared_methods(self, ll_text):
        # Methods WITHOUT type-level `this` must be defined exactly ONCE
        # on the non-generic CopyBase (shared via methodSources), not
        # copied into each generic subclass specialization.
        #
        # The symbol format is `sk.CopyBase::methodName` (CopyBase is
        # non-generic, so no type arguments in the symbol). The closing
        # `"` prevents `describe` from prefix-matching `describeTwice`.
        for sym in (
            "CopyBase::describe",
            "CopyBase::describeTwice",
            "CopyBase::soundTag",
        ):
            defined = re.findall(
                rf'^define\b[^\n]*@"sk\.{re.escape(sym)}"',
                ll_text,
                re.MULTILINE,
            )
            self.assertEqual(
                len(defined),
                1,
                f"Expected single definition of {sym}, got {len(defined)}: {defined}",
            )

        # No vtable slots for non-this methods on any subclass vtable.
        vtable_lines = re.findall(
            r'^@"?sk\.vtable\.[^\n]+',
            ll_text,
            re.MULTILINE,
        )
        self.assertTrue(
            vtable_lines, "Expected sk.vtable globals in emitted IR"
        )
        target_vtables = "\n".join(
            line
            for line in vtable_lines
            if any(
                cls in line.split("=", 1)[0] for cls in ("SubA", "SubB", "SubC")
            )
        )
        for sym in (
            "CopyBase::describe",
            "CopyBase::describeTwice",
            "CopyBase::soundTag",
        ):
            self.assertIsNone(
                re.search(
                    rf'ptr @"sk\.{re.escape(sym)}"',
                    target_vtables,
                ),
                f"Unexpected vtable slot for {sym}",
            )

    def _count_definitions(self, ll_text, symbol_prefix):
        """Count `define` lines matching a symbol prefix in LLVM IR."""
        return len(
            re.findall(
                rf'^define\b[^\n]*@"sk\.{re.escape(symbol_prefix)}',
                ll_text,
                re.MULTILINE,
            )
        )

    def _ir_metrics(self, ll_text):
        """Collect quantitative IR size metrics for reporting."""
        total_defines = len(re.findall(r"^define\b", ll_text, re.MULTILINE))
        total_lines = len(ll_text.splitlines())
        vtable_entries = len(
            re.findall(r'^@"?sk\.vtable\.', ll_text, re.MULTILINE)
        )
        # Per-method definition counts for copydown-relevant methods.
        # Without the fix, these would be copied into each generic subclass
        # specialization (3+ definitions each). With the fix, they stay on
        # the non-generic CopyBase (1 definition each).
        method_counts = {}
        for sym in (
            "CopyBase::describe",
            "CopyBase::describeTwice",
            "CopyBase::soundTag",
            "CopyBase::selfCopy",
        ):
            method_counts[sym] = self._count_definitions(ll_text, sym + '"')
        return {
            "total_defines": total_defines,
            "total_lines": total_lines,
            "vtable_entries": vtable_entries,
            "method_counts": method_counts,
        }

    def test_ir_size_metrics(self):
        """Report quantitative IR metrics demonstrating duplication reduction.

        Without the fix (class-level is_self_parameterized gate), methods
        without type-level `this` are copied into every generic subclass
        specialization. With the fix (per-method uses_this_type check),
        they stay on the non-generic base class — exactly 1 definition each.

        Expected method definition counts (after fix):
        - CopyBase::describe:    1 (was 3+ without fix — one per subclass)
        - CopyBase::describeTwice: 1 (was 3+ without fix)
        - CopyBase::soundTag:    1 (was 3+ without fix)
        - CopyBase::selfCopy:    1+ (has type-level `this`, still copied
                                 down conservatively — may be >1)
        """
        for name, extra in (
            ("oneshot", ["--release", "--one-shot", "--no-inline"]),
            ("reactive", ["--release", "--no-inline"]),
        ):
            with self.subTest(backend=name):
                ll_path = self.root / f"metrics-{name}.ll"
                self.run_skc(
                    *extra,
                    "--emit",
                    "llvm-ir",
                    "--export-function-as",
                    "main=skip_main",
                    str(self.source),
                    "-o",
                    str(ll_path),
                )
                metrics = self._ir_metrics(ll_path.read_text())
                print(
                    f"\n=== IR Metrics ({name}) ===\n"
                    f"  total define lines: {metrics['total_defines']}\n"
                    f"  total IR lines:     {metrics['total_lines']}\n"
                    f"  vtable entries:     {metrics['vtable_entries']}\n"
                    f"  method definitions:"
                )
                for sym, count in metrics["method_counts"].items():
                    print(f"    {sym}: {count}")
                # Non-this methods must be defined exactly once.
                for sym in (
                    "CopyBase::describe",
                    "CopyBase::describeTwice",
                    "CopyBase::soundTag",
                ):
                    self.assertEqual(
                        metrics["method_counts"][sym],
                        1,
                        f"{sym} should have exactly 1 definition "
                        f"(shared via methodSources), got "
                        f"{metrics['method_counts'][sym]}",
                    )

    def test_oneshot_shared_methods(self):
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
        self._assert_shared_methods(ll_path.read_text())

    def test_reactive_shared_methods(self):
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
        self._assert_shared_methods(ll_path.read_text())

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


if __name__ == "__main__":
    unittest.main()
