import { expect } from "earl";
import { Utils, type Environment } from "@skip-wasm/std";

type FnPtr = Parameters<Utils["etry"]>[0];
type ExnPtr = Parameters<Utils["ethrow"]>[0];
type ErrorWithCause = Error & { cause?: unknown };

type WasmTagCtor = new (desc: { parameters: string[] }) => unknown;
type WasmExceptionCtor = new (tag: unknown, args: unknown[]) => unknown;

function makeWasmTag(): unknown {
  const Tag = (WebAssembly as unknown as { Tag: WasmTagCtor }).Tag;
  return new Tag({ parameters: ["i32"] });
}

function makeWasmException(tag: unknown, ptr: number): unknown {
  const Exn = (WebAssembly as unknown as { Exception: WasmExceptionCtor })
    .Exception;
  return new Exn(tag, [ptr]);
}

function makeHarness(opts?: {
  initThrows?: () => void;
  skipMain?: (utils: Utils) => void;
  clearPinsThrows?: () => void;
}) {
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
  let nextExnPtr = 1000;

  function registerFn(fn: () => number): FnPtr {
    const id = nextFnId++;
    fns.set(id, fn);
    return id as unknown as FnPtr;
  }

  function registerExn(id: number, message: string): ExnPtr {
    messages.set(id, allocString(message));
    return id as unknown as ExnPtr;
  }

  const cppTag = makeWasmTag();
  const events: string[] = [];
  let gcFrame = 77;
  let obstackAlive = true;
  let lastExternalExnId = 0;

  const exports = {
    memory,
    __heap_base: 0,
    __cpp_exception: cppTag,
    SKIP_call0: (fnId: number) => fns.get(fnId)!(),
    SKIP_callWithException: (fnId: number, _excId: number) => fns.get(fnId)!(),
    SKIP_getExceptionMessage: (skExc: number) => {
      events.push(`getMsg:${obstackAlive ? "live" : "dead"}`);
      return messages.get(skExc) ?? 0;
    },
    SKIP_String_byteSize: (strPtr: number) => strings.get(strPtr)?.length ?? 0,
    SKIP_new_Obstack: () => {
      obstackAlive = true;
      return 1;
    },
    SKIP_destroy_Obstack: () => {
      events.push("destroyObstack");
      obstackAlive = false;
    },
    SKIP_gc_get_frame: () => gcFrame,
    SKIP_gc_restore_frame: (frame: number) => {
      events.push(`restoreFrame:${frame}`);
      gcFrame = frame;
    },
    SKIP_gc_clear_pins: () => {
      events.push("clearPins");
      opts?.clearPinsThrows?.();
    },
    skip_main: () => {
      events.push("skipMain");
      opts?.skipMain?.(utils);
    },
    SKIP_clearExn: () => {
      events.push("clearExn");
    },
    SKIP_throwExternalException: (excId: number) => {
      lastExternalExnId = excId;
      const ptr = nextExnPtr++;
      const msg = utils.getExceptionMessage(excId);
      registerExn(ptr, `external:${excId}\n${msg}`);
      throw makeWasmException(cppTag, ptr);
    },
    SKIP_skstore_init: () => {},
    SKIP_initializeSkip: () => {
      opts?.initThrows?.();
    },
    SKIP_skstore_end_of_init: () => {},
  } as unknown as WebAssembly.Exports;

  const env = {
    onException: () => {
      events.push("onException");
    },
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

  return {
    utils,
    cppTag,
    events,
    getLastExternalExnId: () => lastExternalExnId,
    setGcFrame: (f: number) => {
      gcFrame = f;
    },
    registerFn,
    registerExn,
    skipThrow,
  };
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

describe("Native Wasm EH boundary (unwrapWasmException / throwExternalException)", () => {
  it("unwraps a __cpp_exception WebAssembly.Exception into SkError, invokes onException, and clears SKIP_clearExn", () => {
    const { utils, cppTag, events, registerExn } = makeHarness();
    const excPtr = registerExn(404, "boom from wasm") as unknown as number;
    const wasmExn = makeWasmException(cppTag, excPtr);

    const unwrapped = utils.unwrapWasmException(wasmExn);
    expect(unwrapped).toBeA(Error);
    expect((unwrapped as Error).message).toEqual("boom from wasm");
    expect(events).toEqual(["onException", "getMsg:live", "clearExn"]);
  });

  it("round-trips JS errors through throwExternalException and unwrapWasmException", () => {
    const { utils, events } = makeHarness();
    class CustomError extends Error {
      code = 42;
    }
    const original = new CustomError("js callback failed");

    let thrown: unknown;
    try {
      utils.throwExternalException(original);
    } catch (e) {
      thrown = e;
    }

    const unwrapped = utils.unwrapWasmException(thrown);
    expect(unwrapped).toEqual(original);
    expect(events).toEqual(["onException", "getMsg:live", "clearExn"]);
  });

  it("re-throws an existing WebAssembly.Exception in throwExternalException without re-wrapping", () => {
    const { utils, cppTag, registerExn } = makeHarness();
    const excPtr = registerExn(505, "already wasm") as unknown as number;
    const wasmExn = makeWasmException(cppTag, excPtr);

    let caught: unknown;
    try {
      utils.throwExternalException(wasmExn);
    } catch (e) {
      caught = e;
    }
    expect(caught).toEqual(wasmExn);
  });

  it("passes through non-matching WebAssembly.Exception and plain JS errors untouched", () => {
    const { utils, events } = makeHarness();
    const foreignTag = makeWasmTag();
    const foreignExn = makeWasmException(foreignTag, 123);
    const plainErr = new Error("plain");

    expect(utils.unwrapWasmException(foreignExn)).toEqual(foreignExn);
    expect(utils.unwrapWasmException(plainErr)).toEqual(plainErr);
    expect(events).toEqual([]);
  });

  it("unwraps Wasm exceptions before destroying obstack in runWithGc", () => {
    const { utils, cppTag, events, setGcFrame, registerExn } = makeHarness();
    const excPtr = registerExn(606, "gc unwind") as unknown as number;

    let caught: unknown;
    try {
      utils.runWithGc(() => {
        setGcFrame(999);
        throw makeWasmException(cppTag, excPtr);
      });
    } catch (e) {
      caught = e;
    }

    expect(caught).toBeA(Error);
    expect((caught as Error).message).toEqual("gc unwind");
    expect(events).toEqual([
      "restoreFrame:77",
      "onException",
      "getMsg:live",
      "clearExn",
      "clearPins",
      "destroyObstack",
    ]);
  });

  it("unwraps Wasm exceptions and restores GC frame in runCheckError", () => {
    const { utils, cppTag, events, setGcFrame, registerExn } = makeHarness();
    const excPtr = registerExn(707, "reactive query fail") as unknown as number;

    let caught: unknown;
    try {
      utils.runCheckError(() => {
        setGcFrame(888);
        throw makeWasmException(cppTag, excPtr);
      });
    } catch (e) {
      caught = e;
    }

    expect(caught).toBeA(Error);
    expect((caught as Error).message).toEqual("reactive query fail");
    expect(events).toEqual([
      "restoreFrame:77",
      "onException",
      "getMsg:live",
      "clearExn",
      "clearPins",
    ]);
  });

  it("unwraps Wasm exceptions and restores GC frame in init", () => {
    let excPtrRef = 0;
    const { utils, cppTag, events, setGcFrame, registerExn } = makeHarness({
      initThrows: () => {
        setGcFrame(555);
        throw makeWasmException(cppTag, excPtrRef);
      },
    });
    excPtrRef = registerExn(808, "init fail") as unknown as number;

    let caught: unknown;
    try {
      utils.init();
    } catch (e) {
      caught = e;
    }

    expect(caught).toBeA(Error);
    expect((caught as Error).message).toEqual("init fail");
    expect(events).toEqual([
      "restoreFrame:77",
      "onException",
      "getMsg:live",
      "clearExn",
    ]);
  });

  it("handles non-Error JS thrown values without crashing in getExceptionMessage/getExceptionStack", () => {
    const { utils, getLastExternalExnId } = makeHarness();

    for (const [value, expectedMsg] of [
      ["raw string", "raw string"],
      [42, "42"],
      [null, "null"],
      [undefined, "undefined"],
      [{ message: "custom object" }, "custom object"],
    ] as const) {
      let thrown: unknown;
      try {
        utils.throwExternalException(value);
      } catch (e) {
        thrown = e;
      }
      // Round-tripping back to JS preserves the exact thrown value.
      expect(utils.unwrapWasmException(thrown)).toEqual(value);
      // getExceptionMessage and getExceptionStack never throw on non-Errors.
      const lastId = getLastExternalExnId();
      expect(utils.getExceptionMessage(lastId)).toEqual(expectedMsg);
      expect(utils.getExceptionStack(lastId)).toEqual("");
    }
  });

  it("clears GC pins on normal return from main and runCheckError", () => {
    const { utils, events } = makeHarness();

    expect(utils.main(["arg1"], "hello")).toEqual("");
    expect(events).toEqual(["skipMain", "clearPins"]);

    events.length = 0;
    expect(utils.runCheckError(() => 42)).toEqual(42);
    expect(events).toEqual(["clearPins"]);
  });

  it("defers GC pin clearing until outermost call across reentrant main/runCheckError/runWithGc", () => {
    const { utils, events } = makeHarness({
      skipMain: (u) => {
        events.push("outerMain:start");
        u.runCheckError(() => {
          events.push("innerRunCheckError:start");
          u.runWithGc(() => {
            events.push("innerRunWithGc");
            return 1;
          });
          events.push("innerRunCheckError:end");
        });
        events.push("outerMain:end");
      },
    });

    utils.main([], "");
    expect(events).toEqual([
      "skipMain",
      "outerMain:start",
      "innerRunCheckError:start",
      "innerRunWithGc",
      "destroyObstack",
      "innerRunCheckError:end",
      "outerMain:end",
      "clearPins",
    ]);
  });

  it("preserves outer main buffers and args across nested runCheckError calls", () => {
    const { utils } = makeHarness({
      skipMain: (u) => {
        u.log("before-");
        u.runCheckError(() => {
          u.log("inner");
        });
        expect(u.args).toEqual(["main", "--flag"]);
        expect(new TextDecoder().decode(u.readStdInBytes(5))).toEqual("input");
        u.log("after");
      },
    });

    expect(utils.main(["--flag"], "input")).toEqual("before-after");
  });

  it("preserves primary exception if SKIP_gc_clear_pins throws during unwind", () => {
    const { utils, cppTag, registerExn } = makeHarness({
      clearPinsThrows: () => {
        throw new Error("secondary clearPins failure");
      },
    });
    const excPtr = registerExn(909, "primary failure") as unknown as number;

    let caught: unknown;
    try {
      utils.runCheckError(() => {
        throw makeWasmException(cppTag, excPtr);
      });
    } catch (e) {
      caught = e;
    }

    expect(caught).toBeA(Error);
    expect((caught as Error).message).toEqual("primary failure");
  });
});
