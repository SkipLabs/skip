import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  run_string_fastpath_wasm_tests: () => number;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const exports = instance.exports as unknown as Exports;

const rc = exports.run_string_fastpath_wasm_tests();
assert.equal(rc, 0, `run_string_fastpath_wasm_tests failed at line ${rc}`);
console.log("string fastpath wasm: OK");
