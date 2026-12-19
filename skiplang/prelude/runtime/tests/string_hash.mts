import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  run_string_hash_tests: () => number;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const { run_string_hash_tests } = instance.exports as unknown as Exports;

const rc = run_string_hash_tests();
assert.equal(rc, 0, `run_string_hash_tests failed with code ${rc}`);
console.log("sk_string_set_hash Wasm checks: OK");
