import type * as Internal from "../skiplang-std/internal.js";
import type { Pointer, float, int, Nullable } from "../skiplang-std/index.js";
import { cloneIfProxy } from "../skiplang-std/index.js";

export type { float, int, Nullable, Pointer };

// Cast: @types/node types Uint8Array.buffer as ArrayBufferLike (= ArrayBuffer |
// SharedArrayBuffer), but APIs like WebAssembly.instantiate expect ArrayBuffer.
// Safe because Node's TextEncoder, Buffer, and Uint8Array constructors never use
// SharedArrayBuffer. Unsafe if buf was constructed over a SharedArrayBuffer.
// WARNING: Do NOT use on sliced Uint8Arrays (e.g. new Uint8Array(buf, offset, len))
// — .buffer returns the full backing ArrayBuffer, not the slice.
// Remove when @types/node narrows Uint8Array.buffer to ArrayBuffer.
export function toArrayBuffer(buf: Uint8Array): ArrayBuffer {
  return buf.buffer as ArrayBuffer;
}

export type ptr<InternalType extends Internal.T<any>> = Internal.Opaque<
  number,
  InternalType
> &
  Pointer<InternalType>;

export function toPtr<T extends Internal.T<any>>(pointer: Pointer<T>): ptr<T> {
  return pointer as ptr<T>;
}

export function toNullablePtr<T extends Internal.T<any>>(
  pointer: Nullable<Pointer<T>>,
): Nullable<ptr<T>> {
  return pointer ? (pointer as ptr<T>) : null;
}

export function toNullablePointer<T extends Internal.T<any>>(
  ptrVal: Nullable<ptr<T>>,
): Nullable<Pointer<T>> {
  return ptrVal !== null && ptrVal != 0 ? ptrVal : null;
}

export enum Stream {
  OUT,
  ERR,
  DEBUG,
}

export class State {
  exceptionId = 0;
  exceptions = new Map<int, Exception>();
}

export class Exception {
  id: int;
  err: Error;

  constructor(err: Error, state: State) {
    this.id = ++state.exceptionId;
    this.err = err;
    state.exceptions.set(this.id, this);
  }
}

class SkRuntimeExit extends Error {
  code: int;

  constructor(code: int, message?: string) {
    super(message ?? `Runtime exit with code: ${code}`);
    this.code = code;
  }
}

class SkError extends Error {}

export interface Shared {
  getName: () => string;
}

const O_RDONLY = 0;
const O_WRONLY = 1;
const O_RDWR = 2;
const O_CREAT = 100;
const O_EXCL = 200;
const O_TRUNC = 1000;
const O_APPEND = 4000;

export class Options {
  constructor(
    public read: boolean = true,
    public write: boolean = false,
    public append: boolean = false,
    public truncate: boolean = false,
    public create: boolean = true,
    public create_new: boolean = false,
  ) {}

  static w() {
    return new Options(false, true);
  }

  toFlags() {
    let res: number;
    if (this.read && this.write) {
      res = O_RDWR;
    } else if (this.read) {
      res = O_RDONLY;
    } else if (this.write) {
      res = O_WRONLY;
    } else {
      return -1;
    }

    if (this.append) {
      res |= O_APPEND;
    }
    if (this.truncate) {
      res |= O_TRUNC;
    }
    if (this.create) {
      res |= O_CREAT;
    }
    if (this.create_new) {
      res |= O_EXCL;
    }
    return res;
  }

  static fromFlags(flags: int) {
    const is = (flags: int, value: int) => {
      return (flags & value) == value;
    };
    return new Options(
      !is(flags, O_WRONLY),
      is(flags, O_WRONLY) || is(flags, O_RDWR),
      is(flags, O_APPEND),
      is(flags, O_TRUNC),
      is(flags, O_CREAT),
      is(flags, O_EXCL),
    );
  }
}

export interface FileSystem {
  openFile(filename: string, flags: Options, mode: int): number;
  closeFile(fd: int): void;
  watchFile(filename: string, f: (change: string) => void): void;
  writeToFile(fd: int, content: string): void;
  appendToFile(filename: string, content: string): void;
  write(fd: int, content: string): int;
  read(fd: int, len: int): string | null;
  readBytes?(fd: int, len: int): Uint8Array;
  exists(filename: string): boolean;
}

export interface System {
  setenv(name: string, value: string): void;
  getenv(name: string): string | null;
  unsetenv(name: string): void;
}

export type RuntimeTarget = "browser" | "node" | "bun";

export interface Environment {
  shared: Map<string, Shared>;
  name: () => string;
  target?: RuntimeTarget;
  disableWarnings: boolean;
  environment: string[];
  timestamp: () => float;
  decodeUTF8: (utf8: ArrayBuffer | Uint8Array) => string;
  encodeUTF8: (str: string) => Uint8Array;
  onException: () => void;
  base64Decode: (base64: string) => Uint8Array;
  base64Encode: (toEncode: string, url?: boolean) => string;
  fs: () => FileSystem;
  sys: () => System;
  crypto: () => Crypto;
  fetch: (url: URL | string) => Promise<Uint8Array | ArrayBuffer>;
  fetchResponse?: (url: URL | string) => Promise<Response>;
}

