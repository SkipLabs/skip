import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

interface WasmEHGlobal {
  Tag: new (...args: unknown[]) => unknown;
}

interface Exports {
  test_save_and_clear_exn: () => number;
  test_shadow_stack_restore: () => number;
  test_get_exn: () => number;
  test_get_recorded_exn_root: () => number;
  SKIP_clearExn: () => void;
  __cpp_exception: unknown;
}

const WasmEH = WebAssembly as unknown as WasmEHGlobal;

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const mod = await WebAssembly.compile(new Uint8Array(readFileSync(wasmPath)));
const instance = await WebAssembly.instantiate(mod, {});
const {
  test_save_and_clear_exn,
  test_shadow_stack_restore,
  test_get_exn,
  test_get_recorded_exn_root,
  SKIP_clearExn,
  __cpp_exception: cppException,
} = instance.exports as unknown as Exports;

assert.ok(
  cppException instanceof WasmEH.Tag,
  "__cpp_exception tag must be exported",
);
assert.equal(
  typeof SKIP_clearExn,
  "function",
  "SKIP_clearExn must be exported",
);

assert.equal(
  test_save_and_clear_exn(),
  0,
  "SKIP_saveExn/SKIP_clearExn must update both current exception and GC exn root",
);
assert.equal(
  test_shadow_stack_restore(),
  0,
  "SKIP_gc_get_frame/SKIP_gc_restore_frame must unwind nested shadow-stack frames",
);
assert.equal(test_get_exn(), 0x12345678);
assert.equal(test_get_recorded_exn_root(), 0x12345678);
SKIP_clearExn();
assert.equal(test_get_exn(), 0);
assert.equal(test_get_recorded_exn_root(), 0);
console.log("Wasm exception-root and GC shadow-stack checks passed.");
