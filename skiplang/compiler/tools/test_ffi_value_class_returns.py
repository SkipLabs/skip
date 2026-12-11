"""IR invariants and native runtime execution for multi-value `value class` FFI returns."""

import concurrent.futures
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


def find_llvm_tool(name):
    env_bin = os.environ.get("LLVM_BIN")
    if env_bin:
        candidate = Path(env_bin) / name
        if candidate.exists():
            return str(candidate)
    for directory in ("/usr/lib/llvm-20/bin", "/opt/homebrew/opt/llvm@20/bin"):
        candidate = Path(directory) / name
        if candidate.exists():
            return str(candidate)
    found = shutil.which(name)
    if found:
        return found
    raise RuntimeError(f"Required LLVM tool not found: {name}")


def extract_function_ir(ir_text, symbol):
    pattern = re.compile(
        rf'^define\b[^\n]*@"?{re.escape(symbol)}"?\([^\n]*\n.*?\n\}}',
        re.MULTILINE | re.DOTALL,
    )
    match = pattern.search(ir_text)
    return match.group(0) if match else None


C_HELPER = r"""
#include <stdint.h>

typedef struct {
  int64_t a;
  void* b;
} CPair;

extern CPair sk_export_pair(int64_t a, void* label);
extern void* sk_alloc_payload(int64_t id, void* label);

CPair c_make_pair(int64_t a, void* label) {
  // Call back into Skip to allocate (may trigger GC under --gc).
  void* p = sk_alloc_payload(a + 100, label);
  CPair r;
  r.a = a * 3;
  r.b = p;
  return r;
}

CPair c_call_sk_pair(int64_t a, void* label) {
  return sk_export_pair(a, label);
}
"""


LL_HELPER = r"""
declare { i8, ptr, ptr } @sk_export_step(i8 zeroext, i64, ptr)
declare { i8, ptr, ptr } @sk_export_step_passthrough(i8 zeroext, ptr, ptr)
declare { i8, ptr, ptr } @sk_gc_export_step(i8 zeroext, i64, ptr)
declare { i8, ptr, ptr } @sk_gc_export_aliased(i8 zeroext, i64, ptr)
declare { i8, ptr, ptr } @sk_gc_export_dag(i64)
declare { i8, ptr, ptr } @sk_gc_export_opt_pair(i1 zeroext, i8 zeroext, i64)
declare { ptr, ptr } @sk_gc_export_str_pair(i64)
declare { i8, ptr, ptr } @sk_gc_export_mut_aliased(i64)
declare { i1, i8, i16 } @sk_export_flags(i1 zeroext, i8 zeroext, i16 zeroext)
declare { i64, ptr, i8 } @sk_export_nested(i64, ptr, i8 zeroext)
declare zeroext i8 @sk_export_one_byte(i8 zeroext)
declare void @sk_export_empty()
declare void @sk_throw_msg(ptr)
declare void @sk_force_gc()

define { i8, ptr, ptr } @ll_make_step(i8 zeroext %tag, ptr %v, ptr %s) uwtable {
  %is_throw = icmp eq i8 %tag, 99
  br i1 %is_throw, label %do_throw, label %ok
do_throw:
  call void @sk_throw_msg(ptr %v)
  unreachable
ok:
  ; Trigger GC while %v and %s are live across the call.
  call void @sk_force_gc()
  %t1 = add i8 %tag, 1
  %r0 = insertvalue { i8, ptr, ptr } undef, i8 %t1, 0
  %r1 = insertvalue { i8, ptr, ptr } %r0, ptr %v, 1
  %r2 = insertvalue { i8, ptr, ptr } %r1, ptr %s, 2
  ret { i8, ptr, ptr } %r2
}

define { i8, ptr, ptr } @ll_roundtrip_step(i8 zeroext %tag, ptr %v, ptr %s) uwtable {
  %r = call { i8, ptr, ptr } @sk_export_step_passthrough(i8 zeroext %tag, ptr %s, ptr %v)
  ret { i8, ptr, ptr } %r
}

define { i1, i8, i16 } @ll_make_flags(i1 zeroext %f, i8 zeroext %b, i16 zeroext %s) uwtable {
  %r = call { i1, i8, i16 } @sk_export_flags(i1 zeroext %f, i8 zeroext %b, i16 zeroext %s)
  ret { i1, i8, i16 } %r
}

define { i64, ptr, i8 } @ll_call_sk_nested(i64 %a, ptr %label, i8 zeroext %e) uwtable {
  %r = call { i64, ptr, i8 } @sk_export_nested(i64 %a, ptr %label, i8 zeroext %e)
  ret { i64, ptr, i8 } %r
}

define zeroext i8 @ll_call_sk_one_byte(i8 zeroext %b) uwtable {
  %r = call zeroext i8 @sk_export_one_byte(i8 zeroext %b)
  ret i8 %r
}

define void @ll_call_sk_empty() uwtable {
  call void @sk_export_empty()
  ret void
}

define { i8, ptr, ptr } @ll_call_sk_export_step(i8 zeroext %tag, i64 %id, ptr %label) uwtable {
  %r = call { i8, ptr, ptr } @sk_export_step(i8 zeroext %tag, i64 %id, ptr %label)
  ret { i8, ptr, ptr } %r
}

define { i8, ptr, ptr } @ll_call_sk_gc_export_step(i8 zeroext %tag, i64 %id, ptr %label) uwtable {
  %r = call { i8, ptr, ptr } @sk_gc_export_step(i8 zeroext %tag, i64 %id, ptr %label)
  ret { i8, ptr, ptr } %r
}

define { i8, ptr, ptr } @ll_call_sk_gc_export_aliased(i8 zeroext %tag, i64 %id, ptr %label) uwtable {
  %r = call { i8, ptr, ptr } @sk_gc_export_aliased(i8 zeroext %tag, i64 %id, ptr %label)
  ret { i8, ptr, ptr } %r
}

define { i8, ptr, ptr } @ll_call_sk_gc_export_dag(i64 %iter) uwtable {
  %r = call { i8, ptr, ptr } @sk_gc_export_dag(i64 %iter)
  ret { i8, ptr, ptr } %r
}

define { i8, ptr, ptr } @ll_call_sk_gc_export_opt_pair(i1 zeroext %useNone, i8 zeroext %tag, i64 %id) uwtable {
  %r = call { i8, ptr, ptr } @sk_gc_export_opt_pair(i1 zeroext %useNone, i8 zeroext %tag, i64 %id)
  ret { i8, ptr, ptr } %r
}

define { ptr, ptr } @ll_call_sk_gc_export_str_pair(i64 %k) uwtable {
  %r = call { ptr, ptr } @sk_gc_export_str_pair(i64 %k)
  ret { ptr, ptr } %r
}

define { i8, ptr, ptr } @ll_call_sk_gc_export_mut_aliased(i64 %k) uwtable {
  %r = call { i8, ptr, ptr } @sk_gc_export_mut_aliased(i64 %k)
  ret { i8, ptr, ptr } %r
}
"""


