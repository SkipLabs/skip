import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

const wasmBytes = readFileSync(process.argv[2]);
const wasmModule = new WebAssembly.Module(wasmBytes);

class SimulatedOomError extends Error {
  constructor(code) {
    super(`OOM(${code})`);
    this.code = code;
  }
}

function freshInstance() {
  return new WebAssembly.Instance(wasmModule, {
    env: {
      js_throw_oom(code) {
        throw new SimulatedOomError(code);
      },
    },
  }).exports;
}

for (const fn of [
  "test_w1_quarantine_isolation",
  "test_w2_fresh_block_reentrant_oom",
  "test_w3_large_alloc_reentrant_oom",
  "test_w6_single_major_gc_on_oom",
  "test_w7_runWithGc_region_reclaim",
  "test_w9_copy_roots_inflight_obj",
]) {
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
  } catch (e) {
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
  } catch (e) {
    if (e instanceof SimulatedOomError) threwOom = true;
    else throw e;
  }
  assert.equal(threwOom, true, "W5 expected OOM");
  assert.equal(exp.test_w5_intern_oom_check(), 0, "W5 check failed");
}

// W8: void region exit OOM
{
  const exp = freshInstance();
  let threwOom = false;
  try {
    exp.test_w8_void_exit_oom_trigger();
  } catch (e) {
    if (e instanceof SimulatedOomError) threwOom = true;
    else throw e;
  }
  assert.equal(threwOom, true, "W8 expected OOM");
  assert.equal(exp.test_w8_void_exit_oom_check(), 0, "W8 check failed");
}

// W10: major GC early OOM
{
  const exp = freshInstance();
  let threwOom = false;
  try {
    exp.test_w10_major_early_oom_trigger();
  } catch (e) {
    if (e instanceof SimulatedOomError) threwOom = true;
    else throw e;
  }
  assert.equal(threwOom, true, "W10 expected OOM");
  assert.equal(exp.test_w10_major_early_oom_check(), 0, "W10 check failed");
}

// W11: sk_string_alloc uint32 overflow
// PINNED BUG: before fix, sk_string_alloc wraps total size to 0 and returns a
// string claiming size 0xFFFFFFF7 instead of throwing OOM(24).
{
  const exp = freshInstance();
  assert.equal(
    exp.test_w11_string_alloc_overflow(),
    0,
    "W11 expected pinned wrapped allocation before fix",
  );
}

console.log("GC Wasm32 edge-case checks: OK (11 cases)");
