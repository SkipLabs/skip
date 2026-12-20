/**
 * The `@skipruntime/core` package contains internal implementation detail for the Skip Framework and should not need to be used directly. See the public API exposed by the `@skipruntime/helpers` package.
 *
 * @packageDocumentation
 */

import type {
  Pointer,
  Nullable,
  Json,
  JsonConverter,
  JsonObject,
  Managed,
} from "../skiplang-json/index.js";
import {
  deepFreeze,
  SkManaged,
  checkOrCloneParam,
} from "../skiplang-json/index.js";

import { sknative } from "../skiplang-std/index.js";

import type * as Internal from "./internal.js";
import { type AnySkipService } from "./internal.js";
import {
  type AllInputDefs,
  type AllSharedCollections,
  type CollectionUpdate,
  type Context,
  type EagerCollection,
  type Entry,
  type InputCollections,
  type LazyCollection,
  type LazyCompute,
  type Mapper,
  type NamedEagerCollections,
  type NamedInputDefinitions,
  type Values,
  type DepSafe,
  type Reducer,
  type Resource,
  type SkipService,
  Watermark,
  type ExternalService,
  InputDefinition,
  AbstractEagerCollection,
  AbstractLazyCollection,
  type GCConfig,
  type SharedCollections,
  type AsyncFunction,
} from "./api.js";
import { eagerCollectionBrand, lazyCollectionBrand } from "./brands.js";

import {
  SkipClassNameError,
  SkipError,
  SkipAsyncCallPendingError,
  SkipNonUniqueValueError,
  SkipPersistenceError,
  SkipResourceInstanceInUseError,
  SkipTransactionConflictError,
  SkipUnknownCollectionError,
} from "./errors.js";
import {
  eraseService,
  type Notifier,
  type Handle,
  type FromBinding,
} from "./binding.js";

export * from "./api.js";
export * from "./errors.js";
export * from "./persistence.js";
export * from "./transaction.js";

import {
  AsyncRWLock,
  PersistenceCoordinator,
  canonicalJsonStringify,
} from "./persistence.js";
import {
  TransactionImpl,
  executeWithRetry,
  validateTransactionTtlMs,
  type RunTransactionOptions,
  type Transaction,
  type TransactionForkTarget,
  type TransactionOptions,
  type TransactionReadRecord,
} from "./transaction.js";

export type JSONMapper = Mapper<Json, Json, Json, Json>;
export type JSONLazyCompute = LazyCompute<Json, Json>;
export type JSONOperator = JSONMapper | JSONLazyCompute | Reducer<Json, Json>;

export type HandlerInfo<P> = {
  object: P;
  name: string;
  params: readonly DepSafe[];
};

/* One suspended async call, as Skip serializes it in an aborted write's result.
    `function` is the handle id, not a name: only Skip can compute the name. */
type PendingCall = {
  callId: string;
  function: number;
  input: Json;
};

/* Per-write async state: resolved results and the async functions seen so far.
    One instance per converging write (one runAsync call), so overlapping writes
    never see or clear each other's state. */
type AsyncWriteState = {
  /* Resolved async results, keyed by "<fnHash>:<inputHash>" as Skip builds them.
      Filled by the replay loop between two write attempts, read by Skip during a write. */
  results: Map<string, JsonObject>;
  /* Async functions seen during the write, by handle id. Skip returns those ids
      in the pending list; the replay loop looks them up here. Kept separately from
      `handles` because Skip frees its handle when the aborted transaction is torn down,
      while we still need the object afterwards. */
  functions: Map<number, AsyncFunction<Json, Json | null>>;
};

/* Upper bound on sequential replay rounds for one write. Non-progress (re-issuing
   already-resolved calls) is detected immediately; this quota only guards against
   unbounded deterministic or non-deterministic chains. */
const MAX_ASYNC_REPLAYS = 1000;

type AsyncContextStore<T> = {
  getStore(): T | undefined;
  run<R>(store: T, fn: () => R): R;
};

/* Runtime-agnostic optional AsyncLocalStorage lookup (available in Node 22.3+
   and Bun without static `node:` imports so browser/Wasm bundles stay clean). */
function createOptionalAsyncStorage<T>(): AsyncContextStore<T> | null {
  const proc = (
    globalThis as {
      process?: {
        getBuiltinModule?: (id: string) => unknown;
      };
    }
  ).process;
  if (typeof proc?.getBuiltinModule !== "function") {
    return null;
  }
  try {
    const mod = proc.getBuiltinModule("node:async_hooks") as
      | { AsyncLocalStorage?: new <S>() => AsyncContextStore<S> }
      | undefined;
    if (typeof mod?.AsyncLocalStorage === "function") {
      return new mod.AsyncLocalStorage<T>();
    }
  } catch {
    // Fall back to synchronous re-entrancy tracking when node:async_hooks is unavailable.
  }
  return null;
}

const activeComputeServiceStorage =
  createOptionalAsyncStorage<ReadonlySet<string>>();

function instantiateUserObject<
  Params extends readonly DepSafe[],
  Result extends object,
>(
  what: string,
  ctor: new (...params: Params) => Result,
  params: Params,
): HandlerInfo<Result> {
  const checkedParams = params.map(checkOrCloneParam) as unknown as Params;
  const obj = new ctor(...checkedParams);
  Object.freeze(obj);
  if (!obj.constructor.name) {
    throw new SkipClassNameError(
      `${what} classes must be defined at top-level.`,
    );
  }
  return {
    object: obj,
    name: obj.constructor.name,
    params: checkedParams,
  };
}

export enum LoadStatus {
  Incompatible,
  Changed,
  Same,
}

export interface ChangeManager {
  needInputReload(name: string): boolean;
  needResourceReload(name: string): LoadStatus;
  needExternalServiceReload(name: string, resource: string): boolean;
  needMapperReload(name: string): boolean;
  needReducerReload(name: string): boolean;
  needLazyComputeReload(name: string): boolean;
}

export class ServiceDefinition {
  constructor(
    private service: AnySkipService,
    private readonly externals: Map<string, ExternalService> = new Map(),
    private readonly loadedInitialData?: Map<string, Entry<Json, Json>[]>,
  ) {
    // Untyped (plain JavaScript) consumers get no compile-time check that the
    // service has the required shape; fail fast with an actionable message
    // instead of a TypeError from deep inside service initialization.
    const inputs: unknown = service.inputs;
    if (
      typeof inputs !== "object" ||
      inputs === null ||
      Array.isArray(inputs)
    ) {
      throw new Error(
        "initialData" in service
          ? "`SkipService.initialData` has been replaced by `inputs`: define each input collection as `inputs: { <name>: new InputDefinition(<initial entries>) }`."
          : "`SkipService.inputs` must be an object associating input collection names to `InputDefinition`s.",
      );
    }
  }

  buildResource(name: string, parameters: Json): Resource<SharedCollections> {
    const builder = this.service.resources[name];
    if (!builder) throw new Error(`Resource '${name}' not exist.`);
    return new builder(parameters);
  }

  inputs(): string[] {
    return Object.keys(this.service.inputs);
  }

  hasInput(name: string): boolean {
    return Object.prototype.hasOwnProperty.call(this.service.inputs, name);
  }

  resources(): string[] {
    return Object.keys(this.service.resources);
  }

  initialData(name: string): Entry<Json, Json>[] {
    const inputDef = this.service.inputs[name];
    if (!inputDef) throw new Error(`Input definition '${name}' not exist.`);
    const loaded = this.loadedInitialData?.get(name);
    if (loaded !== undefined) {
      return loaded.slice();
    }
    // Duck-typed rather than `instanceof InputDefinition`: the service may
    // have been built against another copy of @skipruntime/core than the one
    // running the service, in which case `instanceof` would spuriously fail.
    const initial = (inputDef as InputDefinition<Json, Json>).initial;
    if (!Array.isArray(initial))
      throw new Error(
        `Input definition '${name}' must be an \`InputDefinition\`.`,
      );
    return initial.slice();
  }

  createGraph(
    inputCollections: NamedEagerCollections,
    context: Context,
  ): SharedCollections {
    return this.service.createGraph(
      inputCollections as unknown as InputCollections<NamedInputDefinitions>,
      context,
    );
  }

  subscribe(
    external: string,
    writer: CollectionWriter<Json, Json>,
    instance: string,
    resource: string,
    params: Json,
  ): Promise<void> {
    if (!this.service.externalServices)
      throw new Error(`No external services defined.`);
    const supplier = this.service.externalServices[external];
    if (!supplier)
      throw new Error(`External services '${external}' not exist.`);
    this.externals.set(`${external}/${instance}`, supplier);
    // Ensure notification is made outside the current context update
    return new Promise((resolve, reject) => {
      setTimeout(() => {
        supplier
          .subscribe(instance, resource, params, {
            update: writer.update.bind(writer),
            error: (_) => {},
          })
          .then(resolve)
          .catch(reject);
      }, 0);
    });
  }

  unsubscribe(external: string, instance: string) {
    if (!this.service.externalServices)
      throw new Error(`No external services defined.`);
    const supplier = this.externals.get(`${external}/${instance}`);
    if (!supplier)
      throw new Error(`External services '${external}/${instance}' not exist.`);
    supplier.unsubscribe(instance);
    this.externals.delete(`${external}/${instance}`);
  }

  async shutdown(): Promise<void> {
    const promises: Promise<void>[] = [];
    const uniqueServices = new Set(this.externals.values());
    if (this.service.externalServices) {
      for (const es of Object.values(this.service.externalServices)) {
        uniqueServices.add(es);
      }
    }
    for (const es of uniqueServices) {
      promises.push(es.shutdown());
    }
    await Promise.all(promises);
  }

  derive(service: AnySkipService): ServiceDefinition {
    return new ServiceDefinition(service, new Map(this.externals));
  }
}

const MAX_HANDLE_ID = 0x7fffffff;

class Handles {
  private nextID: number = 1;
  private readonly objects = new Map<number, unknown>();

  register<T>(v: T): Handle<T> {
    if (this.objects.size >= MAX_HANDLE_ID) {
      throw new SkipError("Handle table exhausted.");
    }
    let id = this.nextID;
    while (this.objects.has(id)) {
      id = id >= MAX_HANDLE_ID ? 1 : id + 1;
    }
    this.nextID = id >= MAX_HANDLE_ID ? 1 : id + 1;
    this.objects.set(id, v);
    return id as Handle<T>;
  }

  get<T>(id: Handle<T>): T {
    return this.objects.get(id) as T;
  }

  getOpt<T>(id: Handle<T>): T | null | undefined {
    return this.objects.has(id) ? (this.objects.get(id) as T) : null;
  }

  apply<R, P extends any[]>(id: Handle<(..._: P) => R>, parameters: P): R {
    const fn = this.get(id);
    return fn.apply(null, parameters);
  }

  deleteHandle<T>(id: Handle<T>): T {
    /* Idempotent: the monotonic 31-bit ring avoids immediate LIFO reuse,
       while single-ownership invariants at FFI boundaries (e.g. checking
       currentArrow before ExternalPointer::create in FFI.sk) prevent double
       deletions. */
    if (!this.objects.has(id)) return undefined as T;
    const current = this.objects.get(id) as T;
    this.objects.delete(id);
    return current;
  }

  deleteErrorHandle(id: Handle<Error>): Error {
    const err = this.objects.get(id) as Error | undefined;
    this.objects.delete(id);
    return err ?? new SkipError("Unknown runtime error.");
  }
}

export class Stack {
  private readonly stack: Pointer<Internal.Context>[] = [];

  push(pointer: Pointer<Internal.Context>) {
    this.stack.push(pointer);
  }

  get(): Nullable<Pointer<Internal.Context>> {
    if (this.stack.length == 0) return null;
    return this.stack[this.stack.length - 1]!;
  }

  pop(): void {
    this.stack.pop();
  }
}

function formatKey(key: Json): string {
  try {
    return JSON.stringify(key);
  } catch {
    return "<unserializable key>";
  }
}

class LazyCollectionImpl<K extends Json, V extends Json>
  extends SkManaged
  implements LazyCollection<K, V>
{
  readonly [lazyCollectionBrand]: typeof lazyCollectionBrand =
    lazyCollectionBrand;
  readonly #refs: ToBinding;

  constructor(
    readonly lazyCollection: string,
    refs: ToBinding,
  ) {
    super();
    this.#refs = refs;
    Object.freeze(this);
  }

  getArray(key: K): readonly (V & DepSafe)[] & Managed {
    return this.#refs
      .json()
      .importJSON(
        this.#refs.binding.SkipRuntime_LazyCollection__getArray(
          this.lazyCollection,
          this.#refs.json().exportJSON(key),
        ),
      ) as readonly (V & DepSafe)[] & Managed;
  }

  getUnique(key: K, _default?: { ifNone?: V; ifMany?: V }): V & DepSafe {
    const values = this.getArray(key);
    switch (values.length) {
      case 1:
        return values[0]!;
      case 0:
        if (_default?.ifNone !== undefined) return deepFreeze(_default.ifNone);
        throw new SkipNonUniqueValueError(
          `Key ${formatKey(key)} not found in lazy collection '${this.lazyCollection}'.`,
        );
      default:
        if (_default?.ifMany !== undefined) return deepFreeze(_default.ifMany);
        throw new SkipNonUniqueValueError(
          `Key ${formatKey(key)} has ${values.length} values in lazy collection '${this.lazyCollection}', expected 1.`,
        );
    }
  }

  static getName(coll: AbstractLazyCollection): string {
    return (coll as LazyCollectionImpl<Json, Json>).lazyCollection;
  }
}