export interface Memory {
  buffer: ArrayBuffer;
  grow?: (delta: number) => number;
}

interface WasmTag {
  readonly __wasmTagBrand?: never;
}

interface WasmException {
  is(tag: WasmTag): boolean;
  getArg(tag: WasmTag, index: number): unknown;
}

type WasmExceptionCtor = new (...args: unknown[]) => WasmException;
type WasmTagCtor = new (...args: unknown[]) => WasmTag;

function isWasmException(exn: unknown): exn is WasmException {
  const Ctor = (WebAssembly as unknown as { Exception?: WasmExceptionCtor })
    .Exception;
  return typeof Ctor === "function" && exn instanceof Ctor;
}

function isWasmTag(tag: unknown): tag is WasmTag {
  const Ctor = (WebAssembly as unknown as { Tag?: WasmTagCtor }).Tag;
  return typeof Ctor === "function" && tag instanceof Ctor;
}

interface Exported {
  SKIP_throw_EndOfFile: () => void;
  SKIP_String_byteSize: (strPtr: ptr<Internal.String>) => int;
  SKIP_Obstack_alloc: (size: int) => ptr<Internal.Raw>;
  SKIP_new_Obstack: () => ptr<Internal.Obstack>;
  SKIP_destroy_Obstack: (pos: ptr<Internal.Obstack>) => void;
  sk_string_create: (
    addr: ptr<Internal.Raw>,
    size: int,
  ) => ptr<Internal.String>;
  sk_string_alloc?: (size: int) => ptr<Internal.String>;
  sk_string_set_hash?: (strPtr: ptr<Internal.String>) => void;
  SKIP_createByteArray: (size: int) => ptr<Internal.Array<Internal.Byte>>;
  SKIP_createFloatArray: (size: int) => ptr<Internal.Array<Internal.Float>>;
  SKIP_createUInt32Array: (size: int) => ptr<Internal.Array<Internal.UInt32>>;
  SKIP_getArraySize: <Ty>(skArray: ptr<Internal.Array<Internal.T<Ty>>>) => int;
  SKIP_call0: <Ret>(
    fnc: ptr<Internal.Function<Internal.Void, Internal.T<Ret>>>,
  ) => ptr<Internal.T<Ret>>;
  SKIP_skstore_init: (size: int) => void;
  SKIP_initializeSkip: () => void;
  SKIP_skstore_end_of_init: () => void;
  SKIP_throwExternalException?: (exc: int) => void;
  SKIP_clearExn?: () => void;
  SKIP_getExceptionMessage: (
    skExc: ptr<Internal.Exception>,
  ) => ptr<Internal.String>;
  SKIP_formatExceptionChain?: (
    skExc: ptr<Internal.Exception>,
  ) => ptr<Internal.String>;
  SKIP_get_persistent_size: () => int;
  SKIP_get_version: () => number;
  SKIP_reanchor_heap_end?: () => void;
  SKIP_gc_get_frame?: () => int;
  SKIP_gc_restore_frame?: (frame: int) => void;
  SKIP_gc_pin?: (ptr: int) => void;
  SKIP_gc_clear_pins?: () => void;
  skip_main: () => void;
  memory: Memory;
  __heap_base: number;
  __cpp_exception?: WasmTag;
}

export interface WasmSupplier {
  completeWasm: (wasm: object, utils: Utils) => void;
}

function utf8Encode(str: string): Uint8Array {
  return new TextEncoder().encode(str);
}

export type Main = (new_args: string[], new_stdin: string) => string;

export type App = {
  environment: Environment;
  main: Main;
};

export class Utils {
  private readonly exports: Exported;
  private readonly env: Environment;
  private readonly state: State;
  private readonly states: Map<string, any>;

  args: string[];
  private current_stdin: number;
  private stdin: Uint8Array;
  private stdout: string[];
  private stderr: string[];
  private stddebug: string[];
  private readonly mainFn?: string;
  private exception?: Error;
  private wasmCallDepth: number = 0;

  exit = (code: int) => {
    const message =
      code != 0 && this.stderr.length > 0 ? this.stderr.join("") : undefined;
    throw new SkRuntimeExit(code, message);
  };

  constructor(exports: WebAssembly.Exports, env: Environment, mainFn?: string) {
    this.states = new Map();
    this.args = [];
    this.current_stdin = 0;
    this.stdin = utf8Encode("");
    this.stdout = [];
    this.stderr = [];
    this.stddebug = [];
    this.exports = exports as any as Exported;
    this.env = env;
    this.state = new State();
    this.mainFn = mainFn;
  }
  log = (str: string, kind?: Stream, newLine: boolean = false) => {
    kind = kind ?? Stream.OUT;
    str += newLine ? "\n" : "";
    if (kind == Stream.DEBUG) {
      // Flush buffered this.stddebug output at newlines
      const idx = str.lastIndexOf("\n");
      if (idx == -1) this.stddebug.push(str);
      else {
        console.error(this.stddebug.join("") + str.slice(0, idx));
        this.stddebug = [str.slice(idx + 1)];
      }
    } else if (kind == Stream.ERR) {
      this.stderr.push(str);
    } else {
      this.stdout.push(str);
    }
  };
  sklog = (
    strPtr: ptr<Internal.String>,
    kind?: Stream,
    newLine: boolean = false,
  ) => {
    const str = this.importString(strPtr);
    this.log(str, kind, newLine);
  };

