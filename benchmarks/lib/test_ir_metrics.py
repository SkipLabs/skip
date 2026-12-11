"""Unit tests for benchmarks/lib/ir_metrics.py."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from benchmarks.lib import ir_metrics


class IrMetricsTests(unittest.TestCase):
    def test_analyze_llvm_ir_text_counts_defines_generics_and_noreturn(
        self,
    ) -> None:
        ir_text = """\
define void @"sk.invariant_violation<Int>"(ptr %msg) #1 {
entry:
  unreachable
}

define void @"sk.invariant_violation<String>"(ptr %msg) #1 {
entry:
  unreachable
}

define void @"sk.invariant_violation"(ptr %msg) noreturn {
entry:
  unreachable
}

define internal void @sk.invariant_violation.1(ptr %msg) noreturn {
entry:
  unreachable
}

define i64 @"sk.SKDB.error<Void>"(i64 %pos, ptr %msg) #2 {
entry:
  unreachable
}

define i64 @"sk.add"(i64 %a, i64 %b) #0 {
entry:
  %r = add i64 %a, %b
  ret i64 %r
}

attributes #0 = { nounwind }
attributes #1 = { noreturn uwtable }
attributes #2 = { uwtable }
"""
        res = ir_metrics.analyze_llvm_ir_text(ir_text)
        self.assertEqual(res["define_count"], 6)
        self.assertEqual(res["generic_define_count"], 3)
        self.assertEqual(res["noreturn_define_count"], 4)
        self.assertEqual(
            res["symbol_counts"]["invariant_violation"],
            {"total": 4, "generic": 2},
        )
        self.assertEqual(
            res["symbol_counts"]["SKDB.error"],
            {"total": 1, "generic": 1},
        )
        self.assertGreater(res["ir_lines"], 20)
        self.assertGreater(res["ir_bytes"], 200)

    def test_analyze_llvm_ir_files_aggregates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p1 = Path(tmp) / "a.ll"
            p2 = Path(tmp) / "b.ll"
            p1.write_text(
                'define void @"sk.skipExit<Int>"(i64 %c) #0 {\n  unreachable\n}\n'
                "attributes #0 = { noreturn }\n",
                encoding="utf-8",
            )
            p2.write_text(
                'define void @"sk.skipExit"(i64 %c) noreturn {\n  unreachable\n}\n',
                encoding="utf-8",
            )
            agg = ir_metrics.analyze_llvm_ir_files([p1, p2])
            self.assertEqual(agg["ll_file_count"], 2)
            self.assertEqual(agg["define_count"], 2)
            self.assertEqual(agg["generic_define_count"], 1)
            self.assertEqual(agg["noreturn_define_count"], 2)
            self.assertEqual(
                agg["symbol_counts"]["skipExit"],
                {"total": 2, "generic": 1},
            )

    def test_analyze_static_never_text_distinguishes_unbound_vs_bounded(
        self,
    ) -> None:
        sk_code = """\
@no_return
fun old_die<T>(msg: String): T {
  throw RuntimeError(msg)
}

fun wildcard_die(msg: String): _ {
  invariant_violation(msg)
}

fun bounded_downcast<Expected: Base>(x: Base): Expected {
  x match {
  | v @ Expected _ -> v
  | _ -> throw TypeMismatchError()
  }
}

fun identity<T>(x: T): T {
  x
}

fun new_die(msg: String): never {
  throw RuntimeError(msg)
}

fun use_never(x: Int): Int {
  x match {
  | 0 -> 1
  | _ ->
    new_die("bad");
    never
  }
}
"""
        res = ir_metrics.analyze_static_never_text(sk_code)
        self.assertEqual(res["no_return_annotations"], 1)
        self.assertEqual(res["unbound_generic_diverging"], 2)
        self.assertEqual(res["never_return_functions"], 1)
        self.assertEqual(res["never_statements"], 1)


if __name__ == "__main__":
    unittest.main()