export class EagerCollectionImpl<K extends Json, V extends Json>
  extends SkManaged
  implements EagerCollection<K, V>
{
  readonly [eagerCollectionBrand]: typeof eagerCollectionBrand =
    eagerCollectionBrand;
  readonly #refs: ToBinding;

  constructor(
    public readonly collection: string,
    refs: ToBinding,
  ) {
    super();
    this.#refs = refs;
    Object.freeze(this);
  }

  getArray(key: K): readonly (V & DepSafe)[] & Managed {
    return this.#refs
      .json()
      .importJSON(
        this.#refs.binding.SkipRuntime_Collection__getArray(
          this.collection,
          this.#refs.json().exportJSON(key),
        ),
      ) as readonly (V & DepSafe)[] & Managed;
  }

  getUnique(key: K, _default?: { ifNone?: V; ifMany?: V }): V & DepSafe {
    const values = this.getArray(key);
    switch (values.length) {
      case 1:
        return values[0]!;
      case 0:
        if (_default?.ifNone !== undefined) return deepFreeze(_default.ifNone);
        throw new SkipNonUniqueValueError(
          `Key ${formatKey(key)} not found in collection '${this.collection}'.`,
        );
      default:
        if (_default?.ifMany !== undefined) return deepFreeze(_default.ifMany);
        throw new SkipNonUniqueValueError(
          `Key ${formatKey(key)} has ${values.length} values in collection '${this.collection}', expected 1.`,
        );
    }
  }

  size = () => {
    return Number(
      this.#refs.binding.SkipRuntime_Collection__size(this.collection),
    );
  };

  slice(start: K, end: K): EagerCollection<K, V> {
    return this.slices([start, end]);
  }

  slices(...ranges: [K, K][]): EagerCollection<K, V> {
    const skcollection = this.#refs.binding.SkipRuntime_Collection__slice(
      this.collection,
      this.#refs.json().exportJSON(ranges),
    );
    return this.derive<K, V>(skcollection);
  }

  take(limit: number): EagerCollection<K, V> {
    const skcollection = this.#refs.binding.SkipRuntime_Collection__take(
      this.collection,
      BigInt(limit),
    );
    return this.derive<K, V>(skcollection);
  }

  map<K2 extends Json, V2 extends Json, Params extends readonly DepSafe[]>(
    mapper: new (...params: Params) => Mapper<K, V, K2, V2>,
    ...params: Params
  ): EagerCollection<K2, V2> {
    const mapperObj = instantiateUserObject("Mapper", mapper, params);
    const skmapper = this.#refs.binding.SkipRuntime_createMapper(
      this.#refs.handles.register(mapperObj),
    );
    const mapped = this.#refs.binding.SkipRuntime_Collection__map(
      this.collection,
      skmapper,
    );
    return this.derive<K2, V2>(mapped);
  }

  mapReduce<
    K2 extends Json,
    V2 extends Json,
    MapperParams extends readonly DepSafe[],
  >(
    mapper: new (...params: MapperParams) => Mapper<K, V, K2, V2>,
    ...mapperParams: MapperParams
  ) {
    return <Accum extends Json, ReducerParams extends readonly DepSafe[]>(
      reducer: new (...params: ReducerParams) => Reducer<V2, Accum>,
      ...reducerParams: ReducerParams
    ) => {
      const mapperObj = instantiateUserObject("Mapper", mapper, mapperParams);
      const reducerObj = instantiateUserObject(
        "Reducer",
        reducer,
        reducerParams,
      );

      const skmapper = this.#refs.binding.SkipRuntime_createMapper(
        this.#refs.handles.register(mapperObj),
      );

      if (
        sknative in reducerObj.object &&
        typeof reducerObj.object[sknative] == "string"
      ) {
        return this.derive<K2, Accum>(
          this.#refs.binding.SkipRuntime_Collection__nativeMapReduce(
            this.collection,
            skmapper,
            reducerObj.object[sknative],
          ),
        );
      } else {
        const skreducer = this.#refs.binding.SkipRuntime_createReducer(
          this.#refs.handles.register(reducerObj),
        );
        return this.derive<K2, Accum>(
          this.#refs.binding.SkipRuntime_Collection__mapReduce(
            this.collection,
            skmapper,
            skreducer,
          ),
        );
      }
    };
  }

  reduce<Accum extends Json, Params extends readonly DepSafe[]>(
    reducer: new (...params: Params) => Reducer<V, Accum>,
    ...params: Params
  ): EagerCollection<K, Accum> {
    const reducerObj = instantiateUserObject("Reducer", reducer, params);
    if (
      sknative in reducerObj.object &&
      typeof reducerObj.object[sknative] == "string"
    ) {
      return this.derive<K, Accum>(
        this.#refs.binding.SkipRuntime_Collection__nativeReduce(
          this.collection,
          reducerObj.object[sknative],
        ),
      );
    } else {
      const skreducer = this.#refs.binding.SkipRuntime_createReducer(
        this.#refs.handles.register(reducerObj),
      );
      return this.derive<K, Accum>(
        this.#refs.binding.SkipRuntime_Collection__reduce(
          this.collection,
          skreducer,
        ),
      );
    }
  }

  merge(...others: EagerCollection<K, V>[]): EagerCollection<K, V> {
    const otherNames = others.map((other) =>
      EagerCollectionImpl.getName(other),
    );
    const mapped = this.#refs.binding.SkipRuntime_Collection__merge(
      this.collection,
      this.#refs.json().exportJSON(otherNames),
    );
    return this.derive<K, V>(mapped);
  }

  private derive<K2 extends Json, V2 extends Json>(
    collection: string,
  ): EagerCollection<K2, V2> {
    return new EagerCollectionImpl<K2, V2>(collection, this.#refs);
  }

  static getName(coll: AbstractEagerCollection): string {
    // The brand field is structural, so the type system cannot guarantee that
    // a user-provided collection (from Resource.instantiate, createGraph, or
    // merge) was actually created by the Skip runtime.
    if (!(coll instanceof EagerCollectionImpl))
      throw new Error(
        "Expected an eager collection created by the Skip runtime.",
      );
    return (coll as EagerCollectionImpl<Json, Json>).collection;
  }
}

const MAX_JSON_DEPTH = 256;
const MAX_JSON_NODES = 1_000_000;
const MAX_ASYNC_CONCURRENCY = 64;

function cloneJsonValue(
  value: unknown,
  seen = new Set<object>(),
  depth = 0,
  budget = { nodes: 0 },
): Json | null {
  if (depth > MAX_JSON_DEPTH) {
    throw new SkipError(
      `JSON value exceeds maximum nesting depth of ${MAX_JSON_DEPTH}.`,
    );
  }
  if (++budget.nodes > MAX_JSON_NODES) {
    throw new SkipError(
      `JSON value exceeds maximum node budget of ${MAX_JSON_NODES}.`,
    );
  }
  if (value === undefined) {
    throw new SkipError("Expected a JSON-serializable value, got undefined.");
  }
  if (value === null) {
    return null;
  }
  if (typeof value === "boolean" || typeof value === "string") {
    return value;
  }
  if (typeof value === "number") {
    if (!Number.isFinite(value)) {
      throw new RangeError(
        `Cannot export non-finite number '${String(value)}' to JSON.`,
      );
    }
    return value;
  }
  if (typeof value !== "object") {
    throw new SkipError(
      `Expected a JSON-serializable value, got ${typeof value}.`,
    );
  }
  if (seen.has(value)) {
    throw new SkipError("Cannot serialize cyclic object as JSON.");
  }
  seen.add(value);
  try {
    if (Array.isArray(value)) {
      const arr: (Json | null)[] = new Array<Json | null>(value.length);
      for (let i = 0; i < value.length; i++) {
        if (!(i in value)) {
          throw new SkipError(
            `Expected a JSON-serializable value at array index ${i}, got empty slot.`,
          );
        }
        const elem: unknown = value[i];
        arr[i] =
          elem === undefined
            ? null
            : cloneJsonValue(elem, seen, depth + 1, budget);
      }
      return arr as Json;
    }
    const proto: unknown = Object.getPrototypeOf(value);
    if (proto !== Object.prototype && proto !== null) {
      throw new SkipError(
        "Expected a plain JSON object, got non-plain object instance.",
      );
    }
    const out: { [k: string]: Json | null } = {};
    for (const [k, v] of Object.entries(value)) {
      Object.defineProperty(out, k, {
        value:
          v === undefined ? null : cloneJsonValue(v, seen, depth + 1, budget),
        enumerable: true,
        writable: true,
        configurable: true,
      });
    }
    return out;
  } finally {
    seen.delete(value);
  }
}

function validateAsyncFunctionParam(
  value: unknown,
  seen = new Set<object>(),
  depth = 0,
  budget = { nodes: 0 },
): void {
  if (depth > MAX_JSON_DEPTH) {
    throw new SkipError(
      `AsyncFunction parameter exceeds maximum nesting depth of ${MAX_JSON_DEPTH}.`,
    );
  }
  if (++budget.nodes > MAX_JSON_NODES) {
    throw new SkipError(
      `AsyncFunction parameter exceeds maximum node budget of ${MAX_JSON_NODES}.`,
    );
  }
  if (
    value instanceof EagerCollectionImpl ||
    value instanceof LazyCollectionImpl
  ) {
    throw new SkipError(
      "AsyncFunction parameters cannot contain reactive collections.",
    );
  }
  if (
    value === null ||
    typeof value === "boolean" ||
    typeof value === "string"
  ) {
    return;
  }
  if (typeof value === "number") {
    if (!Number.isFinite(value)) {
      throw new RangeError(
        `Cannot export non-finite number '${String(value)}' as AsyncFunction parameter.`,
      );
    }
    return;
  }
  if (typeof value !== "object") {
    throw new SkipError(
      `AsyncFunction parameters must be JSON-serializable, got ${typeof value}.`,
    );
  }
  if (seen.has(value)) {
    throw new SkipError("AsyncFunction parameters cannot contain cycles.");
  }
  seen.add(value);
  try {
    if (Array.isArray(value)) {
      if (Object.getOwnPropertySymbols(value).length > 0) {
        throw new SkipError(
          "AsyncFunction parameters cannot contain symbol-keyed properties.",
        );
      }
      for (const name of Object.getOwnPropertyNames(value)) {
        if (name === "length") continue;
        const desc = Object.getOwnPropertyDescriptor(value, name);
        if (desc && !desc.enumerable) {
          throw new SkipError(
            `AsyncFunction parameters cannot contain non-enumerable property '${name}'.`,
          );
        }
      }
      for (let i = 0; i < value.length; i++) {
        if (!(i in value)) {
          throw new SkipError(
            `AsyncFunction parameter array has empty slot at index ${i}.`,
          );
        }
        validateAsyncFunctionParam(value[i], seen, depth + 1, budget);
      }
      return;
    }
    const proto: unknown = Object.getPrototypeOf(value);
    if (proto !== Object.prototype && proto !== null) {
      throw new SkipError(
        "AsyncFunction parameters must be plain JSON values.",
      );
    }
    if (Object.getOwnPropertySymbols(value).length > 0) {
      throw new SkipError(
        "AsyncFunction parameters cannot contain symbol-keyed properties.",
      );
    }
    for (const name of Object.getOwnPropertyNames(value)) {
      const desc = Object.getOwnPropertyDescriptor(value, name);
      if (desc && !desc.enumerable) {
        throw new SkipError(
          `AsyncFunction parameters cannot contain non-enumerable property '${name}'.`,
        );
      }
      validateAsyncFunctionParam(
        (value as Record<string, unknown>)[name],
        seen,
        depth + 1,
        budget,
      );
    }
  } finally {
    seen.delete(value);
  }
}

class CollectionWriter<K extends Json, V extends Json> {
  readonly #refs: ToBinding;
  #forkName: Nullable<string>;
  readonly #serviceId: Nullable<string>;

  constructor(
    public readonly collection: string,
    refs: ToBinding,
    forkName: Nullable<string>,
    serviceId: Nullable<string> = refs.getActiveServiceId(),
  ) {
    this.#refs = refs;
    this.#forkName = forkName;
    this.#serviceId = serviceId;
  }

  async update(values: Entry<K, V>[], isInit: boolean): Promise<void> {
    const snapshot = cloneJsonValue(values) as Entry<K, V>[];
    const serviceId = this.#serviceId;
    const parentFork = this.getForkName();
    const startReloadGen = this.#refs.getReloadGen(serviceId);
    this.#refs.assertServiceOpen(serviceId);
    const asyncState = this.#refs.createAsyncWriteState();
    this.#refs.setFork(parentFork);
    const uuid = crypto.randomUUID();
    const fork = this.fork(uuid);
    try {
      await fork.update_(snapshot, isInit, serviceId, asyncState);
      this.#refs.assertServiceOpen(serviceId);
      if (this.getForkName() !== parentFork) {
        throw new SkipError(
          "Parent fork changed while async calls were pending.",
        );
      }
      if (this.#refs.getReloadGen(serviceId) !== startReloadGen) {
        throw new SkipError(
          "ConcurrentFork: service was reloaded while write was pending.",
        );
      }
      await fork.mergeAsync(serviceId, asyncState, startReloadGen);
    } catch (ex: unknown) {
      try {
        fork.abortFork();
      } catch (_: unknown) {
        // Ignore cleanup failure so the original exception propagates.
      }
      throw ex;
    }
  }

  private update_(
    values: Entry<K, V>[],
    isInit: boolean,
    serviceId: Nullable<string>,
    asyncState: AsyncWriteState,
  ): Promise<void> {
    this.#refs.setFork(this.#forkName);
    if (!this.#refs.needGC()) {
      throw new SkipError("CollectionWriter.update cannot be performed.");
    }
    return this.#refs.runAsync(
      () =>
        this.#refs.binding.SkipRuntime_CollectionWriter__update(
          this.collection,
          this.#refs.json().exportJSON(values),
          isInit,
        ),
      serviceId,
      asyncState,
    );
  }

  private fork(name: string): CollectionWriter<K, V> {
    this.#refs.setFork(this.#forkName);
    this.#refs.fork(name);
    return new CollectionWriter(
      this.collection,
      this.#refs,
      name,
      this.#serviceId,
    );
  }

  private mergeAsync(
    serviceId: Nullable<string>,
    asyncState: AsyncWriteState,
    expectedReloadGen?: number,
  ): Promise<void> {
    if (!this.#forkName) throw new Error("Unable to merge fork on main.");
    this.#refs.setFork(this.#forkName);
    return this.#refs.mergeAsync(
      [],
      true,
      serviceId,
      asyncState,
      expectedReloadGen,
    );
  }

  private abortFork(): void {
    if (!this.#forkName) throw new Error("Unable to abord fork on main.");
    this.#refs.setFork(this.#forkName);
    this.#refs.abortFork();
  }

  private getForkName(): Nullable<string> {
    const forkName = this.#forkName;
    if (!forkName) return null;
    if (
      !this.#refs.runWithGC(() =>
        this.#refs.binding.SkipRuntime_Runtime__forkExists(forkName),
      )
    ) {
      this.#forkName = null;
    }
    return this.#forkName;
  }
}

