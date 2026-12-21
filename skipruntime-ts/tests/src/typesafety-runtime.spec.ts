import { describe, it } from "node:test";
import { expect } from "earl";
import type { AnySkipService } from "@skipruntime/core/internal.js";
import {
  EagerCollectionImpl,
  InputDefinition,
  ServiceDefinition,
  ToBinding,
  deepFreeze,
  type AbstractEagerCollection,
  type AbstractLazyCollection,
  type AsyncFunction,
  type Context,
  type DepSafe,
  type EagerCollection,
  type HandlerInfo,
  type JSONLazyCompute,
  type JSONMapper,
  type LazyCollection,
  type LazyCompute,
  type Managed,
  type Mapper,
  type Reducer,
  type Resource,
  type SharedCollections,
  type Values,
} from "@skipruntime/core";
import type { FromBinding, Handle } from "@skipruntime/core/binding.js";
import type { Json, JsonConverter, Pointer } from "@skipruntime/core/json.js";
import type * as Internal from "@skipruntime/core/internal.js";

// Pure-JS runtime semantics checks for @skipruntime/core type-level encodings
// (no Wasm or native runtime needed):
// - Nominal abstract bases are inhabited by real runtime Symbol properties (not
//   phantom `never` fields that are `undefined` at runtime).
// - Reactive callback interfaces (`Mapper`, `Reducer`, `LazyCompute`,
//   `Resource`) are invoked as methods with a `this` receiver on implementing
//   classes (detaching them without a receiver breaks `this`-reading classes).
// - Runtime guards mirror static bounds (rejecting structural collection fakes
//   and array/null/primitive `inputs`).