  private saveMainEnvironment = () => ({
    args: this.args,
    exception: this.exception,
    current_stdin: this.current_stdin,
    stdin: this.stdin,
    stdout: this.stdout,
    stderr: this.stderr,
    stddebug: this.stddebug,
  });

  private restoreMainEnvironment = (
    saved: ReturnType<Utils["saveMainEnvironment"]>,
  ) => {
    this.args = saved.args;
    this.exception = saved.exception;
    this.current_stdin = saved.current_stdin;
    this.stdin = saved.stdin;
    this.stdout = saved.stdout;
    this.stderr = saved.stderr;
    this.stddebug = saved.stddebug;
  };

  private clearGcPins = (preservePrimaryError: boolean) => {
    if (!preservePrimaryError) {
      this.exports.SKIP_gc_clear_pins?.();
      return;
    }
    try {
      this.exports.SKIP_gc_clear_pins?.();
    } catch {
      // Do not mask the primary exception while unwinding.
    }
  };

  clearMainEnvironment = (new_args: string[] = [], new_stdin: string = "") => {
    this.args = [this.mainFn ?? "main"].concat(new_args);
    this.exception = undefined;
    this.current_stdin = 0;
    this.stdin = utf8Encode(new_stdin);
    this.stdout = [];
    this.stderr = [];
    this.stddebug = [];
  };

  // Runs a Wasm entrypoint and checks for errors. Callers must not return an
  // unimported Wasm GC pointer: outermost return clears all GC pins.
  runCheckError = <T>(fn: () => T) => {
    const savedEnv =
      this.wasmCallDepth > 0 ? this.saveMainEnvironment() : undefined;
    this.clearMainEnvironment();
    const savedGCFrame = this.exports.SKIP_gc_get_frame?.();
    this.wasmCallDepth++;
    let hasPrimaryError = false;
    try {
      let res: T;
      try {
        res = fn();
      } catch (exn) {
        hasPrimaryError = true;
        if (savedGCFrame !== undefined) {
          this.exports.SKIP_gc_restore_frame?.(savedGCFrame);
        }
        throw this.unwrapWasmException(exn);
      } finally {
        this.wasmCallDepth--;
        if (this.wasmCallDepth === 0) {
          this.clearGcPins(hasPrimaryError);
        }
      }
      if (this.stddebug.length > 0) {
        console.log(this.stddebug.join(""));
      }
      if (this.stderr.length > 0) {
        const error = new Error(this.stderr.join(""));
        (error as any).cause = this.exception;
        throw error;
      }
      return res;
    } finally {
      if (savedEnv !== undefined) {
        this.restoreMainEnvironment(savedEnv);
      }
    }
  };

  main = (new_args: string[], new_stdin: string) => {
    const savedEnv =
      this.wasmCallDepth > 0 ? this.saveMainEnvironment() : undefined;
    let exitCode = 0;
    this.clearMainEnvironment(new_args, new_stdin);
    const savedGCFrame = this.exports.SKIP_gc_get_frame?.();
    this.wasmCallDepth++;
    let hasPrimaryError = false;
    try {
      try {
        if (!this.mainFn) {
          this.exports.skip_main();
        } else {
          // @ts-expect-error: Element implicitly has an 'any' type because expression of type 'string' can't be used to index type 'Exported'.
          const mainFn = this.exports[this.mainFn];
          // eslint-disable-next-line @typescript-eslint/no-unsafe-call
          mainFn();
        }
      } catch (exn) {
        if (savedGCFrame !== undefined) {
          this.exports.SKIP_gc_restore_frame?.(savedGCFrame);
        }
        const unwrapped = this.unwrapWasmException(exn);
        if (unwrapped instanceof SkRuntimeExit) {
          exitCode = unwrapped.code;
        } else {
          hasPrimaryError = true;
          if (
            this.exception &&
            this.exception != unwrapped &&
            typeof unwrapped === "object" &&
            unwrapped !== null
          )
            (unwrapped as any).cause = this.exception;
          throw unwrapped;
        }
      } finally {
        this.wasmCallDepth--;
        if (this.wasmCallDepth === 0) {
          this.clearGcPins(hasPrimaryError);
        }
      }
      if (this.stddebug.length > 0) {
        console.log(this.stddebug.join(""));
      }
      if (exitCode != 0 || this.stderr.length > 0) {
        const message =
          this.stderr.length > 0 ? this.stderr.join("") : undefined;
        let tmp = "";
        const lines: string[] = [];
        message?.split("\n").forEach((line) => {
          const matches = [...line.matchAll(/external:([0-9]+)/g)].sort(
            (v1: string[], v2: string[]) => {
              const i1 = parseInt(v1[1]!); // matched regexp has a pair of parens
              const i2 = parseInt(v2[1]!);
              if (i2 < i1) {
                return 1;
              }
              if (i2 > i1) {
                return -1;
              }
              return 0;
            },
          );
          if (matches.length > 0) {
            matches.forEach((match) => {
              line = line.replace(match[0], "");
            });
            tmp = line;
          } else {
            lines.push(tmp + line);
            tmp = "";
          }
        });
        if (tmp != "") {
          lines.push(tmp);
        }
        const error = new SkRuntimeExit(exitCode, lines.join("\n").trim());
        (error as any).cause = this.exception;
        throw error;
      }
      return this.stdout.join("");
    } finally {
      if (savedEnv !== undefined) {
        this.restoreMainEnvironment(savedEnv);
      }
    }
  };

