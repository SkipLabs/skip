import { describe, it } from "node:test";
import { expect } from "earl";
import { SkipError } from "@skipruntime/core";
import {
  BaseEnvironment,
  loadWasmStreaming,
  run,
  type Environment,
  type ToWasmManager,
} from "@skip-wasm/std";

function encodeSection(id: number, payload: number[]): number[] {
  return [id, payload.length, ...payload];
}

function encodeString(s: string): number[] {
  const bytes = Array.from(new TextEncoder().encode(s));
  return [bytes.length, ...bytes];
}

function makeMinimalSkipWasm(): Uint8Array {
  const typeSection = encodeSection(1, [
    2,
    0x60,
    0x00,
    0x00, // type 0: () -> ()
    0x60,
    0x01,
    0x7f,
    0x00, // type 1: (i32) -> ()
  ]);
  const funcSection = encodeSection(3, [3, 1, 0, 0]);
  const memSection = encodeSection(5, [1, 0x00, 1]);
  const globalSection = encodeSection(6, [1, 0x7f, 0x00, 0x41, 0x00, 0x0b]);
  const exportSection = encodeSection(7, [
    5,
    ...encodeString("memory"),
    0x02,
    0,
    ...encodeString("__heap_base"),
    0x03,
    0,
    ...encodeString("SKIP_skstore_init"),
    0x00,
    0,
    ...encodeString("SKIP_initializeSkip"),
    0x00,
    1,
    ...encodeString("SKIP_skstore_end_of_init"),
    0x00,
    2,
  ]);
  const emptyBody = [2, 0, 0x0b];
  const codeSection = encodeSection(10, [
    3,
    ...emptyBody,
    ...emptyBody,
    ...emptyBody,
  ]);
  return new Uint8Array([
    0x00,
    0x61,
    0x73,
    0x6d,
    0x01,
    0x00,
    0x00,
    0x00,
    ...typeSection,
    ...funcSection,
    ...memSection,
    ...globalSection,
    ...exportSection,
    ...codeSection,
  ]);
}

const MINIMAL_WASM = makeMinimalSkipWasm();

function makeWasmResponse(
  bytes: Uint8Array,
  contentType = "application/wasm",
): Response {
  const stream = new ReadableStream<Uint8Array>({
    start(controller) {
      controller.enqueue(bytes);
      controller.close();
    },
  });
  return new Response(stream, {
    status: 200,
    headers: { "content-type": contentType },
  });
}

class StubEnv extends BaseEnvironment {
  readonly target = "browser" as const;
  fetchCalls = 0;
  fetchResponseCalls = 0;

  name(): string {
    return "stub";
  }

  fetch(): Promise<ArrayBuffer> {
    this.fetchCalls++;
    return Promise.resolve(MINIMAL_WASM.slice().buffer);
  }

  fetchResponse(): Promise<Response> {
    this.fetchResponseCalls++;
    return Promise.resolve(makeWasmResponse(MINIMAL_WASM));
  }
}

