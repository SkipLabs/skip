import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

const { instance } = await WebAssembly.instantiate(
  readFileSync(process.argv[2]),
);
const {
  wasm_eh_throw,
  wasm_eh_try_catch,
  wasm_eh_nested_rethrow,
  __cpp_exception,
} = instance.exports;

assert.ok(
  __cpp_exception instanceof WebAssembly.Tag,
  "__cpp_exception tag must be exported",
);

// 1. Direct throw caught inside Wasm returns the exact exception pointer.
assert.equal(wasm_eh_try_catch(42), 42);
assert.equal(wasm_eh_try_catch(0x123456), 0x123456);

// 2. Uncaught throw escapes to JS as WebAssembly.Exception carrying the pointer.
let escaped;
try {
  wasm_eh_throw(98765);
} catch (e) {
  escaped = e;
}
assert.ok(escaped instanceof WebAssembly.Exception);
assert.ok(escaped.is(__cpp_exception));
assert.equal(escaped.getArg(__cpp_exception, 0), 98765);

// 3. Nested try/catch inside an outer handler followed by rethrow preserves outer pointer.
let rethrown;
try {
  wasm_eh_nested_rethrow(1111, 2222);
} catch (e) {
  rethrown = e;
}
assert.ok(rethrown instanceof WebAssembly.Exception);
assert.ok(rethrown.is(__cpp_exception));
assert.equal(rethrown.getArg(__cpp_exception, 0), 1111);

console.log("Wasm standardized EH checks passed.");