  importOptString = (strPtr: ptr<Internal.String>) => {
    if (strPtr > 0) {
      return this.importString(strPtr);
    }
    return null;
  };
  importString = (strPtr: ptr<Internal.String>) => {
    const size = this.exports.SKIP_String_byteSize(strPtr);
    const utf8 = new Uint8Array(this.exports.memory.buffer, strPtr, size);
    return this.env.decodeUTF8(utf8);
  };
  exportString = (s: string): ptr<Internal.String> => {
    const tmp = new Uint8Array(s.length * 3);
    let i = 0;
    for (let ci = 0; ci != s.length; ci++) {
      let c = s.charCodeAt(ci);
      if (c < 128) {
        tmp[i++] = c;
        continue;
      }
      if (c < 2048) {
        tmp[i++] = (c >> 6) | 192;
      } else {
        if (c > 0xd7ff && c < 0xdc00) {
          if (++ci >= s.length)
            throw new Error("UTF-8 encode: incomplete surrogate pair");
          const c2 = s.charCodeAt(ci);
          if (c2 < 0xdc00 || c2 > 0xdfff)
            throw new Error(
              `UTF-8 encode: second surrogate character 0x${c2.toString(16)} at index ${ci} out of range`,
            );
          c = 0x10000 + ((c & 0x03ff) << 10) + (c2 & 0x03ff);
          tmp[i++] = (c >> 18) | 240;
          tmp[i++] = ((c >> 12) & 63) | 128;
        } else tmp[i++] = (c >> 12) | 224;
        tmp[i++] = ((c >> 6) & 63) | 128;
      }
      tmp[i++] = (c & 63) | 128;
    }
    // Allocate a valid Skip String directly (single allocation, no unrooted
    // headerless scratch buffer in the local-GC heap) when the Wasm module
    // exports `sk_string_alloc` + `sk_string_set_hash`.
    if (this.exports.sk_string_alloc && this.exports.sk_string_set_hash) {
      const strPtr = this.exports.sk_string_alloc(i);
      new Uint8Array(this.exports.memory.buffer, strPtr, i).set(
        tmp.subarray(0, i),
      );
      this.exports.sk_string_set_hash(strPtr);
      this.exports.SKIP_gc_pin?.(strPtr);
      return strPtr;
    }
    const addr = this.exports.SKIP_Obstack_alloc(i);
    new Uint8Array(this.exports.memory.buffer, addr, i).set(tmp.subarray(0, i));
    const strPtr = this.exports.sk_string_create(addr, i);
    this.exports.SKIP_gc_pin?.(strPtr);
    return strPtr;
  };
  importBytes = (
    skArray: ptr<Internal.Array<Internal.Byte>>,
    sizeof: int = 1,
  ) => {
    const size = this.exports.SKIP_getArraySize(skArray) * sizeof;
    const skData = new Uint8Array(this.exports.memory.buffer, skArray, size);
    const copy = new Uint8Array(size);
    copy.set(skData);
    return copy;
  };
  importBytes2 = (skBytes: ptr<Internal.T<any>>, size: int = 1) => {
    const skData = new Uint8Array(this.exports.memory.buffer, skBytes, size);
    const copy = new Uint8Array(size);
    copy.set(skData);
    return copy;
  };
  exportBytes = (view: Uint8Array) => {
    const skArray = this.exports.SKIP_createByteArray(view.byteLength);
    const data = new Uint8Array(
      this.exports.memory.buffer,
      skArray,
      view.byteLength,
    );
    data.set(view);
    this.exports.SKIP_gc_pin?.(skArray);
    return skArray;
  };
  exportBytes2 = (view: Uint8Array, skBytes: ptr<Internal.T<any>>) => {
    const data = new Uint8Array(
      this.exports.memory.buffer,
      skBytes,
      view.byteLength,
    );
    data.set(view);
  };
  importUInt32s = (skArray: ptr<Internal.Array<Internal.UInt32>>) => {
    const size = this.exports.SKIP_getArraySize(skArray);
    const skData = new Uint32Array(this.exports.memory.buffer, skArray, size);
    const copy = new Uint32Array(size);
    copy.set(skData);
    return copy;
  };

