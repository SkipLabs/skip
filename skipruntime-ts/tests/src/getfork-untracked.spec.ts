// Regression pins for mistralai/skip#360 (Option A): skipruntime's
// `getFork()` reads mutable host fork state that the TS side reassigns via
// `setFork()`, so it is declared `untracked native` — not tracked `@debug`,
// whose no-CSE guarantee does not extend transitively through tracked
// wrappers (a tracked wrapper around a `@debug` call is still CSE-mergeable
// at -O1+). Tracked callers cross explicitly via
// `Unsafe.unsafe_untracked_call(untracked () -> getFork())` at the audited
// boundaries (see skiplang/core/src/Utils.sk and skiplang/ffi/src/FFI.sk).
//
// The production call sites compile under either declaration (an explicit
// crossing accepts a tracked callee too), so only a source-level pin catches
// a revert of the declaration itself; the compiler-side CSE semantics are
// pinned at -O2 by skiplang/compiler/tests/reactive/codegen/cse_untracked.sk.in.
import { describe, it } from "node:test";
import { expect } from "earl";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { ToBinding } from "@skipruntime/core";
import type { FromBinding } from "@skipruntime/core/binding.js";

function makeToBinding(): ToBinding {
  return new ToBinding(
    {} as unknown as FromBinding,
    (fn) => fn(),
    () => {
      throw new Error("no JSON converter in this test");
    },
    () => new Error("no error mapping in this test"),
  );
}

describe("getFork host fork state (issue #360)", () => {
  it("SkipRuntime_getFork reflects the latest setFork assignment", () => {
    const toBinding = makeToBinding();
    expect(toBinding.SkipRuntime_getFork()).toEqual(null);
    toBinding.setFork("fork-a");
    expect(toBinding.SkipRuntime_getFork()).toEqual("fork-a");
    // Freshness across setFork: the read must see the reassigned state, not
    // a stale earlier value.
    toBinding.setFork("fork-b");
    expect(toBinding.SkipRuntime_getFork()).toEqual("fork-b");
    toBinding.setFork(null);
    expect(toBinding.SkipRuntime_getFork()).toEqual(null);
  });

  it("declares getFork as untracked native, without @debug or @allow_tracked_call", () => {
    // Resolved relative to the compiled spec (tests/dist/src/) so the pin
    // holds regardless of the mocha working directory.
    const externSk = fileURLToPath(
      new URL("../../../skiplang/core/src/Extern.sk", import.meta.url),
    );
    const source = readFileSync(externSk, "utf8");
    // Strip line comments: the declaration's doc comment deliberately
    // mentions `@debug` and `@allow_tracked_call` when explaining why they
    // are NOT used.
    const code = source.replace(/\/\/[^\n]*/g, "");
    const idx = code.indexOf("fun getFork");
    expect(idx >= 0).toEqual(true);
    // The declaration block: from the end of the previous statement through
    // the semicolon ending getFork's declaration, annotations included.
    const start = code.lastIndexOf(";", idx) + 1;
    const end = code.indexOf(";", idx);
    const decl = code.slice(start, end + 1);
    expect(
      /untracked\s+native\s+fun\s+getFork\(\)\s*:\s*\?String\s*;/.test(decl),
    ).toEqual(true);
    expect(decl.includes("@debug")).toEqual(false);
    expect(decl.includes("@allow_tracked_call")).toEqual(false);
  });
});