class ContextImpl implements Context {
  readonly #refs: ToBinding;

  constructor(refs: ToBinding) {
    this.#refs = refs;
  }

  createLazyCollection<
    K extends Json,
    V extends Json,
    Params extends readonly DepSafe[],
  >(
    compute: new (...params: Params) => LazyCompute<K, V>,
    ...params: Params
  ): LazyCollection<K, V> {
    const computeObj = instantiateUserObject("LazyCompute", compute, params);
    const skcompute = this.#refs.binding.SkipRuntime_createLazyCompute(
      this.#refs.handles.register(computeObj),
    );
    const lazyCollection =
      this.#refs.binding.SkipRuntime_Context__createLazyCollection(skcompute);
    return new LazyCollectionImpl<K, V>(lazyCollection, this.#refs);
  }

  useExternalResource<K extends Json, V extends Json>(resource: {
    service: string;
    identifier: string;
    params?: Json;
  }): EagerCollection<K, V> {
    const collection =
      this.#refs.binding.SkipRuntime_Context__useExternalResource(
        resource.service,
        resource.identifier,
        this.#refs.json().exportJSON(resource.params ?? {}),
      );
    return new EagerCollectionImpl<K, V>(collection, this.#refs);
  }

  /* Ask Skip for the result of an async call. A "pending" outcome means the call has not
      resolved: we throw, which unwinds the user's mapper and lets the write collect it. */
  asyncCall<
    K extends Json,
    V extends Json | null,
    Params extends readonly DepSafe[],
  >(
    fn: new (...params: Params) => AsyncFunction<K, V>,
    key: K,
    ...params: Params
  ): V {
    // Validate write state and parameters before instantiating or registering
    // the handle so hostile deep/DAG/cyclic parameters cannot overwhelm
    // checkOrCloneParam or leak a JS handle.
    this.#refs.assertInAsyncWrite();
    for (const param of params) {
      validateAsyncFunctionParam(param);
    }
    const fnObj = instantiateUserObject("AsyncFunction", fn, params);
    const skjson = this.#refs.json();
    const skKey = skjson.exportJSON(key);
    const handle = this.#refs.handles.register(fnObj);
    let result: Pointer<Internal.CJSON>;
    try {
      result = this.#refs.binding.SkipRuntime_Context__asyncCall(handle, skKey);
    } finally {
      // getInfo runs synchronously inside SkipRuntime_Context__asyncCall; release
      // the temporary handle immediately rather than relying on Skip finalizers.
      this.#refs.handles.deleteHandle(handle);
    }
    const outcome = skjson.importJSON(result) as
      | { status: "pending" }
      | { status: "ok"; value: V };
    if (outcome.status === "pending") {
      this.#refs.rememberAsyncFunction(handle, fnObj.object);
      throw new SkipAsyncCallPendingError();
    }
    return outcome.value;
  }

  jsonExtract(value: JsonObject, pattern: string): Json[] {
    const skjson = this.#refs.json();
    return skjson.importJSON(
      this.#refs.binding.SkipRuntime_Context__jsonExtract(
        skjson.exportJSON(value),
        pattern,
      ),
    ) as Json[];
  }
}

export class ServiceInstanceFactory {
  constructor(private init: (service: AnySkipService) => ServiceInstance) {}

  initService(service: AnySkipService): ServiceInstance {
    return this.init(service);
  }
}

/**
 * Nominal wrapper around a reactive subscription identifier.
 */
export class SubscriptionID {
  private readonly id: string;

  constructor(id: string) {
    this.id = id;
  }

  toString(): string {
    return this.id;
  }

  toJSON(): string {
    return this.id;
  }
}

/**
 * A `ServiceInstance` is a running instance of a `SkipService`, providing access to its resources
 * and operations to manage subscriptions and the service itself.
 */
export interface ServiceInstance {
  readonly forkName: Nullable<string>;

  /**
   * Instantiate a resource with some parameters and client session authentication token.
   *
   * @remarks
   * The instance remains in the reactive graph until it is closed via
   * `closeResourceInstance` or its subscription ends via `unsubscribe`
   * (e.g. an SSE client disconnect), after which the resource GC destroys it
   * once its TTL expires and a subsequent activity triggers a sweep. See
   * `SkipService.gcConfig` to tune the GC.
   *
   * @param identifier - The resource instance identifier
   * @param resource - A resource name, which must correspond to a key in this `SkipService`'s `resources` field
   * @param params - Resource parameters, which will be passed to the resource constructor specified in this `SkipService`'s `resources` field
   * @returns The resulting promise
   */
  instantiateResource(
    identifier: string,
    resource: string,
    params: Json,
  ): Promise<void>;

  /**
   * Creates if not exists and get all current values of specified resource.
   *
   * @remarks `K` and `V` are caller-asserted and not validated at runtime.
   *
   * @param resource - the resource name corresponding to a key in remotes field of SkipService
   * @param params - the parameters of the resource used to build the resource with the corresponding constructor specified in remotes field of SkipService
   * @returns The current values of the corresponding resource with reactive response token to allow subscription
   */
  getAll<K extends Json, V extends Json>(
    resource: string,
    params?: Json,
  ): Promise<Entry<K, V>[]>;

  /**
   * Get the current value of a key in the specified resource instance, creating it if it doesn't already exist.
   *
   * @remarks `K` and `V` are caller-asserted and not validated at runtime.
   *
   * @param resource - A resource name, which must correspond to a key in this `SkipService`'s `resources` field
   * @param key - A key to look up in the resource instance
   * @param params - Resource parameters, passed to the resource constructor specified in this `SkipService`'s `resources` field
   * @returns The current value(s) for this key in the specified resource instance
   */
  getArray<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params?: Json,
  ): Promise<V[]>;

  /**
   * Close the specified resource instance and queue it for garbage collection.
   *
   * @remarks
   * The instance is tombstoned immediately but destroyed asynchronously by
   * the resource GC: once its TTL expires (default 30s, configurable via
   * `SkipService.gcConfig`) and a subsequent runtime activity (`subscribe`,
   * `instantiateResource`, `unsubscribe`, or `closeResourceInstance`)
   * triggers a sweep. This method does not guarantee synchronous destruction.
   *
   * When a subscription ends via `unsubscribe` (e.g. an SSE client
   * disconnects), the instance is already tombstoned automatically — calling
   * this method afterwards is redundant but harmless.
   *
   * @param resourceInstanceId - The resource identifier
   */
  closeResourceInstance(resourceInstanceId: string): void;

  /**
   * Returns the size in bytes of Skip's persistent memory.
   *
   * This measures the memory used by Skip's internal allocator.
   * Useful for detecting memory leaks in the runtime.
   *
   * @returns The persistent memory size in bytes.
   */
  getSkipPersistentSize(): number;

  /**
   * Initiate reactive subscription on a resource instance.
   *
   * @remarks `K` and `V` are caller-asserted and not validated at runtime.
   *
   * If the instance was previously tombstoned (e.g. by an earlier
   * `unsubscribe` or `closeResourceInstance`) but not yet swept by the GC,
   * subscribing revives it: the tombstone is cleared and the instance stays
   * live. Once the GC has destroyed the instance, subscribing throws
   * `SkipUnknownCollectionError`.
   *
   * @param resourceInstanceId - the resource instance identifier
   * @param notifier - the object containing subscription callbacks
   * @param notifier.subscribed - A callback to execute when subscription effectively done
   * @param notifier.notify - A callback to execute on collection updates
   * @param notifier.close - A callback to execute on resource close
   * @param watermark - the watermark where to start the subscription
   * @returns A subscription identifier
   */
  subscribe<K extends Json, V extends Json>(
    resourceInstanceId: string,
    notifier: {
      subscribed: () => void;
      notify: (update: CollectionUpdate<K, V>) => void;
      close: () => void;
    },
    watermark?: string | Watermark,
  ): SubscriptionID;

  /**
   * Terminate a client's subscription to a reactive resource instance.
   *
   * @remarks
   * This is the SSE disconnect path: when the last subscription to a resource
   * instance ends, the instance is automatically tombstoned and queued for
   * garbage collection. The GC destroys it once its TTL expires (default 30s,
   * configurable via `SkipService.gcConfig`) and a subsequent runtime
   * activity (`subscribe`, `instantiateResource`, `unsubscribe`,
   * `closeResourceInstance`) triggers a sweep. No manual cleanup is needed.
   *
   * @param id - The subscription identifier returned by a call to `subscribe`
   */
  unsubscribe(id: SubscriptionID): void;

  /**
   * Update an input collection.
   *
   * @remarks `K` and `V` are caller-asserted and not validated at runtime against the service's `InputDefinition`.
   *
   * @param collection - the name of the input collection to update
   * @param entries - entries to update in the collection.
   */
  update<K extends Json, V extends Json>(
    collection: string,
    entries: Entry<K, V>[],
  ): Promise<void>;

  /**
   * Update multiple input collections atomically.
   * @param collections - The collections to update with the values
   */
  updateAll(collections: {
    [name: string]: Entry<Json, Json>[];
  }): Promise<void>;

  /**
   * Close all resources and shut down the service.
   * Any subsequent calls on the service will result in errors.
   * @returns The promise of externals services shutdowns
   */
  close(): Promise<unknown>;

  /**
   * Hot-reload the running service with a new `SkipService` definition.
   *
   * @remarks The replacement service may have a different `InputDefs` or
   * `ResourceInputs` shape from the service originally passed to `initService`;
   * `changes` controls which inputs, resources, and computations are reloaded.
   */
  reload<
    InputDefs extends AllInputDefs<InputDefs>,
    ResourceInputs extends AllSharedCollections<ResourceInputs>,
  >(
    service: SkipService<InputDefs, ResourceInputs>,
    changes: ChangeManager,
  ): Promise<void>;

  /**
   * Attempt to complete any secondary 2PC commits that previously failed after
   * the pivot committed. Resolves immediately if no commits are pending.
   */
  drainPendingCommits(): Promise<void>;

  /**
   * Start an optimistic concurrency control (OCC) transaction with snapshot
   * reads, read-your-own-writes, and read-set / write-write validation on commit.
   */
  startTransaction(options?: TransactionOptions): Transaction;

  /**
   * Execute `fn` inside an OCC transaction, automatically committing and
   * retrying on {@link SkipTransactionConflictError}.
   */
  runTransaction<T>(
    fn: (tx: Transaction) => Promise<T>,
    options?: RunTransactionOptions,
  ): Promise<T>;
}

export class ServiceInstanceImpl implements ServiceInstance {
  readonly #refs: ToBinding;
  #definition: ServiceDefinition;
  #persistence?: PersistenceCoordinator;
  readonly #txCommitMutex = new AsyncRWLock();
  readonly #activeTransactions = new Map<string, TransactionImpl>();
  readonly #keyVersions = new Map<string, Map<string, number>>();
  #writeSeq = 0;
  #closed = false;
  readonly #serviceId: string;