  exportUInt32s(array: Uint32Array) {
    const skArray = this.exports.SKIP_createUInt32Array(array.length);
    const skData = new Uint32Array(
      this.exports.memory.buffer,
      skArray,
      array.length,
    );
    skData.set(array);
    this.exports.SKIP_gc_pin?.(skArray);
    return skArray;
  }
  importFloats = (skArray: ptr<Internal.Array<Internal.Float>>) => {
    const size = this.exports.SKIP_getArraySize(skArray);
    const skData = new Float64Array(this.exports.memory.buffer, skArray, size);
    const copy = new Float64Array(size);
    copy.set(skData);
    return copy;
  };

  exportFloats(array: Float64Array) {
    const skArray = this.exports.SKIP_createFloatArray(array.length);
    const skData = new Float64Array(
      this.exports.memory.buffer,
      skArray,
      array.length,
    );
    skData.set(array);
    this.exports.SKIP_gc_pin?.(skArray);
    return skArray;
  }
  call = <Ret>(
    fnId: ptr<Internal.Function<Internal.Void, Internal.T<Ret>>>,
  ): ptr<Internal.T<Ret>> => {
    const savedGCFrame = this.exports.SKIP_gc_get_frame?.();
    try {
      return this.exports.SKIP_call0(fnId);
    } catch (exn) {
      if (savedGCFrame !== undefined) {
        this.exports.SKIP_gc_restore_frame?.(savedGCFrame);
      }
      throw exn;
    }
  };
  getBytesFromBuffer = (dataPtr: ptr<Internal.T<any>>, length: int) => {
    return new Uint8ClampedArray(this.exports.memory.buffer, dataPtr, length);
  };
  init = () => {
    const heapBase = this.exports.__heap_base.valueOf();
    const size = this.exports.memory.buffer.byteLength - heapBase;
    const savedGCFrame = this.exports.SKIP_gc_get_frame?.();
    try {
      this.exports.SKIP_skstore_init(size);
      this.exports.SKIP_initializeSkip();
      this.exports.SKIP_skstore_end_of_init();
    } catch (exn) {
      if (savedGCFrame !== undefined) {
        this.exports.SKIP_gc_restore_frame?.(savedGCFrame);
      }
      throw this.unwrapWasmException(exn);
    }
  };
  deleteException = (exc: int) => {
    this.state.exceptions.delete(exc);
  };

  private static safeGetProp(obj: unknown, key: string): unknown {
    if (typeof obj !== "object" || obj === null) {
      return undefined;
    }
    try {
      return (obj as Record<string, unknown>)[key];
    } catch {
      return undefined;
    }
  }

  private static safeToString(val: unknown): string {
    try {
      return String(val);
    } catch {
      return "[unstringifiable value]";
    }
  }

  private static safeIsError(val: unknown): boolean {
    try {
      return val instanceof Error;
    } catch {
      return false;
    }
  }

  private static formatSingleJsError(err: unknown): string {
    const msg = Utils.safeGetProp(err, "message");
    if (typeof msg === "string") {
      return msg;
    }
    return Utils.safeToString(err);
  }

  private static formatWasmStack(
    name: string,
    message: string,
    wasmStack: string,
  ): string | null {
    const lines = wasmStack.split("\n");
    const firstFrame = lines.findIndex(
      (line) =>
        /^\s+at\s/.test(line) ||
        /^[^@\s]*@(?:\[(?:native|wasm) code\]|.+:(?:\d+(?::\d+)?|0x[0-9a-f]+))\s*$/i.test(
          line,
        ),
    );
    if (firstFrame < 0) {
      return null;
    }
    return `${name}: ${message}\n${lines.slice(firstFrame).join("\n")}`;
  }

  getExceptionMessage = (exc: int): string => {
    const entry = this.state.exceptions.get(exc);
    if (!entry) {
      return "Unknown";
    }
    const parts: string[] = [Utils.formatSingleJsError(entry.err)];
    const seen = new Set<unknown>([entry.err]);
    let cur: unknown = entry.err;
    let depth = 0;
    while (typeof cur === "object" && cur !== null && depth < 32) {
      const cause = Utils.safeGetProp(cur, "cause");
      if (cause === undefined || cause === null) {
        break;
      }
      if (seen.has(cause)) {
        parts.push("Caused by: ... (cyclic cause)");
        break;
      }
      seen.add(cause);
      const causeName = Utils.safeIsError(cause)
        ? Utils.safeGetProp(cause, "name")
        : undefined;
      const name =
        typeof causeName === "string" && causeName.length > 0
          ? `${causeName}: `
          : "";
      parts.push(`Caused by: ${name}${Utils.formatSingleJsError(cause)}`);
      cur = cause;
      depth++;
    }
    return parts.join("\n");
  };

