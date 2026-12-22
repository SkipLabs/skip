import { describe, it } from "node:test";
import { expect } from "earl";
import { Utils, type Environment } from "@skip-wasm/std";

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
  formatChain?: (skExc: number) => string | undefined;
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
  let nextExnPtr = 1000;

  function registerExn(id: number, message: string): number {
    messages.set(id, allocString(message));
    return id;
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
    SKIP_call0: () => 0,
    SKIP_getExceptionMessage: (skExc: number) => {
      events.push(`getMsg:${obstackAlive ? "live" : "dead"}`);
      return messages.get(skExc) ?? 0;
    },
    ...(opts?.formatChain
      ? {
          SKIP_formatExceptionChain: (skExc: number) => {
            const formatted = opts.formatChain!(skExc);
            return formatted !== undefined ? allocString(formatted) : 0;
          },
        }
      : {}),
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

  return {
    utils,
    cppTag,
    events,
    getLastExternalExnId: () => lastExternalExnId,
    setGcFrame: (f: number) => {
      gcFrame = f;
    },
    registerExn,
  };
}

describe("Native Wasm EH boundary (unwrapWasmException / throwExternalException)", () => {
  it("unwraps a __cpp_exception WebAssembly.Exception into SkError, invokes onException, and clears SKIP_clearExn", () => {
    const { utils, cppTag, events, registerExn } = makeHarness();
    const excPtr = registerExn(404, "boom from wasm");
    const wasmExn = makeWasmException(cppTag, excPtr);

    const unwrapped = utils.unwrapWasmException(wasmExn);
    expect(unwrapped).toBeA(Error);
    expect((unwrapped as Error).message).toEqual("boom from wasm");
    expect(events).toEqual(["onException", "getMsg:live", "clearExn"]);
  });

  it("uses SKIP_formatExceptionChain and preserves WebAssembly.Exception stack when present", () => {
    const { utils, cppTag, registerExn } = makeHarness({
      formatChain: () =>
        "WrappedException: outer\nCaused by: RuntimeError: inner",
    });
    const excPtr = registerExn(405, "outer");
    const wasmExn = makeWasmException(cppTag, excPtr) as { stack?: string };
    wasmExn.stack = "WebAssembly.Exception\n    at wasm_fn (<wasm>:1:2)";

    const unwrapped = utils.unwrapWasmException(wasmExn);
    expect(unwrapped).toBeA(Error);
    expect((unwrapped as Error).message).toEqual(
      "WrappedException: outer\nCaused by: RuntimeError: inner",
    );
    expect((unwrapped as Error).stack).toEqual(
      "Error: WrappedException: outer\nCaused by: RuntimeError: inner\n    at wasm_fn (<wasm>:1:2)",
    );
  });

  it("preserves Firefox SpiderMonkey Wasm hex-offset frames and skips V8 headers containing '@'", () => {
    const { utils, cppTag, registerExn } = makeHarness();

    // Firefox / SpiderMonkey Wasm stack ending in :0x<hex>
    const excPtr1 = registerExn(406, "ff boom");
    const ffExn = makeWasmException(cppTag, excPtr1) as { stack?: string };
    ffExn.stack =
      "fn@https://example.com/mod.wasm:wasm-function[12]:0x4a2f\ncaller@https://example.com/app.js:10:5";
    const unwrapped1 = utils.unwrapWasmException(ffExn) as Error;
    expect(unwrapped1.stack).toEqual(
      "Error: ff boom\nfn@https://example.com/mod.wasm:wasm-function[12]:0x4a2f\ncaller@https://example.com/app.js:10:5",
    );

    // V8 header line containing '@' and a port must not be treated as a frame
    const excPtr2 = registerExn(407, "v8 boom");
    const v8Exn = makeWasmException(cppTag, excPtr2) as { stack?: string };
    v8Exn.stack =
      "Error: connect user@db:5432\n    at connect (https://example.com/app.js:20:3)";
    const unwrapped2 = utils.unwrapWasmException(v8Exn) as Error;
    expect(unwrapped2.stack).toEqual(
      "Error: v8 boom\n    at connect (https://example.com/app.js:20:3)",
    );
  });

  it("round-trips JS errors through throwExternalException and unwrapWasmException", () => {
    const { utils, events, getLastExternalExnId } = makeHarness();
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

    expect(utils.getExceptionStack(getLastExternalExnId())).toEqual(
      original.stack ?? "",
    );

    const unwrapped = utils.unwrapWasmException(thrown);
    expect(unwrapped).toEqual(original);
    expect(events).toEqual(["onException", "getMsg:live", "clearExn"]);
  });

  it("re-throws an existing WebAssembly.Exception in throwExternalException without re-wrapping", () => {
    const { utils, cppTag, registerExn } = makeHarness();
    const excPtr = registerExn(505, "already wasm");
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
    const excPtr = registerExn(606, "gc unwind");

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
    const excPtr = registerExn(707, "reactive query fail");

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
    excPtrRef = registerExn(808, "init fail");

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

  it("preserves nested Wasm -> JS -> Wasm cause chains and stacks with cycle guard", () => {
    const { utils, cppTag, registerExn, getLastExternalExnId } = makeHarness({
      formatChain: (skExc) => {
        if (skExc === 901) {
          const extId = getLastExternalExnId();
          return `wasm outer\nCaused by: ExternalException: ${utils.getExceptionMessage(extId)}`;
        }
        return undefined;
      },
    });

    // 1. Inner Wasm exception escapes to JS
    const innerPtr = registerExn(900, "inner wasm boom");
    const innerWasmExn = makeWasmException(cppTag, innerPtr) as {
      stack?: string;
    };
    innerWasmExn.stack =
      "WebAssembly.Exception\n    at inner_wasm (<wasm>:1:10)";
    const innerJsErr = utils.unwrapWasmException(innerWasmExn) as Error;

    // 2. JS wraps inner Wasm error in a JS Error with `cause` and throws back into Wasm
    const midJsErr = new Error("js middleware failed") as Error & {
      cause?: unknown;
    };
    midJsErr.cause = innerJsErr;
    midJsErr.stack =
      "Error: js middleware failed\n    at middleware (app.js:20:5)";
    try {
      utils.throwExternalException(midJsErr);
    } catch {
      // caught inside Wasm and wrapped into outer Wasm exception 901
    }

    const extId = getLastExternalExnId();
    expect(utils.getExceptionMessage(extId)).toEqual(
      "js middleware failed\nCaused by: Error: inner wasm boom",
    );
    expect(utils.getExceptionStack(extId)).toEqual(
      "Error: js middleware failed\n    at middleware (app.js:20:5)\n" +
        "Caused by: Error: inner wasm boom\n    at inner_wasm (<wasm>:1:10)",
    );

    // 3. Outer Wasm exception escapes back to JS with the full chain
    const outerPtr = registerExn(901, "wasm outer");
    const outerWasmExn = makeWasmException(cppTag, outerPtr) as {
      stack?: string;
    };
    outerWasmExn.stack =
      "WebAssembly.Exception\n    at outer_wasm (<wasm>:2:30)";
    const outerJsErr = utils.unwrapWasmException(outerWasmExn) as Error;
    expect(outerJsErr.message).toEqual(
      "wasm outer\nCaused by: ExternalException: js middleware failed\nCaused by: Error: inner wasm boom",
    );
    expect(outerJsErr.stack).toEqual(
      "Error: wasm outer\nCaused by: ExternalException: js middleware failed\nCaused by: Error: inner wasm boom\n    at outer_wasm (<wasm>:2:30)",
    );

    // 4. Cyclic JS cause chain terminates cleanly
    const cyclic = new Error("loop") as Error & { cause?: unknown };
    cyclic.cause = cyclic;
    try {
      utils.throwExternalException(cyclic);
    } catch {
      // recorded in state.exceptions
    }
    expect(utils.getExceptionMessage(getLastExternalExnId())).toEqual(
      "loop\nCaused by: ... (cyclic cause)",
    );
  });
});
