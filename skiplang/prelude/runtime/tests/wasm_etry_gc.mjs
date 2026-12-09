import assert from "node:assert/strict";
import { readFileSync } from "node:fs";

const mod = await WebAssembly.compile(readFileSync(process.argv[2]));
const instance = await WebAssembly.instantiate(mod, {});
const { test_etry_normal, test_etry_throw, __cpp_exception } = instance.exports;

assert.ok(
  __cpp_exception instanceof WebAssembly.Tag,
  "__cpp_exception tag must be exported",
);

assert.equal(
  test_etry_normal(),
  0,
  "SKIP_etry normal return must root onError and pop shadow frame",
);
assert.equal(
  test_etry_throw(),
  0,
  "SKIP_etry catch path must root onError, unwind shadow frames, and pass caught exception",
);
console.log("Wasm SKIP_etry GC shadow-stack checks passed.");
