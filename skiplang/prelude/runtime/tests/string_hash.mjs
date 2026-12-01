import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

const { instance } = await WebAssembly.instantiate(
  readFileSync(process.argv[2]),
);
const { run_string_hash_tests } = instance.exports;

const rc = run_string_hash_tests();
assert.equal(rc, 0, `run_string_hash_tests failed with code ${rc}`);
console.log("sk_string_set_hash Wasm checks: OK");