describe("loadWasmStreaming and run", () => {
  it("does not re-instantiate or re-run finishWasmInit when link.complete throws", async () => {
    let completeCalls = 0;
    const manager: ToWasmManager = {
      prepare: () => ({
        complete: () => {
          completeCalls++;
          throw new SkipError("init boom");
        },
      }),
    };

    const res = makeWasmResponse(MINIMAL_WASM);
    let caught: unknown;
    try {
      await loadWasmStreaming(Promise.resolve(res), [manager], new StubEnv());
    } catch (err) {
      caught = err;
    }

    expect(caught).toBeA(SkipError);
    expect((caught as Error).message).toEqual("init boom");
    expect(completeCalls).toEqual(1);
  });

  it("does not clone or double-buffer the response body on streaming compile success", async () => {
    const res = makeWasmResponse(MINIMAL_WASM);
    let cloneCalls = 0;
    res.clone = () => {
      cloneCalls++;
      throw new Error("res.clone() must not be called on streaming path");
    };

    let completeCalls = 0;
    const manager: ToWasmManager = {
      prepare: () => ({
        complete: () => {
          completeCalls++;
        },
      }),
    };

    await loadWasmStreaming(Promise.resolve(res), [manager], new StubEnv());
    expect(completeCalls).toEqual(1);
    expect(cloneCalls).toEqual(0);
  });

  it("does not clone, re-compile, or re-fetch on WebAssembly.CompileError", async () => {
    const res = makeWasmResponse(new Uint8Array([0, 1, 2, 3]));
    let cloneCalls = 0;
    let arrayBufferCalls = 0;
    res.clone = () => {
      cloneCalls++;
      throw new Error("res.clone() must not be called");
    };
    const origArrayBuffer = res.arrayBuffer.bind(res);
    res.arrayBuffer = () => {
      arrayBufferCalls++;
      return origArrayBuffer();
    };
    const env = new StubEnv();
    let fetchCalls = 0;
    env.fetch = () => {
      fetchCalls++;
      return Promise.resolve(MINIMAL_WASM.slice().buffer);
    };

    let caught: unknown;
    try {
      await loadWasmStreaming(
        Promise.resolve(res),
        [],
        env,
        undefined,
        "https://example.test/mod.wasm",
      );
    } catch (err) {
      caught = err;
    }

    expect(caught).toBeA(WebAssembly.CompileError);
    expect(cloneCalls).toEqual(0);
    expect(arrayBufferCalls).toEqual(0);
    expect(fetchCalls).toEqual(0);
  });

  it("falls back to arrayBuffer compile directly when compileStreaming fails before reading body", async () => {
    const origCompileStreaming = WebAssembly.compileStreaming;
    WebAssembly.compileStreaming = () =>
      Promise.reject(new TypeError("streaming disabled"));
    try {
      const res = makeWasmResponse(MINIMAL_WASM);
      let cloneCalls = 0;
      res.clone = () => {
        cloneCalls++;
        throw new Error("res.clone() must not be called");
      };
      let completeCalls = 0;
      const manager: ToWasmManager = {
        prepare: () => ({
          complete: () => {
            completeCalls++;
          },
        }),
      };

      await loadWasmStreaming(Promise.resolve(res), [manager], new StubEnv());
      expect(completeCalls).toEqual(1);
      expect(cloneCalls).toEqual(0);
    } finally {
      WebAssembly.compileStreaming = origCompileStreaming;
    }
  });

  it("falls back to env.fetch(url) when compileStreaming consumes body before non-CompileError", async () => {
    const origCompileStreaming = WebAssembly.compileStreaming;
    WebAssembly.compileStreaming = async (source) => {
      const r = await source;
      await r.arrayBuffer();
      throw new TypeError("streaming aborted mid-stream");
    };
    try {
      let fetchCalls = 0;
      const env = new StubEnv();
      env.fetch = () => {
        fetchCalls++;
        return Promise.resolve(MINIMAL_WASM.slice().buffer);
      };
      let completeCalls = 0;
      const manager: ToWasmManager = {
        prepare: () => ({
          complete: () => {
            completeCalls++;
          },
        }),
      };

      await loadWasmStreaming(
        Promise.resolve(makeWasmResponse(MINIMAL_WASM)),
        [manager],
        env,
        undefined,
        "https://example.test/mod.wasm",
      );
      expect(fetchCalls).toEqual(1);
      expect(completeCalls).toEqual(1);

      let caughtWithoutUrl: unknown;
      try {
        await loadWasmStreaming(
          Promise.resolve(makeWasmResponse(MINIMAL_WASM)),
          [],
          env,
        );
      } catch (err) {
        caughtWithoutUrl = err;
      }
      expect(caughtWithoutUrl).toBeA(TypeError);
    } finally {
      WebAssembly.compileStreaming = origCompileStreaming;
    }
  });

  it("uses fetchResponse for object-literal environments defining both fetch and fetchResponse", async () => {
    let fetchCalls = 0;
    let fetchResponseCalls = 0;
    const base = new StubEnv();
    const literalEnv: Environment = {
      shared: base.shared,
      disableWarnings: false,
      environment: [],
      target: "browser",
      name: () => "literal",
      fs: () => base.fileSystem,
      sys: () => base.system,
      timestamp: base.timestamp,
      decodeUTF8: base.decodeUTF8,
      encodeUTF8: base.encodeUTF8,
      base64Decode: base.base64Decode,
      base64Encode: base.base64Encode,
      crypto: base.crypto,
      onException: () => {},
      fetch: () => {
        fetchCalls++;
        return Promise.resolve(MINIMAL_WASM.slice().buffer);
      },
      fetchResponse: () => {
        fetchResponseCalls++;
        return Promise.resolve(makeWasmResponse(MINIMAL_WASM));
      },
    };

    await run(
      new URL("https://example.invalid/mod.wasm"),
      [],
      [],
      () => literalEnv,
    );
    expect(fetchResponseCalls).toEqual(1);
    expect(fetchCalls).toEqual(0);
  });

  it("honors an instance override of env.fetch over prototype fetchResponse", async () => {
    let overrideFetchCalls = 0;
    const env = new StubEnv();
    await run(
      new URL("https://example.invalid/mod.wasm"),
      [],
      [
        (e) => {
          e.fetch = () => {
            overrideFetchCalls++;
            return Promise.resolve(MINIMAL_WASM.slice().buffer);
          };
        },
      ],
      () => env,
    );
    expect(overrideFetchCalls).toEqual(1);
    expect(env.fetchResponseCalls).toEqual(0);
  });

  it("does not emit unhandledRejection when manager.prepare throws while responsePromise rejects", async () => {
    let unhandled: unknown = undefined;
    const onUnhandled = (reason: unknown) => {
      unhandled = reason;
    };
    process.once("unhandledRejection", onUnhandled);
    try {
      const responsePromise = new Promise<Response>((_, reject) =>
        setTimeout(() => reject(new Error("network down")), 10),
      );
      const badManager = {
        prepare() {
          throw new Error("prepare failed");
        },
      };
      let caught: unknown = undefined;
      try {
        await loadWasmStreaming(
          responsePromise,
          [
            badManager as unknown as Parameters<
              typeof loadWasmStreaming
            >[1][number],
          ],
          new StubEnv(),
        );
      } catch (err: unknown) {
        caught = err;
      }
      expect(caught instanceof Error).toEqual(true);
      await new Promise((r) => setTimeout(r, 30));
      expect(unhandled).toEqual(undefined);
    } finally {
      process.off("unhandledRejection", onUnhandled);
    }
  });

  it("cancels Response.body on non-OK status and compileStreaming fallback, and accepts MIME parameters", async () => {
    let cancelled = false;
    const bodyStream = new ReadableStream<Uint8Array>({
      start(controller) {
        controller.enqueue(MINIMAL_WASM);
      },
      cancel() {
        cancelled = true;
      },
    });
    const errRes = new Response(bodyStream, { status: 500, statusText: "Err" });
    let err: unknown = undefined;
    try {
      await loadWasmStreaming(Promise.resolve(errRes), [], new StubEnv());
    } catch (e: unknown) {
      err = e;
    }
    expect(err instanceof Error).toEqual(true);
    await new Promise((r) => setTimeout(r, 10));
    expect(cancelled).toEqual(true);

    // MIME essence with parameters must still use compileStreaming.
    const orig = WebAssembly.compileStreaming;
    let streamingCalls = 0;
    WebAssembly.compileStreaming = async (
      src: Response | PromiseLike<Response>,
    ) => {
      streamingCalls++;
      const r = await src;
      return WebAssembly.compile(await r.arrayBuffer());
    };
    try {
      const paramRes = makeWasmResponse(
        MINIMAL_WASM,
        "application/wasm; charset=binary",
      );
      await loadWasmStreaming(Promise.resolve(paramRes), [], new StubEnv());
      expect(streamingCalls).toEqual(1);
    } finally {
      WebAssembly.compileStreaming = orig;
    }
  });
});