SKIP_SOURCE = r"""
class Payload(id: Int, label: String, child: ?Payload = None())
mutable class MutBox(mutable n: Int, label: String)
class Boom(msg: String) extends Exception {
  fun getMessage(): String { this.msg }
}

value class Empty()
value class OneByte(b: Int8)
value class Pair(a: Int, b: Payload)
value class StepResult(tag: Int8, value: Payload, state: Payload)
value class StrPair(shortStr: String, longStr: String)
value class SmallFlags(flag: Bool, b: Int8, s: Int16)
value class OptPair(tag: Int8, opt: ?Payload, p: Payload)
value class Nested(inner: Pair, extra: Int8)

@cpp_extern("c_make_pair")
@may_alloc
native fun cMakePair(a: Int, label: String): Pair;

@cpp_extern("c_call_sk_pair")
@may_alloc
native fun cCallSkPair(a: Int, label: String): Pair;

@cpp_extern("ll_make_step")
@may_alloc
native fun llMakeStep(tag: Int8, v: Payload, s: Payload): StepResult;

@cpp_extern("ll_roundtrip_step")
@no_alloc
@no_throw
native fun llRoundtripStep(r: StepResult): StepResult;

@cpp_extern("ll_make_flags")
@no_alloc
@no_throw
native fun llMakeFlags(f: Bool, b: Int8, s: Int16): SmallFlags;

@cpp_extern("ll_call_sk_nested")
@may_alloc
native fun llCallSkNested(a: Int, label: String, e: Int8): Nested;

@cpp_extern("ll_call_sk_one_byte")
@no_alloc
@no_throw
native fun llCallSkOneByte(b: Int8): OneByte;

@cpp_extern("ll_call_sk_empty")
@no_alloc
@no_throw
native fun llCallSkEmpty(): Empty;

@cpp_extern("ll_call_sk_export_step")
@may_alloc
native fun llCallSkExportStep(tag: Int8, id: Int, label: String): StepResult;

@cpp_extern("ll_call_sk_gc_export_step")
@may_alloc
native fun llCallSkGcExportStep(tag: Int8, id: Int, label: String): StepResult;

@cpp_extern("ll_call_sk_gc_export_aliased")
@may_alloc
native fun llCallSkGcExportAliased(
  tag: Int8,
  id: Int,
  label: String,
): StepResult;

@cpp_extern("ll_call_sk_gc_export_dag")
@may_alloc
native fun llCallSkGcExportDag(iter: Int): StepResult;

@cpp_extern("ll_call_sk_gc_export_opt_pair")
@may_alloc
native fun llCallSkGcExportOptPair(
  useNone: Bool,
  tag: Int8,
  id: Int,
): OptPair;

@cpp_extern("ll_call_sk_gc_export_str_pair")
@may_alloc
native fun llCallSkGcExportStrPair(k: Int): StrPair;

@cpp_extern("ll_call_sk_gc_export_mut_aliased")
@may_alloc
native fun llCallSkGcExportMutAliased(
  k: Int,
): (Int8, mutable MutBox, mutable MutBox);

@cpp_export("sk_alloc_payload")
fun skAllocPayload(id: Int, label: String): Payload {
  Payload(id, label + "_alloc")
}

@cpp_export("sk_throw_msg")
fun skThrowMsg(p: Payload): void {
  throw Boom("boom:" + p.label)
}

@cpp_export("sk_force_gc")
fun skForceGc(): void {
  junk = mutable Vector<String>[];
  for (i in Range(0, 4000)) {
    junk.push("gc_" + i.toString())
  };
  localGC();
  void
}

@cpp_export("sk_export_empty")
fun skExportEmpty(_e: Empty): Empty {
  Empty()
}

@cpp_export("sk_export_one_byte")
fun skExportOneByte(b: Int8): OneByte {
  OneByte(b)
}

@cpp_export("sk_export_pair")
fun skExportPair(a: Int, label: String): Pair {
  Pair(a + 1, Payload(a * 2, label + "_sk"))
}

@cpp_export("sk_export_pair_passthrough")
fun skExportPairPassthrough(a: Int, b: Payload): Pair {
  Pair(a, b)
}

@cpp_export("sk_export_step")
fun skExportStep(tag: Int8, id: Int, label: String): StepResult {
  StepResult(tag, Payload(id, label + "_v"), Payload(id + 1, label + "_s"))
}

@cpp_export("sk_export_step_passthrough")
fun skExportStepPassthrough(
  tag: Int8,
  value: Payload,
  state: Payload,
): StepResult {
  StepResult(tag, value, state)
}

@cpp_export("sk_export_flags")
fun skExportFlags(flag: Bool, b: Int8, s: Int16): SmallFlags {
  SmallFlags(flag, b, s)
}

@cpp_export("sk_export_nested")
fun skExportNested(a: Int, label: String, e: Int8): Nested {
  Nested(Pair(a, Payload(a, label + "_nest")), e)
}

@gc
@cpp_export("sk_gc_export_step")
fun skGcExportStep(tag: Int8, id: Int, label: String): StepResult {
  scratch = mutable Vector<String>[];
  for (i in Range(0, 15000)) {
    scratch.push("junk_" + i.toString())
  };
  v = Payload(id, label + "_" + scratch.size().toString());
  s = Payload(id + 10, label + "_state");
  StepResult(tag, v, s)
}

@gc
@cpp_export("sk_gc_export_aliased")
fun skGcExportAliased(tag: Int8, id: Int, label: String): StepResult {
  scratch = mutable Vector<String>[];
  for (i in Range(0, 15000)) {
    scratch.push("alias_" + i.toString())
  };
  shared = Payload(id, label + "_shared_" + scratch.size().toString());
  StepResult(tag, shared, shared)
}

@gc
@cpp_export("sk_gc_export_dag")
fun skGcExportDag(iter: Int): StepResult {
  scratch = mutable Vector<String>[];
  for (i in Range(0, 50000)) {
    scratch.push("dag_" + i.toString())
  };
  leaf = Payload(iter, "leaf_" + scratch.size().toString());
  v = Payload(iter + 1, "v_" + iter.toString(), Some(leaf));
  s = Payload(iter + 2, "s_" + iter.toString(), Some(leaf));
  StepResult(Int8::truncate(iter % 127), v, s)
}

@gc
@cpp_export("sk_gc_export_opt_pair")
fun skGcExportOptPair(useNone: Bool, tag: Int8, id: Int): OptPair {
  scratch = mutable Vector<String>[];
  for (i in Range(0, 15000)) {
    scratch.push("opt_" + i.toString())
  };
  p = Payload(id, "ok_" + scratch.size().toString());
  opt: ?Payload = if (useNone) None() else Some(Payload(id + 1, "some"));
  OptPair(tag, opt, p)
}

@gc
@cpp_export("sk_gc_export_str_pair")
fun skGcExportStrPair(k: Int): StrPair {
  scratch = mutable Vector<String>[];
  for (i in Range(0, 15000)) {
    scratch.push("str_" + i.toString())
  };
  StrPair(
    "s" + (k % 10).toString(),
    "long_evacuated_string_" + k.toString() + "_" + scratch.size().toString(),
  )
}

@gc
@cpp_export("sk_gc_export_mut_aliased")
fun skGcExportMutAliased(k: Int): (Int8, mutable MutBox, mutable MutBox) {
  scratch = mutable Vector<String>[];
  for (i in Range(0, 15000)) {
    scratch.push("mut_" + i.toString())
  };
  box = mutable MutBox(k, "mut_" + scratch.size().toString());
  (Int8::truncate(k), box, box)
}

@no_inline
fun alwaysThrowStep(): StepResult {
  throw Boom("always_throw_step")
}

@gc
@cpp_export("sk_gc_noreturn_step")
fun skGcNoreturnStep(): StepResult {
  r = alwaysThrowStep();
  StepResult(r.tag, r.value, r.state)
}

@gc
fun gcCallsExtern(shouldThrow: Bool): StepResult {
  r = llMakeStep(
    if (shouldThrow) Int8::truncate(99) else Int8::truncate(4),
    Payload(11, "in_gc_v"),
    Payload(12, "in_gc_s"),
  );
  scratch = mutable Vector<String>[];
  for (i in Range(0, 15000)) {
    scratch.push("post_" + i.toString())
  };
  StepResult(
    r.tag,
    Payload(r.value.id, r.value.label + "_" + scratch.size().toString()),
    r.state,
  )
}

fun main(): void {
  _ = llCallSkEmpty();
  ob = llCallSkOneByte(Int8::truncate(-42));
  p1 = cMakePair(7, "hi");
  skForceGc();
  p2 = cCallSkPair(10, "yo");
  skForceGc();
  r1 = llRoundtripStep(
    llMakeStep(Int8::truncate(3), Payload(1, "v1"), Payload(2, "s1")),
  );
  skForceGc();
  f1 = llMakeFlags(true, Int8::truncate(-5), Int16::truncate(-300));
  f2 = llMakeFlags(false, Int8::truncate(127), Int16::truncate(32000));
  n1 = llCallSkNested(99, "ns", Int8::truncate(-7));
  skForceGc();
  r2 = llCallSkExportStep(Int8::truncate(8), 50, "exp");
  skForceGc();
  r3 = llCallSkGcExportStep(Int8::truncate(9), 60, "gcexp");
  skForceGc();
  r4 = llCallSkGcExportAliased(Int8::truncate(10), 70, "ali");
  skForceGc();
  o1 = llCallSkGcExportOptPair(true, Int8::truncate(11), 80);
  o2 = llCallSkGcExportOptPair(false, Int8::truncate(12), 81);
  skForceGc();
  sp = llCallSkGcExportStrPair(7);
  skForceGc();
  (mtag, ma, mb) = llCallSkGcExportMutAliased(13);
  skForceGc();
  ma.!n = 913;
  r5 = gcCallsExtern(false);
  skForceGc();
  caught = try {
    _ = gcCallsExtern(true);
    "no-throw"
  } catch {
  | e -> e.getMessage()
  };
  caughtNoreturn = try {
    _ = skGcNoreturnStep();
    "no-throw"
  } catch {
  | e -> e.getMessage()
  };
  localGC();
  before = SKStore.obstackAllocatedBytes();
  lastDag = "";
  for (i in Range(0, 10)) {
    d = llCallSkGcExportDag(i);
    !lastDag =
      `${d.tag}:${d.value.label}:${d.value.child.fromSome().label}|` +
      `${d.state.label}:${d.state.child.fromSome().label}`
  };
  after = SKStore.obstackAllocatedBytes();
  dagBounded = after < before + 12 * 1024 * 1024;
  o1s = o1.opt match {
  | None() -> "none"
  | Some(x) -> x.label
  };
  o2s = o2.opt match {
  | None() -> "none"
  | Some(x) -> x.label
  };
  print_raw(
    `${ob.b}\n` +
      `${p1.a}:${p1.b.id}:${p1.b.label}\n` +
      `${p2.a}:${p2.b.id}:${p2.b.label}\n` +
      `${r1.tag}:${r1.value.id}:${r1.value.label}:${r1.state.id}:${r1.state.label}\n` +
      `${f1.flag}:${f1.b}:${f1.s}|${f2.flag}:${f2.b}:${f2.s}\n` +
      `${n1.inner.a}:${n1.inner.b.label}:${n1.extra}\n` +
      `${r2.tag}:${r2.value.id}:${r2.value.label}:${r2.state.id}:${r2.state.label}\n` +
      `${r3.tag}:${r3.value.id}:${r3.value.label}:${r3.state.id}:${r3.state.label}\n` +
      `${r4.tag}:${r4.value.id}:${r4.value.label}:${r4.state.id}:${r4.state.label}\n` +
      `${o1.tag}:${o1s}:${o1.p.label}|${o2.tag}:${o2s}:${o2.p.label}\n` +
      `${sp.shortStr}:${sp.longStr}\n` +
      `${mtag}:${mb.n}:${mb.label}\n` +
      `${r5.tag}:${r5.value.id}:${r5.value.label}:${r5.state.id}:${r5.state.label}\n` +
      `${caught}|${caughtNoreturn}\n` +
      `${lastDag}|bounded=${dagBounded}\n`,
  )
}
"""

