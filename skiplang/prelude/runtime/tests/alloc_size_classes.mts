import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  check_size_classes: () => number;
  check_overflow: () => number;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const exports = instance.exports as unknown as Exports;

assert.equal(exports.check_size_classes(), 0);
assert.throws(() => exports.check_overflow(), WebAssembly.RuntimeError);
console.log(
  "Wasm size classes, free-list reuse, accounting, and overflow passed.",
);
