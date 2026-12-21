"""Tests for the differential IR verification harness (issue #91).

Run with the backend regression runner so compiler-gated tests get the skc
wrapper environment:

    python3 tools/run_backend_tests.py --compiler stage1/bin/skc \
        --sysroot stage1/target/host/release/deps --scratch /tmp/skc-checks \
        test_ir_verification

Pure-Python tests run anywhere; tests needing LLVM tools skip without them;
tests needing skc skip without the wrapper env vars. To also prove oracle
idempotence on a real skc-generated module locally, point SKC_IR_SAMPLE at
any skc --emit=llvm-ir output file.
"""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

import ir_verification as irv

TOOLS_DIR = Path(__file__).resolve().parent
NATIVE_TESTS_DIR = TOOLS_DIR.parent / "tests" / "Native"

# A small valid module (checked with llvm-as + opt -passes=verify) exercising
# comments, a ModuleID line, attribute groups, quoted identifiers containing
# !N (which must never be treated as metadata references), linkage keywords,
# parameter attributes, a tail call, and metadata definitions.
SAMPLE_MODULE = """; ModuleID = 'probe.ll'
source_filename = "probe.c"

%struct.Pair = type { i64, i64 }

@global_counter = global i64 0

declare i64 @external_dep(ptr nocapture %p)
declare void @external_dep_void()

define internal i64 @add_pair(ptr %pair) unnamed_addr #0 {
entry:
  %a = getelementptr %struct.Pair, ptr %pair, i32 0, i32 0
  %va = load i64, ptr %a, align 8, !invariant.load !0
  %b = getelementptr %struct.Pair, ptr %pair, i32 0, i32 1
  %vb = load i64, ptr %b, align 8
  %sum = add i64 %va, %vb
  ret i64 %sum
}

define linkonce_odr i64 @"quoted!1.name"(ptr %"arg!2.1") #0 {
entry:
  %r = call i64 @external_dep(ptr nocapture %"arg!2.1")
  tail call void @external_dep_void()
  ret i64 %r
}

attributes #0 = { nounwind }

!llvm.module.flags = !{!1, !2}

!0 = !{}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
"""

# Same graph as SAMPLE_MODULE with metadata renumbered (!5/!6/!7) and
# definitions reordered; normalization must erase the difference.
SHUFFLED_MODULE = (
    SAMPLE_MODULE.replace("!invariant.load !0", "!invariant.load !7")
    .replace("!llvm.module.flags = !{!1, !2}", "!llvm.module.flags = !{!5, !6}")
    .replace(
        '!0 = !{}\n!1 = !{i32 1, !"wchar_size", i32 4}\n'
        '!2 = !{i32 7, !"frame-pointer", i32 2}',
        '!5 = !{i32 1, !"wchar_size", i32 4}\n'
        '!6 = !{i32 7, !"frame-pointer", i32 2}\n!7 = !{}',
    )
)

TINY_SOURCE = 'fun main(): void {\n  print_raw("hello\\n")\n}\n'

SCALE_FUNCTIONS = 120


def scale_source(count=SCALE_FUNCTIONS):
    """A deterministic program with `count` chained functions (scale proxy).

    Bounded stand-in for the issue's "one skc self-build" corpus item: a
    full compiler self-build twice would add tens of minutes to the CI
    critical path, so the harness exercises a large generated module instead
    (see the PR body for the disclosed deviation).
    """
    lines = ["fun f0(x: Int): Int { x + 1 }"]
    for index in range(1, count):
        lines.append(
            f"fun f{index}(x: Int): Int {{ f{index - 1}(x) + {index} }}"
        )
    lines.append(
        f'fun main(): void {{ print_raw(f{count - 1}(0).toString() + "\\n") }}'
    )
    return "\n".join(lines) + "\n"


def llvm_tools_or_none():
    try:
        return irv.llvm_bin()
    except irv.IrError:
        return None


def skc_wrapper():
    return os.environ.get("SKC_FUNCTION_TEST_COMPILER")


class NormalizerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tools = llvm_tools_or_none()
        if cls.tools is None:
            raise unittest.SkipTest("Needs LLVM tools (llvm-as/llvm-dis/opt)")

    def test_parse_print_canonicalizes(self):
        printed = irv.parse_print(SAMPLE_MODULE, self.tools)
        # Comments are dropped and ModuleID is the constant stdin marker.
        self.assertNotIn("; ModuleID = 'probe.ll'", printed)
        self.assertIn("; ModuleID = '<stdin>'", printed)
        # Attribute groups are hoisted into canonical comment headers.
        self.assertIn("; Function Attrs: nounwind", printed)

    def test_normalize_is_deterministic(self):
        first = irv.normalize(SAMPLE_MODULE, self.tools)
        second = irv.normalize(SAMPLE_MODULE, self.tools)
        self.assertEqual(first, second)

    def test_normalize_erases_metadata_numbering_and_order(self):
        self.assertEqual(
            irv.normalize(SAMPLE_MODULE, self.tools),
            irv.normalize(SHUFFLED_MODULE, self.tools),
        )

    def test_renumber_metadata_is_quote_aware(self):
        renumbered = irv.renumber_metadata(SAMPLE_MODULE)
        # Quoted identifiers containing !N are not metadata references.
        self.assertIn('@"quoted!1.name"', renumbered)
        self.assertIn('%"arg!2.1"', renumbered)
        self.assertIn('!"wchar_size"', renumbered)

    def test_renumber_metadata_sequential_by_first_appearance(self):
        renumbered = irv.renumber_metadata(SHUFFLED_MODULE)
        # First metadata reference in text order is the body's !7 -> !0.
        self.assertIn("!invariant.load !0", renumbered)
        self.assertIn("!llvm.module.flags = !{!1, !2}", renumbered)
        # Definitions are relabeled in place (line order preserved).
        self.assertIn('!1 = !{i32 1, !"wchar_size", i32 4}', renumbered)
        self.assertIn('!2 = !{i32 7, !"frame-pointer", i32 2}', renumbered)
        self.assertIn("!0 = !{}", renumbered)

    def test_renumber_metadata_idempotent(self):
        once = irv.renumber_metadata(SAMPLE_MODULE)
        self.assertEqual(once, irv.renumber_metadata(once))

    def test_normalize_idempotent(self):
        once = irv.normalize(SAMPLE_MODULE, self.tools)
        self.assertEqual(once, irv.normalize(once, self.tools))

    def test_normalize_idempotent_on_real_skc_output(self):
        sample = os.environ.get("SKC_IR_SAMPLE")
        if not sample:
            self.skipTest("Set SKC_IR_SAMPLE to a real skc .ll output")
        text = Path(sample).read_text()
        once = irv.normalize(text, self.tools)
        self.assertEqual(once, irv.normalize(once, self.tools))
        ok, diagnostics = irv.verify_module(text, self.tools)
        self.assertTrue(ok, diagnostics)