  constructor(
    refs: ToBinding,
    readonly forkName: Nullable<string>,
    definition: ServiceDefinition,
    persistence?: PersistenceCoordinator,
    serviceId: string = crypto.randomUUID(),
  ) {
    this.#refs = refs;
    this.#definition = definition;
    this.#persistence = persistence;
    this.#serviceId = serviceId;
    if (!this.forkName) {
      this.#persistence?.setReconcileLock((fn) =>
        this.#txCommitMutex.runExclusive(fn),
      );
      refs.registerOpenService(serviceId);
    }
  }

  instantiateResource(
    identifier: string,
    resource: string,
    params: Json,
  ): Promise<void> {
    this.#refs.setFork(this.forkName);
    return this.#refs.runAsync(
      () =>
        this.#refs.binding.SkipRuntime_Runtime__createResource(
          identifier,
          resource,
          this.#refs.json().exportJSON(params),
        ),
      this.#serviceId,
    );
  }

  async getAll<K extends Json, V extends Json>(
    resource: string,
    params: Json = {},
  ): Promise<Entry<K, V>[]> {
    const uuid = crypto.randomUUID();
    await this.instantiateResource(uuid, resource, params);
    try {
      this.#refs.setFork(this.forkName);
      const result = this.#refs.runWithGC(() => {
        return this.#refs
          .json()
          .importJSON(
            this.#refs.binding.SkipRuntime_Runtime__getAll(
              resource,
              this.#refs.json().exportJSON(params),
            ),
            true,
          );
      });
      if (typeof result == "number")
        throw this.#refs.handles.deleteHandle(result as Handle<Error>);
      return result as Entry<K, V>[];
    } finally {
      this.closeResourceInstance(uuid);
    }
  }

  async getArray<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params: Json = {},
  ): Promise<V[]> {
    const uuid = crypto.randomUUID();
    await this.instantiateResource(uuid, resource, params);
    try {
      this.#refs.setFork(this.forkName);
      const skjson = this.#refs.json();
      const result = this.#refs.runWithGC(() => {
        return skjson.importJSON(
          this.#refs.binding.SkipRuntime_Runtime__getForKey(
            resource,
            skjson.exportJSON(params),
            skjson.exportJSON(key),
          ),
          true,
        );
      });
      if (typeof result == "number")
        throw this.#refs.handles.deleteHandle(result as Handle<Error>);
      return result as V[];
    } finally {
      this.closeResourceInstance(uuid);
    }
  }

  closeResourceInstance(resourceInstanceId: string): void {
    this.#refs.setFork(this.forkName);
    const errorHdl = this.#refs.runWithGC(() => {
      return this.#refs.binding.SkipRuntime_Runtime__closeResource(
        resourceInstanceId,
      );
    });
    if (errorHdl) throw this.#refs.handles.deleteHandle(errorHdl);
  }

  getSkipPersistentSize(): number {
    return Number(this.#refs.binding.SkipRuntime_getSkipPersistentSize());
  }

  subscribe<K extends Json, V extends Json>(
    resourceInstanceId: string,
    notifier: {
      subscribed: () => void;
      notify: (update: CollectionUpdate<K, V>) => void;
      close: () => void;
    },
    watermark?: string | Watermark,
  ): SubscriptionID {
    this.#refs.setFork(this.forkName);
    const session = this.#refs.runWithGC(() => {
      const sknotifier = this.#refs.binding.SkipRuntime_createNotifier(
        this.#refs.handles.register(notifier),
      );
      return this.#refs.binding.SkipRuntime_Runtime__subscribe(
        resourceInstanceId,
        sknotifier,
        watermark?.toString() ?? null,
      );
    });
    if (session == -1n) {
      throw new SkipUnknownCollectionError(
        `Unknown resource instance '${resourceInstanceId}'`,
      );
    } else if (session == -2n) {
      throw new SkipResourceInstanceInUseError(
        `Resource instance '${resourceInstanceId}' cannot be subscribed twice.`,
      );
    } else if (session < 0n) {
      throw this.#refs.handles.deleteHandle(Number(-session) as Handle<Error>);
    }
    return new SubscriptionID(resourceInstanceId);
  }

  unsubscribe(id: SubscriptionID): void {
    this.#refs.setFork(this.forkName);
    const errorHdl = this.#refs.runWithGC(() => {
      return this.#refs.binding.SkipRuntime_Runtime__unsubscribe(id.toString());
    });
    if (errorHdl) {
      throw this.#refs.handles.deleteHandle(errorHdl);
    }
  }

  async update<K extends Json, V extends Json>(
    collection: string,
    entries: Entry<K, V>[],
  ): Promise<void> {
    this.#refs.assertNotInAsyncCompute(this.#serviceId, "update");
    if (!this.#definition.hasInput(collection)) {
      throw new SkipUnknownCollectionError(`Unknown input '${collection}'`);
    }
    const snapshot = cloneJsonValue(entries) as Entry<K, V>[];
    this.#refs.assertServiceOpen(this.#serviceId);
    if (this.#persistence?.isPersisted(collection)) {
      return this.#txCommitMutex.runExclusive(async () => {
        let fork: ServiceInstanceImpl | null = null;
        let asyncState: AsyncWriteState | null = null;
        let startReloadGen = 0;
        let committedEntries: Entry<Json, Json>[] = snapshot as Entry<
          Json,
          Json
        >[];
        await this.#persistence!.executeWrite(
          { [collection]: snapshot as Entry<Json, Json>[] },
          {
            apply: async () => {
              this.#refs.assertServiceOpen(this.#serviceId);
              startReloadGen = this.#refs.getReloadGen(this.#serviceId);
              asyncState = this.#refs.createAsyncWriteState();
              this.#refs.setFork(this.forkName);
              fork = this.fork(crypto.randomUUID());
              const normalized = await fork.update_(
                collection,
                snapshot,
                asyncState,
                true,
              );
              committedEntries = (normalized ?? snapshot) as Entry<
                Json,
                Json
              >[];
              return { [collection]: committedEntries };
            },
            merge: async () => {
              this.#refs.assertServiceOpen(this.#serviceId);
              await fork!.mergeAsync([], true, asyncState!, startReloadGen);
              this.#recordCommittedKeys({ [collection]: committedEntries });
            },
            abort: () => {
              try {
                fork?.abortFork();
              } catch (_: unknown) {
                // Ignore cleanup failure so the original exception propagates.
              }
            },
          },
        );
      });
    }
    return this.#txCommitMutex.runShared(async () => {
      if (this.#persistence?.hasPendingCommits()) {
        throw new SkipPersistenceError(
          "Writes blocked while pending 2PC commits are awaiting reconciliation.",
        );
      }
      this.#refs.assertServiceOpen(this.#serviceId);
      const startReloadGen = this.#refs.getReloadGen(this.#serviceId);
      const asyncState = this.#refs.createAsyncWriteState();
      this.#refs.setFork(this.forkName);
      const uuid = crypto.randomUUID();
      const fork = this.fork(uuid);
      try {
        const normalized = await fork.update_(
          collection,
          snapshot,
          asyncState,
          this.#activeTransactions.size > 0,
        );
        this.#refs.assertServiceOpen(this.#serviceId);
        if (this.#refs.getReloadGen(this.#serviceId) !== startReloadGen) {
          throw new SkipError(
            "ConcurrentFork: service was reloaded while write was pending.",
          );
        }
        await fork.mergeAsync([], true, asyncState, startReloadGen);
        if (this.#activeTransactions.size > 0) {
          const finalEntries =
            normalized ?? this.#normalizeJson(snapshot as Entry<Json, Json>[]);
          this.#recordCommittedKeys({
            [collection]: finalEntries,
          });
        } else {
          this.#recordCommittedKeys({
            [collection]: snapshot as Entry<Json, Json>[],
          });
        }
      } catch (ex: unknown) {
        try {
          fork.abortFork();
        } catch (_: unknown) {
          // Ignore cleanup failure so the original exception propagates.
        }
        throw ex;
      }
    });
  }

  /* Runs the write through runAsync, which replays it until no async call is pending. */
  private async update_<K extends Json, V extends Json>(
    collection: string,
    entries: Entry<K, V>[],
    asyncState: AsyncWriteState = this.#refs.createAsyncWriteState(),
    normalize: boolean = false,
  ): Promise<Entry<K, V>[] | undefined> {
    if (!this.#definition.hasInput(collection)) {
      throw new SkipUnknownCollectionError(`Unknown input '${collection}'`);
    }
    this.#refs.setFork(this.forkName);
    let normalized: Entry<K, V>[] | undefined;
    await this.#refs.runAsync(
      () => {
        const json = this.#refs.json();
        const exported = json.exportJSON(entries);
        if (normalize && normalized === undefined) {
          normalized = json.importJSON(exported, true) as Entry<K, V>[];
        }
        return this.#refs.binding.SkipRuntime_Runtime__update(
          collection,
          exported,
        );
      },
      this.#serviceId,
      asyncState,
    );
    return normalized;
  }

  async updateAll(collections: {
    [name: string]: Entry<Json, Json>[];
  }): Promise<void> {
    this.#refs.assertNotInAsyncCompute(this.#serviceId, "updateAll");
    const inputNames = Object.keys(collections);
    for (const input of inputNames) {
      if (!this.#definition.hasInput(input)) {
        throw new SkipUnknownCollectionError(`Unknown input '${input}'`);
      }
    }
    const snapshot = cloneJsonValue(collections) as {
      [name: string]: Entry<Json, Json>[];
    };
    this.#refs.assertServiceOpen(this.#serviceId);
    if (
      this.#persistence &&
      inputNames.some((c) => this.#persistence!.isPersisted(c))
    ) {
      return this.#txCommitMutex.runExclusive(async () => {
        let fork: ServiceInstanceImpl | null = null;
        let asyncState: AsyncWriteState | null = null;
        let startReloadGen = 0;
        let committedCollections: Record<string, Entry<Json, Json>[]> =
          snapshot;
        await this.#persistence!.executeWrite(snapshot, {
          apply: async () => {
            this.#refs.assertServiceOpen(this.#serviceId);
            startReloadGen = this.#refs.getReloadGen(this.#serviceId);
            asyncState = this.#refs.createAsyncWriteState();
            this.#refs.setFork(this.forkName);
            fork = this.fork(crypto.randomUUID());
            const normalized = await fork.updateAll_(
              snapshot,
              asyncState,
              true,
            );
            committedCollections = normalized ?? snapshot;
            return committedCollections;
          },
          merge: async () => {
            this.#refs.assertServiceOpen(this.#serviceId);
            await fork!.mergeAsync([], true, asyncState!, startReloadGen);
            this.#recordCommittedKeys(committedCollections);
          },
          abort: () => {
            try {
              fork?.abortFork();
            } catch (_: unknown) {
              // Ignore cleanup failure so the original exception propagates.
            }
          },
        });
      });
    }
    return this.#txCommitMutex.runShared(async () => {
      if (this.#persistence?.hasPendingCommits()) {
        throw new SkipPersistenceError(
          "Writes blocked while pending 2PC commits are awaiting reconciliation.",
        );
      }
      this.#refs.assertServiceOpen(this.#serviceId);
      const startReloadGen = this.#refs.getReloadGen(this.#serviceId);
      const asyncState = this.#refs.createAsyncWriteState();
      this.#refs.setFork(this.forkName);
      const uuid = crypto.randomUUID();
      const fork = this.fork(uuid);
      try {
        const normalized = await fork.updateAll_(
          snapshot,
          asyncState,
          this.#activeTransactions.size > 0,
        );
        this.#refs.assertServiceOpen(this.#serviceId);
        if (this.#refs.getReloadGen(this.#serviceId) !== startReloadGen) {
          throw new SkipError(
            "ConcurrentFork: service was reloaded while write was pending.",
          );
        }
        await fork.mergeAsync([], true, asyncState, startReloadGen);
        if (this.#activeTransactions.size > 0) {
          const finalCollections = normalized ?? this.#normalizeJson(snapshot);
          this.#recordCommittedKeys(finalCollections);
        } else {
          this.#recordCommittedKeys(snapshot);
        }
      } catch (ex: unknown) {
        try {
          fork.abortFork();
        } catch (_: unknown) {
          // Ignore cleanup failure so the original exception propagates.
        }
        if (ex instanceof Error) {
          const matches =
            /^(?:InvariantViolation: )?Invariant violation: Directory not found: \/([^/]+)\/$/.exec(
              ex.message,
            );
          if (matches?.length === 2) {
            throw new SkipUnknownCollectionError(
              `Unknown input '${matches[1]}'`,
            );
          }
        }
        throw ex;
      }
    });
  }

  private async updateAll_(
    collections: {
      [name: string]: Entry<Json, Json>[];
    },
    asyncState: AsyncWriteState = this.#refs.createAsyncWriteState(),
    normalize: boolean = false,
  ): Promise<Record<string, Entry<Json, Json>[]> | undefined> {
    this.#refs.setFork(this.forkName);
    let normalized: Record<string, Entry<Json, Json>[]> | undefined;
    await this.#refs.runAsync(
      () => {
        const json = this.#refs.json();
        const exported = json.exportJSON(collections);
        if (normalize && normalized === undefined) {
          normalized = json.importJSON(exported, true) as Record<
            string,
            Entry<Json, Json>[]
          >;
        }
        return this.#refs.binding.SkipRuntime_Runtime__updateAll(exported);
      },
      this.#serviceId,
      asyncState,
    );
    return normalized;
  }

  drainPendingCommits(): Promise<void> {
    this.#refs.assertNotInAsyncCompute(this.#serviceId, "drainPendingCommits");
    if (!this.#persistence) return Promise.resolve();
    return this.#persistence.drainPendingCommits();
  }

  startTransaction(options?: TransactionOptions): Transaction {
    this.#refs.assertNotInAsyncCompute(this.#serviceId, "startTransaction");
    if (this.#closed) {
      throw new SkipError("Cannot start a transaction on a closed service.");
    }
    if (this.forkName) {
      throw new SkipError("Transactions cannot be started inside a fork.");
    }
    if (options?.ttlMs !== undefined) {
      validateTransactionTtlMs(options.ttlMs);
    }
    const txId = crypto.randomUUID();
    const startSeq = this.#writeSeq;
    const baseForkImpl = this.fork(`tx-base-${txId}`);
    let workForkImpl: ServiceInstanceImpl;
    try {
      workForkImpl = this.fork(`tx-work-${txId}`);
    } catch (ex: unknown) {
      try {
        baseForkImpl.abortFork();
      } catch (_: unknown) {
        // Ignore cleanup failure.
      }
      throw ex;
    }

    const wrapFork = (f: ServiceInstanceImpl): TransactionForkTarget => ({
      getAll: <K extends Json, V extends Json>(
        resource: string,
        params: Json = {},
      ) => f.getAll<K, V>(resource, params),
      getArray: <K extends Json, V extends Json>(
        resource: string,
        key: K,
        params: Json = {},
      ) => f.getArray<K, V>(resource, key, params),
      applyUpdate: async (collection: string, entries: Entry<Json, Json>[]) => {
        if (!this.#definition.hasInput(collection)) {
          throw new SkipUnknownCollectionError(`Unknown input '${collection}'`);
        }
        const normalized = await f.update_(
          collection,
          entries,
          undefined,
          true,
        );
        return normalized ?? entries;
      },
      applyUpdateAll: async (
        collections: Record<string, Entry<Json, Json>[]>,
      ) => {
        for (const input of Object.keys(collections)) {
          if (!this.#definition.hasInput(input)) {
            throw new SkipUnknownCollectionError(`Unknown input '${input}'`);
          }
        }
        const normalized = await f.updateAll_(collections, undefined, true);
        return normalized ?? collections;
      },
      cancelPendingAsync: (reason: Error) => {
        if (f.forkName !== null) {
          this.#refs.cancelPendingAsyncWrites(f.forkName, reason);
        }
      },
      abortFork: () => f.abortFork(),
    });

    let tx: TransactionImpl;
    try {
      tx = new TransactionImpl(
        txId,
        {
          startSeq,
          baseFork: wrapFork(baseForkImpl),
          workFork: wrapFork(workForkImpl),
          validateAndCommit: (seq, baseFork, reads, writes) =>
            this.#validateAndCommitTransaction(seq, baseFork, reads, writes),
          onClosed: (id) => {
            this.#activeTransactions.delete(id);
            this.#pruneKeyVersions();
          },
        },
        options,
      );
    } catch (ex: unknown) {
      try {
        baseForkImpl.abortFork();
      } catch (_: unknown) {
        // Ignore cleanup failure.
      }
      try {
        workForkImpl.abortFork();
      } catch (_: unknown) {
        // Ignore cleanup failure.
      }
      throw ex;
    }
    this.#activeTransactions.set(txId, tx);
    return tx;
  }

  runTransaction<T>(
    fn: (tx: Transaction) => Promise<T>,
    options?: RunTransactionOptions,
  ): Promise<T> {
    return executeWithRetry((opts) => this.startTransaction(opts), fn, options);
  }

  #normalizeJson<T extends Json>(value: T): T {
    this.#refs.setFork(this.forkName);
    return this.#refs.runWithGC(() => {
      const json = this.#refs.json();
      return json.importJSON(json.exportJSON(value), true) as T;
    });
  }

  #recordCommittedKeys(collections: Record<string, Entry<Json, Json>[]>): void {
    const seq = ++this.#writeSeq;
    if (this.#activeTransactions.size === 0) {
      this.#keyVersions.clear();
      return;
    }
    for (const [col, entries] of Object.entries(collections)) {
      let colMap = this.#keyVersions.get(col);
      if (!colMap) {
        colMap = new Map();
        this.#keyVersions.set(col, colMap);
      }
      for (const entry of entries) {
        colMap.set(canonicalJsonStringify(entry[0]), seq);
      }
    }
  }

  #pruneKeyVersions(): void {
    if (this.#activeTransactions.size === 0) {
      this.#keyVersions.clear();
      return;
    }
    let minStartSeq = Infinity;
    for (const tx of this.#activeTransactions.values()) {
      if (tx.startSeq < minStartSeq) {
        minStartSeq = tx.startSeq;
      }
    }
    for (const [col, colMap] of this.#keyVersions.entries()) {
      for (const [k, ver] of colMap.entries()) {
        if (ver <= minStartSeq) {
          colMap.delete(k);
        }
      }
      if (colMap.size === 0) {
        this.#keyVersions.delete(col);
      }
    }
  }

  async #validateAndCommitTransaction(
    startSeq: number,
    baseFork: TransactionForkTarget,
    reads: readonly TransactionReadRecord[],
    writes: Record<string, Entry<Json, Json>[]>,
  ): Promise<void> {
    this.#refs.assertNotInAsyncCompute(this.#serviceId, "commit");
    return this.#txCommitMutex.runExclusive(async () => {
      // 1. Check write-write conflicts against keys committed after startSeq.
      for (const [col, entries] of Object.entries(writes)) {
        const colVersions = this.#keyVersions.get(col);
        if (!colVersions) continue;
        for (const entry of entries) {
          const keyStr = canonicalJsonStringify(entry[0]);
          const ver = colVersions.get(keyStr);
          if (ver !== undefined && ver > startSeq) {
            throw new SkipTransactionConflictError(
              `Transaction write-write conflict on collection '${col}' key ${keyStr}.`,
            );
          }
        }
      }

      // 2. Validate read-set against latest committed state on main.
      for (const r of reads) {
        if (r.kind === "getAll") {
          const expected = await baseFork.getAll(r.resource, r.params);
          const actual = await this.getAll(r.resource, r.params);
          if (
            canonicalJsonStringify(expected) !== canonicalJsonStringify(actual)
          ) {
            throw new SkipTransactionConflictError(
              `Transaction read-set conflict on resource '${r.resource}'.`,
            );
          }
        } else {
          const expected = await baseFork.getArray(
            r.resource,
            r.key!,
            r.params,
          );
          const actual = await this.getArray(r.resource, r.key!, r.params);
          if (
            canonicalJsonStringify(expected) !== canonicalJsonStringify(actual)
          ) {
            throw new SkipTransactionConflictError(
              `Transaction read-set conflict on resource '${r.resource}' key ${JSON.stringify(r.key)}.`,
            );
          }
        }
      }

      // 3. Apply writes (no-op if read-only transaction).
      const touchedCols = Object.keys(writes);
      if (touchedCols.length === 0) {
        return;
      }

      const hasPersisted =
        this.#persistence !== undefined &&
        touchedCols.some((c) => this.#persistence!.isPersisted(c));

      if (hasPersisted) {
        let commitFork: ServiceInstanceImpl | null = null;
        let asyncState: AsyncWriteState | null = null;
        let startReloadGen = 0;
        let committedWrites: Record<string, Entry<Json, Json>[]> = writes;
        await this.#persistence!.executeWrite(writes, {
          apply: async () => {
            this.#refs.assertServiceOpen(this.#serviceId);
            startReloadGen = this.#refs.getReloadGen(this.#serviceId);
            asyncState = this.#refs.createAsyncWriteState();
            this.#refs.setFork(this.forkName);
            commitFork = this.fork(crypto.randomUUID());
            const normalized = await commitFork.updateAll_(
              writes,
              asyncState,
              true,
            );
            committedWrites = normalized ?? writes;
            return committedWrites;
          },
          merge: async () => {
            this.#refs.assertServiceOpen(this.#serviceId);
            await commitFork!.mergeAsync([], true, asyncState!, startReloadGen);
            this.#recordCommittedKeys(committedWrites);
          },
          abort: () => {
            try {
              commitFork?.abortFork();
            } catch (_: unknown) {
              // Ignore cleanup failure.
            }
          },
        });
      } else {
        if (this.#persistence?.hasPendingCommits()) {
          throw new SkipPersistenceError(
            "Writes blocked while pending 2PC commits are awaiting reconciliation.",
          );
        }
        this.#refs.assertServiceOpen(this.#serviceId);
        const startReloadGen = this.#refs.getReloadGen(this.#serviceId);
        const asyncState = this.#refs.createAsyncWriteState();
        this.#refs.setFork(this.forkName);
        const commitFork = this.fork(crypto.randomUUID());
        try {
          await commitFork.updateAll_(writes, asyncState);
          await commitFork.mergeAsync([], true, asyncState, startReloadGen);
          this.#recordCommittedKeys(writes);
        } catch (ex: unknown) {
          try {
            commitFork.abortFork();
          } catch (_: unknown) {
            // Ignore cleanup failure.
          }
          if (
            ex instanceof Error &&
            (ex.message.includes("Fork conflict") ||
              ex.message.includes("ConcurrentFork"))
          ) {
            throw new SkipTransactionConflictError(ex.message);
          }
          throw ex;
        }
      }
    });
  }

  async close(): Promise<unknown> {
    this.#refs.assertNotInAsyncCompute(this.#serviceId, "close");
    const wasClosed = this.#closed;
    const wasServiceOpen =
      this.forkName === null && !this.#refs.isServiceClosed(this.#serviceId);
    const savedGCProvider = this.#refs.getGCConfigProvider(this.forkName);
    if (this.forkName === null) {
      this.#refs.markServiceClosed(this.#serviceId);
    }
    this.#refs.cancelPendingAsyncWrites(
      this.forkName,
      new SkipError("Service closed while async calls were pending."),
      this.#serviceId,
    );
    this.#closed = true;
    let irreversible = false;
    let closePromise: Promise<unknown>;
    try {
      const active = Array.from(this.#activeTransactions.values());
      await Promise.allSettled(active.map((tx) => tx.abort()));
      this.#activeTransactions.clear();
      this.#keyVersions.clear();
      if (this.#persistence?.hasPersistedStores()) {
        try {
          await this.#persistence.drainPendingCommits();
        } catch (_: unknown) {
          // Best-effort drain on shutdown; startup recovery handles remaining commits.
        }
        // Close outside #txCommitMutex so any in-flight reconciliation loop
        // waiting on #txCommitMutex can finish without deadlocking shutdown.
        irreversible = true;
        await this.#persistence.close();
      }
      this.#refs.setFork(this.forkName);
      const result = this.#refs.runWithGC(() => {
        return this.#refs.binding.SkipRuntime_closeService();
      });
      if (result >= 0) {
        irreversible = true;
        if (this.#persistence && !this.#persistence.hasPersistedStores()) {
          await this.#persistence.close();
        }
        this.#refs.deleteGCConfigProvider(this.forkName);
        closePromise = this.#refs.handles.deleteHandle(
          result as Handle<Promise<unknown>>,
        );
      } else {
        const errorHdl = -(result as number) as Handle<Error>;
        throw this.#refs.handles.deleteErrorHandle(errorHdl);
      }
    } catch (ex: unknown) {
      if (!irreversible) {
        this.#closed = wasClosed;
        if (wasServiceOpen) {
          this.#refs.markServiceOpen(this.#serviceId);
        }
        this.#refs.setGCConfigProvider(this.forkName, savedGCProvider);
      }
      throw ex;
    } finally {
      if (irreversible && this.forkName === null) {
        this.#refs.cleanupClosedService(this.#serviceId);
      }
    }
    return await closePromise;
  }

  async reload<
    InputDefs extends AllInputDefs<InputDefs>,
    ResourceInputs extends AllSharedCollections<ResourceInputs>,
  >(
    service: SkipService<InputDefs, ResourceInputs>,
    changes: ChangeManager,
  ): Promise<void> {
    this.#refs.assertNotInAsyncCompute(this.#serviceId, "reload");
    if (this.forkName) {
      throw new SkipError("Reload cannot be called in transaction.");
    }
    const provider = service.gcConfig ? service.gcConfig.bind(service) : null;
    return this.#refs.runReloadExclusive(this.#serviceId, async () => {
      if (this.#persistence?.hasPendingCommits()) {
        throw new SkipPersistenceError(
          "Reload blocked while pending 2PC commits are awaiting reconciliation.",
        );
      }
      this.#refs.assertServiceOpen(this.#serviceId);
      const definition = this.#definition.derive(eraseService(service));
      this.#refs.registerServiceDefinitionId(definition, this.#serviceId);
      const asyncState = this.#refs.createAsyncWriteState();
      this.#refs.setFork(this.forkName);
      const uuid = crypto.randomUUID();
      const fork = this.fork(uuid);
      this.#refs.setGCConfigProvider(uuid, provider);
      const registeredHandles: Handle<ServiceDefinition>[] = [];
      const state = { merged: false };
      try {
        const streamsToClose = await fork._reload(
          definition,
          changes,
          asyncState,
          registeredHandles,
        );
        this.#refs.assertServiceOpen(this.#serviceId);
        await this.#txCommitMutex.runShared(async () => {
          if (this.#persistence?.hasPendingCommits()) {
            throw new SkipPersistenceError(
              "Reload blocked while pending 2PC commits are awaiting reconciliation.",
            );
          }
          await fork.mergeAsync(streamsToClose, false, asyncState);
          state.merged = true;
          this.#definition = definition;
          this.#refs.bumpReloadGen(this.#serviceId);
        });
        // Release handles from superseded attempts; the last handle belongs to
        // the committed service and is owned by SkipRuntime_deleteService.
        while (registeredHandles.length > 1) {
          this.#refs.handles.deleteHandle(registeredHandles.shift()!);
        }
        this.#refs.setGCConfigProvider(this.forkName, provider);
        this.closeResourceStreams(streamsToClose);
      } catch (ex: unknown) {
        if (!state.merged) {
          try {
            fork.abortFork();
          } catch (_: unknown) {
            // Ignore cleanup failure so the original exception propagates.
          }
          for (const h of registeredHandles) {
            this.#refs.handles.deleteHandle(h);
          }
        }
        throw ex;
      } finally {
        this.#refs.deleteGCConfigProvider(uuid);
      }
    });
  }

  private async _reload(
    definition: ServiceDefinition,
    changes: ChangeManager,
    asyncState: AsyncWriteState,
    registeredHandles: Handle<ServiceDefinition>[],
  ): Promise<string[]> {
    this.#refs.setFork(this.forkName);
    const result = await this.#refs.runAsyncResult<
      [Handle<Promise<void>>[], string[]]
    >(
      () => {
        const changesHdl = this.#refs.handles.register(changes);
        this.#refs.changes = changesHdl;
        try {
          const skservicehHdl = this.#refs.handles.register(definition);
          registeredHandles.push(skservicehHdl);
          const skservice =
            this.#refs.binding.SkipRuntime_createService(skservicehHdl);
          return this.#refs.binding.SkipRuntime_Runtime__reload(skservice);
        } finally {
          this.#refs.handles.deleteHandle(changesHdl);
          this.#refs.changes = null;
        }
      },
      this.#serviceId,
      asyncState,
    );
    const [handles, res] = result;
    const promises = handles.map((h) => this.#refs.handles.deleteHandle(h));
    await Promise.all(promises);
    this.#refs.assertServiceOpen(this.#serviceId);
    return res;
  }

  private fork(name: string): ServiceInstanceImpl {
    if (this.forkName) throw new Error(`Unable to fork ${this.forkName}.`);
    this.#refs.setFork(this.forkName);
    this.#refs.fork(name);
    this.#refs.forkGCConfigProvider(this.forkName, name);
    return new ServiceInstanceImpl(
      this.#refs,
      name,
      this.#definition,
      undefined,
      this.#serviceId,
    );
  }

  private async mergeAsync(
    ignore: string[],
    allowSync = true,
    asyncState: AsyncWriteState,
    expectedReloadGen?: number,
  ): Promise<void> {
    if (!this.forkName) throw new Error("Unable to merge fork on main.");
    this.#refs.setFork(this.forkName);
    await this.#refs.mergeAsync(
      ignore,
      allowSync,
      this.#serviceId,
      asyncState,
      expectedReloadGen,
    );
    this.#refs.deleteGCConfigProvider(this.forkName);
  }

  private abortFork(): void {
    if (!this.forkName) throw new Error("Unable to abord fork on main.");
    this.#refs.setFork(this.forkName);
    try {
      this.#refs.abortFork();
    } finally {
      this.#refs.deleteGCConfigProvider(this.forkName);
    }
  }

  private closeResourceStreams(streams: string[]): void {
    this.#refs.setFork(this.forkName);
    const errorHdl = this.#refs.runWithGC(() => {
      return this.#refs.binding.SkipRuntime_Runtime__closeResourceStreams(
        this.#refs.json().exportJSON(streams),
      );
    });
    if (errorHdl) throw this.#refs.handles.deleteHandle(errorHdl);
  }
}

