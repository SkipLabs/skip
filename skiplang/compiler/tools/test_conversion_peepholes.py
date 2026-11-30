"""Verify conversion peephole optimizations in Skip's emitted LLVM IR (-O0)."""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


def extract_function_body(ir: str, symbol: str) -> str:
    pattern = re.compile(
        rf"^define [^\n]*@{re.escape(symbol)}\b[^\n]*\{{(.*?)^\}}",
        re.MULTILINE | re.DOTALL,
    )
    match = pattern.search(ir)
    if not match:
        raise AssertionError(f"Function @{symbol} not found in emitted LLVM IR")
    return match.group(1)


def body_instructions(body: str) -> list[str]:
    lines = []
    for raw in body.splitlines():
        line = raw.strip()
        if not line or line.endswith(":"):
            continue
        # Strip debug metadata suffix for readable assertions.
        line = re.sub(r", !dbg !\d+$", "", line)
        lines.append(line)
    return lines


@unittest.skipUnless(
    os.environ.get("SKC_EMISSION_TEST_COMPILER"),
    "Set SKC_EMISSION_TEST_COMPILER to a matching wrapper",
)
class ConversionPeepholeTests(unittest.TestCase):
    def test_conversion_peepholes_fire_before_llvm_opt(self):
        source = """\
@export("conv_i128_from_int_to_int")
fun conv_i128_from_int_to_int(x: Int): Int {
  Int128::fromInt(x).toInt()
}

@export("conv_i128_from_int_hi")
fun conv_i128_from_int_hi(x: Int): Int {
  Int128::fromInt(x).hi()
}

@export("conv_i128_from_u64_to_u64")
fun conv_i128_from_u64_to_u64(u: UInt64): UInt64 {
  Int128::fromUInt64(u).toUInt64()
}

@export("conv_i128_from_u64_hi")
fun conv_i128_from_u64_hi(u: UInt64): Int {
  Int128::fromUInt64(u).hi()
}

@export("conv_i128_from_halves_lo")
fun conv_i128_from_halves_lo(lo: UInt64, hi: Int): UInt64 {
  Int128::fromHalves(lo, hi).lo()
}

@export("conv_i128_from_halves_hi")
fun conv_i128_from_halves_hi(lo: UInt64, hi: Int): Int {
  Int128::fromHalves(lo, hi).hi()
}

@export("conv_u128_from_halves_lo")
fun conv_u128_from_halves_lo(lo: UInt64, hi: UInt64): UInt64 {
  UInt128::fromHalves(lo, hi).lo()
}

@export("conv_u128_from_halves_hi")
fun conv_u128_from_halves_hi(lo: UInt64, hi: UInt64): UInt64 {
  UInt128::fromHalves(lo, hi).hi()
}

@export("conv_u8_to_int")
fun conv_u8_to_int(u: UInt8): Int {
  u.toInt()
}

@export("conv_u16_to_int")
fun conv_u16_to_int(u: UInt16): Int {
  u.toInt()
}

@export("conv_u32_to_int")
fun conv_u32_to_int(u: UInt32): Int {
  u.toInt()
}

@export("conv_i8_round_trip_create")
fun conv_i8_round_trip_create(x: Int8): Int8 {
  Int8::create(x.toInt())
}

@export("conv_u8_round_trip_create")
fun conv_u8_round_trip_create(u: UInt8): UInt8 {
  UInt8::create(u.toInt())
}

@export("conv_u32_round_trip_create")
fun conv_u32_round_trip_create(u: UInt32): UInt32 {
  UInt32::create(u.toInt())
}

@export("conv_u32_to_u64_create")
fun conv_u32_to_u64_create(u: UInt32): UInt64 {
  UInt64::create(u.toInt())
}

@export("conv_i32_to_i8_trunc")
fun conv_i32_to_i8_trunc(x: Int32): Int8 {
  Int8::truncate(x.toInt())
}

@export("conv_i128_from_u8_via_int")
fun conv_i128_from_u8_via_int(u: UInt8): Int128 {
  Int128::fromInt(u.toInt())
}

@export("conv_i128_from_i16_to_int")
fun conv_i128_from_i16_to_int(x: Int16): Int {
  Int128::fromInt(x.toInt()).toInt()
}

@export("conv_u8_ushr8")
fun conv_u8_ushr8(u: UInt8): Int {
  u.toInt().ushr(8)
}

@export("conv_u8_and_mask")
fun conv_u8_and_mask(u: UInt8): Int {
  u.toInt().and(0xFF)
}

@export("conv_u8_range_checks")
fun conv_u8_range_checks(u: UInt8): Bool {
  n = u.toInt();
  !(n < 0) && n >= 0 && n <= 255 && n.ule(255) && n != -1 && n != 256
}

fun main(): void {
  void
}
"""
        with tempfile.TemporaryDirectory(prefix="skip-conv-peepholes-") as tmp:
            root = Path(tmp)
            src = root / "conv.sk"
            ir_path = root / "conv.ll"
            src.write_text(source)
            result = subprocess.run(
                [
                    os.environ["SKC_EMISSION_TEST_COMPILER"],
                    "--verify",
                    "-O",
                    "0",
                    "--emit",
                    "llvm-ir",
                    "--export-function-as",
                    "main=skip_main",
                    str(src),
                    "-o",
                    str(ir_path),
                ],
                text=True,
                capture_output=True,
                timeout=180,
            )
            self.assertEqual(result.returncode, 0, result.stderr[-12000:])
            ir = ir_path.read_text()

            # Pure identity round-trips: single `ret` with no extend/trunc/throw.
            for sym in (
                "conv_i128_from_int_to_int",
                "conv_i128_from_u64_to_u64",
                "conv_i128_from_halves_lo",
                "conv_i128_from_halves_hi",
                "conv_u128_from_halves_lo",
                "conv_u128_from_halves_hi",
                "conv_i8_round_trip_create",
                "conv_u8_round_trip_create",
                "conv_u32_round_trip_create",
            ):
                instrs = body_instructions(extract_function_body(ir, sym))
                self.assertEqual(
                    len(instrs),
                    1,
                    f"{sym} should collapse to a single ret, got: {instrs}",
                )
                self.assertTrue(instrs[0].startswith("ret "), instrs)

            # Constant-folded results: single `ret <type> <const>`.
            self.assertEqual(
                body_instructions(
                    extract_function_body(ir, "conv_i128_from_u64_hi")
                ),
                ["ret i64 0"],
            )
            self.assertEqual(
                body_instructions(extract_function_body(ir, "conv_u8_ushr8")),
                ["ret i64 0"],
            )
            self.assertEqual(
                body_instructions(
                    extract_function_body(ir, "conv_u8_range_checks")
                ),
                ["ret i1 1"],
            )

            # Single-instruction conversions (no redundant sext/and/throw/intermediate).
            for sym, expected_op in (
                ("conv_i128_from_int_hi", "ashr i64 "),
                ("conv_u8_to_int", "zext i8 "),
                ("conv_u16_to_int", "zext i16 "),
                ("conv_u32_to_int", "zext i32 "),
                ("conv_u32_to_u64_create", "zext i32 "),
                ("conv_i32_to_i8_trunc", "trunc i32 "),
                ("conv_i128_from_u8_via_int", "zext i8 "),
                ("conv_i128_from_i16_to_int", "sext i16 "),
                ("conv_u8_and_mask", "zext i8 "),
            ):
                instrs = body_instructions(extract_function_body(ir, sym))
                self.assertEqual(
                    len(instrs),
                    2,
                    f"{sym} should be 1 op + ret, got: {instrs}",
                )
                self.assertIn(expected_op, instrs[0], instrs)
                self.assertTrue(instrs[1].startswith("ret "), instrs)


if __name__ == "__main__":
    unittest.main()