class ComparatorTests(unittest.TestCase):
    def test_symbol_set_extraction(self):
        self.assertEqual(
            irv.symbol_set(SAMPLE_MODULE),
            {
                ('"quoted!1.name"', "linkonce_odr", "i64(ptr)"),
                ("add_pair", "internal", "i64(ptr)"),
                ("external_dep", "external", "i64(ptr nocapture)"),
                ("external_dep_void", "external", "void()"),
            },
        )

    def test_symbol_set_detects_linkage_change(self):
        changed = SAMPLE_MODULE.replace(
            "define internal i64 @add_pair", "define i64 @add_pair"
        )
        self.assertNotEqual(
            irv.symbol_set(SAMPLE_MODULE), irv.symbol_set(changed)
        )

    def test_opcode_histograms(self):
        self.assertEqual(
            irv.opcode_histograms(SAMPLE_MODULE),
            {
                "add_pair": {
                    "getelementptr": 2,
                    "load": 2,
                    "add": 1,
                    "ret": 1,
                },
                '"quoted!1.name"': {"call": 2, "ret": 1},
            },
        )

    def test_histograms_detect_injected_instruction(self):
        mutated = SAMPLE_MODULE.replace(
            "  %sum = add i64 %va, %vb\n",
            "  %sum = add i64 %va, %vb\n  %injected = add i64 1, 2\n",
        )
        self.assertNotEqual(mutated, SAMPLE_MODULE)
        before = irv.opcode_histograms(SAMPLE_MODULE)
        after = irv.opcode_histograms(mutated)
        self.assertEqual(before['"quoted!1.name"'], after['"quoted!1.name"'])
        self.assertEqual(
            before["add_pair"]["add"] + 1, after["add_pair"]["add"]
        )

    def test_t2_diff_identical_modules(self):
        report = irv.diff_modules(SAMPLE_MODULE, SAMPLE_MODULE)
        self.assertTrue(report["identical"])

    def test_t2_diff_flags_only_the_changed_function(self):
        mutated = SAMPLE_MODULE.replace(
            "  %sum = add i64 %va, %vb\n",
            "  %sum = add i64 %va, %vb\n  %injected = add i64 1, 2\n",
        )
        report = irv.diff_modules(SAMPLE_MODULE, mutated)
        self.assertFalse(report["identical"])
        self.assertEqual(list(report["functions_changed"]), ["add_pair"])
        self.assertEqual(report["added"], [])
        self.assertEqual(report["removed"], [])
        self.assertEqual(report["outside"], {})

    def test_t2_diff_added_removed_and_outside(self):
        added = SAMPLE_MODULE + "\ndefine void @new_fn() {\n  ret void\n}\n"
        report = irv.diff_modules(SAMPLE_MODULE, added)
        self.assertEqual(report["added"], ["new_fn"])
        report = irv.diff_modules(added, SAMPLE_MODULE)
        self.assertEqual(report["removed"], ["new_fn"])
        moved = SAMPLE_MODULE.replace(
            "@global_counter = global i64 0", "@global_counter = global i64 1"
        )
        report = irv.diff_modules(SAMPLE_MODULE, moved)
        self.assertFalse(report["identical"])
        self.assertTrue(report["outside"])

    def test_t2_diff_is_bounded(self):
        many_lines_a = (
            ["define void @f() {"]
            + [f"  %v{i} = add i64 {i}, 1" for i in range(200)]
            + ["  ret void", "}"]
        )
        many_lines_b = (
            ["define void @f() {"]
            + [f"  %v{i} = add i64 {i}, 2" for i in range(200)]
            + ["  ret void", "}"]
        )
        text_a = "\n".join(many_lines_a) + "\n"
        text_b = "\n".join(many_lines_b) + "\n"
        report = irv.diff_modules(text_a, text_b)
        entry = report["functions_changed"]["f"]
        self.assertLessEqual(len(entry["diff"]), irv.MAX_DIFF_LINES)
        self.assertTrue(entry["truncated"])


class CompareTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tools = llvm_tools_or_none()
        if cls.tools is None:
            raise unittest.SkipTest("Needs LLVM tools (llvm-as/llvm-dis/opt)")

    def test_identical_modules_compare_clean(self):
        report = irv.compare(SAMPLE_MODULE, SAMPLE_MODULE, self.tools)
        self.assertTrue(report["verifier"]["a_clean"])
        self.assertTrue(report["verifier"]["b_clean"])
        self.assertTrue(report["normalized_identical"])
        self.assertTrue(report["symbols"]["identical"])
        self.assertTrue(report["histograms"]["identical"])
        self.assertTrue(report["diff"]["identical"])

    def test_injected_instruction_is_caught(self):
        """Done-when: a deliberately injected one-instruction change is caught.

        The mutation is valid IR (the verifier stays clean on both sides) and
        keeps the symbol set identical, so only the opcode histograms and the
        normalized per-function diff detect it.
        """
        mutated = SAMPLE_MODULE.replace(
            "  %sum = add i64 %va, %vb\n",
            "  %sum = add i64 %va, %vb\n  %injected = add i64 1, 2\n",
        )
        self.assertNotEqual(mutated, SAMPLE_MODULE)
        report = irv.compare(SAMPLE_MODULE, mutated, self.tools)
        self.assertTrue(report["verifier"]["a_clean"])
        self.assertTrue(report["verifier"]["b_clean"])
        self.assertFalse(report["normalized_identical"])
        self.assertTrue(report["symbols"]["identical"])
        self.assertFalse(report["histograms"]["identical"])
        self.assertEqual(list(report["histograms"]["changed"]), ["add_pair"])
        self.assertFalse(report["diff"]["identical"])
        self.assertEqual(
            list(report["diff"]["functions_changed"]), ["add_pair"]
        )


