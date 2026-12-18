import { readFileSync } from "node:fs";
import assert from "node:assert/strict";

interface Exports {
  memory: WebAssembly.Memory;
  input_buffer: () => number;
  parse: (len: number) => number;
  result: () => number;
}

const wasmPath = process.argv[2];
assert.ok(wasmPath, "Expected path to wasm binary as argv[2]");

const { instance } = await WebAssembly.instantiate(
  new Uint8Array(readFileSync(wasmPath)),
);
const { memory, input_buffer, parse, result } =
  instance.exports as unknown as Exports;
const SUCCESS = 0;

function s2d(str: string): { status: number; value: number } {
  const bytes = new TextEncoder().encode(str);
  assert.ok(bytes.length <= 4096, str);
  new Uint8Array(memory.buffer, input_buffer(), bytes.length).set(bytes);
  return { status: parse(bytes.length), value: result() };
}

// Number() is correctly rounded, so s2d must agree with it bit for bit
// (Object.is also tells 0 from -0).
function check(str: string): void {
  const { status, value } = s2d(str);
  assert.equal(status, SUCCESS, `s2d status for ${str}`);
  assert.ok(
    Object.is(value, Number(str)),
    `${str}: ${value} != ${Number(str)}`,
  );
}

for (const str of [
  "0",
  "-0",
  "0.3",
  "0.1",
  "1e-1",
  "3.14",
  "-3.14",
  "3.141592653589793",
  "0.30000000000000004",
  "1e+21",
  "1E-7",
  "9007199254740993", // 2^53 + 1: ties to even
  "5e-324", // smallest subnormal
  "4.9406564584124654e-324",
  "2.4703282292062328e-324", // just above half of it: rounds up
  "2.2250738585072011e-308", // largest subnormal
  "2.2250738585072014e-308", // smallest normal
  "1.7976931348623157e308", // DBL_MAX
  "1.7976931348623158e308", // rounds down to DBL_MAX
  "1.8e308", // overflows to infinity
  "1e-400", // underflows to zero
  // Edge forms the grammar in String.toFloatOption accepts.
  "5.",
  "0.",
  "1e0",
  "10e-1",
  "-0.0e0",
  // Trailing zeros and large exponents handled directly by s2d_n.
  "0.300000000000000000",
  "100000000000000000000",
  "1e10000",
  "1e-10000",
  "-1e99999999999999999999",
  "-1e-99999999999999999999",
  "0e99999999999999999999",
  "-0e99999999999999999999",
]) {
  check(str);
}

// Malformed inputs and non-positive lengths are rejected.
assert.equal(parse(0), 1); // INPUT_TOO_SHORT
assert.equal(parse(-1), 1); // INPUT_TOO_SHORT
for (const bad of [
  "-",
  ".",
  "-.",
  "e5",
  "1e",
  "1E",
  "1e+",
  "1e-",
  "1.2.3",
  "1\0",
  "123456789012345678x",
]) {
  assert.equal(s2d(bad).status, 3, `expected MALFORMED_INPUT for ${bad}`);
}

// Arbitrary-precision (>17 significant digits), exact midpoints, and long
// strings with cancelling exponents are all handled directly by s2d_n.
for (const str of [
  "123456789012345678",
  "-123456789012345678",
  "0.1000000000000000000000000000001",
  "99999999999999999999",
  "3.14159265358979323846264338327950288",
  "2.71828182845904523536028747135266250",
  // Exact midpoint between DBL_MAX and 2^1024 (rounds up to Infinity), and just below.
  "1.7976931348623158079372897140530341507993413271003782693617377898e308",
  "1.7976931348623158079372897140530341507993413271003782693617377897e308",
  // Exact midpoint between 0 and smallest subnormal (2^-1075), and tiny nudge above.
  "2.4703282292062327208828439643411068618252990130716238221279284125033775363510437593264991818081799618989828234772285886546332835517796989819938739800539093906315035659515570226392290858392449105184435931802849936536152500319370457678249219365623669863658480757001585769269903706311928279558551332927834338409351978015531246597263579574622766465272827220056374006485499977096599470454020828166226237857393450736339007967761930577506740176324673600968951340535537458516661134223766678604162159680461914467291840300530057530849048765391711386591646239524912623653881879636239373280423891018672348497668235089863388587925628302755995657524455507255189313690836254779186948667994968324049705821028513185451396213837722826145437693412532098591327667236328125e-324",
  "2.470328229206232720882843964341106861825299013071623822127928412503377536351043759326499181808179961898982823477228588654633283551779698981993873980053909390631503565951557022639229085839244910518443593180284993653615250031937045767824921936562366986365848075700158576926990370631192827955855133292783433840935197801553124659726357957462276646527282722005637400648549997709659947045402082816622623785739345073633900796776193057750674017632467360096895134053553745851666113422376667860416215968046191446729184030053005753084904876539171138659164623952491262365388187963623937328042389101867234849766823508986338858792562830275599565752445550725518931369083625477918694866799496832404970582102851318545139621383772282614543769341253209859132766723632812500001e-324",
  // Long strings with cancelling exponents.
  `0.${"0".repeat(3000)}1e+3001`,
  `1${"0".repeat(3000)}e-3000`,
  `-1.${"7".repeat(1000)}e-300`,
]) {
  check(str);
}

// xorshift64, so failures are reproducible.
let state = 0x9e3779b97f4a7c15n;
function next(): bigint {
  state ^= (state << 13n) & 0xffffffffffffffffn;
  state ^= state >> 7n;
  state ^= (state << 17n) & 0xffffffffffffffffn;
  return state;
}
const below = (n: number): number => Number(next() % BigInt(n));

// Random decimal strings with up to 17 digits and exponents across, and
// beyond, the double range.
for (let i = 0; i < 100000; i++) {
  const ndigits = 1 + below(17);
  const dot = below(ndigits);
  let str = below(2) ? "-" : "";
  for (let d = 0; d < ndigits; d++) {
    if (d === dot && d > 0) str += ".";
    str += String(below(10));
  }
  if (below(3)) str += `e${below(700) - 350}`;
  check(str);
}

// Shortest round-trip digits of random doubles, in exponent form: s2d counts
// trailing zeros as significant digits, so String(1e20) would be too long.
const bits = new DataView(new ArrayBuffer(8));
for (let i = 0; i < 100000; i++) {
  bits.setBigUint64(0, next());
  const value = bits.getFloat64(0);
  if (Number.isFinite(value)) check(value.toExponential());
}

console.log("Wasm s2d agrees with Number() on all inputs.");
