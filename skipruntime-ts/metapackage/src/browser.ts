import {
  SkipError,
  type AllInputDefs,
  type AllSharedCollections,
  type ServiceInstance,
  type SkipService,
} from "@skipruntime/core";
import { initService as initWasmService } from "@skipruntime/wasm";
import type {
  InitServiceOptions,
  ResolvedRuntime,
  RuntimeBackend,
  RuntimeLoaders,
} from "./types.js";

export type {
  InitServiceFn,
  InitServiceOptions,
  ResolvedBackend,
  ResolvedRuntime,
  RuntimeBackend,
  RuntimeLoaders,
} from "./types.js";

/**
 * Resolve the runtime module for browser targets.
 *
 * Browsers only support the Wasm backend; requesting `"native"` or an unknown
 * backend throws a `SkipError`.
 *
 * @param backend - Requested runtime backend (`"auto"` or `"wasm"`).
 * @param loaders - Optional loader overrides for testing.
 * @returns The resolved Wasm runtime module.
 */
export async function resolveRuntime(
  backend: RuntimeBackend = "auto",
  loaders?: RuntimeLoaders,
): Promise<ResolvedRuntime> {
  const validBackends: readonly string[] = ["auto", "wasm", "native"];
  if (!validBackends.includes(backend)) {
    throw new SkipError(`Unknown Skip runtime backend: ${backend}`);
  }
  if (backend === "native") {
    throw new SkipError(
      'The "native" Skip runtime backend is not available in browser environments; use "wasm" or "auto".',
    );
  }
  if (loaders?.loadWasm) {
    const mod = await loaders.loadWasm();
    return { backend: "wasm", initService: mod.initService };
  }
  return {
    backend: "wasm",
    initService: initWasmService,
  };
}

/**
 * Initialize a Skip reactive service in a browser environment (Wasm backend).
 *
 * @param service - The SkipService definition to initialize.
 * @param options - Optional runtime backend selection.
 * @returns The initialized reactive service instance.
 */
export async function initService<
  InputDefs extends AllInputDefs<InputDefs>,
  ResourceInputs extends AllSharedCollections<ResourceInputs>,
>(
  service: SkipService<InputDefs, ResourceInputs>,
  options?: InitServiceOptions,
): Promise<ServiceInstance> {
  const runtime = await resolveRuntime(options?.backend ?? "auto");
  return runtime.initService(service);
}