/**
 * Runtime value alias of `ServiceInstanceImpl`, kept so that existing value
 * imports of `ServiceInstance` (e.g. `x instanceof ServiceInstance`) keep
 * working now that `ServiceInstance` is also an interface.
 *
 * Deprecated: use `ServiceInstanceImpl` (or type-only `ServiceInstance`)
 * instead. (Not tagged `@deprecated`: this const merges with the
 * `ServiceInstance` interface, and the tag would mark every type-only use of
 * the interface as deprecated too.)
 */
export const ServiceInstance = ServiceInstanceImpl;

class ValuesImpl<T> implements Values<T> {
  /* Lazy Iterable/Sequence: values are generated from
    the Iterator pointer and stored in materialized.
    Once finished the pointer is nullified. */
  private readonly materialized: (T & DepSafe)[] = [];

  constructor(
    private readonly skjson: JsonConverter,
    private readonly binding: FromBinding,
    private pointer: Pointer<Internal.NonEmptyIterator> | null,
    private readonly key?: Json,
  ) {
    this.pointer = pointer;
  }

  private next(): Nullable<T & DepSafe> {
    if (this.pointer === null) {
      return null;
    }

    const v = this.skjson.importOptJSON(
      this.binding.SkipRuntime_NonEmptyIterator__next(this.pointer),
    ) as Nullable<T & DepSafe>;

    if (v === null) {
      this.pointer = null;
    } else {
      this.materialized.push(v);
    }
    return v;
  }