EXPECTED_OUTPUT_PREFIX = (
    "-42\n"
    "21:107:hi_alloc\n"
    "11:20:yo_sk\n"
    "4:2:s1:1:v1\n"
    "true:-5:-300|false:127:32000\n"
    "99:ns_nest:-7\n"
    "8:50:exp_v:51:exp_s\n"
    "9:60:gcexp_15000:70:gcexp_state\n"
    "10:70:ali_shared_15000:70:ali_shared_15000\n"
    "11:none:ok_15000|12:some:ok_15000\n"
    "s7:long_evacuated_string_7_15000\n"
    "13:913:mut_15000\n"
    "5:11:in_gc_v_15000:12:in_gc_s\n"
    "boom:in_gc_v|always_throw_step\n"
    "9:v_9:leaf_50000|s_9:leaf_50000|"
)


@unittest.skipUnless(
    os.environ.get("SKC_FUNCTION_TEST_COMPILER"), "Needs skc wrapper"
)
class FfiValueClassReturnTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="skip-ffi-valclass-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / "main.sk"
        self.source.write_text(SKIP_SOURCE)

    def run_skc(self, *args):
        result = subprocess.run(
            [os.environ["SKC_FUNCTION_TEST_COMPILER"], *args],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.assertEqual(
            result.returncode,
            0,
            f"skc {' '.join(args)} failed:\n{result.stdout}\n{result.stderr}",
        )
        return result

    def build_helper_archive(self):
        clang = find_llvm_tool("clang")
        llvm_ar = find_llvm_tool("llvm-ar")
        c_file = self.root / "helper.c"
        ll_file = self.root / "helper.ll"
        c_obj = self.root / "helper_c.o"
        ll_obj = self.root / "helper_ll.o"
        archive = self.root / "libhelper.a"
        c_file.write_text(C_HELPER)
        ll_file.write_text(LL_HELPER)
        for cmd in (
            [clang, "-O2", "-c", str(c_file), "-o", str(c_obj)],
            [clang, "-O2", "-c", str(ll_file), "-o", str(ll_obj)],
            [llvm_ar, "rcs", str(archive), str(c_obj), str(ll_obj)],
        ):
            res = subprocess.run(
                cmd,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                res.returncode,
                0,
                f"{' '.join(cmd)} failed:\n{res.stdout}\n{res.stderr}",
            )
        return archive

    def assert_ir_valid(self, ll_path):
        opt = find_llvm_tool("opt")
        res = subprocess.run(
            [opt, "-passes=verify", "-disable-output", str(ll_path)],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.assertEqual(
            res.returncode,
            0,
            f"opt verify failed on {ll_path}:\n{res.stdout}\n{res.stderr}",
        )

    def test_ir_invariants_reactive_gc_and_dwarf(self):
        ll_path = self.root / "out_gc.ll"
        self.run_skc(
            "--emit=llvm-ir",
            "-g",
            "--export-function-as",
            "main=skip_main",
            "-O0",
            "-o",
            str(ll_path),
            str(self.source),
        )
        self.assert_ir_valid(ll_path)
        ir = ll_path.read_text()

        # Declarations and definitions use aggregate struct returns with no
        # zeroext/signext on aggregate returns, and zeroext on small scalars.
        self.assertRegex(ir, r"declare \{ i64, ptr \} @c_make_pair\(i64, ptr\)")
        self.assertRegex(
            ir,
            r"declare \{ i8, ptr, ptr \} @ll_make_step\(i8 zeroext, ptr, ptr\)",
        )
        self.assertRegex(
            ir,
            r"declare \{ i1, i8, i16 \} @ll_make_flags\(i1 zeroext, i8 zeroext, i16 zeroext\)",
        )
        self.assertRegex(ir, r"define void @sk_export_empty\(\)")
        self.assertRegex(
            ir, r"define zeroext i8 @sk_export_one_byte\(i8 zeroext %v0\)"
        )
        self.assertRegex(
            ir,
            r"define \{ i1, i8, i16 \} @sk_export_flags\(i1 zeroext %v0, i8 zeroext %v1, i16 zeroext %v2\)",
        )
        self.assertRegex(
            ir,
            r"define \{ i64, ptr, i8 \} @sk_export_nested\(i64 %v0, ptr %v1, i8 zeroext %v2\)",
        )
        self.assertRegex(
            ir,
            r"define \{ i8, ptr, ptr \} @sk_export_step_passthrough\(i8 zeroext %v0, ptr %v1, ptr %v2\)",
        )
        self.assertNotRegex(ir, r"(zeroext|signext)\s*\{")

        # Pure value class returns perform zero heap allocations.
        for sym in (
            "sk_export_flags",
            "sk_export_pair_passthrough",
            "sk_export_step_passthrough",
        ):
            body = extract_function_ir(ir, sym)
            self.assertIsNotNone(body, f"Missing {sym}")
            self.assertNotIn("SKIP_gc_alloc", body)
            self.assertNotIn("SKIP_Obstack_alloc", body)

        # @gc @cpp_export returning 2 GC pointers evacuates both via
        # SKIP_gc_region_exit_ptrs(..., 2).
        gc_step_body = extract_function_ir(ir, "sk_gc_export_step")
        self.assertIsNotNone(gc_step_body)
        self.assertIn("%gcregion.roots = alloca [2 x ptr]", gc_step_body)
        self.assertIn(
            "call void @SKIP_gc_region_exit_ptrs(ptr %gcregion, ptr %gcregion.roots, i32 2)",
            gc_step_body,
        )
        self.assertIn("ret { i8, ptr, ptr }", gc_step_body)

        # @gc caller invoking a throwing @cpp_extern returning { i8, ptr, ptr }
        # extracts all 3 slots in the normal continuation and unwinds the
        # region on exception.
        gc_caller = extract_function_ir(ir, "sk.gcCallsExtern")
        self.assertIsNotNone(gc_caller)
        self.assertRegex(
            gc_caller,
            r"invoke \{ i8, ptr, ptr \} @ll_make_step\([^)]*\)\s+to label %gcregion\.cont\d+ unwind label %gcregion\.unwind",
        )
        self.assertIn("extractvalue { i8, ptr, ptr }", gc_caller)
        self.assertIn(
            "call void @SKIP_gc_region_unwind(ptr %gcregion)", gc_caller
        )

        # @gc calling a noreturn multi-value callee must not emit a duplicate
        # unreachable or synthesize an implicit unnamed dead block (e.g. `0:`).
        gc_noreturn = extract_function_ir(ir, "sk_gc_noreturn_step")
        self.assertIsNotNone(gc_noreturn)
        self.assertRegex(
            gc_noreturn,
            r"invoke \{ i8, ptr, ptr \} @sk\.alwaysThrowStep\(\)\s+to label %gcregion\.cont\d+ unwind label %gcregion\.unwind",
        )
        self.assertNotRegex(gc_noreturn, r"(?m)^\d+:")
        self.assertEqual(gc_noreturn.count("unreachable"), 1)
        self.assertNotIn("extractvalue", gc_noreturn)

        # @gc @cpp_export returning two Strings (short inline + long heap)
        # evacuates both pointer slots via SKIP_gc_region_exit_ptrs(..., 2).
        gc_str_body = extract_function_ir(ir, "sk_gc_export_str_pair")
        self.assertIsNotNone(gc_str_body)
        self.assertIn(
            "call void @SKIP_gc_region_exit_ptrs(ptr %gcregion, ptr %gcregion.roots, i32 2)",
            gc_str_body,
        )

        # DWARF return struct for (Int8, Payload, Payload) preserves
        # declaration order (member "0" at offset 0, "1" at 64, "2" at 128).
        ret_match = re.search(
            r'!\d+ = !DICompositeType\(tag: DW_TAG_structure_type, name: "\(Int8, Payload, Payload\)", size: 192, elements: !(\d+)\)',
            ir,
        )
        self.assertIsNotNone(ret_match, "Missing DWARF return struct metadata")
        elems_id = ret_match.group(1)
        elems_match = re.search(
            rf"^!{elems_id} = !\{{!(\d+), !(\d+), !(\d+)\}}$", ir, re.MULTILINE
        )
        self.assertIsNotNone(elems_match)
        m0_id, m1_id, m2_id = elems_match.groups()
        m0 = re.search(rf"^!{m0_id} = .*$", ir, re.MULTILINE).group(0)
        m1 = re.search(rf"^!{m1_id} = .*$", ir, re.MULTILINE).group(0)
        m2 = re.search(rf"^!{m2_id} = .*$", ir, re.MULTILINE).group(0)
        self.assertIn('name: "0"', m0)
        self.assertNotIn("offset:", m0)
        self.assertIn('name: "1"', m1)
        self.assertIn("offset: 64", m1)
        self.assertIn('name: "2"', m2)
        self.assertIn("offset: 128", m2)

    def test_ir_invariants_nogc_and_legacy(self):
        for name, extra in (
            ("nogc", ["--no-gc"]),
            ("legacy", ["--no-incremental-backend"]),
        ):
            ll_path = self.root / f"out_{name}.ll"
            self.run_skc(
                "--emit=llvm-ir",
                *extra,
                "--export-function-as",
                "main=skip_main",
                "-O0",
                "-o",
                str(ll_path),
                str(self.source),
            )
            self.assert_ir_valid(ll_path)
            ir = ll_path.read_text()
            self.assertNotRegex(ir, r"(zeroext|signext)\s*\{")
            self.assertRegex(
                ir, r"define\b.*\{\s*i8,\s*ptr,\s*ptr\s*\}\s*@sk_export_step\("
            )
            self.assertRegex(
                ir, r"define\b.*\{\s*i1,\s*i8,\s*i16\s*\}\s*@sk_export_flags\("
            )
            self.assertRegex(
                ir, r"declare\b.*\{\s*i8,\s*ptr,\s*ptr\s*\}\s*@ll_make_step\("
            )
            self.assertRegex(
                ir, r"declare\b.*\{\s*i64,\s*ptr\s*\}\s*@c_make_pair\("
            )

    def _run_runtime_case(self, tag, skc_flags, expect_bounded, env_extra=None):
        archive = self.build_helper_archive()
        binary = self.root / f"bin_{tag}"
        self.run_skc(
            *skc_flags,
            "--export-function-as",
            "main=skip_main",
            "--link-args",
            str(archive),
            "-o",
            str(binary),
            str(self.source),
        )
        run_env = dict(os.environ)
        if env_extra:
            run_env.update(env_extra)
        res = subprocess.run(
            [str(binary)],
            env=run_env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.assertEqual(
            res.returncode,
            0,
            f"Runtime {tag} failed (rc={res.returncode}):\n{res.stdout}\n{res.stderr}",
        )
        if expect_bounded:
            self.assertEqual(
                res.stdout, EXPECTED_OUTPUT_PREFIX + "bounded=true\n"
            )
        else:
            self.assertTrue(
                res.stdout.startswith(EXPECTED_OUTPUT_PREFIX),
                f"Unexpected output for {tag}:\n{res.stdout}",
            )
        return res

    def test_runtime_gc_o0_stress(self):
        self._run_runtime_case(
            "gc_o0",
            ["-O0"],
            expect_bounded=True,
            env_extra={"SK_GC_STRESS": "1", "SK_GC_VERIFY_WB": "1"},
        )

    def test_runtime_gc_o2_stress_and_region_stats(self):
        res = self._run_runtime_case(
            "gc_o2",
            ["-O2"],
            expect_bounded=True,
            env_extra={
                "SK_GC_STRESS": "1",
                "SK_GC_VERIFY_WB": "1",
                "SK_GC_STATS": "1",
            },
        )
        match = re.search(r"reg_evac=(\d+)", res.stderr)
        self.assertIsNotNone(
            match, f"Missing GC stats in stderr:\n{res.stderr}"
        )
        self.assertGreaterEqual(int(match.group(1)), 10)

    def test_runtime_gc_cgu4_o2(self):
        self._run_runtime_case(
            "gc_cgu4_o2",
            ["-O2", "--codegen-units=4"],
            expect_bounded=True,
            env_extra={"SK_GC_STRESS": "1", "SK_GC_VERIFY_WB": "1"},
        )

    def test_runtime_nogc_o0(self):
        self._run_runtime_case(
            "nogc_o0", ["--no-gc", "-O0"], expect_bounded=False
        )

    def test_runtime_nogc_o2(self):
        self._run_runtime_case(
            "nogc_o2", ["--no-gc", "-O2"], expect_bounded=False
        )

    def test_runtime_legacy_o0(self):
        self._run_runtime_case(
            "legacy_o0",
            ["--no-incremental-backend", "-O0"],
            expect_bounded=False,
        )

    def test_runtime_legacy_o2(self):
        self._run_runtime_case(
            "legacy_o2",
            ["--no-incremental-backend", "-O2"],
            expect_bounded=False,
        )

    def test_rejects_named_value_class_at_ffi_boundaries(self):
        compiler = os.environ["SKC_FUNCTION_TEST_COMPILER"]
        rejected = {
            "cpp_export_ret": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@cpp_export("f") fun f(): NamedPair '
                "{ NamedPair{z => 1, a => Int8::truncate(2)} }\n"
                "fun main(): void { void }\n"
            ),
            "cpp_export_param": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@cpp_export("f") fun f(x: NamedPair): Int { x.z }\n'
                "fun main(): void { void }\n"
            ),
            "cpp_extern_ret": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@cpp_extern("f") @no_alloc native fun f(): NamedPair;\n'
                "fun main(): void { void }\n"
            ),
            "cpp_extern_param": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@cpp_extern("f") @no_alloc native fun f(x: NamedPair): Int;\n'
                "fun main(): void { void }\n"
            ),
            "nested_in_positional": (
                "value class NamedPair{z: Int, a: Int8}\n"
                "value class Outer(x: Int, inner: NamedPair)\n"
                '@cpp_export("f") fun f(): Outer '
                "{ Outer(1, NamedPair{z => 1, a => Int8::truncate(2)}) }\n"
                "fun main(): void { void }\n"
            ),
            "nested_in_tuple": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@cpp_export("f") fun f(): (Int, NamedPair) '
                "{ (1, NamedPair{z => 1, a => Int8::truncate(2)}) }\n"
                "fun main(): void { void }\n"
            ),
            "nested_in_option": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@cpp_export("f") fun f(): ?NamedPair { None() }\n'
                "fun main(): void { void }\n"
            ),
            "nested_in_generic_value_class": (
                "value class NamedPair{z: Int, a: Int8}\n"
                "value class Wrap<T>(v: T)\n"
                '@cpp_export("f") fun f(): Wrap<NamedPair> '
                "{ Wrap(NamedPair{z => 1, a => Int8::truncate(2)}) }\n"
                "fun main(): void { void }\n"
            ),
            "via_type_alias": (
                "value class NamedPair{z: Int, a: Int8}\n"
                "type Alias = NamedPair;\n"
                '@cpp_export("f") fun f(): Alias '
                "{ NamedPair{z => 1, a => Int8::truncate(2)} }\n"
                "fun main(): void { void }\n"
            ),
            "cpp_export_value_class_decl": (
                "@cpp_export\n"
                "value class NamedPair{z: Int, a: Int8}\n"
                "fun main(): void { void }\n"
            ),
            "cpp_export_class_field": (
                "value class NamedPair{z: Int, a: Int8}\n"
                "@cpp_export\n"
                "class CStruct(p: NamedPair)\n"
                "fun main(): void { void }\n"
            ),
            "cpp_export_method_receiver": (
                "value class NamedPair{z: Int, a: Int8} {\n"
                '  @cpp_export("m") fun m(): Int { this.z }\n'
                "}\n"
                "fun main(): void { void }\n"
            ),
            "wasm_export_ret": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@wasm_export("f") fun f(): NamedPair '
                "{ NamedPair{z => 1, a => Int8::truncate(2)} }\n"
                "fun main(): void { void }\n"
            ),
            "export_ret": (
                "value class NamedPair{z: Int, a: Int8}\n"
                '@export("f") fun f(): NamedPair '
                "{ NamedPair{z => 1, a => Int8::truncate(2)} }\n"
                "fun main(): void { void }\n"
            ),
        }

        def check_rejected(item):
            name, src = item
            path = self.root / f"reject_{name}.sk"
            path.write_text(src)
            res = subprocess.run(
                [compiler, "--check", str(path)],
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            return name, res

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            results = list(pool.map(check_rejected, rejected.items()))
        for name, res in results:
            self.assertNotEqual(
                res.returncode,
                0,
                f"Expected rejection for {name}, but skc --check succeeded",
            )
            self.assertIn(
                "named fields",
                res.stderr,
                f"Unexpected error for {name}:\n{res.stderr}",
            )

        # Heap classes wrapping an internal named value class remain opaque
        # pointers across FFI and are still allowed.
        ok_path = self.root / "allow_opaque_heap.sk"
        ok_path.write_text(
            "value class NamedInternal{z: Int, a: Int8}\n"
            "class HeapBox(n: NamedInternal, extra: Int)\n"
            "value class PosPair(a: Int, b: HeapBox)\n"
            '@cpp_export("f") fun f(p: PosPair): PosPair { p }\n'
            '@cpp_export("g") fun g(h: HeapBox): HeapBox { h }\n'
            "fun main(): void { void }\n"
        )
        self.run_skc("--check", str(ok_path))


if __name__ == "__main__":
    unittest.main()