class SkcBackendFlagTests(unittest.TestCase):
    """Behavior of the hidden --backend selector (needs the skc wrapper)."""

    @classmethod
    def setUpClass(cls):
        if not skc_wrapper():
            raise unittest.SkipTest("Needs skc wrapper")
        cls.tools = llvm_tools_or_none()
        if cls.tools is None:
            raise unittest.SkipTest("Needs LLVM tools (llvm-as/llvm-dis/opt)")

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-ir-backend-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / "input.sk"
        self.source.write_text(TINY_SOURCE)

    def run_skc(self, *args, timeout=300):
        return subprocess.run(
            [skc_wrapper(), *args],
            text=True,
            capture_output=True,
            timeout=timeout,
            cwd=self.root,
        )

    def compile_ll(self, out_name, *extra):
        out = self.root / out_name
        result = self.run_skc(
            "--one-shot",
            "-O0",
            "--emit",
            "llvm-ir",
            "--export-function-as",
            "main=skip_main",
            str(self.source),
            "-o",
            str(out),
            *extra,
        )
        self.assertEqual(result.returncode, 0, result.stderr[-4000:])
        return out.read_text()

    def test_backend_llvm_not_implemented(self):
        result = self.run_skc("--backend=llvm", str(self.source))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not implemented yet", result.stderr)

    def test_backend_both_not_implemented(self):
        result = self.run_skc("--backend=both", str(self.source))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not implemented yet", result.stderr)

    def test_backend_invalid_value_rejected(self):
        result = self.run_skc("--backend=bogus", str(self.source))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Invalid --backend value", result.stderr)

    def test_backend_hidden_from_help(self):
        result = self.run_skc("--help")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("--emit", result.stdout)
        self.assertNotIn("--backend", result.stdout)

    def test_backend_text_matches_default(self):
        explicit = self.compile_ll("explicit.ll", "--backend=text")
        default = self.compile_ll("default.ll")
        self.assertEqual(
            irv.normalize(explicit, self.tools),
            irv.normalize(default, self.tools),
        )


# Number of round-robin batches the Native corpus is split into, one test
# method each, so run_backend_tests.py fans the corpus across its --jobs
# workers instead of serializing it in a single ~220s method that dominates
# the backend-regressions critical path (mistralai/skip#107). Within a batch
# files compile serially; parallelism comes from the runner across batches.
CORPUS_BATCH_COUNT = 8


def corpus_batches():
    """Partition tests/Native/*.sk into balanced round-robin batches.

    Honors SKC_IR_CORPUS_LIMIT (default 0 = all files). Returns a list of
    (batch_name, files) groups; an empty corpus yields a single empty batch
    so the "no corpus files" assertion still fires when that batch runs.
    """
    files = sorted(NATIVE_TESTS_DIR.glob("*.sk"))
    limit = int(os.environ.get("SKC_IR_CORPUS_LIMIT", "0"))
    if limit > 0:
        files = files[:limit]
    if not files:
        return [("batch_0", ())]
    count = min(CORPUS_BATCH_COUNT, len(files))
    return [
        (f"batch_{index}", tuple(files[index::count])) for index in range(count)
    ]


