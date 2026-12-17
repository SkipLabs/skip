import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  check_wasm_segments_and_dedup: () => number;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const exports = instance.exports as unknown as Exports;

assert.equal(exports.check_wasm_segments_and_dedup(), 0);
console.log(
  "Wasm dual-pool 64 KiB segments, cross-class reuse, and string dedup passed.",
);