  getUnique(_default?: { ifMany?: T }): T & DepSafe {
    if (this.materialized.length < 1) {
      this.next();
    }
    const first = this.materialized[0];
    if (first === undefined /* i.e. this.materialized.length == 0 */) {
      const forKey =
        this.key !== undefined ? ` for key ${formatKey(this.key)}` : "";
      throw new SkipNonUniqueValueError(
        `No values found${forKey}, expected 1.`,
      );
    }
    if (this.materialized.length >= 2 || this.next() !== null) {
      if (_default?.ifMany !== undefined) return deepFreeze(_default.ifMany);
      const forKey =
        this.key !== undefined ? ` for key ${formatKey(this.key)}` : "";
      throw new SkipNonUniqueValueError(
        `Multiple values found${forKey}, expected 1.`,
      );
    }
    return first;
  }

  toArray(): (T & DepSafe)[] {
    while (this.next() !== null);
    return this.materialized;
  }

  [Symbol.iterator](): Iterator<T & DepSafe> {
    let i = 0;
    const next = (): IteratorResult<T & DepSafe> => {
      // Invariant: this.materialized.length >= i
      let value = this.materialized[i];
      if (value === undefined /* i.e. this.materialized.length == i */) {
        const next = this.next();
        if (next === null) {
          return { value: null, done: true };
        }
        value = next;
      }
      i++;
      return { value };
    };

    return { next };
  }
}

export class ToBinding {
  readonly #stack: Stack;
  #skjson?: JsonConverter;
  #forkName: Nullable<string>;
  readonly #initializingHandles: Set<Handle<ServiceDefinition>>;
  readonly #openServices: Set<string>;
  readonly #serviceDefinitionIds: WeakMap<ServiceDefinition, string>;
  #activeServiceId: Nullable<string>;
  readonly handles: Handles;
  changes: Nullable<Handle<ChangeManager>>;
  readonly #gcConfigProviders: Map<string, () => GCConfig>;
  readonly #reloadLocks: Map<string, AsyncRWLock>;
  readonly #reloadGens: Map<string, number>;

  constructor(
    public binding: FromBinding,
    public runWithGC: <T>(fn: () => T) => T,
    private getConverter: () => JsonConverter,
    private getError: (skExc: Pointer<Internal.Exception>) => Error,
  ) {
    this.#stack = new Stack();
    this.handles = new Handles();
    this.#forkName = null;
    this.changes = null;
    this.#initializingHandles = new Set();
    this.#gcConfigProviders = new Map();
    this.#reloadLocks = new Map();
    this.#reloadGens = new Map();
    this.#openServices = new Set();
    this.#serviceDefinitionIds = new WeakMap();
    this.#activeServiceId = null;
  }

  registerServiceDefinitionId(
    definition: ServiceDefinition,
    serviceId: string,
  ): void {
    this.#serviceDefinitionIds.set(definition, serviceId);
  }

  getReloadGen(serviceId: Nullable<string>): number {
    if (serviceId === null) return 0;
    return this.#reloadGens.get(serviceId) ?? 0;
  }

  bumpReloadGen(serviceId: string): void {
    this.#reloadGens.set(serviceId, (this.#reloadGens.get(serviceId) ?? 0) + 1);
  }

  runReloadExclusive<T>(serviceId: string, fn: () => Promise<T>): Promise<T> {
    let lock = this.#reloadLocks.get(serviceId);
    if (!lock) {
      lock = new AsyncRWLock();
      this.#reloadLocks.set(serviceId, lock);
    }
    return lock.runExclusive(fn);
  }

  getActiveServiceId(): Nullable<string> {
    return this.#activeServiceId;
  }

  registerOpenService(serviceId: string): void {
    this.#openServices.add(serviceId);
  }

  markServiceOpen(serviceId: string): void {
    this.#openServices.add(serviceId);
    this.#activeServiceId = serviceId;
  }

  markServiceClosed(serviceId: string): void {
    this.#openServices.delete(serviceId);
    if (this.#activeServiceId === serviceId) {
      this.#activeServiceId = null;
    }
  }

  cleanupClosedService(serviceId: string): void {
    this.#reloadLocks.delete(serviceId);
    this.#reloadGens.delete(serviceId);
  }

  isServiceClosed(serviceId: Nullable<string>): boolean {
    return serviceId !== null && !this.#openServices.has(serviceId);
  }

  assertServiceOpen(serviceId: Nullable<string>): void {
    if (this.isServiceClosed(serviceId)) {
      throw new SkipError("Service closed while async calls were pending.");
    }
  }

  register<T>(v: T): Handle<T> {
    return this.handles.register(v);
  }

  deleteHandle<T>(id: Handle<T>): T {
    return this.handles.deleteHandle(id);
  }

  SkipRuntime_getErrorHdl(exn: Pointer<Internal.Exception>): Handle<Error> {
    return this.handles.register(this.getError(exn));
  }

  SkipRuntime_pushContext(context: Pointer<Internal.Context>): void {
    this.#stack.push(context);
  }

  SkipRuntime_popContext(): void {
    this.#stack.pop();
  }

  SkipRuntime_getContext(): Nullable<Pointer<Internal.Context>> {
    return this.#stack.get();
  }

  SkipRuntime_getFork(): Nullable<string> {
    return this.#forkName;
  }

  SkipRuntime_getChangeManager(): number {
    return this.changes ?? 0;
  }

  getGCConfigProvider(forkName: Nullable<string>): Nullable<() => GCConfig> {
    return this.#gcConfigProviders.get(forkName ?? "") ?? null;
  }

  setGCConfigProvider(
    forkName: Nullable<string>,
    provider: Nullable<() => GCConfig>,
  ): void {
    const key = forkName ?? "";
    if (provider) {
      this.#gcConfigProviders.set(key, provider);
    } else {
      this.#gcConfigProviders.delete(key);
    }
  }

  deleteGCConfigProvider(forkName: Nullable<string>): void {
    this.#gcConfigProviders.delete(forkName ?? "");
  }

  forkGCConfigProvider(fromFork: Nullable<string>, toFork: string): void {
    const provider = this.#gcConfigProviders.get(fromFork ?? "");
    if (provider) {
      this.#gcConfigProviders.set(toFork, provider);
    } else {
      this.#gcConfigProviders.delete(toFork);
    }
  }

  SkipRuntime_callGCConfigProvider(): Pointer<Internal.CJSON> {
    const skjson = this.getJsonConverter();
    const provider = this.#gcConfigProviders.get(this.#forkName ?? "");
    if (!provider) {
      return skjson.exportJSON({});
    }
    const config: unknown = provider();
    if (
      typeof config !== "object" ||
      config === null ||
      Array.isArray(config)
    ) {
      throw new TypeError("gcConfig() must return a plain object");
    }
    const record = config as Record<string, unknown>;
    const sanitized: Record<string, unknown> = {};
    for (const [key, value] of Object.entries(record)) {
      if (value === undefined) continue;
      if (
        (key === "ttlMillis" || key === "maxGarbageSize") &&
        typeof value === "number" &&
        (!Number.isFinite(value) ||
          value < -9223372036854775808 ||
          value >= 9223372036854775808)
      ) {
        throw new RangeError(
          `GCConfig: '${key}' must be a finite number in Int64 range`,
        );
      }
      sanitized[key] = value;
    }
    return skjson.exportJSON(sanitized as JsonObject);
  }

  setFork(name: Nullable<string>): void {
    this.#forkName = name;
  }

  // Mapper

  SkipRuntime_Mapper__mapEntry(
    skmapper: Handle<HandlerInfo<JSONMapper>>,
    key: Pointer<Internal.CJSON>,
    values: Pointer<Internal.NonEmptyIterator>,
  ): Pointer<Internal.CJArray> {
    const skjson = this.getJsonConverter();
    const mapper = this.handles.get(skmapper);
    const context = new ContextImpl(this);
    const importedKey = skjson.importJSON(key) as Json;
    let entries;
    try {
      entries = Array.from(
        mapper.object.mapEntry(
          importedKey,
          new ValuesImpl<Json>(skjson, this.binding, values, importedKey),
          context,
        ),
      );
    } catch (ex: unknown) {
      /* A suspended async call, not a failure. Caught here so no exception crosses the
         boundary: the two backends convert exceptions differently, and only the native
         one preserves the error name. No entries is what EagerDir produces when it
         catches AsyncCallPending itself, and the write aborts anyway once the collected
         calls surface, so this row's output is discarded. */
      if (
        ex instanceof SkipAsyncCallPendingError ||
        (ex instanceof Error && ex.name === "SkipAsyncCallPendingError")
      ) {
        return skjson.exportJSON([]);
      }
      throw ex;
    }
    return skjson.exportJSON(entries);
  }

  SkipRuntime_Mapper__getInfo(
    skmapper: Handle<HandlerInfo<JSONMapper>>,
  ): Pointer<Internal.CJObject> {
    return this.getInfo(skmapper);
  }

  SkipRuntime_Mapper__isEquals(
    mapper: Handle<HandlerInfo<JSONMapper>>,
    other: Handle<HandlerInfo<JSONMapper>>,
  ): number {
    const object = this.handles.get(mapper);
    if (this.getChanges()?.needMapperReload(object.name)) {
      return 0;
    }
    return this.isEquals(mapper, other);
  }

  SkipRuntime_deleteMapper(mapper: Handle<HandlerInfo<JSONMapper>>): void {
    this.handles.deleteHandle(mapper);
  }

  // AsyncFunction

  /* The async state of the write currently running a Skip attempt. Skip-side cache
      reads and function registrations happen only inside those synchronous attempts,
      so this pointer always names the write they belong to. Nested/reentrant writes
      save and restore it around their own attempts. */
  private currentAsync: AsyncWriteState | null = null;

  /* Stable per-runtime identity for AsyncFunction constructors. Two different
      top-level classes may share a name (e.g. exported by different modules); the
      class name alone would make their CallIds collide and silently share cached
      results. Keyed by the constructor object, so repeated uses of the same class --
      including across replays of one write -- get the same id. */
  private readonly asyncFunctionCtorIds = new WeakMap<object, number>();
  private nextAsyncFunctionCtorId = 1;

  SkipRuntime_AsyncFunction__getInfo(
    fn: Handle<HandlerInfo<AsyncFunction<Json, Json | null>>>,
  ): Pointer<Internal.CJObject> {
    const object = this.handles.get(fn);
    const ctor = object.object.constructor;
    let ctorId = this.asyncFunctionCtorIds.get(ctor);
    if (ctorId === undefined) {
      ctorId = this.nextAsyncFunctionCtorId++;
      this.asyncFunctionCtorIds.set(ctor, ctorId);
    }
    return this.getInfo(fn, { ctorId });
  }

  SkipRuntime_AsyncCache__get(
    callId: string,
  ): Nullable<Pointer<Internal.CJSON>> {
    const entry = this.currentAsync?.results.get(callId);
    if (entry === undefined) return null;
    return this.getJsonConverter().exportJSON(entry);
  }

  assertInAsyncWrite(): void {
    if (this.currentAsync === null) {
      throw new SkipError("asyncCall outside of a write.");
    }
  }

  private readonly activeSyncComputeServices = new Map<string, number>();

  private isInAsyncCompute(serviceId: Nullable<string>): boolean {
    if (serviceId === null) return false;
    if ((this.activeSyncComputeServices.get(serviceId) ?? 0) > 0) {
      return true;
    }
    return activeComputeServiceStorage?.getStore()?.has(serviceId) ?? false;
  }

  assertNotInAsyncCompute(
    serviceId: Nullable<string>,
    operation: string,
  ): void {
    if (this.isInAsyncCompute(serviceId)) {
      throw new SkipError(
        `Cannot call ServiceInstance.${operation}() re-entrantly on the same service from inside AsyncFunction.compute().`,
      );
    }
  }

  private invokeAsyncCompute<T>(
    serviceId: Nullable<string>,
    fn: () => Promise<T>,
  ): Promise<T> {
    const runSync = (): Promise<T> => {
      if (serviceId === null) {
        return fn();
      }
      this.activeSyncComputeServices.set(
        serviceId,
        (this.activeSyncComputeServices.get(serviceId) ?? 0) + 1,
      );
      try {
        return fn();
      } finally {
        const next = (this.activeSyncComputeServices.get(serviceId) ?? 1) - 1;
        if (next <= 0) {
          this.activeSyncComputeServices.delete(serviceId);
        } else {
          this.activeSyncComputeServices.set(serviceId, next);
        }
      }
    };
    if (serviceId === null || activeComputeServiceStorage === null) {
      return runSync();
    }
    const nextSet = new Set(activeComputeServiceStorage.getStore());
    nextSet.add(serviceId);
    return activeComputeServiceStorage.run(nextSet, runSync);
  }

  /* Active cancellation hooks for in-flight runPendingCalls promises, keyed by
     service and target fork so service close() or fork abort cancels only the
     affected writes promptly. */
  private readonly activeCancellations = new Set<{
    serviceId: Nullable<string>;
    fork: Nullable<string>;
    cancel: (reason: Error) => void;
  }>();

