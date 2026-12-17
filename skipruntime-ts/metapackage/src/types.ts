import type {
  AllInputDefs,
  AllSharedCollections,
  ServiceInstance,
  SkipService,
} from "@skipruntime/core";

/**
 * Runtime backend selection for `initService`.
 *
 * - `"auto"`: prefer native N-API (`@skipruntime/native`) on Node.js/Bun, falling back to Wasm (`@skipruntime/wasm`) if unavailable; always Wasm in browsers.
 * - `"native"`: require `@skipruntime/native` (throws in browsers or when the native addon is unavailable).
 * - `"wasm"`: force `@skipruntime/wasm`.
 */
export type RuntimeBackend = "auto" | "native" | "wasm";

/**
 * Resolved runtime backend actually selected for execution.
 */
export type ResolvedBackend = "native" | "wasm";

/**
 * Options for initializing a Skip reactive service via `@skiplabs/skip`.
 */
export type InitServiceOptions = {
  /**
   * Runtime backend to use. Defaults to `"auto"`.
   */
  backend?: RuntimeBackend;
};

/**
 * Function signature for initializing a Skip reactive service on a concrete backend.
 */
export type InitServiceFn = <
  InputDefs extends AllInputDefs<InputDefs>,
  ResourceInputs extends AllSharedCollections<ResourceInputs>,
>(
  service: SkipService<InputDefs, ResourceInputs>,
) => Promise<ServiceInstance>;

/**
 * A resolved runtime module together with the backend that was selected.
 */
export type ResolvedRuntime = {
  backend: ResolvedBackend;
  initService: InitServiceFn;
};

/**
 * Optional loader overrides (primarily for testing fallback behavior).
 */
export type RuntimeLoaders = {
  loadNative?: () => Promise<{ initService: InitServiceFn }>;
  loadWasm?: () => Promise<{ initService: InitServiceFn }>;
};
