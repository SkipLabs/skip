"""Verify wasm32 object allocation sizes cover vtable + 64-bit padded fields.

On 32-bit targets (vtableByteSize = 4), lowerObject and With must allocate
vtableByteSize + roundUp(numFieldBits, 64) / 8 bytes (matching vtable.sk's
m_userByteSize and the 64-bit gap-zeroing loop), not
roundUp(vtableByteSize * 8 + numFieldBits, 64) / 8. Under-allocating by 4 bytes
causes the gap-zeroing `store i64 0` to write 4 bytes past the allocation, which
overlaps coalesced allocations and causes LLVM DSE to delete the vtable store
when `allocsize(0)` is present on SKIP_Obstack_alloc.
"""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
PRELUDE_DIR = REPO_ROOT / "skiplang" / "prelude"
OPT_BIN = shutil.which("opt-20") or shutil.which("opt")

ALLOC_RE = re.compile(
    r"(%[\w.]+)\s*=\s*(?:tail\s+)?call\s+[^@]*@SKIP_Obstack_c?alloc\("
    r"(?:i32|i64)\s+(\d+)\)"
)
GEP_RE = re.compile(
    r"(%[\w.]+)\s*=\s*getelementptr(?:\s+inbounds)?\s+i8,\s*ptr\s+(%[\w.]+),"
    r"\s*(?:i32|i64)\s+(-?\d+)"
)
BITCAST_RE = re.compile(r"(%[\w.]+)\s*=\s*bitcast\s+ptr\s+(%[\w.]+)\s+to\s+ptr")
STORE_RE = re.compile(
    r"store\s+(?:volatile\s+)?(i\d+|ptr|double|float)\s+[^,]+,\s*ptr\s+(%[\w.]+)"
)
LOAD_RE = re.compile(
    r"=\s*load\s+(?:volatile\s+)?(i\d+|ptr|double|float),\s*ptr\s+(%[\w.]+)"
)


def _type_bytes(llvm_type, ptr_bytes):
    if llvm_type == "ptr":
        return ptr_bytes
    if llvm_type == "double":
        return 8
    if llvm_type == "float":
        return 4
    if llvm_type.startswith("i"):
        return (int(llvm_type[1:]) + 7) // 8
    return ptr_bytes


def _find_oob_alloc_accesses(ll_text, ptr_bytes=4):
    """Return any out-of-bounds loads/stores against constant-size obstack allocs."""
    oob = []
    for func in ll_text.split("\ndefine ")[1:]:
        fname = func.split("(", 1)[0].split()[-1]
        allocs = {}
        for line in func.splitlines():
            m = ALLOC_RE.search(line)
            if m:
                allocs[m.group(1)] = (0, int(m.group(2)))
                continue
            m = GEP_RE.search(line)
            if m and m.group(2) in allocs:
                off, size = allocs[m.group(2)]
                allocs[m.group(1)] = (off + int(m.group(3)), size)
                continue
            m = BITCAST_RE.search(line)
            if m and m.group(2) in allocs:
                allocs[m.group(1)] = allocs[m.group(2)]
                continue
            for kind, regex in (("store", STORE_RE), ("load", LOAD_RE)):
                m = regex.search(line)
                if m and m.group(2) in allocs:
                    off, size = allocs[m.group(2)]
                    width = _type_bytes(m.group(1), ptr_bytes)
                    if off < 0 or off + width > size:
                        oob.append((fname, kind, m.group(1), off, width, size))
    return oob


def _extract_function(ll_text, symbol_substring):
    for func in ll_text.split("\ndefine ")[1:]:
        header = func.splitlines()[0]
        if symbol_substring in header:
            body, _, _ = func.partition("\n}\n")
            return "define " + body + "\n}\n"
    return None


