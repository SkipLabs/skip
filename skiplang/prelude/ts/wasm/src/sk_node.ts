import type { int } from "../skiplang-std/index.js";
import { isBun, type RuntimeTarget } from "./sk_types.js";
import { BaseEnvironment } from "./sk_env_base.js";

import * as fsPromises from "node:fs/promises";
import * as path from "node:path";
import { fileURLToPath } from "node:url";

class ServerEnv extends BaseEnvironment {
  readonly target: RuntimeTarget = isBun() ? "bun" : "node";

  throwRuntime = (code: int): void => {
    this.onException();
    process.exit(code);
  };

  name(): string {
    return "node";
  }

  async fetch(url: URL | string): Promise<Uint8Array | ArrayBuffer> {
    if (url instanceof URL) {
      if (url.protocol === "http:" || url.protocol === "https:") {
        const res = await globalThis.fetch(url);
        if (!res.ok) {
          throw new Error(
            `Failed to fetch Wasm module (${res.status} ${res.statusText}): ${res.url || String(url)}`,
          );
        }
        return res.arrayBuffer();
      }
      if (url.protocol === "file:") {
        return fsPromises.readFile(fileURLToPath(url));
      }
      throw new Error(
        `Unsupported URL protocol for Wasm module: ${url.protocol}`,
      );
    }
    if (typeof url === "string") {
      if (url.startsWith("http://") || url.startsWith("https://")) {
        const res = await globalThis.fetch(url);
        if (!res.ok) {
          throw new Error(
            `Failed to fetch Wasm module (${res.status} ${res.statusText}): ${res.url || url}`,
          );
        }
        return res.arrayBuffer();
      }
      return fsPromises.readFile(url);
    }
    const maybeDefault = (url as { default?: string }).default;
    if (typeof maybeDefault === "string") {
      return fsPromises.readFile(
        "./" + path.relative(process.cwd(), maybeDefault),
      );
    }
    return fsPromises.readFile(url);
  }
}

export function environment(environment?: string[]): ServerEnv {
  return new ServerEnv(environment);
}
