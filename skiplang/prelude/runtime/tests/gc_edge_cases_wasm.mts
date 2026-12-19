import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

type SimpleTestName =
  | "test_w1_quarantine_isolation"
  | "test_w2_fresh_block_reentrant_oom"
  | "test_w3_large_alloc_reentrant_oom"
  | "test_w6_single_major_gc_on_oom"
  | "test_w7_runWithGc_region_reclaim"
  | "test_w9_copy_roots_inflight_obj"
  | "test_w12_copy_forward_size_wrap"
  | "test_w13_minor_gc_oom_safe_young_set";

interface Exports extends Record<SimpleTestName, () => number> {
  test_w4_write_barrier_no_reentrant_gc: () => void;
  test_w4_write_barrier_check: () => number;
  test_w5_intern_oom_trigger: () => void;
  test_w5_intern_oom_check: () => number;
  test_w8_void_exit_oom_trigger: () => void;
  test_w8_void_exit_oom_check: () => number;
  test_w10_major_early_oom_trigger: () => void;
  test_w10_major_early_oom_check: () => number;
  test_w11_string_alloc_overflow: () => void;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const wasmBytes = new Uint8Array(readFileSync(wasmPath));
const wasmModule = new WebAssembly.Module(wasmBytes);

class SimulatedOomError extends Error {
  readonly code: number;

  constructor(code: number) {
    super(`OOM(${code})`);
    this.code = code;
  }
}

function freshInstance(): Exports {
  return new WebAssembly.Instance(wasmModule, {
    env: {
      js_throw_oom(code: number): never {
        throw new SimulatedOomError(code);
      },
    },
  }).exports as unknown as Exports;
}

const simpleTests: readonly SimpleTestName[] = [
  "test_w1_quarantine_isolation",
  "test_w2_fresh_block_reentrant_oom",
  "test_w3_large_alloc_reentrant_oom",
  "test_w6_single_major_gc_on_oom",
  "test_w7_runWithGc_region_reclaim",
  "test_w9_copy_roots_inflight_obj",
  "test_w12_copy_forward_size_wrap",
  "test_w13_minor_gc_oom_safe_young_set",
];

for (const fn of simpleTests) {
  const exp = freshInstance();
  assert.equal(exp[fn](), 0, `${fn} failed`);
}

// W4: write barrier must not trigger re-entrant Major GC (throws OOM with
// remset_overflow = 1 when memory is exhausted).
{
  const exp = freshInstance();
  let threwOom = false;
  try {
    exp.test_w4_write_barrier_no_reentrant_gc();
  } catch (e: unknown) {
    if (e instanceof SimulatedOomError) threwOom = true;
    else throw e;
  }
  assert.equal(threwOom, true, "W4 expected OOM without re-entrant GC");
  assert.equal(exp.test_w4_write_barrier_check(), 0, "W4 check failed");
}

// W5: mid-intern OOM
{
  const exp = freshInstance();
  let threwOom = false;
  try {
    exp.test_w5_intern_oom_trigger();
  } catch (e: unknown) {
    if (e instanceof SimulatedOomError) threwOom = true;
    else throw e;
  }
  assert.equal(threwOom, true, "W5 expected OOM");
  assert.equal(exp.test_w5_intern_oom_check(), 0, "W5 check failed");
}

// W8: void region exit frees large objects in O(1) without allocating, so it
// never OOMs or leaves freed pointers in large_set / stuck region_depth.
{
  const exp = freshInstance();
  exp.test_w8_void_exit_oom_trigger();
  assert.equal(exp.test_w8_void_exit_oom_check(), 0, "W8 check failed");
}

// W10: major GC early OOM
{
  const exp = freshInstance();
  let threwOom = false;
  try {
    exp.test_w10_major_early_oom_trigger();
  } catch (e: unknown) {
    if (e instanceof SimulatedOomError) threwOom = true;
    else throw e;
  }
  assert.equal(threwOom, true, "W10 expected OOM");
  assert.equal(exp.test_w10_major_early_oom_check(), 0, "W10 check failed");
}

// W11: sk_string_alloc uint32 overflow must throw ERROR_OUT_OF_MEMORY (24).
{
  const exp = freshInstance();
  let oomCode = -1;
  try {
    exp.test_w11_string_alloc_overflow();
  } catch (e: unknown) {
    if (e instanceof SimulatedOomError) oomCode = e.code;
    else throw e;
  }
  assert.equal(oomCode, 24, "W11 expected ERROR_OUT_OF_MEMORY (24)");
}

console.log("GC Wasm32 edge-case checks: OK (13 cases)");
