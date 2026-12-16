import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  test_gensym: (largerThan: bigint) => bigint;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const { test_gensym } = instance.exports as unknown as Exports;

// Monotonic progression starting from 1 when largerThan = 0.
assert.equal(test_gensym(0n), 1n);
assert.equal(test_gensym(0n), 2n);
assert.equal(test_gensym(0n), 3n);

// Lower bound strictly below current counter is ignored; counter still advances.
assert.equal(test_gensym(1n), 4n);
assert.equal(test_gensym(4n), 5n);

// Lower bound equal to current counter (6) must return strictly greater (7).
assert.equal(test_gensym(6n), 7n);
assert.equal(test_gensym(0n), 8n);

// Jumping well above the current counter returns largerThan + 1 and keeps
// subsequent calls strictly monotonic above it.
assert.equal(test_gensym(100n), 101n);
assert.equal(test_gensym(0n), 102n);
assert.equal(test_gensym(50n), 103n);

// Boundary: exactly 1 GiB is accepted and returns 1 GiB + 1.
const maxBound = 1024n * 1024n * 1024n;
assert.equal(test_gensym(maxBound), maxBound + 1n);
assert.equal(test_gensym(0n), maxBound + 2n);

// Above 1 GiB must trap via SKIP_throw_cruntime(2).
assert.throws(
  () => test_gensym(maxBound + 1n),
  WebAssembly.RuntimeError,
  "SKIP_genSym above 1 GiB must trap",
);

console.log("Wasm SKIP_genSym checks passed.");
