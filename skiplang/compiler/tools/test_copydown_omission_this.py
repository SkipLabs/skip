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
