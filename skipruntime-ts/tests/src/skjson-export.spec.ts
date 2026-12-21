import { describe, it } from "node:test";
import { expect } from "earl";
import { exportJSON, type Binding } from "@skipruntime/core/json.js";

type RecordedCall =
  | { kind: "int"; value: number }
  | { kind: "float"; value: number };

function makeRecordingBinding(): {
  binding: Binding;
  calls: RecordedCall[];
} {
  const calls: RecordedCall[] = [];
  let nextPtr = 1;
  const alloc = () => nextPtr++ as never;

  const binding = {
    SKIP_SKJSON_createCJNull: () => alloc(),
    SKIP_SKJSON_createCJBool: () => alloc(),
    SKIP_SKJSON_createCJString: () => alloc(),
    SKIP_SKJSON_createCJInt: (v: number) => {
      calls.push({ kind: "int", value: v });
      return alloc();
    },
    SKIP_SKJSON_createCJFloat: (v: number) => {
      calls.push({ kind: "float", value: v });
      return alloc();
    },
    SKIP_SKJSON_startCJArray: () => alloc(),
    SKIP_SKJSON_addToCJArray: () => {},
    SKIP_SKJSON_endCJArray: () => alloc(),
    SKIP_SKJSON_startCJObject: () => alloc(),
    SKIP_SKJSON_addToCJObject: () => {},
    SKIP_SKJSON_endCJObject: () => alloc(),
  } as unknown as Binding;

  return { binding, calls };
}

describe("skjson exportJSON numeric edge cases", () => {
  it("rejects NaN, Infinity, and -Infinity with RangeError", () => {
    const { binding, calls } = makeRecordingBinding();

    for (const bad of [
      Number.NaN,
      Number.POSITIVE_INFINITY,
      Number.NEGATIVE_INFINITY,
    ]) {
      expect(() => exportJSON(binding, bad)).toThrow(RangeError);
      expect(() => exportJSON(binding, [1, bad])).toThrow(RangeError);
      expect(() => exportJSON(binding, { nested: bad })).toThrow(RangeError);
    }

    // No int/float bridge call should have been reached for rejected values
    // (only the `1` in `[1, bad]` above).
    expect(calls).toEqual([
      { kind: "int", value: 1 },
      { kind: "int", value: 1 },
      { kind: "int", value: 1 },
    ]);
  });

  it("routes integers within signed Int64 range to createCJInt", () => {
    const { binding, calls } = makeRecordingBinding();
    // 2^63 - 1024 is the largest IEEE-754 double strictly below 2^63.
    const maxDoubleBelowInt64Max = 9223372036854774784;
    const int64Min = -9223372036854775808;
    const values = [
      0,
      -0,
      42,
      -42,
      Number.MAX_SAFE_INTEGER,
      Number.MIN_SAFE_INTEGER,
      2 ** 53,
      int64Min,
      maxDoubleBelowInt64Max,
    ];

    for (const v of values) {
      exportJSON(binding, v);
    }

    expect(calls).toEqual(values.map((value) => ({ kind: "int", value })));
  });

  it("routes fractional numbers and finite integers outside signed Int64 range to createCJFloat", () => {
    const { binding, calls } = makeRecordingBinding();
    // First IEEE-754 double strictly below -(2^63): -(2^63) - 2048.
    const belowInt64Min = -9223372036854777856;
    const int64UpperBound = 9223372036854775808; // 2^63
    const values = [
      0.5,
      -3.14,
      Number.MIN_VALUE,
      int64UpperBound,
      belowInt64Min,
      1e20,
      -1e20,
      Number.MAX_VALUE,
      -Number.MAX_VALUE,
    ];

    for (const v of values) {
      exportJSON(binding, v);
    }

    expect(calls).toEqual(values.map((value) => ({ kind: "float", value })));
  });
});
