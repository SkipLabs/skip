import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

const { instance } = await WebAssembly.instantiate(
  readFileSync(process.argv[2]),
);
assert.equal(instance.exports.check_wasm_segments_and_dedup(), 0);
console.log(
  "Wasm dual-pool 64 KiB segments, cross-class reuse, and string dedup passed.",
);
