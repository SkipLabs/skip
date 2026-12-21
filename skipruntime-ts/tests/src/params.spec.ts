import { describe, it } from "node:test";
import { expect } from "earl";
import {
  EagerCollectionImpl,
  ToBinding,
  deepFreeze,
  type Mapper,
  type Reducer,
  type Values,
  type DepSafe,
  type Json,
} from "@skipruntime/core";
import type { FromBinding, Handle } from "@skipruntime/core/binding.js";
import {
  checkOrCloneParam,
  sk_isObjectProxy,
  sk_managed,
  type JsonConverter,
  type Pointer,
} from "@skipruntime/core/json.js";
import type * as Internal from "@skipruntime/core/internal.js";

function makeCollection(): {
  collection: EagerCollectionImpl<string, string>;
  registeredMappers: Handle<any>[];
  registeredReducers: Handle<any>[];
  toBinding: ToBinding;
} {
  const registeredMappers: Handle<any>[] = [];
  const registeredReducers: Handle<any>[] = [];
  const store = new Map<number, Json>();
  let nextPtr = 1;
  const converter = {
    exportJSON(value: Json) {
      const ptr = nextPtr++;
      store.set(ptr, value);
      return ptr as unknown as Pointer<Internal.CJSON>;
    },
    importJSON(ptr: Pointer<Internal.CJSON>) {
      return store.get(ptr as unknown as number) ?? null;
    },
    importOptJSON(ptr: Pointer<Internal.CJSON> | null) {
      if (ptr === null) return null;
      return store.get(ptr as unknown as number) ?? null;
    },
  } as unknown as JsonConverter;

  const binding = {
    SkipRuntime_createMapper: (ref: Handle<any>) => {
      registeredMappers.push(ref);
      return registeredMappers.length as unknown as Pointer<Internal.Mapper>;
    },
    SkipRuntime_createReducer: (ref: Handle<any>) => {
      registeredReducers.push(ref);
      return registeredReducers.length as unknown as Pointer<Internal.Reducer>;
    },
    SkipRuntime_Collection__map: () => "mapped",
    SkipRuntime_Collection__reduce: () => "reduced",
    SkipRuntime_Collection__mapReduce: () => "mapReduced",
  } as unknown as FromBinding;

  const toBinding = new ToBinding(
    binding,
    (fn) => fn(),
    () => converter,
    () => new Error("skip exception"),
  );
  const collection = new EagerCollectionImpl<string, string>(
    "input",
    toBinding,
  );
  return { collection, registeredMappers, registeredReducers, toBinding };
}

class ArrayParamMapper implements Mapper<string, string, string, string> {
  constructor(
    readonly userId: string,
    readonly groupIds: readonly string[],
  ) {}

  mapEntry(key: string, values: Values<string>): Iterable<[string, string]> {
    const v = values.getUnique();
    return this.groupIds.includes(v) ? [[key, `${this.userId}:${v}`]] : [];
  }
}

class CustomObject {
  constructor(public value: number) {}
}

class CustomParamMapper implements Mapper<string, string, string, string> {
  constructor(readonly custom: CustomObject & DepSafe) {}

  mapEntry(key: string, values: Values<string>): Iterable<[string, string]> {
    return [[key, `${values.getUnique()}:${this.custom.value}`]];
  }
}

class ParamReducer implements Reducer<string, string> {
  initial: string | null = "";

  constructor(
    readonly prefixes: readonly string[],
    readonly meta: { readonly sep: string },
  ) {}

  add(accum: string | null, value: string): string {
    return `${accum ?? ""}${this.meta.sep}${this.prefixes.join(",")}:${value}`;
  }

  remove(_accum: string, _value: string): string | null {
    return null;
  }
}

function makeFakeObjectProxy(data: Record<string, unknown>): any {
  return {
    [sk_isObjectProxy]: true,
    [sk_managed]: true,
    clone: () => structuredClone(data),
    ...data,
  };
}