  getExceptionStack = (exc: int): string => {
    const entry = this.state.exceptions.get(exc);
    if (!entry) {
      return "";
    }
    const parts: string[] = [];
    const seen = new Set<unknown>();
    let cur: unknown = entry.err;
    let depth = 0;
    while (cur !== undefined && cur !== null && depth < 32) {
      if (seen.has(cur)) {
        break;
      }
      seen.add(cur);
      const stack = Utils.safeGetProp(cur, "stack");
      if (typeof stack === "string" && stack.length > 0) {
        parts.push(depth === 0 ? stack : `Caused by: ${stack}`);
      }
      const next = Utils.safeGetProp(cur, "cause");
      if (next !== undefined && next !== null) {
        cur = next;
        depth++;
      } else {
        break;
      }
    }
    return parts.join("\n");
  };

  getErrorObject = (skExc: ptr<Internal.Exception>): Error => {
    if (skExc == 0) {
      return new Error("SKStore Internal error");
    }
    this.exports.SKIP_gc_pin?.(skExc);
    let message = this.importString(
      this.exports.SKIP_getExceptionMessage(skExc),
    );
    let errStack: string | undefined;
    const lines = message.split("\n");
    if (lines[0]!.startsWith("external:")) {
      // only "".split("") is the empty array
      const external = lines.shift()!;
      const id = parseInt(external.substring(9));
      if (this.state.exceptions.has(id)) {
        message = this.getExceptionMessage(id);
        errStack = this.getExceptionStack(id) || undefined;
      } else if (message.trim() == "") {
        message = "SKStore Internal error";
      }
    } else if (this.exports.SKIP_formatExceptionChain) {
      const savedGCFrame = this.exports.SKIP_gc_get_frame?.();
      try {
        const formatted = this.exports.SKIP_formatExceptionChain(skExc);
        if (formatted != 0) {
          message = this.importString(formatted);
        }
      } catch {
        if (savedGCFrame !== undefined) {
          this.exports.SKIP_gc_restore_frame?.(savedGCFrame);
        }
        this.exports.SKIP_clearExn?.();
        // Fall back to the already-extracted base message.
      }
    }
    const error = new Error(message);
    if (errStack) {
      error.stack = errStack;
    }
    if (this.exception) {
      Object.defineProperty(error, "cause", {
        enumerable: true,
        writable: true,
        value: this.exception,
      });
    }
    return error;
  };

  getPersistentSize = () => this.exports.SKIP_get_persistent_size();
  getVersion = () => this.exports.SKIP_get_version();
  getMemoryBuffer = () => this.exports.memory.buffer;
  growMemory = (delta: number): number => {
    if (!this.exports.memory.grow) {
      throw new Error("Wasm memory does not support grow");
    }
    return this.exports.memory.grow(delta);
  };
  reanchorHeapEnd = () => {
    this.exports.SKIP_reanchor_heap_end?.();
  };

  readStdInBytes = (len: int): Uint8Array => {
    if (len <= 0 || this.current_stdin >= this.stdin.length) {
      return new Uint8Array(0);
    }
    const end = Math.min(this.current_stdin + len, this.stdin.length);
    const slice = this.stdin.subarray(this.current_stdin, end);
    this.current_stdin = end;
    return slice;
  };

  unwrapWasmException = (exn: unknown): unknown => {
    const tag = this.exports.__cpp_exception;
    if (isWasmException(exn) && isWasmTag(tag) && exn.is(tag)) {
      this.env.onException();
      const skExc = exn.getArg(tag, 0) as ptr<Internal.Exception>;
      try {
        if (skExc == 0) {
          return new SkError("SKStore Internal error");
        }
        this.exports.SKIP_gc_pin?.(skExc);
        const skMessage = this.exports.SKIP_getExceptionMessage(skExc);
        let message =
          skMessage != 0
            ? this.importString(skMessage)
            : "SKStore Internal error";
        const lines = message.split("\n");
        if (lines[0]!.startsWith("external:")) {
          const external = lines.shift()!;
          message = lines.join("\n");
          const id = parseInt(external.substring(9));
          if (this.state.exceptions.has(id)) {
            return this.state.exceptions.get(id)!.err;
          } else if (message.trim() == "") {
            message = "SKStore Internal error";
          }
        } else if (this.exports.SKIP_formatExceptionChain) {
          const savedGCFrame = this.exports.SKIP_gc_get_frame?.();
          try {
            const formatted = this.exports.SKIP_formatExceptionChain(skExc);
            if (formatted != 0) {
              message = this.importString(formatted);
            }
          } catch {
            if (savedGCFrame !== undefined) {
              this.exports.SKIP_gc_restore_frame?.(savedGCFrame);
            }
            // Fall back to the already-extracted base message (finally clears exn).
          }
        }
        const err = new SkError(message);
        const wasmStack = (exn as { stack?: string }).stack;
        if (typeof wasmStack === "string" && wasmStack.length > 0) {
          const formattedStack = Utils.formatWasmStack(
            err.name,
            message,
            wasmStack,
          );
          if (formattedStack !== null) {
            err.stack = formattedStack;
          }
        }
        return err;
      } finally {
        this.exports.SKIP_clearExn?.();
      }
    }
    return exn;
  };

