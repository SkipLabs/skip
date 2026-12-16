import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

type WasmTag = object;

interface WasmException {
  is(tag: WasmTag): boolean;
  getArg(tag: WasmTag, index: number): unknown;
}

interface WasmEHGlobal {
  Tag: new (...args: unknown[]) => WasmTag;
  Exception: new (...args: unknown[]) => WasmException;
}

interface Exports {
  wasm_eh_throw: (ptr: number) => void;
  wasm_eh_try_catch: (ptr: number) => number;
  wasm_eh_nested_rethrow: (outer: number, inner: number) => void;
  __cpp_exception: WasmTag;
}

const WasmEH = WebAssembly as unknown as WasmEHGlobal;

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const {
  wasm_eh_throw,
  wasm_eh_try_catch,
  wasm_eh_nested_rethrow,
  __cpp_exception: cppException,
} = instance.exports as unknown as Exports;

assert.ok(
  cppException instanceof WasmEH.Tag,
  "__cpp_exception tag must be exported",
);

// 1. Direct throw caught inside Wasm returns the exact exception pointer.
assert.equal(wasm_eh_try_catch(42), 42);
assert.equal(wasm_eh_try_catch(0x123456), 0x123456);

// 2. Uncaught throw escapes to JS as WebAssembly.Exception carrying the pointer.
let escaped: unknown;
let threwEscaped = false;
try {
  wasm_eh_throw(98765);
} catch (e: unknown) {
  threwEscaped = true;
  escaped = e;
}
assert.ok(threwEscaped, "expected wasm_eh_throw to throw");
assert.ok(escaped instanceof WasmEH.Exception);
assert.ok(escaped.is(cppException));
assert.equal(escaped.getArg(cppException, 0), 98765);

// 3. Nested try/catch inside an outer handler followed by rethrow preserves outer pointer.
let rethrown: unknown;
let threwRethrown = false;
try {
  wasm_eh_nested_rethrow(1111, 2222);
} catch (e: unknown) {
  threwRethrown = true;
  rethrown = e;
}
assert.ok(threwRethrown, "expected wasm_eh_nested_rethrow to throw");
assert.ok(rethrown instanceof WasmEH.Exception);
assert.ok(rethrown.is(cppException));
assert.equal(rethrown.getArg(cppException, 0), 1111);

console.log("Wasm standardized EH checks passed.");