describe("Mapper and Reducer parameter dependency-safety", () => {
  it("rejects mutable plain arrays and objects with an actionable error pointing to deepFreeze()", () => {
    const { collection } = makeCollection();
    const mutableArr = ["group-1", "group-2"];
    const mutableObj = { sep: "-" };

    expect(() =>
      collection.map(ArrayParamMapper, "user-1", mutableArr as any),
    ).toThrow(/deepFreeze/);
    expect(() =>
      collection.reduce(ParamReducer, deepFreeze(["p"]), mutableObj as any),
    ).toThrow(/deepFreeze/);
    expect(() => checkOrCloneParam(mutableArr)).toThrow(/deepFreeze/);
    expect(() => checkOrCloneParam(mutableObj)).toThrow(/deepFreeze/);
  });

  it("keeps deepFreeze() values by reference and fails loud on caller mutation", () => {
    const { collection, registeredMappers, toBinding } = makeCollection();
    const frozenIds = deepFreeze(["group-1", "group-2"]);

    collection.map(ArrayParamMapper, "user-1", frozenIds);

    expect(registeredMappers.length).toEqual(1);
    const mapper = toBinding.handles.get(registeredMappers[0]!)
      .object as ArrayParamMapper;
    expect(mapper.groupIds === frozenIds).toEqual(true);
    expect(Object.isFrozen(mapper.groupIds)).toEqual(true);
    expect(() => (frozenIds as string[]).push("group-3")).toThrow(TypeError);
  });

  it("accepts deeply Object.freeze()'d plain arrays and objects in checkOrCloneParam() and deepFreeze()", () => {
    const { collection, registeredMappers, registeredReducers, toBinding } =
      makeCollection();
    const frozenArr = Object.freeze(["group-1", "group-2"]);
    const frozenMeta = Object.freeze({
      sep: ":",
      nested: Object.freeze(["a", "b"]),
    });

    // Zero-copy in checkOrCloneParam and deepFreeze.
    expect(checkOrCloneParam(frozenArr) === frozenArr).toEqual(true);
    expect(checkOrCloneParam(frozenMeta) === frozenMeta).toEqual(true);
    expect(deepFreeze(frozenArr) === frozenArr).toEqual(true);
    expect(deepFreeze(frozenMeta) === frozenMeta).toEqual(true);

    // Mixed outer-mutable + inner-Object.freeze() works with deepFreeze().
    const mixed = deepFreeze({ ids: frozenArr, count: 2 });
    expect(Object.isFrozen(mixed)).toEqual(true);
    expect(mixed.ids === frozenArr).toEqual(true);
    expect(checkOrCloneParam(mixed) === mixed).toEqual(true);

    collection.map(ArrayParamMapper, "user-1", deepFreeze(frozenArr));
    collection.reduce(
      ParamReducer,
      deepFreeze(frozenArr),
      deepFreeze(frozenMeta),
    );
    expect(registeredMappers.length).toEqual(1);
    expect(registeredReducers.length).toEqual(1);
    const mapper = toBinding.handles.get(registeredMappers[0]!)
      .object as ArrayParamMapper;
    expect(mapper.groupIds === frozenArr).toEqual(true);
    const reducer = toBinding.handles.get(registeredReducers[0]!)
      .object as ParamReducer;
    expect(reducer.meta === frozenMeta).toEqual(true);
  });

  it("handles null-prototype, own __proto__, and cyclic deeply Object.frozen plain objects", () => {
    const nullProto = Object.create(null) as Record<string, unknown>;
    nullProto["a"] = Object.freeze([1, 2]);
    Object.freeze(nullProto);
    expect(checkOrCloneParam(nullProto) === nullProto).toEqual(true);
    expect(deepFreeze(nullProto) === nullProto).toEqual(true);

    const withProto = JSON.parse(
      '{"__proto__": {"admin": true}, "ok": 1}',
    ) as Record<string, any>;
    Object.freeze(withProto["__proto__"]);
    Object.freeze(withProto);
    expect(checkOrCloneParam(withProto) === withProto).toEqual(true);

    const cyclic: Record<string, unknown> = { ok: 1 };
    cyclic["self"] = cyclic;
    Object.freeze(cyclic);
    expect(checkOrCloneParam(cyclic) === cyclic).toEqual(true);
    expect(deepFreeze(cyclic) === cyclic).toEqual(true);
  });

  it("rejects shallowly Object.frozen objects, getters, and frozen non-plain objects", () => {
    const shallow = Object.freeze({ nested: ["mutable"] });
    expect(() => checkOrCloneParam(shallow)).toThrow(/deepFreeze/);
    expect(() => deepFreeze(shallow)).toThrow(/Object\.frozen/);

    const sym = Symbol("hidden");
    const symShallow = Object.freeze({ [sym]: ["mutable"] });
    expect(() => checkOrCloneParam(symShallow)).toThrow(/deepFreeze/);
    expect(() => deepFreeze(symShallow)).toThrow(/Object\.frozen/);

    const current = "initial";
    const withGetter = Object.freeze({
      get label() {
        return current;
      },
    });
    expect(() => checkOrCloneParam(withGetter)).toThrow(/deepFreeze/);
    expect(() => deepFreeze(withGetter)).toThrow(/Object\.frozen/);

    const withUndefined = Object.freeze({ a: undefined });
    expect(() => checkOrCloneParam(withUndefined)).toThrow(/deepFreeze/);
    expect(() => deepFreeze(withUndefined)).toThrow(/Object\.frozen/);

    for (const frozenNonPlain of [
      Object.freeze(new Date()),
      Object.freeze(new Map([["a", 1]])),
      Object.freeze(new Set([1, 2])),
      Object.freeze(new Uint8Array(0)),
      Object.freeze(new CustomObject(1)),
    ]) {
      expect(() => checkOrCloneParam(frozenNonPlain)).toThrow(/deepFreeze/);
      expect(() => deepFreeze(frozenNonPlain)).toThrow(/Object\.frozen/);
    }
    expect(() => checkOrCloneParam(new Uint8Array([1, 2]))).toThrow(
      /deepFreeze/,
    );
  });

  it("accepts deepFreeze()'d custom class instances and rejects unfrozen ones", () => {
    const { collection, registeredMappers, toBinding } = makeCollection();
    const unfrozen = new CustomObject(7);
    expect(() => collection.map(CustomParamMapper, unfrozen as any)).toThrow(
      /deepFreeze/,
    );

    const frozen = deepFreeze(new CustomObject(42));
    collection.map(CustomParamMapper, frozen);
    expect(registeredMappers.length).toEqual(1);
    const mapper = toBinding.handles.get(registeredMappers[0]!)
      .object as CustomParamMapper;
    expect(mapper.custom === frozen).toEqual(true);
  });

  it("accepts bigint, symbol, and null primitives and rejects undefined and functions", () => {
    const sym = Symbol("k");
    expect(checkOrCloneParam(42n)).toEqual(42n);
    expect(checkOrCloneParam(sym)).toEqual(sym);
    expect(checkOrCloneParam(null)).toEqual(null);
    expect(checkOrCloneParam(true)).toEqual(true);
    expect(checkOrCloneParam(123)).toEqual(123);
    expect(checkOrCloneParam("abc")).toEqual("abc");

    expect(() => checkOrCloneParam(undefined)).toThrow(/cannot be deep-frozen/);
    expect(() => checkOrCloneParam(() => 1)).toThrow(/cannot be deep-frozen/);
  });

  it("deep-freezes cloned ObjectProxy values top-level and inside frozen arrays/objects", () => {
    const { collection } = makeCollection();
    const proxy = makeFakeObjectProxy({
      name: "alice",
      tags: ["admin", "ops"],
    });

    const cloned = checkOrCloneParam(proxy);
    expect(cloned).toEqual({ name: "alice", tags: ["admin", "ops"] });
    expect(Object.isFrozen(cloned)).toEqual(true);
    expect(Object.isFrozen(cloned.tags)).toEqual(true);
    expect(sk_isObjectProxy in cloned).toEqual(false);

    // Nested proxy alongside Skip-managed collection: proxy is cloned & frozen,
    // while the Skip collection is preserved by reference.
    const container = Object.freeze({
      user: proxy,
      items: Object.freeze([proxy]),
      coll: collection,
    });
    const checked = checkOrCloneParam(container);
    expect(checked.coll === collection).toEqual(true);
    expect(Object.isFrozen(checked)).toEqual(true);
    expect(Object.isFrozen(checked.user)).toEqual(true);
    expect(Object.isFrozen(checked.user.tags)).toEqual(true);
    expect(sk_isObjectProxy in checked.user).toEqual(false);
    expect(Object.isFrozen(checked.items)).toEqual(true);
    expect(sk_isObjectProxy in checked.items[0]).toEqual(false);
  });

  it("keeps Skip-managed collections by reference when passed directly or nested", () => {
    const { collection } = makeCollection();
    expect(checkOrCloneParam(collection) === collection).toEqual(true);

    const wrapped = deepFreeze({ coll: collection, ids: ["a"] });
    expect(checkOrCloneParam(wrapped) === wrapped).toEqual(true);
    expect(wrapped.coll === collection).toEqual(true);

    const frozenWrapped = Object.freeze({
      coll: collection,
      ids: Object.freeze(["a"]),
    });
    expect(checkOrCloneParam(frozenWrapped) === frozenWrapped).toEqual(true);
  });
});