  throwExternalException = (err: unknown): never => {
    if (isWasmException(err)) {
      // eslint-disable-next-line @typescript-eslint/only-throw-error
      throw err;
    }
    if (this.exports.SKIP_throwExternalException) {
      const exception = new Exception(err as Error, this.state);
      this.exports.SKIP_throwExternalException(exception.id);
    }
    throw err;
  };

  runWithGc = <T>(fn: () => T) => {
    const isOutermost = this.wasmCallDepth === 0;
    if (isOutermost) {
      this.stddebug = [];
    }
    const obsPos = this.exports.SKIP_new_Obstack();
    const savedGCFrame = this.exports.SKIP_gc_get_frame?.();
    let obsDestroyed = false;
    const destroyObstackOnce = () => {
      if (!obsDestroyed) {
        obsDestroyed = true;
        this.exports.SKIP_destroy_Obstack(obsPos);
      }
    };
    this.wasmCallDepth++;
    try {
      // clone must be done before SKIP_destroy_Obstack
      const res = cloneIfProxy(fn());
      if (this.wasmCallDepth === 1) {
        this.clearGcPins(false);
      }
      destroyObstackOnce();
      return res;
    } catch (ex) {
      if (savedGCFrame !== undefined) {
        this.exports.SKIP_gc_restore_frame?.(savedGCFrame);
      }
      // Unwrap before destroying the obstack while skExc is still live, and
      // always clear pins + destroy obsPos once even if unwrapping throws.
      try {
        const unwrapped = this.unwrapWasmException(ex);
        throw unwrapped;
      } finally {
        if (this.wasmCallDepth === 1) {
          this.clearGcPins(true);
        }
        destroyObstackOnce();
      }
    } finally {
      this.wasmCallDepth--;
      if (this.wasmCallDepth === 0 && this.stddebug.length > 0) {
        const out = this.stddebug.join("");
        this.stddebug = [];
        console.log(out);
      }
    }
  };

  getState<T>(name: string, create: () => T): T {
    let state = this.states.get(name);
    if (state == undefined) {
      state = create();
      this.states.set(name, state);
    }
    return state as T;
  }
}

export interface Links {
  complete: (utils: Utils, exports: object) => void;
}

export interface ToWasmManager {
  prepare: (wasm: object) => Links | null;
}

export type ModuleInit = (e: Environment) => Promise<ToWasmManager>;
export type EnvInit = (e: Environment) => void;

export function resolve(path: string) {
  const elements = import.meta.url.split("/");
  elements.pop();
  const pelems = path.split("/");
  pelems.forEach((e) => {
    if (e == "..") {
      if (elements.length == 1) {
        throw new Error("Invalid path: " + path);
      } else {
        elements.pop();
      }
    } else if (e != ".") {
      elements.push(e);
    }
  });
  return elements.join("/");
}

export function trimEndChar(str: string, ch: string) {
  let end = str.length;
  while (end > 0 && str[end - 1] === ch) --end;
  return end < str.length ? str.substring(0, end) : str;
}

export function humanSize(bytes: int) {
  const thresh = 1024;
  if (Math.abs(bytes) < thresh) {
    return `${bytes} B`;
  }

  const units = ["kB", "MB", "GB", "TB", "PB", "EB", "ZB", "YB"];
  let u = -1;
  const r = 10 ** 1;
  do {
    bytes /= thresh;
    ++u;
  } while (
    Math.round(Math.abs(bytes) * r) / r >= thresh &&
    u < units.length - 1
  );

  return `${bytes.toFixed(1)} ${units[u]}`;
}

function finishWasmInit(
  instance: WebAssembly.Instance,
  links: (Links | null)[],
  environment: Environment,
  main?: string,
) {
  const exports = instance.exports;
  const utils = new Utils(exports, environment, main);
  utils.init();
  links.forEach((link) => {
    if (link) {
      link.complete(utils, exports);
    }
  });
  return { environment: environment, main: utils.main };
}

export function loadWasm(
  buffer: ArrayBuffer | Uint8Array,
  managers: ToWasmManager[],
  environment: Environment,
  main?: string,
) {
  const wasm = {};
  const links = managers.map((manager) => manager.prepare(wasm));
  const bytes = buffer instanceof ArrayBuffer ? buffer : toArrayBuffer(buffer);
  return WebAssembly.instantiate(bytes, { env: wasm }).then((result) =>
    finishWasmInit(result.instance, links, environment, main),
  );
}

