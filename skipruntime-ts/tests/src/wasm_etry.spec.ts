import { expect } from "earl";
import { Utils, type Environment } from "@skip-wasm/std";

type FnPtr = Parameters<Utils["etry"]>[0];
type ExnPtr = Parameters<Utils["ethrow"]>[0];
type ErrorWithCause = Error & { cause?: unknown };

function makeHarness() {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const encoder = new TextEncoder();
  const decoder = new TextDecoder();
  let nextOffset = 16;
  const strings = new Map<number, { offset: number; length: number }>();

  function allocString(s: string): number {
    const bytes = encoder.encode(s);
    const offset = nextOffset;
    new Uint8Array(memory.buffer, offset, bytes.length).set(bytes);
    nextOffset += bytes.length;
    strings.set(offset, { offset, length: bytes.length });
    return offset;
  }

  const messages = new Map<number, number>();
  const fns = new Map<number, () => number>();
  let nextFnId = 1;

  function registerFn(fn: () => number): FnPtr {
    const id = nextFnId++;
    fns.set(id, fn);
    return id as unknown as FnPtr;
  }

  function registerExn(id: number, message: string): ExnPtr {
    messages.set(id, allocString(message));
    return id as unknown as ExnPtr;
  }

  const exports = {
    memory,
    SKIP_call0: (fnId: number) => fns.get(fnId)!(),
    SKIP_callWithException: (fnId: number, _excId: number) => fns.get(fnId)!(),
    SKIP_getExceptionMessage: (skExc: number) => messages.get(skExc) ?? 0,
    SKIP_String_byteSize: (strPtr: number) => strings.get(strPtr)?.length ?? 0,
  } as unknown as WebAssembly.Exports;

  const env = {
    onException: () => {},
    decodeUTF8: (bytes: Uint8Array) => decoder.decode(bytes),
  } as unknown as Environment;

  const utils = new Utils(exports, env);

  // Mirror C runtime32_specific.c's single global `exn` slot and SKIP_throw.
  let cExn = 0;
  function skipThrow(exc: ExnPtr): never {
    const rethrow = cExn === (exc as unknown as number);
    cExn = exc as unknown as number;
    utils.ethrow(exc, rethrow);
    throw new Error("unreachable");
  }

  return { utils, registerFn, registerExn, skipThrow };
}

describe("Wasm Utils.etry / Utils.ethrow", () => {
  it("preserves the original stack trace when a nested try/catch runs before rethrow", () => {
    const { utils, registerFn, registerExn, skipThrow } = makeHarness();
    const outerExn = registerExn(101, "outer failure");
    const innerExn = registerExn(202, "inner failure");

    function outerThrowSite(): number {
      return skipThrow(outerExn);
    }

    function innerThrowSite(): number {
      return skipThrow(innerExn);
    }

    const innerBody = registerFn(innerThrowSite);
    const innerHandler = registerFn(() => 0);

    function outerFinallyHandler(): number {
      // Catch an inner exception inside the outer handler (clobbers C's `exn`).
      utils.etry(innerBody, innerHandler);
      // Rethrow the outer exception; C passes rethrow=false because `exn` changed.
      return skipThrow(outerExn);
    }

    const outerBody = registerFn(outerThrowSite);
    const outerHandler = registerFn(outerFinallyHandler);

    let caught: Error | undefined;
    try {
      utils.etry(outerBody, outerHandler);
    } catch (e) {
      caught = e as Error;
    }

    expect(caught).not.toEqual(undefined);
    expect(caught!.message).toEqual("outer failure");
    expect(caught!.stack ?? "").toInclude("outerThrowSite");
    expect(utils.getErrorObject(outerExn).stack).toEqual(caught!.stack);
  });

  it("restores this.exception after a nested etry completes and clears it after outer etry", () => {
    const { utils, registerFn, registerExn, skipThrow } = makeHarness();
    const outerExn = registerExn(101, "outer failure");
    const innerExn = registerExn(202, "inner failure");
    const probeExn = registerExn(303, "probe");

    const innerBody = registerFn(() => skipThrow(innerExn));
    const innerHandler = registerFn(() => 0);

    let causeInsideOuterHandler: unknown;
    const outerBody = registerFn(() => skipThrow(outerExn));
    const outerHandler = registerFn(() => {
      utils.etry(innerBody, innerHandler);
      // this.exception must be restored to outerExn's Error, not cleared to undefined.
      causeInsideOuterHandler = (
        utils.getErrorObject(probeExn) as ErrorWithCause
      ).cause;
      return 0;
    });

    utils.etry(outerBody, outerHandler);

    expect(causeInsideOuterHandler).toBeA(Error);
    expect((causeInsideOuterHandler as Error).message).toEqual("outer failure");
    // Once the outer etry finishes, this.exception is restored to undefined.
    expect((utils.getErrorObject(probeExn) as ErrorWithCause).cause).toEqual(
      undefined,
    );
  });

  it("does not reuse stacks across distinct null-pointer internal errors", () => {
    const { utils } = makeHarness();
    const nullExn = 0 as unknown as ExnPtr;

    function firstNullThrow(): never {
      utils.ethrow(nullExn, false);
      throw new Error("unreachable");
    }

    function secondNullThrow(): never {
      utils.ethrow(nullExn, false);
      throw new Error("unreachable");
    }

    let firstErr: Error | undefined;
    try {
      firstNullThrow();
    } catch (e) {
      firstErr = e as Error;
    }

    let secondErr: Error | undefined;
    try {
      secondNullThrow();
    } catch (e) {
      secondErr = e as Error;
    }

    expect(firstErr.stack ?? "").toInclude("firstNullThrow");
    expect(secondErr.stack ?? "").toInclude("secondNullThrow");
    expect(secondErr.stack ?? "").not.toInclude("firstNullThrow");
  });
});
