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

  private async fetchUrl(parsed: URL): Promise<Uint8Array | ArrayBuffer> {
    if (
      parsed.protocol === "http:" ||
      parsed.protocol === "https:" ||
      parsed.protocol === "data:"
    ) {
      const res = await globalThis.fetch(parsed);
      if (!res.ok) {
        void res.body?.cancel().catch(() => {});
        throw new Error(
          `Failed to fetch Wasm module (${res.status} ${res.statusText}): ${res.url || String(parsed)}`,
        );
      }
      return res.arrayBuffer();
    }
    if (parsed.protocol === "file:") {
      return fsPromises.readFile(fileURLToPath(parsed));
    }
    throw new Error(
      `Unsupported URL protocol for Wasm module: ${parsed.protocol}`,
    );
  }

  async fetch(url: URL | string): Promise<Uint8Array | ArrayBuffer> {
    if (url instanceof URL) {
      return this.fetchUrl(url);
    }
    if (typeof url === "string") {
      // Treat scheme-prefixed strings (file:, http:, https:, data:) as URLs,
      // while leaving Windows drive paths like C:\... as filesystem paths.
      if (
        /^[a-zA-Z][a-zA-Z\d+\-.]*:/.test(url) &&
        !/^[a-zA-Z]:[\\/]/.test(url)
      ) {
        return this.fetchUrl(new URL(url));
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