async function compileWasmFromResponse(
  res: Response,
  environment: Environment,
  url?: URL | string,
): Promise<WebAssembly.Module> {
  if (typeof WebAssembly.compileStreaming === "function") {
    const contentType = (res.headers.get("content-type") ?? "")
      .split(";", 1)[0]!
      .trim()
      .toLowerCase();
    if (contentType === "application/wasm") {
      try {
        return await WebAssembly.compileStreaming(res);
      } catch (err) {
        if (err instanceof WebAssembly.CompileError) {
          throw err;
        }
        if (!res.bodyUsed && !res.body?.locked) {
          const bytes = await res.arrayBuffer();
          return await WebAssembly.compile(bytes);
        }
        if (res.body && !res.body.locked) {
          void res.body.cancel().catch(() => {});
        }
        if (url !== undefined) {
          const fetched = await environment.fetch(url);
          const bytes =
            fetched instanceof ArrayBuffer
              ? fetched
              : fetched.byteOffset === 0 &&
                  fetched.byteLength === fetched.buffer.byteLength
                ? toArrayBuffer(fetched)
                : fetched.slice().buffer;
          return await WebAssembly.compile(bytes);
        }
        throw err;
      }
    }
  }
  const bytes = await res.arrayBuffer();
  return await WebAssembly.compile(bytes);
}

export async function loadWasmStreaming(
  responsePromise: Promise<Response>,
  managers: ToWasmManager[],
  environment: Environment,
  main?: string,
  url?: URL | string,
) {
  const res = await responsePromise;
  if (!res.ok) {
    void res.body?.cancel().catch(() => {});
    const label = res.url || (url !== undefined ? String(url) : "<unknown>");
    throw new Error(
      `Failed to fetch Wasm module (${res.status} ${res.statusText}): ${label}`,
    );
  }
  const wasm = {};
  let links: (Links | null)[];
  try {
    links = managers.map((manager) => manager.prepare(wasm));
  } catch (err) {
    void res.body?.cancel().catch(() => {});
    throw err;
  }
  const mod = await compileWasmFromResponse(res, environment, url);
  const instance = await WebAssembly.instantiate(mod, { env: wasm });
  return finishWasmInit(instance, links, environment, main);
}

async function start(
  modules: ModuleInit[],
  buffer: Uint8Array | ArrayBuffer,
  environment: Environment,
  main?: string,
) {
  const promises = modules.map((fn) => fn(environment));
  const ms = await Promise.all(promises);
  return await loadWasm(buffer, ms, environment, main);
}

async function startStreaming(
  modules: ModuleInit[],
  responsePromise: Promise<Response>,
  environment: Environment,
  main?: string,
  url?: URL | string,
) {
  const modulesPromise = Promise.all(
    modules.map((fn) => Promise.resolve().then(() => fn(environment))),
  );
  const [msOutcome, resOutcome] = await Promise.allSettled([
    modulesPromise,
    responsePromise,
  ]);
  if (msOutcome.status === "rejected") {
    if (resOutcome.status === "fulfilled") {
      void resOutcome.value.body?.cancel().catch(() => {});
    }
    throw msOutcome.reason;
  }
  if (resOutcome.status === "rejected") {
    throw resOutcome.reason;
  }
  return await loadWasmStreaming(
    Promise.resolve(resOutcome.value),
    msOutcome.value,
    environment,
    main,
    url,
  );
}

export function isBun(): boolean {
  return typeof (globalThis as { Bun?: unknown }).Bun !== "undefined";
}

export function isNode(): boolean {
  return (
    typeof process !== "undefined" &&
    (process.release as { name?: string } | undefined)?.name === "node"
  );
}

export type EnvCreator = (environment?: string[]) => Environment;

export function loadEnv(
  createEnvironment: EnvCreator,
  extensions: EnvInit[],
  envVals?: string[],
) {
  const env = createEnvironment(envVals);
  extensions.forEach((fn) => fn(env));
  return env;
}

export type Metadata = {
  filepath: string;
  line: number;
  column: number;
};

/**
 * Collect function script metadata (name, line, colum)
 * @param offset The offset of the function for the one to collect metadata
 * @returns The script metadata of the offset function
 */
export function metadata(offset: number): Metadata {
  const stack = new Error().stack!.split("\n");
  // Skip "Error" and metadata call
  const internalOffset = 2;
  const adjustedOffset = internalOffset + offset;
  const frame = stack[adjustedOffset];
  if (frame === undefined) throw new Error(`Invalid offset: ${offset}`);
  const info = /\((.*):(\d+):(\d+)\)$/.exec(frame);
  if (info === null) throw new Error(`No location found: ${frame}`);
  const metadata = {
    filepath: info[1]!, // matched regexp has 3 pairs of parens
    line: parseInt(info[2]!),
    column: parseInt(info[3]!),
  };
  return metadata;
}

export async function run(
  wasmUrl: URL | (() => URL | string | Promise<URL | string>),
  modules: ModuleInit[],
  extensions: EnvInit[],
  createEnvironment: EnvCreator,
  main?: string,
) {
  const env = createEnvironment();
  const origFetch = env.fetch;
  const origFetchResponse = env.fetchResponse;
  extensions.forEach((fn) => fn(env));
  const url = typeof wasmUrl === "function" ? await wasmUrl() : wasmUrl;
  const fetchOverridden =
    env.fetch !== origFetch && env.fetchResponse === origFetchResponse;
  if (env.fetchResponse && !fetchOverridden) {
    return await startStreaming(
      modules,
      env.fetchResponse(url),
      env,
      main,
      url,
    );
  }
  const buffer = await env.fetch(url);
  return await start(modules, buffer, env, main);
}
