import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

const wasmPath = process.argv[2];
const expectedVersion = Number(process.argv[3]);
assert.ok(
  expectedVersion === 1 || expectedVersion === 2,
  `expected version 1 or 2, got ${process.argv[3]}`,
);

const { instance } = await WebAssembly.instantiate(readFileSync(wasmPath));
const { run_string_hash_tests } = instance.exports;

const rc = run_string_hash_tests(expectedVersion);
assert.equal(
  rc,
  0,
  `run_string_hash_tests(${expectedVersion}) failed with code ${rc}`,
);
console.log(`sk_string_set_hash v${expectedVersion} Wasm checks: OK`);