  cancelPendingAsyncWrites(
    fork: Nullable<string>,
    reason: Error,
    serviceId: Nullable<string> = null,
  ): void {
    const cancelAll = fork === null && serviceId === null;
    for (const entry of Array.from(this.activeCancellations)) {
      const matchesService =
        serviceId !== null && entry.serviceId === serviceId;
      const matchesFork = fork !== null && entry.fork === fork;
      if (cancelAll || matchesService || matchesFork) {
        entry.cancel(reason);
      }
    }
  }

  /* Keep an async function reachable by handle id for the replay loop. Skip frees its own
    handle when the aborted transaction is torn down, so we hold a second reference. */
  rememberAsyncFunction(
    handle: Handle<HandlerInfo<AsyncFunction<Json, Json | null>>>,
    fn: AsyncFunction<Json, Json | null>,
  ): void {
    // Handle is an opaque number; the map only needs its numeric identity.
    // asyncCall only runs inside a write attempt, so there is always a current write.
    this.assertInAsyncWrite();
    this.currentAsync!.functions.set(handle as unknown as number, fn);
  }

  /* Run every pending call and store its result. Fail-fast via Promise.all so a
     hanging sibling does not delay rejection when another call rejects, and
     race against service close / fork abort cancellation. */
  async runPendingCalls(
    pending: PendingCall[],
    state: AsyncWriteState,
    fork: Nullable<string>,
    serviceId: Nullable<string> = null,
    cancelToken?: {
      cancelled: Error | null;
      attachReject: (reject: (reason: Error) => void) => void;
      detachReject: () => void;
    },
  ): Promise<void> {
    /* Resolve every function handle before invoking any user code: compute() runs
       synchronously until its first await and may reenter the runtime (starting
       another write). Skip calls already resolved in `state.results` and
       deduplicate within `pending` by `callId`. */
    const seen = new Set<string>();
    const resolved: {
      callId: string;
      input: Json;
      fn: AsyncFunction<Json, Json | null>;
    }[] = [];
    for (const call of pending) {
      if (seen.has(call.callId) || state.results.has(call.callId)) continue;
      seen.add(call.callId);
      const fn = state.functions.get(call.function);
      if (fn === undefined) {
        throw new SkipError(`Unknown async function handle ${call.function}.`);
      }
      resolved.push({ callId: call.callId, input: call.input, fn });
    }
    if (resolved.length === 0) {
      return;
    }
    if (cancelToken?.cancelled) {
      throw cancelToken.cancelled;
    }
    let cancelEntry:
      | {
          serviceId: Nullable<string>;
          fork: Nullable<string>;
          cancel: (reason: Error) => void;
        }
      | undefined;
    const cancelPromise = new Promise<never>((_, reject) => {
      if (cancelToken !== undefined) {
        cancelToken.attachReject(reject);
      } else {
        cancelEntry = { serviceId, fork, cancel: reject };
        this.activeCancellations.add(cancelEntry);
      }
    });
    const results: { callId: string; value: Json | null }[] = new Array<{
      callId: string;
      value: Json | null;
    }>(resolved.length);
    const poolState = { nextIdx: 0, stopped: false };
    const workerCount = Math.min(MAX_ASYNC_CONCURRENCY, resolved.length);
    const workers: Promise<void>[] = [];
    for (let w = 0; w < workerCount; w++) {
      const worker = (async () => {
        while (!poolState.stopped && poolState.nextIdx < resolved.length) {
          const idx = poolState.nextIdx++;
          const { callId, input, fn } = resolved[idx]!;
          try {
            const value: unknown = await this.invokeAsyncCompute(
              serviceId,
              () => fn.compute(input),
            );
            if (value === undefined) {
              throw new SkipError(
                "AsyncFunction.compute() returned undefined; return a JSON value (e.g. null) instead.",
              );
            }
            const cloned = cloneJsonValue(value);
            results[idx] = { callId, value: cloned };
          } catch (err: unknown) {
            poolState.stopped = true;
            throw err;
          }
        }
      })();
      // Attach no-op rejection handler so any sibling worker rejecting after
      // fail-fast or cancellation does not trigger an unhandledRejection event.
      worker.catch(() => {});
      workers.push(worker);
    }
    try {
      await Promise.race([Promise.all(workers), cancelPromise]);
      for (const { callId, value } of results) {
        state.results.set(callId, { ok: value });
      }
    } finally {
      poolState.stopped = true;
      if (cancelToken !== undefined) {
        cancelToken.detachReject();
      } else if (cancelEntry !== undefined) {
        this.activeCancellations.delete(cancelEntry);
      }
    }
  }

  // LazyCompute

  SkipRuntime_LazyCompute__compute(
    sklazyCompute: Handle<HandlerInfo<JSONLazyCompute>>,
    self: string,
    skkey: Pointer<Internal.CJSON>,
  ): Pointer<Internal.CJArray> {
    const skjson = this.getJsonConverter();
    const lazyCompute = this.handles.get(sklazyCompute);
    const context = new ContextImpl(this);
    const previousAsync = this.currentAsync;
    this.currentAsync = null;
    try {
      const result = lazyCompute.object.compute(
        new LazyCollectionImpl<Json, Json>(self, this),
        skjson.importJSON(skkey) as Json,
        context,
      );
      return skjson.exportJSON(Array.from(result));
    } finally {
      this.currentAsync = previousAsync;
    }
  }

  SkipRuntime_LazyCompute__getInfo(
    lazyCompute: Handle<HandlerInfo<JSONLazyCompute>>,
  ): Pointer<Internal.CJObject> {
    return this.getInfo(lazyCompute);
  }

  SkipRuntime_LazyCompute__isEquals(
    lazyCompute: Handle<HandlerInfo<JSONLazyCompute>>,
    other: Handle<HandlerInfo<JSONLazyCompute>>,
  ): number {
    const object = this.handles.get(lazyCompute);
    if (this.getChanges()?.needLazyComputeReload(object.name)) {
      return 0;
    }
    return this.isEquals(lazyCompute, other);
  }

  SkipRuntime_deleteLazyCompute(
    lazyCompute: Handle<HandlerInfo<JSONLazyCompute>>,
  ): void {
    this.handles.deleteHandle(lazyCompute);
  }

  // Resource

  SkipRuntime_Resource__instantiate(
    skresource: Handle<Resource<SharedCollections>>,
    skcollections: Pointer<Internal.CJObject>,
  ): string {
    const skjson = this.getJsonConverter();
    const resource = this.handles.get(skresource);
    const collections: {
      [key: string]: AbstractEagerCollection | AbstractLazyCollection;
    } = {};
    const keysIds = skjson.importJSON(skcollections) as {
      [key: string]: { name: string; type: string };
    };
    for (const [key, info] of Object.entries(keysIds)) {
      let col: AbstractEagerCollection | AbstractLazyCollection;
      if (info.type === "eager")
        col = new EagerCollectionImpl<Json, Json>(info.name, this);
      else if (info.type === "lazy")
        col = new LazyCollectionImpl<Json, Json>(info.name, this);
      else throw new Error(`Unknown collection type ${info.type}`);
      Object.defineProperty(collections, key, {
        value: col,
        enumerable: true,
        configurable: true,
        writable: true,
      });
    }
    const collection = resource.instantiate(collections, new ContextImpl(this));
    return EagerCollectionImpl.getName(collection);
  }

  SkipRuntime_deleteResource(
    resource: Handle<Resource<SharedCollections>>,
  ): void {
    this.handles.deleteHandle(resource);
  }

  // ServiceDefinition

  SkipRuntime_ServiceDefinition__createGraph(
    skservice: Handle<ServiceDefinition>,
    skcollections: Pointer<Internal.CJObject>,
  ): Pointer<Internal.CJObject> {
    const skjson = this.getJsonConverter();
    const service = this.handles.get(skservice);
    const collections: {
      [key: string]: AbstractEagerCollection;
    } = {};
    const keysIds = skjson.importJSON(skcollections) as {
      [key: string]: string;
    };
    for (const [key, name] of Object.entries(keysIds)) {
      Object.defineProperty(collections, key, {
        value: new EagerCollectionImpl<Json, Json>(name, this),
        enumerable: true,
        configurable: true,
        writable: true,
      });
    }
    const result = service.createGraph(collections, new ContextImpl(this));
    const collectionsNames: { [name: string]: { type: string; name: string } } =
      {};
    for (const [name, collection] of Object.entries(result)) {
      let entry: { type: string; name: string };
      if (collection instanceof EagerCollectionImpl)
        entry = {
          type: "eager",
          name: EagerCollectionImpl.getName(collection),
        };
      else if (collection instanceof LazyCollectionImpl) {
        entry = {
          type: "lazy",
          name: LazyCollectionImpl.getName(collection),
        };
      } else throw new Error(`Invalid collection type`);
      Object.defineProperty(collectionsNames, name, {
        value: entry,
        enumerable: true,
        configurable: true,
        writable: true,
      });
    }
    return skjson.exportJSON(collectionsNames);
  }

  SkipRuntime_ServiceDefinition__inputs(
    skservice: Handle<ServiceDefinition>,
  ): Pointer<Internal.CJArray<Internal.CJSON>> {
    const skjson = this.getJsonConverter();
    const service = this.handles.get(skservice);
    return skjson.exportJSON(service.inputs());
  }

  SkipRuntime_ServiceDefinition__resources(
    skservice: Handle<ServiceDefinition>,
  ): Pointer<Internal.CJArray<Internal.CJSON>> {
    const skjson = this.getJsonConverter();
    const service = this.handles.get(skservice);
    return skjson.exportJSON(service.resources());
  }

  SkipRuntime_ServiceDefinition__initialData(
    skservice: Handle<ServiceDefinition>,
    name: string,
  ): Pointer<Internal.CJArray<Internal.CJSON>> {
    const skjson = this.getJsonConverter();
    const service = this.handles.get(skservice);
    return skjson.exportJSON(service.initialData(name));
  }

  SkipRuntime_ServiceDefinition__buildResource(
    skservice: Handle<ServiceDefinition>,
    name: string,
    skparams: Pointer<Internal.CJObject>,
  ): Pointer<Internal.Resource> {
    const skjson = this.getJsonConverter();
    const service = this.handles.get(skservice);
    const resource = service.buildResource(
      name,
      skjson.importJSON(skparams) as Json,
    );
    return this.binding.SkipRuntime_createResource(
      this.handles.register(resource),
    );
  }

  SkipRuntime_ServiceDefinition__subscribe(
    skservice: Handle<ServiceDefinition>,
    external: string,
    writerId: string,
    instance: string,
    resource: string,
    skparams: Pointer<Internal.CJObject>,
  ): Handle<Promise<void>> {
    const skjson = this.getJsonConverter();
    const service = this.handles.get(skservice);
    const serviceId =
      this.#serviceDefinitionIds.get(service) ?? this.#activeServiceId;
    const writer = new CollectionWriter(
      writerId,
      this,
      this.#forkName,
      serviceId,
    );
    const params = skjson.importJSON(skparams, true) as Json;
    return this.handles.register(
      service.subscribe(external, writer, instance, resource, params),
    );
  }

  SkipRuntime_ServiceDefinition__unsubscribe(
    skservice: Handle<ServiceDefinition>,
    external: string,
    instance: string,
  ): void {
    const service = this.handles.getOpt(skservice);
    if (service == null) return;
    service.unsubscribe(external, instance);
  }

  SkipRuntime_ServiceDefinition__shutdown(
    skservice: Handle<ServiceDefinition>,
  ): Handle<Promise<unknown>> {
    const service = this.handles.getOpt(skservice);
    if (service == null) return this.handles.register(Promise.resolve());
    return this.handles.register(service.shutdown());
  }

  SkipRuntime_deleteService(service: Handle<ServiceDefinition>): void {
    if (!this.#initializingHandles.has(service)) {
      this.handles.deleteHandle(service);
    }
  }

  // Change manager

  SkipRuntime_ChangeManager__needInputReload(
    skmanager: Handle<ChangeManager>,
    name: string,
  ): number {
    const manager = this.handles.get(skmanager);
    return manager.needInputReload(name) ? 1 : 0;
  }

  SkipRuntime_ChangeManager__needResourceReload(
    skmanager: Handle<ChangeManager>,
    name: string,
  ): number {
    const manager = this.handles.get(skmanager);
    return manager.needResourceReload(name);
  }

  SkipRuntime_ChangeManager__needExternalServiceReload(
    skmanager: Handle<ChangeManager>,
    name: string,
    resource: string,
  ): number {
    const manager = this.handles.get(skmanager);
    return manager.needExternalServiceReload(name, resource) ? 1 : 0;
  }

  // Notifier

  SkipRuntime_Notifier__subscribed<K extends Json, V extends Json>(
    sknotifier: Handle<Notifier<K, V>>,
  ): void {
    const notifier = this.handles.get(sknotifier);
    notifier.subscribed();
  }

  SkipRuntime_Notifier__notify<K extends Json, V extends Json>(
    sknotifier: Handle<Notifier<K, V>>,
    skvalues: Pointer<Internal.CJArray<Internal.CJArray<Internal.CJSON>>>,
    watermark: string,
    isUpdates: number,
  ) {
    const skjson = this.getJsonConverter();
    const notifier = this.handles.get(sknotifier);
    const values = skjson.importJSON(skvalues, true) as Entry<K, V>[];
    const isInitial = isUpdates ? false : true;
    notifier.notify({
      values,
      watermark: new Watermark(watermark),
      isInitial,
    });
  }

  SkipRuntime_Notifier__close<K extends Json, V extends Json>(
    sknotifier: Handle<Notifier<K, V>>,
  ): void {
    const notifier = this.handles.get(sknotifier);
    notifier.close();
  }

  SkipRuntime_deleteNotifier<K extends Json, V extends Json>(
    notifier: Handle<Notifier<K, V>>,
  ): void {
    this.handles.deleteHandle(notifier);
  }

  // Reducer

  SkipRuntime_Reducer__init(
    skreducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): Pointer<Internal.CJSON> {
    const skjson = this.getJsonConverter();
    const reducer = this.handles.get(skreducer);
    return skjson.exportJSON(reducer.object.initial);
  }

