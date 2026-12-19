import type { int } from "../skiplang-std/index.js";
import type { RuntimeTarget } from "./sk_types.js";
import { BaseEnvironment } from "./sk_env_base.js";

class BrowserEnv extends BaseEnvironment {
  readonly target: RuntimeTarget = "browser";

  storage = (): Storage => localStorage;

  throwRuntime = (code: int): void => {
    this.onException();
    if (code != 0) {
      throw new Error(`Error with code: ${code}`);
    }
  };

  name(): string {
    return "browser";
  }

  private resolveUrl(url: URL | string): URL {
    return url instanceof URL ? url : new URL(url, import.meta.url);
  }

  fetchResponse(url: URL | string): Promise<Response> {
    return globalThis.fetch(this.resolveUrl(url));
  }

  async fetch(url: URL | string): Promise<ArrayBuffer> {
    const res = await this.fetchResponse(url);
    if (!res.ok) {
      void res.body?.cancel().catch(() => {});
      throw new Error(
        `Failed to fetch Wasm module (${res.status} ${res.statusText}): ${res.url || String(url)}`,
      );
    }
    return res.arrayBuffer();
  }
}

export function environment(environment?: string[]): BrowserEnv {
  return new BrowserEnv(environment);
}
