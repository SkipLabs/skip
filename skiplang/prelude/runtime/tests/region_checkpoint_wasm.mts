import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  check_regions: () => number;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const exports = instance.exports as unknown as Exports;

for (let pass = 0; pass < 3; pass++) {
  assert.equal(exports.check_regions(), 0);
}
console.log("Wasm region evacuation, sharing, cycles and alignment passed.");