@unittest.skipUnless(
    bool(skc_wrapper()) and llvm_tools_or_none() is not None,
    "Needs skc wrapper and LLVM tools (llvm-as/llvm-dis/opt)",
)
class CorpusDeterminismTests(unittest.TestCase):
    """CI corpus: compile with --backend=text twice, compare normalized IR.

    The Native corpus is split into CORPUS_BATCH_COUNT round-robin batches
    (one test method each, attached below) so run_backend_tests.py runs them
    concurrently across its workers. Bounded by SKC_IR_CORPUS_LIMIT
    (default: all tests/Native/*.sk).
    """

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-ir-corpus-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.tools = llvm_tools_or_none()

    def compile_ll(self, source, out_ll, entry, extra=()):
        out_ll.parent.mkdir(parents=True, exist_ok=True)
        result = subprocess.run(
            [
                skc_wrapper(),
                "--backend=text",
                "--one-shot",
                "-O0",
                "--emit",
                "llvm-ir",
                "--export-function-as",
                entry,
                str(source),
                "-o",
                str(out_ll),
                *extra,
            ],
            text=True,
            capture_output=True,
            timeout=600,
            cwd=out_ll.parent,
        )
        if result.returncode != 0:
            raise AssertionError(
                f"skc failed on {source}:\n{result.stderr[-4000:]}"
            )
        return out_ll.read_text()

    def check_pair(self, name, raw_a, raw_b):
        """Assert the two raw outputs normalize byte-identically + T1 clean."""
        norm_a = irv.normalize(raw_a, self.tools)
        norm_b = irv.normalize(raw_b, self.tools)
        if norm_a != norm_b:
            raise AssertionError(
                f"{name}: normalized outputs differ between the two runs"
            )
        # Oracle idempotence on real skc output.
        if irv.normalize(norm_a, self.tools) != norm_a:
            raise AssertionError(f"{name}: oracle not idempotent")
        report = irv.compare(raw_a, raw_b, self.tools)
        problems = []
        if not report["verifier"]["a_clean"]:
            problems.append(
                "verifier a: " + report["verifier"]["a_diagnostics"]
            )
        if not report["verifier"]["b_clean"]:
            problems.append(
                "verifier b: " + report["verifier"]["b_diagnostics"]
            )
        if not report["symbols"]["identical"]:
            problems.append("symbol sets differ")
        if not report["histograms"]["identical"]:
            problems.append("opcode histograms differ")
        if not report["diff"]["identical"]:
            problems.append("per-function diff non-empty")
        if problems:
            raise AssertionError(f"{name}: " + "; ".join(problems))
        return len(norm_a)

    def run_corpus_files(self, files):
        """Compile each file twice; assert normalized byte-identity."""
        self.assertTrue(files, "no tests/Native/*.sk corpus files found")
        sizes = {}
        for source in files:
            match = re.search(
                r"^module (\w+);", source.read_text(), re.MULTILINE
            )
            if match is None:
                raise AssertionError(f"{source}: no module declaration")
            entry = f"{match.group(1)}.main=skip_main"
            raw_a = self.compile_ll(
                source, self.root / "run1" / f"{source.stem}.ll", entry
            )
            raw_b = self.compile_ll(
                source, self.root / "run2" / f"{source.stem}.ll", entry
            )
            sizes[source.stem] = self.check_pair(source.stem, raw_a, raw_b)
        self.assertEqual(len(sizes), len(files))

    def test_scale_program_byte_identical_normalized(self):
        """Bounded proxy for the issue's 'one skc self-build' corpus item."""
        source = self.root / "scale.sk"
        source.write_text(scale_source())
        raw_a = self.compile_ll(
            source,
            self.root / "run1" / "scale.ll",
            "main=skip_main",
            extra=("--no-inline",),
        )
        raw_b = self.compile_ll(
            source,
            self.root / "run2" / "scale.ll",
            "main=skip_main",
            extra=("--no-inline",),
        )
        size = self.check_pair("scale", raw_a, raw_b)
        # The proxy must actually exercise a large module.
        self.assertGreater(size, 100_000, f"scale module too small: {size}")
        functions = irv.opcode_histograms(irv.normalize(raw_a, self.tools))
        self.assertGreaterEqual(len(functions), SCALE_FUNCTIONS)


def _attach_corpus_batches(cls, batches):
    """Attach one `test_*` method per `(batch_name, files)` onto `cls`.

    Mirrors test_reactive_backend.attach_case_tests: each batch becomes an
    independent unittest method so run_backend_tests.py discovery splits them
    into separate units that run concurrently across the runner's workers.
    """
    cls._corpus_batches = {}
    for name, files in batches:
        selected = tuple(files)
        method_name = f"test_native_corpus_byte_identical_normalized_{name}"
        if method_name in cls._corpus_batches:
            raise ValueError(f"Duplicate corpus batch {name!r}")

        def _make_test(selected_files):
            def _test(self):
                self.run_corpus_files(selected_files)

            return _test

        test_fn = _make_test(selected)
        test_fn.__name__ = method_name
        test_fn.__qualname__ = f"{cls.__name__}.{method_name}"
        setattr(cls, method_name, test_fn)
        cls._corpus_batches[method_name] = selected


_attach_corpus_batches(CorpusDeterminismTests, corpus_batches())


if __name__ == "__main__":
    unittest.main()
