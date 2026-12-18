import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  memory: WebAssembly.Memory;
  input_string: (len: number) => number;
  SKIP_String__toFloat_raw: (ptr: number) => number;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

// Zero JS host imports: SKIP_String__toFloat_raw parses every input in Wasm.
const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const { memory, input_string, SKIP_String__toFloat_raw } =
  instance.exports as unknown as Exports;

function toFloat(str: string): number {
  const bytes = new TextEncoder().encode(str);
  assert.ok(bytes.length < 4096, `length ${bytes.length}`);
  const ptr = input_string(bytes.length);
  new Uint8Array(memory.buffer, ptr, bytes.length).set(bytes);
  return SKIP_String__toFloat_raw(ptr);
}

// Number() is correctly rounded, so String.toFloat must agree with it bit for
// bit (Object.is also tells 0 from -0).
function check(str: string): void {
  const value = toFloat(str);
  assert.ok(
    Object.is(value, Number(str)),
    `${str}: ${value} != ${Number(str)}`,
  );
}

for (const str of [
  "-1.5",
  "0.3",
  "-0",
  "3.141592653589793",
  "-1e-7",
  "0.300000000000000000",
  "100000000000000000000",
  "-123456789012345678",
  "-0.30000000000000000001",
  "3.14159265358979323846",
  "2.718281828459045235360287",
  "123456789.123456789",
  "0.1000000000000000055511151231257827",
  `-1.${"7".repeat(200)}e-300`,
  // Previously crashed with ERROR_FLOAT_TOO_LARGE (>= 255 bytes).
  `0.${"0".repeat(300)}1`,
  `0.${"0".repeat(3000)}1e+3001`,
  `1${"0".repeat(3000)}e-3000`,
  `-1.${"7".repeat(1000)}e-300`,
  `1.7976931348623157${"0".repeat(500)}e+308`,
  `1.797693134862315807937289714053${"0".repeat(500)}e+308`,
]) {
  check(str);
}

console.log(
  "Wasm String.toFloat matches Number() on short, long, and >255-byte inputs.",
);
