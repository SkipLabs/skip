# JS↔Skip Numeric Bridge Edge Cases

This document describes how `exportJSON` in `skiplang/skjson/ts/binding/src/index.ts` handles JavaScript `number` edge cases across both `@skipruntime/wasm` and `@skipruntime/native`.

## Enforced Contract

1. **Non-finite numbers (`NaN`, `Infinity`, `-Infinity`) are rejected with `RangeError`:**
   - None of `NaN`, `Infinity`, or `-Infinity` are valid RFC 8259 JSON values.
   - Previously, `Math.trunc(Infinity) === Infinity` routed `±Infinity` to `SKIP_SKJSON_createCJInt`, causing C++/LLVM `fptosi` undefined behavior (silent corruption to `±9223372036854776000`) on native and trapping risk on Wasm, while `NaN` passed through as `CJFloat(NaN)` (breaking total key ordering in `CJFloat#compare` and turning into `null` under `JSON.stringify`).
   - `exportJSON` now rejects any `!Number.isFinite(value)` number with a `RangeError`.

2. **Signed `Int64` bounds check before `SKIP_SKJSON_createCJInt`:**
   - `SKIP_SKJSON_createCJInt` converts a `Float` via `value.toInt()` (`int64`).
   - Only finite integer-valued numbers in `[-2^63, 2^63)` (`-9223372036854775808 <= value < 9223372036854775808`) are routed to `SKIP_SKJSON_createCJInt`.
   - Finite integer-valued doubles outside signed `Int64` range (such as `2^63`, `-(2^63) - 2048`, `±1e20`, `±Number.MAX_VALUE`) are routed to `SKIP_SKJSON_createCJFloat` and round-trip cleanly without overflow, UB, or Wasm traps.

3. **JavaScript safe-integer precision (`> 2^53 - 1`):**
   - IEEE-754 doubles can represent integers exactly up to `Number.MAX_SAFE_INTEGER` (`2^53 - 1 = 9007199254740991`). Values beyond `2^53` are inherently rounded by JavaScript before reaching the bridge.

## Tests

- **Unit tests (`skipruntime-ts/tests/src/skjson-export.spec.ts`):** Verify `exportJSON` directly with a recording `Binding` for `RangeError` rejection (top-level and nested) and exact `createCJInt` vs `createCJFloat` dispatch across signed `Int64` boundaries.
- **Wasm & Native end-to-end tests (`skipruntime-ts/tests/src/tests.ts`):**
  - `testNumericBridgeRejectsNonFinite`
  - `testNumericBridgeBoundaryRoundtrip`
