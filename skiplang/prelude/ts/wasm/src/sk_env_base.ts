import type { float } from "../skiplang-std/index.js";
import type { Environment, RuntimeTarget, Shared } from "./sk_types.js";
import { MemFS, MemSys } from "./sk_mem_utils.js";

const sharedDecoder = new TextDecoder("utf-8");
const sharedEncoder = new TextEncoder();

function bytesToBase64(bytes: Uint8Array, url: boolean): string {
  const chunkSize = 0x8000;
  let binary = "";
  for (let i = 0; i < bytes.length; i += chunkSize) {
    binary += String.fromCharCode(...bytes.subarray(i, i + chunkSize));
  }
  const base64 = btoa(binary);
  if (!url) {
    return base64;
  }
  return base64.replaceAll("+", "-").replaceAll("/", "_").replace(/=+$/, "");
}

function base64ToBytes(base64: string): Uint8Array {
  const normalized = base64.replaceAll("-", "+").replaceAll("_", "/");
  const binary = atob(normalized);
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) {
    bytes[i] = binary.charCodeAt(i);
  }
  return bytes;
}

/**
 * Shared Environment base built on standard Web APIs available across
 * Node.js 22+, Bun, and Browsers/Web Workers (`TextEncoder`/`TextDecoder`,
 * `performance.now`, `crypto`, `atob`/`btoa`).
 *
 * Platform subclasses only implement what genuinely diverges: loading Wasm
 * bytes (`fetch` / `fetchResponse`), process/runtime termination, and
 * platform-specific capabilities.
 */
export abstract class BaseEnvironment implements Environment {
  shared: Map<string, Shared>;
  disableWarnings: boolean = false;
  fileSystem: MemFS;
  system: MemSys;
  environment: string[];
  abstract readonly target: RuntimeTarget;

  constructor(environment?: string[]) {
    this.shared = new Map<string, Shared>();
    this.fileSystem = new MemFS();
    this.system = new MemSys();
    this.environment = environment ?? [];
  }

  abstract name(): string;
  abstract fetch(url: URL | string): Promise<Uint8Array | ArrayBuffer>;

  fs() {
    return this.fileSystem;
  }

  sys() {
    return this.system;
  }

  timestamp: () => float = () => globalThis.performance.now();

  decodeUTF8: (utf8: ArrayBuffer | Uint8Array) => string = (utf8) =>
    sharedDecoder.decode(utf8);

  encodeUTF8: (str: string) => Uint8Array = (str) => sharedEncoder.encode(str);

  base64Decode: (base64: string) => Uint8Array = (base64) =>
    base64ToBytes(base64);

  base64Encode: (toEncode: string, url?: boolean) => string = (
    toEncode,
    url = false,
  ) => bytesToBase64(sharedEncoder.encode(toEncode), url);

  crypto: () => Crypto = () => globalThis.crypto;

  onException(): void {
    /* default nop hook */
  }
}
