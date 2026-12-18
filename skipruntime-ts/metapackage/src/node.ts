import {
  SkipError,
  type AllInputDefs,
  type AllSharedCollections,
  type ServiceInstance,
  type SkipService,
} from "@skipruntime/core";
import type {
  InitServiceFn,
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

const NATIVE_MODULE = "@skipruntime/native";
const defaultLoadNative = () =>
  import(
    /* @vite-ignore */ /* webpackIgnore: true */ NATIVE_MODULE
  ) as Promise<{
    initService: InitServiceFn;
  }>;
const defaultLoadWasm = () => import("@skipruntime/wasm");

function isNativeSpecifier(specifier: string): boolean {
  return (
    specifier === "@skipruntime/native" ||
    specifier.startsWith("@skipruntime/native/") ||
    specifier.includes("skip_runtime.node")
  );
}

function isModuleNotFoundError(err: unknown): boolean {
  if (typeof err !== "object" || err === null || !("code" in err)) {
    return false;
  }
  const code = (err as { code?: unknown }).code;
  if (code !== "ERR_MODULE_NOT_FOUND" && code !== "MODULE_NOT_FOUND") {
    return false;
  }
  const specifier = (err as { specifier?: unknown }).specifier;
  if (typeof specifier === "string") {
    return isNativeSpecifier(specifier);
  }
  const message = (err as { message?: unknown }).message;
  if (typeof message === "string") {
    const match = /Cannot find (?:package|module) '([^']+)'/.exec(message);
    if (match?.[1] !== undefined) {
      return isNativeSpecifier(match[1]);
    }
  }
  return true;
}

/**
 * Resolve the runtime module for server targets (Node.js / Bun).
 *
 * - `"auto"` (default): tries `@skipruntime/native` and falls back to `@skipruntime/wasm` if the native module/addon is absent.
 * - `"native"`: loads `@skipruntime/native` (throws if unavailable).
 * - `"wasm"`: loads `@skipruntime/wasm`.
 *
 * @param backend - Requested runtime backend (`"auto"`, `"native"`, or `"wasm"`).
 * @param loaders - Optional loader overrides for testing fallback behavior.
 * @returns The resolved runtime module and selected backend name.
 */
export async function resolveRuntime(
  backend: RuntimeBackend = "auto",
  loaders?: RuntimeLoaders,
): Promise<ResolvedRuntime> {
  const validBackends: readonly string[] = ["auto", "wasm", "native"];
  if (!validBackends.includes(backend)) {
    throw new SkipError(`Unknown Skip runtime backend: ${backend}`);
  }

  const loadNative = loaders?.loadNative ?? defaultLoadNative;
  const loadWasm = loaders?.loadWasm ?? defaultLoadWasm;

  if (backend === "wasm") {
    const mod = await loadWasm();
    return { backend: "wasm", initService: mod.initService };
  }

  if (backend === "native") {
    const mod = await loadNative();
    return { backend: "native", initService: mod.initService };
  }

  try {
    const mod = await loadNative();
    return { backend: "native", initService: mod.initService };
  } catch (nativeErr: unknown) {
    if (!isModuleNotFoundError(nativeErr)) {
      throw nativeErr;
    }
    try {
      const mod = await loadWasm();
      return { backend: "wasm", initService: mod.initService };
    } catch (wasmErr: unknown) {
      // eslint-disable-next-line preserve-caught-error -- AggregateError preserves both errors in .errors
      throw new AggregateError(
        [nativeErr, wasmErr],
        'Failed to load Skip runtime for "auto" backend (native unavailable and wasm failed)',
      );
    }
  }
}

/**
 * Initialize a Skip reactive service on Node.js or Bun.
 *
 * Defaults to `backend: "auto"` (native N-API when available, automatic fallback to Wasm).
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