  SkipRuntime_Reducer__add(
    skreducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    skacc: Nullable<Pointer<Internal.CJSON>>,
    skvalue: Pointer<Internal.CJSON>,
  ): Pointer<Internal.CJSON> {
    const skjson = this.getJsonConverter();
    const reducer = this.handles.get(skreducer);
    return skjson.exportJSON(
      reducer.object.add(
        skacc ? (skjson.importJSON(skacc) as Json) : null,
        skjson.importJSON(skvalue) as Json & DepSafe,
      ),
    );
  }

  SkipRuntime_Reducer__remove(
    skreducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    skacc: Pointer<Internal.CJSON>,
    skvalue: Pointer<Internal.CJSON>,
  ): Nullable<Pointer<Internal.CJSON>> {
    const skjson = this.getJsonConverter();
    const reducer = this.handles.get(skreducer);
    const result = reducer.object.remove(
      skjson.importJSON(skacc) as Json,
      skjson.importJSON(skvalue) as Json & DepSafe,
    );
    if (result === null) return null;
    return skjson.exportJSON(result);
  }

  SkipRuntime_Reducer__isEquals(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
    other: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): number {
    const object = this.handles.get(reducer);
    if (this.getChanges()?.needReducerReload(object.name)) {
      return 0;
    }
    return this.isEquals(reducer, other);
  }

  SkipRuntime_Reducer__getInfo(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): Pointer<Internal.CJObject> {
    return this.getInfo(reducer);
  }

  SkipRuntime_deleteReducer(
    reducer: Handle<HandlerInfo<Reducer<Json, Json>>>,
  ): void {
    this.handles.deleteHandle(reducer);
  }

  async initService(service: AnySkipService): Promise<ServiceInstance> {
    const persistence = new PersistenceCoordinator(service);
    let loadedData: Map<string, Entry<Json, Json>[]> | undefined;
    if (persistence.hasPersistedStores()) {
      try {
        await persistence.recover();
        loadedData = await persistence.loadAll();
      } catch (ex: unknown) {
        try {
          await persistence.close();
        } catch (_: unknown) {
          // Preserve original error.
        }
        throw ex;
      }
    }
    this.setFork(null);
    const uuid = crypto.randomUUID();
    const serviceId = crypto.randomUUID();
    const previousActiveServiceId = this.#activeServiceId;
    const asyncState = this.createAsyncWriteState();
    this.fork(uuid);
    const definition = new ServiceDefinition(service, new Map(), loadedData);
    this.registerServiceDefinitionId(definition, serviceId);
    const provider = service.gcConfig ? service.gcConfig.bind(service) : null;
    this.setGCConfigProvider(uuid, provider);
    const registeredHandles: Handle<ServiceDefinition>[] = [];
    let merged = false;
    this.markServiceOpen(serviceId);
    try {
      this.setFork(uuid);
      /* Create the Skip-side service object inside each runWithGC attempt so
         no unrooted raw Skip pointer is ever retained across await boundaries.
         Track all handles so aborted attempts are cleaned up on success or error. */
      await this.runAsync(
        () => {
          const skservicehHdl = this.handles.register(definition);
          this.#initializingHandles.add(skservicehHdl);
          registeredHandles.push(skservicehHdl);
          const skservice =
            this.binding.SkipRuntime_createService(skservicehHdl);
          return this.binding.SkipRuntime_initService(skservice);
        },
        serviceId,
        asyncState,
      );
      while (registeredHandles.length > 1) {
        const h = registeredHandles.shift()!;
        this.#initializingHandles.delete(h);
        this.handles.deleteHandle(h);
      }
      this.assertServiceOpen(serviceId);
      this.setFork(uuid);
      await this.mergeAsync([], false, serviceId, asyncState);
      merged = true;
      this.setGCConfigProvider(null, provider);
      return new ServiceInstanceImpl(
        this,
        null,
        definition,
        persistence,
        serviceId,
      );
    } catch (ex: unknown) {
      this.markServiceClosed(serviceId);
      this.cleanupClosedService(serviceId);
      if (
        previousActiveServiceId !== null &&
        !this.isServiceClosed(previousActiveServiceId)
      ) {
        this.#activeServiceId = previousActiveServiceId;
      }
      try {
        await persistence.close();
      } catch (_: unknown) {
        // Ignore cleanup failure so the original exception propagates.
      }
      if (!merged) {
        this.setFork(uuid);
        try {
          this.abortFork();
        } catch (_: unknown) {
          // Ignore cleanup failure so the original exception propagates.
        }
        for (const h of registeredHandles) {
          this.handles.deleteHandle(h);
        }
      }
      throw ex;
    } finally {
      for (const h of registeredHandles) {
        this.#initializingHandles.delete(h);
      }
      this.deleteGCConfigProvider(uuid);
    }
  }

  //
  public getJsonConverter() {
    this.#skjson ??= this.getConverter();
    return this.#skjson;
  }

  public needGC() {
    return this.SkipRuntime_getContext() == null;
  }

  public json() {
    return this.getJsonConverter();
  }

  fork(name: string): void {
    const errorHdl = this.runWithGC(() =>
      this.binding.SkipRuntime_Runtime__fork(name),
    );
    if (errorHdl) throw this.handles.deleteHandle(errorHdl);
  }

  createAsyncWriteState(): AsyncWriteState {
    return { results: new Map(), functions: new Map() };
  }

  merge(
    ignore: string[] = [],
    allowSync = true,
    asyncState: AsyncWriteState | null = null,
  ): void {
    const previousAsync = this.currentAsync;
    this.currentAsync = asyncState;
    try {
      const result = this.runWithGC(() =>
        this.json().importJSON(
          this.binding.SkipRuntime_Runtime__merge(
            this.json().exportJSON(ignore),
            allowSync,
          ),
          true,
        ),
      );
      if (Array.isArray(result)) {
        return;
      } else if (typeof result === "object" && result !== null) {
        throw new SkipError(
          "Unexpected pending async calls during synchronous merge.",
        );
      } else {
        const errorHdl = result as Handle<Error>;
        throw this.handles.deleteErrorHandle(errorHdl);
      }
    } finally {
      this.currentAsync = previousAsync;
    }
  }

  async mergeAsync(
    ignore: string[] = [],
    allowSync = true,
    serviceId: Nullable<string> = null,
    asyncState: AsyncWriteState = this.createAsyncWriteState(),
    expectedReloadGen?: number,
  ): Promise<void> {
    await this.runAsyncResult<unknown[]>(
      () => {
        if (
          expectedReloadGen !== undefined &&
          this.getReloadGen(serviceId) !== expectedReloadGen
        ) {
          throw new SkipError(
            "ConcurrentFork: service was reloaded while write was pending.",
          );
        }
        return this.binding.SkipRuntime_Runtime__merge(
          this.json().exportJSON(ignore),
          allowSync,
        );
      },
      serviceId,
      asyncState,
    );
  }

  abortFork(): void {
    if (this.#forkName !== null) {
      this.cancelPendingAsyncWrites(
        this.#forkName,
        new SkipError(`Fork '${this.#forkName}' was aborted.`),
      );
    }
    const errorHdl = this.runWithGC(() =>
      this.binding.SkipRuntime_Runtime__abortFork(),
    );
    if (errorHdl) {
      throw this.handles.deleteErrorHandle(errorHdl);
    }
  }

  /* Run one Skip call returning an array result, replaying it as long as it
     comes back suspended on async calls. */
  async runAsyncResult<T extends unknown[]>(
    fn: () => Pointer<Internal.CJSON>,
    serviceId: Nullable<string> = null,
    state: AsyncWriteState = this.createAsyncWriteState(),
  ): Promise<T> {
    /* Every caller sets the fork right before calling us, but forkName is shared by all
       instances and the replay loop yields to other callers between attempts. Capture it
       now and restore it before each attempt, so a replay never runs on someone else's
       fork. */
    const fork = this.#forkName;
    let pending: PendingCall[] = [];
    // Keep cancellation active across the entire replay loop (including the
    // microtask gap between runPendingCalls resolving and the next attempt).
    let activeReject: ((reason: Error) => void) | null = null;
    const cancelToken = {
      cancelled: null as Error | null,
      attachReject: (reject: (reason: Error) => void) => {
        if (cancelToken.cancelled !== null) {
          reject(cancelToken.cancelled);
        } else {
          activeReject = reject;
        }
      },
      detachReject: () => {
        activeReject = null;
      },
    };
    const cancelEntry = {
      serviceId,
      fork,
      cancel: (reason: Error) => {
        cancelToken.cancelled ??= reason;
        if (activeReject !== null) {
          const r = activeReject;
          activeReject = null;
          r(reason);
        }
      },
    };
    this.activeCancellations.add(cancelEntry);
    try {
      for (let replays = 0; ; ) {
        // Only await when there is something to run: the first attempt must stay
        // synchronous with the caller's setFork, like before the replay loop existed.
        if (pending.length > 0) {
          if (replays >= MAX_ASYNC_REPLAYS) {
            throw new SkipError(
              `Async calls did not converge: exceeded maximum of ${MAX_ASYNC_REPLAYS} sequential replay rounds.`,
            );
          }
          replays++;
          const prevResolved = state.results.size;
          await this.runPendingCalls(
            pending,
            state,
            fork,
            serviceId,
            cancelToken,
          );
          if (cancelToken.cancelled !== null) {
            throw cancelToken.cancelled;
          }
          if (state.results.size === prevResolved) {
            throw new SkipError(
              "Async calls made no progress: a mapper re-issued only already-resolved calls.",
            );
          }
        }
        if (cancelToken.cancelled !== null) {
          throw cancelToken.cancelled;
        }
        this.assertServiceOpen(serviceId);
        if (
          replays > 0 &&
          fork !== null &&
          !this.runWithGC(() =>
            this.binding.SkipRuntime_Runtime__forkExists(fork),
          )
        ) {
          throw new SkipError(`Fork '${fork}' no longer exists.`);
        }
        this.setFork(fork);
        // Drop function handles from prior attempts before replaying, and capture
        // previousAsync right before this synchronous attempt (never across await).
        state.functions.clear();
        const previousAsync = this.currentAsync;
        this.currentAsync = state;
        let result;
        try {
          result = this.runWithGC(() => {
            return this.json().importJSON(fn(), true);
          });
        } finally {
          this.currentAsync = previousAsync;
        }
        if (Array.isArray(result)) {
          return result as T;
        } else if (typeof result === "object" && result !== null) {
          const pendingCalls = (result as { pendingCalls?: unknown })
            .pendingCalls;
          if (!Array.isArray(pendingCalls) || pendingCalls.length === 0) {
            throw new SkipError(
              "Invalid pendingCalls payload returned by runtime.",
            );
          }
          pending = pendingCalls as PendingCall[];
        } else {
          const errorHdl = result as Handle<Error>;
          throw this.handles.deleteErrorHandle(errorHdl);
        }
      }
    } finally {
      this.activeCancellations.delete(cancelEntry);
    }
  }

  /* Run one Skip call returning promise handles, replaying it as long as it
     comes back suspended on async calls. */
  async runAsync(
    fn: () => Pointer<Internal.CJSON>,
    serviceId: Nullable<string> = null,
    state?: AsyncWriteState,
  ): Promise<void> {
    const handles = await this.runAsyncResult<Handle<Promise<void>>[]>(
      fn,
      serviceId,
      state,
    );
    const promises = handles.map((h) => this.handles.deleteHandle(h));
    await Promise.all(promises);
    this.assertServiceOpen(serviceId);
  }

  private deepEquals(a: Nullable<Json>, b: Nullable<Json>) {
    // Same reference or both NaN
    if (a === b) return true;
    if (a !== a && b !== b) return true; // NaN check

    // Different types or one is null
    if (typeof a !== typeof b || a === null || b === null) return false;

    // Primitives already checked by ===
    if (typeof a !== "object" || typeof b !== "object") return false;

    // Arrays
    if (Array.isArray(a)) {
      if (!Array.isArray(b) || a.length !== b.length) return false;
      for (let i = 0; i < a.length; i++) {
        if (!this.deepEquals(a[i]!, b[i]!)) return false;
      }
      return true;
    }

    // Different array status
    if (Array.isArray(b)) return false;

    // Objects
    const keysA = Object.keys(a);
    const keysB = Object.keys(b);

    if (keysA.length !== keysB.length) return false;

    for (const key of keysA) {
      if (
        !Object.prototype.hasOwnProperty.call(b, key) ||
        !this.deepEquals(a[key]!, b[key]!)
      )
        return false;
    }

    return true;
  }

  private getInfo<T>(
    skmapper: Handle<HandlerInfo<T>>,
    extraFields: Record<string, Json> = {},
  ): Pointer<Internal.CJObject> {
    const skjson = this.getJsonConverter();
    const object = this.handles.get(skmapper);
    const name = object.name;
    const parameters = object.params.map((v) => {
      if (v instanceof EagerCollectionImpl) {
        return {
          type: "collection",
          value: v.collection,
        };
      }
      if (v instanceof LazyCollectionImpl) {
        return {
          type: "collection",
          value: v.lazyCollection,
        };
      }
      return { type: "data", value: v as Json };
    });
    return skjson.exportJSON({ name, parameters, ...extraFields });
  }

  private isEquals<T extends JSONOperator>(
    mapper: Handle<HandlerInfo<T>>,
    other: Handle<HandlerInfo<T>>,
  ): number {
    const object = this.handles.get(mapper);
    const oobject = this.handles.get(other);
    if (object.object.constructor != oobject.object.constructor) {
      return 0;
    }
    if (object.params.length != oobject.params.length) return 0;
    for (const [i, param] of object.params.entries()) {
      const oparam = oobject.params[i];
      if (param instanceof EagerCollectionImpl) {
        if (oparam instanceof EagerCollectionImpl) {
          if (param.collection != oparam.collection) return 0;
        } else {
          return 0;
        }
      } else if (param instanceof LazyCollectionImpl) {
        if (oparam instanceof LazyCollectionImpl) {
          if (param.lazyCollection != oparam.lazyCollection) return 0;
        } else {
          return 0;
        }
      } else if (!this.deepEquals(param as Json, oparam as Json)) {
        return 0;
      }
    }
    return 1;
  }

  private getChanges(): Nullable<ChangeManager> {
    return this.changes ? this.handles.get(this.changes) : null;
  }
}