function makeConverter(): JsonConverter {
  const store = new Map<number, Json>();
  let nextPtr = 1;
  return {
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
}

function makeBinding(overrides: Partial<FromBinding> = {}): {
  toBinding: ToBinding;
  converter: JsonConverter;
} {
  const converter = makeConverter();
  const baseBinding = {
    SkipRuntime_createLazyCompute: () =>
      1 as unknown as Pointer<Internal.LazyCompute>,
    SkipRuntime_Context__createLazyCollection: () => "lazy_coll",
    ...overrides,
  } as unknown as FromBinding;
  const toBinding = new ToBinding(
    baseBinding,
    (fn) => fn(),
    () => converter,
    () => new Error("skip exception"),
  );
  return { toBinding, converter };
}

function ownSelfValuedSymbols(obj: object): symbol[] {
  const record = obj as Record<symbol, unknown>;
  return Object.getOwnPropertySymbols(obj).filter((sym) => record[sym] === sym);
}

describe("JS runtime semantics of type-level encodings", () => {
  describe("nominal brand inhabitation", () => {
    it("populates a real runtime Symbol brand on InputDefinition instances", () => {
      const def = new InputDefinition<string, number>([["a", [1]]]);
      const brandSymbols = ownSelfValuedSymbols(def);
      expect(brandSymbols.length).toBeGreaterThanOrEqual(1);
      expect(
        brandSymbols.some((s) => s.description === "Skip.inputDefinition"),
      ).toEqual(true);
    });

    it("populates a real runtime Symbol brand on EagerCollectionImpl and rejects structural fakes", () => {
      const { toBinding } = makeBinding();
      const eager = new EagerCollectionImpl<string, string>("names", toBinding);
      const brandSymbols = ownSelfValuedSymbols(eager);
      expect(
        brandSymbols.some((s) => s.description === "Skip.eagerCollection"),
      ).toEqual(true);
      expect(EagerCollectionImpl.getName(eager)).toEqual("names");

      // A structural fake carrying the same symbol value is still rejected at
      // runtime by `instanceof EagerCollectionImpl`.
      const sym = brandSymbols.find(
        (s) => s.description === "Skip.eagerCollection",
      )!;
      const fake = { [sym]: sym, collection: "forged" };
      expect(() =>
        EagerCollectionImpl.getName(fake as unknown as AbstractEagerCollection),
      ).toThrow("Expected an eager collection created by the Skip runtime.");
    });

    it("populates a real runtime Symbol brand on LazyCollectionImpl instances", () => {
      const { toBinding, converter } = makeBinding();
      let capturedLazy: AbstractLazyCollection | null = null;
      class PassThroughLazy implements LazyCompute<string, number> {
        compute(_self: LazyCollection<string, number>, _key: string): number[] {
          return [1];
        }
      }
      const service: AnySkipService = {
        inputs: { names: new InputDefinition() },
        resources: {},
        createGraph: (_inputs, ctx: Context): SharedCollections => {
          const lazy = ctx.createLazyCollection(PassThroughLazy);
          capturedLazy = lazy;
          return { lazy };
        },
      };
      const hdl = toBinding.register(
        new ServiceDefinition(service),
      ) as unknown as Handle<ServiceDefinition>;
      toBinding.SkipRuntime_ServiceDefinition__createGraph(
        hdl,
        converter.exportJSON({
          names: "names_coll",
        }) as unknown as Pointer<Internal.CJObject>,
      );

      expect(capturedLazy).not.toEqual(null);
      const brandSymbols = ownSelfValuedSymbols(capturedLazy!);
      expect(
        brandSymbols.some((s) => s.description === "Skip.lazyCollection"),
      ).toEqual(true);
    });

    it("rejects arrays, null, and primitives as SkipService.inputs at runtime", () => {
      for (const badInputs of [[], null, "not-an-object", 42]) {
        const badService = {
          inputs: badInputs,
          resources: {},
          createGraph: () => ({}),
        } as unknown as AnySkipService;
        expect(() => new ServiceDefinition(badService)).toThrow(
          "`SkipService.inputs` must be an object associating input collection names to `InputDefinition`s.",
        );
      }
    });
  });

  describe("this-receiver binding on reactive callback interfaces", () => {
    it("invokes prototype Mapper.mapEntry with `this` bound (and detaching breaks it)", () => {
      class PrefixMapper implements Mapper<string, string, string, string> {
        constructor(private readonly prefix: string) {}

        mapEntry(
          key: string,
          values: Values<string>,
        ): Iterable<[string, string]> {
          return [[key, `${this.prefix}:${values.getUnique()}`]];
        }
      }

      const instance = new PrefixMapper("hi");
      // Detaching a prototype method loses `this`, proving why declaring
      // `mapEntry` as an unbound function-typed property lies about JS runtime.
      // eslint-disable-next-line @typescript-eslint/unbound-method -- intentionally verifying detached method throws
      const detached = instance.mapEntry;
      const singleValue: Values<string> = {
        getUnique: () => "world" as string & DepSafe,
        toArray: () => ["world" as string & DepSafe],
        *[Symbol.iterator]() {
          yield "world" as string & DepSafe;
        },
      };
      expect(() => detached("k", singleValue)).toThrow(TypeError);

      let emitted = false;
      const { toBinding, converter } = makeBinding({
        SkipRuntime_NonEmptyIterator__next: () => {
          if (emitted) return null;
          emitted = true;
          return converter.exportJSON("world");
        },
      });
      const info: HandlerInfo<JSONMapper> = {
        name: "PrefixMapper",
        params: ["hi"],
        object: instance as unknown as JSONMapper,
      };
      const hdl = toBinding.register(info);
      const outPtr = toBinding.SkipRuntime_Mapper__mapEntry(
        hdl,
        converter.exportJSON("k"),
        1 as unknown as Pointer<Internal.NonEmptyIterator>,
      );
      expect(converter.importJSON(outPtr)).toEqual([["k", "hi:world"]]);
    });

    it("invokes prototype Reducer.add and Reducer.remove with `this` bound", () => {
      class WeightedSum implements Reducer<number, number> {
        initial: number | null = 0;

        constructor(private readonly weight: number) {}

        add(accum: number | null, value: number): number {
          return (accum ?? 0) + value * this.weight;
        }

        remove(accum: number, value: number): number | null {
          return accum - value * this.weight;
        }
      }

      const instance = new WeightedSum(10);
      // eslint-disable-next-line @typescript-eslint/unbound-method -- intentionally verifying detached method throws
      const detachedAdd = instance.add;
      expect(() => detachedAdd(0, 3 as number & DepSafe)).toThrow(TypeError);

      const { toBinding, converter } = makeBinding();
      const hdl = toBinding.register({
        name: "WeightedSum",
        params: [10],
        object: instance as unknown as Reducer<Json, Json>,
      });
      const addedPtr = toBinding.SkipRuntime_Reducer__add(
        hdl,
        converter.exportJSON(5),
        converter.exportJSON(3),
      );
      expect(converter.importJSON(addedPtr)).toEqual(35);

      const removedPtr = toBinding.SkipRuntime_Reducer__remove(
        hdl,
        converter.exportJSON(35),
        converter.exportJSON(2),
      );
      expect(converter.importJSON(removedPtr!)).toEqual(15);
    });

    it("invokes prototype LazyCompute.compute with `this` bound", () => {
      class OffsetLazy implements LazyCompute<number, number> {
        constructor(private readonly offset: number) {}

        compute(
          _self: LazyCollection<number, number>,
          key: number,
        ): Iterable<number> {
          return [key + this.offset];
        }
      }

      const instance = new OffsetLazy(100);
      // eslint-disable-next-line @typescript-eslint/unbound-method -- intentionally verifying detached method throws
      const detached = instance.compute;
      expect(() => detached({} as LazyCollection<number, number>, 7)).toThrow(
        TypeError,
      );

      const { toBinding, converter } = makeBinding();
      const info: HandlerInfo<JSONLazyCompute> = {
        name: "OffsetLazy",
        params: [100],
        object: instance as unknown as JSONLazyCompute,
      };
      const hdl = toBinding.register(info);
      const outPtr = toBinding.SkipRuntime_LazyCompute__compute(
        hdl,
        "lazy_offset",
        converter.exportJSON(7),
      );
      expect(converter.importJSON(outPtr)).toEqual([107]);
    });

    it("invokes prototype AsyncFunction.compute with `this` bound", async () => {
      class ScaleAsync implements AsyncFunction<number, number> {
        constructor(private readonly factor: number) {}

        compute(key: number): Promise<number> {
          return Promise.resolve(key * this.factor);
        }
      }

      const instance = new ScaleAsync(3);
      // eslint-disable-next-line @typescript-eslint/unbound-method -- intentionally verifying detached method throws
      const detached = instance.compute;
      expect(() => detached(7)).toThrow(TypeError);

      const { toBinding } = makeBinding();
      const state = toBinding.createAsyncWriteState();
      state.functions.set(1, instance as unknown as AsyncFunction<Json, Json>);
      await toBinding.runPendingCalls(
        [{ callId: "scale:7", function: 1, input: 7 }],
        state,
        null,
      );
      expect(state.results.get("scale:7")).toEqual({ ok: 21 });
    });

    it("invokes prototype Resource.instantiate with `this` bound", () => {
      type Inputs = { readonly names: EagerCollection<string, string> };
      class NamedResource implements Resource<Inputs> {
        private readonly targetKey = "names" as const;

        instantiate(collections: Inputs): AbstractEagerCollection {
          return collections[this.targetKey];
        }
      }

      const instance = new NamedResource();
      // eslint-disable-next-line @typescript-eslint/unbound-method -- intentionally verifying detached method throws
      const detached = instance.instantiate;
      expect(() => detached({} as Inputs)).toThrow(TypeError);

      const { toBinding, converter } = makeBinding();
      const hdl = toBinding.register(
        instance as unknown as Resource<SharedCollections>,
      );
      const collName = toBinding.SkipRuntime_Resource__instantiate(
        hdl,
        converter.exportJSON({
          names: { type: "eager", name: "names_eager_1" },
        }) as unknown as Pointer<Internal.CJObject>,
      );
      expect(collName).toEqual("names_eager_1");
    });
  });

  describe("deepFreeze object overload", () => {
    it("returns T & Managed for objects so they spread without casts while primitives stay DepSafe", () => {
      const frozen = deepFreeze({ a: 1, b: "hello" });
      // Assignable to both Managed and DepSafe, and directly spreadable without a cast.
      const asManaged: Managed = frozen;
      const asDepSafe: DepSafe = asManaged;
      expect(asDepSafe).toEqual(frozen);

      // Destructuring works without a cast.
      const { a, b } = frozen;
      expect([a, b]).toEqual([1, "hello"]);

      // Spreading works in TypeScript without a cast (drops Managed at both
      // type and runtime level).
      // eslint-disable-next-line @typescript-eslint/no-misused-spread
      const copy = { ...frozen, b: "world" };
      expect(copy).toEqual({ a: 1, b: "world" });
      expect(Object.isFrozen(frozen)).toEqual(true);
      expect(Object.isFrozen(copy)).toEqual(false);

      // Primitives still return T & DepSafe cleanly.
      const n: number & DepSafe = deepFreeze(42);
      const s: string & DepSafe = deepFreeze("ok");
      expect(n).toEqual(42);
      expect(s).toEqual("ok");
    });
  });
});