@unittest.skipUnless(
    os.environ.get("SKC_EMISSION_TEST_COMPILER"),
    "Set SKC_EMISSION_TEST_COMPILER to a matching wrapper",
)
class Wasm32ObjectAllocTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="skip-wasm32-alloc-")
        cls.root = Path(cls._tmpdir.name)
        cls.std_sklib = cls.root / "libstd-wasm32.sklib"
        prelude_sources = sorted(
            str(p) for p in (PRELUDE_DIR / "src").rglob("*.sk")
        )
        env = dict(
            os.environ,
            SKC_PREAMBLE=str(PRELUDE_DIR / "preamble" / "preamble32.ll"),
        )
        result = subprocess.run(
            [
                os.environ["SKC_EMISSION_TEST_COMPILER"],
                "--no-std",
                "--target=wasm32-unknown-unknown",
                "--emit=sklib",
                "--sklib-name=std",
                "--one-shot",
                *prelude_sources,
                "-o",
                str(cls.std_sklib),
            ],
            text=True,
            capture_output=True,
            env=env,
            timeout=180,
        )
        if result.returncode != 0:
            cls._tmpdir.cleanup()
            raise AssertionError(
                f"Failed to build wasm32 std sklib:\n{result.stderr[-8000:]}"
            )

    @classmethod
    def tearDownClass(cls):
        cls._tmpdir.cleanup()

    def test_wasm32_object_sizes_and_allocsize_soundness(self):
        source = self.root / "alloc_sizes.sk"
        ll_path = self.root / "alloc_sizes.ll"
        source.write_text("""base class AllocCell {
  fun read(): Int;
}
class CellEmpty() extends AllocCell {
  fun read(): Int { 0 }
}
class CellI32(x: Int32) extends AllocCell {
  fun read(): Int { this.x.toInt() }
}
class TripleI32(a: Int32, b: Int32, c: Int32) extends AllocCell {
  fun read(): Int { this.a.toInt() + this.b.toInt() + this.c.toInt() }
}

@no_inline
fun makeCellEmpty(): AllocCell { CellEmpty() }

@no_inline
fun makeCellI32(x: Int32): AllocCell { CellI32(x) }

@no_inline
fun makeTripleI32(a: Int32, b: Int32, c: Int32): TripleI32 {
  TripleI32(a, b, c)
}

@no_inline
fun makeTwoCellI32(a: Int32, b: Int32): (AllocCell, AllocCell) {
  (CellI32(a), CellI32(b))
}

@no_inline
fun cloneTripleI32(t: TripleI32, d: Int32): TripleI32 {
  t with {a => d}
}

untracked fun main(): void {
  e = makeCellEmpty();
  b = makeCellI32(Int32::truncate(1));
  t = makeTripleI32(Int32::truncate(2), Int32::truncate(3), Int32::truncate(4));
  t2 = cloneTripleI32(t, Int32::truncate(5));
  (p, q) = makeTwoCellI32(Int32::truncate(6), Int32::truncate(7));
  print_raw((e.read() + b.read() + t2.read() + p.read() + q.read()).toString())
}
""")

        result = subprocess.run(
            [
                os.environ["SKC_EMISSION_TEST_COMPILER"],
                "--target=wasm32-unknown-unknown",
                "-l",
                f"std={self.std_sklib}",
                "--emit=llvm-ir",
                "--one-shot",
                "--no-inline",
                "--no-ipa",
                "-O0",
                "--export-function-as",
                "main=skip_main",
                str(source),
                "-o",
                str(ll_path),
            ],
            text=True,
            capture_output=True,
            timeout=180,
        )
        self.assertEqual(result.returncode, 0, result.stderr[-8000:])
        ll_text = ll_path.read_text()

        # 1. Exact allocation sizes on wasm32 (vtable = 4 bytes + 8-byte padded fields).
        fn_cell_i32 = _extract_function(ll_text, "@sk.makeCellI32")
        self.assertIsNotNone(fn_cell_i32)
        self.assertIn("@SKIP_Obstack_alloc(i32 12)", fn_cell_i32)

        fn_triple = _extract_function(ll_text, "@sk.makeTripleI32")
        self.assertIsNotNone(fn_triple)
        self.assertIn("@SKIP_Obstack_alloc(i32 20)", fn_triple)

        # Two coalesced 12-byte objects round to 16 bytes each (32-byte chunk,
        # second object at offset 16 so object 1's [4, 12) does not overlap it).
        fn_two = _extract_function(ll_text, "@sk.makeTwoCellI32")
        self.assertIsNotNone(fn_two)
        self.assertIn("@SKIP_Obstack_alloc(i32 32)", fn_two)
        self.assertIn("getelementptr inbounds i8, ptr %", fn_two)
        self.assertRegex(
            fn_two, r"getelementptr inbounds i8, ptr %[\w.]+, i64 16\b"
        )

        # With shallow-clone size matches lowerObject (20 bytes, not 16).
        fn_clone = _extract_function(ll_text, "@sk.cloneTripleI32")
        self.assertIsNotNone(fn_clone)
        self.assertIn("@SKIP_Obstack_shallowClone(i32 20,", fn_clone)

        # 2. Zero out-of-bounds accesses across the entire emitted wasm32 module.
        oob = _find_oob_alloc_accesses(ll_text, ptr_bytes=4)
        self.assertEqual(oob, [], f"Out-of-bounds obstack accesses: {oob[:10]}")

        # 3. With allocsize(0) on SKIP_Obstack_alloc, LLVM -O2 DSE must preserve
        # the vtable store (previously deleted as UB from the OOB i64 zero store).
        if OPT_BIN:
            patched_ll = self.root / "alloc_sizes_allocsize.ll"
            patched_text = re.sub(
                r"(declare [^\n]*@SKIP_Obstack_alloc\(i32\))([^\n]*)",
                lambda m: (
                    m.group(0)
                    if "allocsize(" in m.group(0)
                    else f"{m.group(1)} allocsize(0){m.group(2)}"
                ),
                ll_text,
                count=1,
            )
            patched_ll.write_text(patched_text)
            opt_res = subprocess.run(
                [OPT_BIN, "-O2", "-S", str(patched_ll)],
                text=True,
                capture_output=True,
                timeout=120,
            )
            self.assertEqual(opt_res.returncode, 0, opt_res.stderr[-4000:])
            for sym in ("@sk.makeCellI32", "@sk.makeTripleI32"):
                opt_fn = _extract_function(opt_res.stdout, sym)
                self.assertIsNotNone(opt_fn, f"Missing {sym} after opt -O2")
                self.assertIn(
                    "@.allVTables",
                    opt_fn,
                    f"LLVM -O2 deleted vtable store in {sym}:\n{opt_fn}",
                )


if __name__ == "__main__":
    unittest.main()
