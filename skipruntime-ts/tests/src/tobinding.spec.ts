import { describe, it } from "node:test";
import { expect } from "earl";
import {
  EagerCollectionImpl,
  InputDefinition,
  LoadStatus,
  ServiceDefinition,
  ServiceInstanceImpl,
  SkipError,
  SkipNonUniqueValueError,
  SubscriptionID,
  ToBinding,
  Watermark,
  type AsyncFunction,
  type ChangeManager,
  type Context,
  type ExternalService,
  type HandlerInfo,
  type JSONLazyCompute,
  type JSONMapper,
} from "@skipruntime/core";
import type { AnySkipService } from "@skipruntime/core/internal.js";
import { SkipServiceBroker } from "@skipruntime/helpers";
import type { FromBinding, Handle } from "@skipruntime/core/binding.js";
import type { Json, JsonConverter, Pointer } from "@skipruntime/core/json.js";
import type * as Internal from "@skipruntime/core/internal.js";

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
    SkipRuntime_createService: () => 1 as unknown as Pointer<Internal.Service>,
    SkipRuntime_Runtime__fork: () => 0 as Handle<Error>,
    SkipRuntime_Runtime__merge: () => converter.exportJSON([]),
    SkipRuntime_Runtime__abortFork: () => 0 as Handle<Error>,
    SkipRuntime_Runtime__forkExists: () => true,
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

function makeService(externalServices?: {
  [name: string]: ExternalService;
}): AnySkipService {
  return {
    inputs: { input: new InputDefinition() },
    resources: {},
    externalServices,
    createGraph: (ic) => ic,
  };
}

describe("ToBinding", () => {
  describe("SkipRuntime_ServiceDefinition__unsubscribe", () => {
    it("is a no-op for an unknown service handle", () => {
      const { toBinding } = makeBinding();
      expect(() => {
        toBinding.SkipRuntime_ServiceDefinition__unsubscribe(
          999 as Handle<ServiceDefinition>,
          "ext",
          "inst",
        );
      }).not.toThrow();
    });

    it("is a no-op after the service handle has been deleted", () => {
      const { toBinding } = makeBinding();
      const handle = toBinding.register(new ServiceDefinition(makeService()));
      toBinding.deleteHandle(handle);

      expect(() => {
        toBinding.SkipRuntime_ServiceDefinition__unsubscribe(
          handle,
          "ext",
          "inst",
        );
      }).not.toThrow();
    });

    it("delegates to ServiceDefinition.unsubscribe when the handle exists", async () => {
      const unsubscribed: string[] = [];
      const external: ExternalService = {
        subscribe: () => Promise.resolve(),
        unsubscribe: (instance) => {
          unsubscribed.push(instance);
        },
        shutdown: () => Promise.resolve(),
      };
      const { toBinding, converter } = makeBinding();
      const handle = toBinding.register(
        new ServiceDefinition(makeService({ ext: external })),
      );
      const subPromiseHdl = toBinding.SkipRuntime_ServiceDefinition__subscribe(
        handle,
        "ext",
        "writer",
        "inst-1",
        "res",
        converter.exportJSON({}),
      );
      await toBinding.deleteHandle(subPromiseHdl);

      toBinding.SkipRuntime_ServiceDefinition__unsubscribe(
        handle,
        "ext",
        "inst-1",
      );
      expect(unsubscribed).toEqual(["inst-1"]);
    });
  });

  describe("SkipRuntime_ServiceDefinition__shutdown", () => {
    it("resolves gracefully for an unknown service handle", async () => {
      const { toBinding } = makeBinding();
      const promiseHdl = toBinding.SkipRuntime_ServiceDefinition__shutdown(
        999 as Handle<ServiceDefinition>,
      );
      expect(await toBinding.deleteHandle(promiseHdl)).toEqual(undefined);
    });

    it("resolves gracefully after the service handle has been deleted", async () => {
      const { toBinding } = makeBinding();
      const handle = toBinding.register(new ServiceDefinition(makeService()));
      toBinding.deleteHandle(handle);

      const promiseHdl =
        toBinding.SkipRuntime_ServiceDefinition__shutdown(handle);
      expect(await toBinding.deleteHandle(promiseHdl)).toEqual(undefined);
    });

    it("delegates to ServiceDefinition.shutdown when the handle exists", async () => {
      let shutDown = false;
      const external: ExternalService = {
        subscribe: () => Promise.resolve(),
        unsubscribe: () => {},
        shutdown: () => {
          shutDown = true;
          return Promise.resolve();
        },
      };
      const { toBinding } = makeBinding();
      const handle = toBinding.register(
        new ServiceDefinition(makeService({ ext: external })),
      );

      const promiseHdl =
        toBinding.SkipRuntime_ServiceDefinition__shutdown(handle);
      await toBinding.deleteHandle(promiseHdl);
      expect(shutDown).toEqual(true);
    });
  });

  describe("abortFork error handling", () => {
    it("preserves the original error when abortFork throws during initService", async () => {
      const originalError = new Error("original init failure");
      const cleanupError = new Error("abortFork cleanup failure");
      let abortCalls = 0;

      const { toBinding, converter } = makeBinding({
        SkipRuntime_initService: () => {
          const errHdl = toBinding.register(originalError);
          return converter.exportJSON(errHdl);
        },
        SkipRuntime_Runtime__abortFork: () => {
          abortCalls++;
          return toBinding.register(cleanupError);
        },
      });

      await expect(toBinding.initService(makeService())).toBeRejectedWith(
        "original init failure",
      );
      expect(abortCalls).toEqual(1);
    });

    it("preserves the original error when abortFork throws during ServiceInstance.update", async () => {
      const originalError = new Error("original update failure");
      const cleanupError = new Error("abortFork cleanup failure");
      let abortCalls = 0;

      const { toBinding, converter } = makeBinding({
        SkipRuntime_Runtime__update: () => {
          const errHdl = toBinding.register(originalError);
          return converter.exportJSON(errHdl);
        },
        SkipRuntime_Runtime__abortFork: () => {
          abortCalls++;
          return toBinding.register(cleanupError);
        },
      });

      const def = new ServiceDefinition(makeService());
      const instance = new ServiceInstanceImpl(toBinding, null, def);

      await expect(instance.update("input", [])).toBeRejectedWith(
        "original update failure",
      );
      expect(abortCalls).toEqual(1);
    });

    it("preserves the original error when abortFork throws during ServiceInstance.reload", async () => {
      const originalError = new Error("original reload failure");
      const cleanupError = new Error("abortFork cleanup failure");
      let abortCalls = 0;

      const { toBinding, converter } = makeBinding({
        SkipRuntime_Runtime__reload: () => {
          const errHdl = toBinding.register(originalError);
          return converter.exportJSON(errHdl);
        },
        SkipRuntime_Runtime__abortFork: () => {
          abortCalls++;
          return toBinding.register(cleanupError);
        },
      });

      const service = makeService();
      const def = new ServiceDefinition(service);
      const instance = new ServiceInstanceImpl(toBinding, null, def);
      const changes: ChangeManager = {
        needInputReload: () => false,
        needResourceReload: () => LoadStatus.Same,
        needExternalServiceReload: () => false,
        needMapperReload: () => false,
        needReducerReload: () => false,
        needLazyComputeReload: () => false,
      };

      await expect(instance.reload(service, changes)).toBeRejectedWith(
        "original reload failure",
      );
      expect(abortCalls).toEqual(1);
    });

    it("preserves the original error when abortFork throws during CollectionWriter.update", async () => {
      const originalError = new Error("original writer update failure");
      const cleanupError = new Error("abortFork cleanup failure");
      let abortCalls = 0;
      let capturedUpdate:
        | ((values: [Json, Json[]][], isInit: boolean) => Promise<void>)
        | undefined;

      const external: ExternalService = {
        subscribe: (_instance, _resource, _params, callbacks) => {
          capturedUpdate = callbacks.update;
          return Promise.resolve();
        },
        unsubscribe: () => {},
        shutdown: () => Promise.resolve(),
      };

      const { toBinding, converter } = makeBinding({
        SkipRuntime_CollectionWriter__update: () => {
          const errHdl = toBinding.register(originalError);
          return converter.exportJSON(errHdl);
        },
        SkipRuntime_Runtime__abortFork: () => {
          abortCalls++;
          return toBinding.register(cleanupError);
        },
      });

      const handle = toBinding.register(
        new ServiceDefinition(makeService({ ext: external })),
      );
      const subPromiseHdl = toBinding.SkipRuntime_ServiceDefinition__subscribe(
        handle,
        "ext",
        "writer",
        "inst-1",
        "res",
        converter.exportJSON({}),
      );
      await toBinding.deleteHandle(subPromiseHdl);

      expect(capturedUpdate).not.toEqual(undefined);
      await expect(capturedUpdate!([], false)).toBeRejectedWith(
        "original writer update failure",
      );
      expect(abortCalls).toEqual(1);
    });
  });

  describe("Watermark and SubscriptionID compatibility", () => {
    it("serializes Watermark and SubscriptionID as plain JSON strings", () => {
      const wm = new Watermark("wm-42");
      const subId = new SubscriptionID("sub-99");
      expect(JSON.stringify({ watermark: wm, subId })).toEqual(
        '{"watermark":"wm-42","subId":"sub-99"}',
      );
    });

    it("handles null, undefined, string, and Watermark in subscribe", () => {
      const seenWatermarks: (string | null)[] = [];
      const { toBinding } = makeBinding({
        SkipRuntime_createNotifier: () =>
          1 as unknown as Pointer<Internal.Notifier>,
        SkipRuntime_Runtime__subscribe: (_id, _notifier, watermark) => {
          seenWatermarks.push(watermark);
          return 1n;
        },
      });
      const def = new ServiceDefinition(makeService());
      const instance = new ServiceInstanceImpl(toBinding, null, def);
      const notifier = {
        subscribed: () => {},
        notify: () => {},
        close: () => {},
      };

      instance.subscribe("res-1", notifier, undefined);
      instance.subscribe("res-2", notifier, null as unknown as undefined);
      instance.subscribe("res-3", notifier, "wm-str");
      instance.subscribe("res-4", notifier, new Watermark("wm-obj"));

      expect(seenWatermarks).toEqual([null, null, "wm-str", "wm-obj"]);
    });
  });

  describe("SkipNonUniqueValueError messages", () => {
    it("sets SkipError subclass name on instances", () => {
      const err = new SkipNonUniqueValueError("test");
      expect(err.name).toEqual("SkipNonUniqueValueError");
      expect(err).toBeA(SkipNonUniqueValueError);
    });

    it("reports key and collection for EagerCollection.getUnique when key is missing or has multiple values", () => {
      const data = new Map<string, Json[]>([
        [JSON.stringify("one"), [42]],
        [JSON.stringify("many"), [1, 2, 3]],
      ]);
      const { toBinding, converter } = makeBinding({
        SkipRuntime_Collection__getArray: (_coll, keyPtr) => {
          const key = converter.importJSON(keyPtr);
          const vals = data.get(JSON.stringify(key)) ?? [];
          return converter.exportJSON(
            vals,
          ) as unknown as Pointer<Internal.CJArray>;
        },
      });
      const coll = new EagerCollectionImpl<Json, Json>("users", toBinding);

      expect(coll.getUnique("one")).toEqual(42);
      expect(coll.getUnique("missing", { ifNone: 0 })).toEqual(0);
      expect(coll.getUnique("many", { ifMany: -1 })).toEqual(-1);

      expect(() => coll.getUnique("missing")).toThrow(
        SkipNonUniqueValueError,
        `Key "missing" not found in collection 'users'.`,
      );
      expect(() => coll.getUnique({ id: 7 })).toThrow(
        SkipNonUniqueValueError,
        `Key {"id":7} not found in collection 'users'.`,
      );
      expect(() => coll.getUnique("many")).toThrow(
        SkipNonUniqueValueError,
        `Key "many" has 3 values in collection 'users', expected 1.`,
      );
    });

    it("reports key and collection for LazyCollection.getUnique when key is missing or has multiple values", () => {
      const data = new Map<string, Json[]>([
        [JSON.stringify("one"), [99]],
        [JSON.stringify("many"), [1, 2]],
      ]);
      const { toBinding, converter } = makeBinding({
        SkipRuntime_LazyCollection__getArray: (_coll, keyPtr) => {
          const key = converter.importJSON(keyPtr);
          const vals = data.get(JSON.stringify(key)) ?? [];
          return converter.exportJSON(
            vals,
          ) as unknown as Pointer<Internal.CJArray>;
        },
      });

      const runCompute = (lookupKey: Json) => {
        const computeInfo: HandlerInfo<JSONLazyCompute> = {
          name: "TestLazy",
          params: [],
          object: {
            compute: (self, _k) => [self.getUnique(lookupKey)],
          },
        };
        const hdl = toBinding.register(computeInfo);
        toBinding.SkipRuntime_LazyCompute__compute(
          hdl,
          "lazy_users",
          converter.exportJSON("trigger"),
        );
      };

      expect(() => runCompute("one")).not.toThrow();
      expect(() => runCompute("missing")).toThrow(
        SkipNonUniqueValueError,
        `Key "missing" not found in lazy collection 'lazy_users'.`,
      );
      expect(() => runCompute("many")).toThrow(
        SkipNonUniqueValueError,
        `Key "many" has 2 values in lazy collection 'lazy_users', expected 1.`,
      );
    });

    it("reports key for Values.getUnique when multiple values exist", () => {
      const sequences: Json[][] = [[10], [10, 20], []];
      const cursors = new Map<number, number>();
      const { toBinding, converter } = makeBinding({
        SkipRuntime_NonEmptyIterator__next: (iterPtr) => {
          const id = iterPtr as unknown as number;
          const seq = sequences[id]!;
          const idx = cursors.get(id) ?? 0;
          if (idx >= seq.length) return null;
          cursors.set(id, idx + 1);
          return converter.exportJSON(seq[idx]!);
        },
      });

      const runMapper = (seqId: number, key: Json) => {
        const mapperInfo: HandlerInfo<JSONMapper> = {
          name: "TestMapper",
          params: [],
          object: {
            mapEntry: (k, values) => [[k, values.getUnique()]],
          },
        };
        const hdl = toBinding.register(mapperInfo);
        toBinding.SkipRuntime_Mapper__mapEntry(
          hdl,
          converter.exportJSON(key),
          seqId as unknown as Pointer<Internal.NonEmptyIterator>,
        );
      };

      expect(() => runMapper(0, "k1")).not.toThrow();
      expect(() => runMapper(1, "k2")).toThrow(
        SkipNonUniqueValueError,
        `Multiple values found for key "k2", expected 1.`,
      );
      expect(() => runMapper(2, "k3")).toThrow(
        SkipNonUniqueValueError,
        `No values found for key "k3", expected 1.`,
      );
    });

    it("reports key and resource for SkipServiceBroker.getUnique", async () => {
      const broker = new SkipServiceBroker({
        host: "localhost",
        control_port: 8081,
        streaming_port: 8080,
      });
      const responses = new Map<string, Json[]>([
        [JSON.stringify("one"), ["v"]],
        [JSON.stringify("many"), ["a", "b"]],
      ]);
      broker.getArray = (<K extends Json, V extends Json>(
        _resource: string,
        _params: Json,
        key: K,
      ): Promise<V[]> =>
        Promise.resolve(
          (responses.get(JSON.stringify(key)) ?? []) as V[],
        )) as typeof broker.getArray;

      expect(await broker.getUnique("users", {}, "one")).toEqual("v");
      await expect(broker.getUnique("users", {}, "missing")).toBeRejectedWith(
        SkipNonUniqueValueError,
        `Key "missing" not found in resource 'users'.`,
      );
      await expect(broker.getUnique("users", {}, "many")).toBeRejectedWith(
        SkipNonUniqueValueError,
        `Key "many" has 2 values in resource 'users', expected 1.`,
      );
    });
  });

  describe("gcConfigProvider and getSkipPersistentSize", () => {
    it("binds this, scopes providers per fork, and cleans up on close", async () => {
      const { toBinding, converter } = makeBinding({
        SkipRuntime_initService: () => converter.exportJSON([]),
        SkipRuntime_closeService: () => toBinding.register(Promise.resolve()),
      });

      const serviceWithThis = {
        ...makeService(),
        ttl: 1234,
        gcConfig() {
          return { ttlMillis: this.ttl, maxGarbageSize: 50 };
        },
      };

      const instance = await toBinding.initService(serviceWithThis);
      toBinding.setFork(null);
      expect(
        converter.importJSON(toBinding.SkipRuntime_callGCConfigProvider()),
      ).toEqual({ ttlMillis: 1234, maxGarbageSize: 50 });

      // Another fork without a registered provider falls back to empty config
      // rather than seeing main's provider.
      toBinding.setFork("other-fork");
      expect(
        converter.importJSON(toBinding.SkipRuntime_callGCConfigProvider()),
      ).toEqual({});

      // Closing main cleans up its provider.
      toBinding.setFork(null);
      await instance.close();
      expect(
        converter.importJSON(toBinding.SkipRuntime_callGCConfigProvider()),
      ).toEqual({});
    });

    it("rejects non-object gcConfig results and non-finite numeric fields", () => {
      const { toBinding } = makeBinding();

      toBinding.setGCConfigProvider(null, () => null as unknown as never);
      expect(() => toBinding.SkipRuntime_callGCConfigProvider()).toThrow(
        TypeError,
      );

      toBinding.setGCConfigProvider(null, () => [] as unknown as never);
      expect(() => toBinding.SkipRuntime_callGCConfigProvider()).toThrow(
        TypeError,
      );

      toBinding.setGCConfigProvider(null, () => ({ ttlMillis: Number.NaN }));
      expect(() => toBinding.SkipRuntime_callGCConfigProvider()).toThrow(
        RangeError,
      );

      toBinding.setGCConfigProvider(null, () => ({
        maxGarbageSize: Number.POSITIVE_INFINITY,
      }));
      expect(() => toBinding.SkipRuntime_callGCConfigProvider()).toThrow(
        RangeError,
      );

      // Finite numbers outside signed Int64 range have zero fractional bits and
      // would otherwise be routed to SKIP_SKJSON_createCJInt (Wasm trap / UB).
      toBinding.setGCConfigProvider(null, () => ({ ttlMillis: 1e20 }));
      expect(() => toBinding.SkipRuntime_callGCConfigProvider()).toThrow(
        RangeError,
      );

      toBinding.setGCConfigProvider(null, () => ({
        maxGarbageSize: 2 ** 63,
      }));
      expect(() => toBinding.SkipRuntime_callGCConfigProvider()).toThrow(
        RangeError,
      );

      toBinding.setGCConfigProvider(null, () => ({
        ttlMillis: -1e20,
      }));
      expect(() => toBinding.SkipRuntime_callGCConfigProvider()).toThrow(
        RangeError,
      );
    });

    it("omits explicit undefined optional fields instead of exporting CJNull", () => {
      const { toBinding, converter } = makeBinding();

      toBinding.setGCConfigProvider(null, () => ({
        enabled: false,
        ttlMillis: undefined,
        maxGarbageSize: null,
        logsEnabled: undefined,
      }));
      expect(
        converter.importJSON(toBinding.SkipRuntime_callGCConfigProvider()),
      ).toEqual({ enabled: false, maxGarbageSize: null });
    });

    it("reads SkipRuntime_getSkipPersistentSize directly without runWithGC", () => {
      let runWithGCCalls = 0;
      const converter = makeConverter();
      const baseBinding = {
        SkipRuntime_getSkipPersistentSize: () => 4096n,
      } as unknown as FromBinding;
      const toBinding = new ToBinding(
        baseBinding,
        (fn) => {
          runWithGCCalls++;
          return fn();
        },
        () => converter,
        () => new Error("skip exception"),
      );
      const instance = new ServiceInstanceImpl(
        toBinding,
        null,
        new ServiceDefinition(makeService()),
      );

      expect(instance.getSkipPersistentSize()).toEqual(4096);
      expect(runWithGCCalls).toEqual(0);
    });
  });

  describe("hasInput and updateAll error handling", () => {
    it("does not treat Object.prototype keys as valid inputs", () => {
      const def = new ServiceDefinition(makeService());
      expect(def.hasInput("input")).toEqual(true);
      expect(def.hasInput("toString")).toEqual(false);
      expect(def.hasInput("constructor")).toEqual(false);
      expect(def.hasInput("valueOf")).toEqual(false);
    });

    it("preserves the original updateAll error when abortFork throws", async () => {
      const { toBinding, converter } = makeBinding({
        SkipRuntime_Runtime__fork: () => 0 as unknown as Handle<any>,
        SkipRuntime_Runtime__updateAll: () => {
          throw new Error("original updateAll failure");
        },
        SkipRuntime_Runtime__abortFork: () => {
          throw new Error("abortFork cleanup failure");
        },
        SkipRuntime_initService: () => converter.exportJSON([]),
      });
      const instance = new ServiceInstanceImpl(
        toBinding,
        null,
        new ServiceDefinition(makeService()),
      );
      await expect(instance.updateAll({ input: [] })).toBeRejectedWith(
        "original updateAll failure",
      );
    });
  });

  describe("multi-service close isolation", () => {
    it("cancels only the closed service's in-flight async calls without disturbing another service on the same ToBinding", async () => {
      const { toBinding } = makeBinding();
      const svcA = "svc-A";
      const svcB = "svc-B";
      toBinding.markServiceOpen(svcA);
      toBinding.markServiceOpen(svcB);

      let releaseA!: () => void;
      const inFlightA = new Promise<void>((resolve) => {
        releaseA = resolve;
      });
      const inFlightB = new Promise<void>(() => {});

      const stateA = {
        results: new Map<string, unknown>(),
        functions: new Map<
          number,
          { compute: (key: unknown) => Promise<unknown> }
        >([
          [
            1,
            {
              compute: async () => {
                await inFlightA;
                return "A-ok";
              },
            },
          ],
        ]),
      };
      const stateB = {
        results: new Map<string, unknown>(),
        functions: new Map<
          number,
          { compute: (key: unknown) => Promise<unknown> }
        >([
          [
            2,
            {
              compute: async () => {
                await inFlightB;
                return "B-should-not-run";
              },
            },
          ],
        ]),
      };

      const wA = toBinding.runPendingCalls(
        [{ callId: "call-A", function: 1, input: 1 }],
        stateA as never,
        null,
        svcA,
      );
      const wB = toBinding.runPendingCalls(
        [{ callId: "call-B", function: 2, input: 2 }],
        stateB as never,
        null,
        svcB,
      );
      const wBSettled = wB.then(
        () => ({ ok: true as const }),
        (err: unknown) => ({ ok: false as const, err }),
      );

      toBinding.markServiceClosed(svcB);
      toBinding.cancelPendingAsyncWrites(
        null,
        new Error("Service closed while async calls were pending."),
        svcB,
      );

      const bRes = await wBSettled;
      expect(bRes.ok).toEqual(false);
      if (!bRes.ok) {
        expect((bRes.err as Error).message).toMatchRegex(/Service closed/);
      }

      // Service A still completes cleanly.
      releaseA();
      await wA;
      expect(stateA.results.get("call-A")).toEqual({ ok: "A-ok" });
      toBinding.markServiceClosed(svcA);
    });
  });

  describe("Context.asyncCall handle cleanup", () => {
    it("releases temporary AsyncFunction handles on ok, pending, and throwing paths", async () => {
      const seenHandles: Handle<
        HandlerInfo<AsyncFunction<Json, Json | null>>
      >[] = [];
      let mode: "ok" | "pending" | "throw" = "ok";
      const { toBinding, converter } = makeBinding({
        SkipRuntime_NonEmptyIterator__next: () => null,
        SkipRuntime_Context__asyncCall: (fnHandle) => {
          seenHandles.push(fnHandle);
          // getInfo runs synchronously inside SkipRuntime_Context__asyncCall while
          // the temporary handle is still registered.
          const infoPtr =
            toBinding.SkipRuntime_AsyncFunction__getInfo(fnHandle);
          expect(
            converter.importJSON(infoPtr as Pointer<Internal.CJSON>) !==
              undefined,
          ).toEqual(true);
          if (mode === "throw") {
            throw new Error("boom in asyncCall");
          }
          if (mode === "pending") {
            return converter.exportJSON({ status: "pending" });
          }
          return converter.exportJSON({ status: "ok", value: 42 });
        },
      });

      class SampleAsync implements AsyncFunction<number, number> {
        compute(key: number): Promise<number> {
          return Promise.resolve(key * 2);
        }
      }

      const mapper: JSONMapper = {
        mapEntry: (_key, _values, ctx: Context) => {
          const val = ctx.asyncCall(SampleAsync, 21);
          return [[1, val]];
        },
      };
      const mapperHandle = toBinding.register({
        name: "TestMapper",
        object: mapper,
        params: [],
      } as HandlerInfo<JSONMapper>);

      for (const nextMode of ["ok", "pending", "throw"] as const) {
        mode = nextMode;
        const before = seenHandles.length;
        try {
          await toBinding.runAsync(() => {
            toBinding.SkipRuntime_Mapper__mapEntry(
              mapperHandle,
              converter.exportJSON(1),
              1 as unknown as Pointer<Internal.NonEmptyIterator>,
            );
            return converter.exportJSON([]);
          });
        } catch (err: unknown) {
          expect(nextMode).toEqual("throw");
          expect((err as Error).message).toMatchRegex(/boom in asyncCall/);
        }
        expect(seenHandles.length).toEqual(before + 1);
        const h = seenHandles[seenHandles.length - 1]!;
        expect(toBinding.handles.getOpt(h)).toEqual(null);
      }
      toBinding.deleteHandle(mapperHandle);
    });
  });

  describe("multi-service isolation and reload post-merge safety", () => {
    it("binds CollectionWriter to its owning ServiceDefinition serviceId instead of shared activeServiceId", async () => {
      let writerUpdates = 0;
      const { toBinding, converter } = makeBinding({
        SkipRuntime_CollectionWriter__update: () => {
          writerUpdates++;
          return converter.exportJSON([]);
        },
      });
      toBinding.markServiceOpen("svc-A");
      toBinding.markServiceOpen("svc-B");

      let capturedUpdate: (() => Promise<void>) | undefined;
      const extA: ExternalService = {
        subscribe(_instance, _resource, _params, callbacks) {
          capturedUpdate = () => callbacks.update([[1, [10]]], true);
          return Promise.resolve();
        },
        unsubscribe() {},
        shutdown() {
          return Promise.resolve();
        },
      };
      const defA = new ServiceDefinition(makeService({ ext: extA }));
      toBinding.registerServiceDefinitionId(defA, "svc-A");
      const hA = toBinding.register(defA);

      // Even though svc-B is the most recently opened activeServiceId and is now
      // closed, subscribing defA must bind its CollectionWriter to svc-A.
      toBinding.markServiceClosed("svc-B");
      const subPromiseHdl = toBinding.SkipRuntime_ServiceDefinition__subscribe(
        hA,
        "ext",
        "writer-A",
        "inst-1",
        "res",
        converter.exportJSON({}),
      );
      await toBinding.deleteHandle(subPromiseHdl);
      expect(capturedUpdate !== undefined).toEqual(true);
      await capturedUpdate!();
      expect(writerUpdates).toEqual(1);

      toBinding.deleteHandle(hA);
      toBinding.markServiceClosed("svc-A");
    });

    it("only suppresses SkipRuntime_deleteService for handles belonging to an in-flight initService", async () => {
      let releaseAsync!: () => void;
      const gate = new Promise<void>((resolve) => {
        releaseAsync = resolve;
      });
      let initCalls = 0;
      let initSvcHandle: Handle<ServiceDefinition> | null = null;
      const { toBinding, converter } = makeBinding({
        SkipRuntime_createService: (h) => {
          initSvcHandle = h;
          return 1 as unknown as Pointer<Internal.Service>;
        },
        SkipRuntime_initService: () => {
          initCalls++;
          if (initCalls === 1) {
            toBinding.rememberAsyncFunction(
              999 as Handle<HandlerInfo<AsyncFunction<Json, Json>>>,
              {
                compute: async () => {
                  await gate;
                  return 1;
                },
              },
            );
            return converter.exportJSON({
              pendingCalls: [{ callId: "c1", function: 999, input: 1 }],
            });
          }
          return converter.exportJSON([]);
        },
        SkipRuntime_closeService: () => toBinding.register(Promise.resolve()),
      });

      const otherHandle = toBinding.register(
        new ServiceDefinition(makeService()),
      );
      const initPromise = toBinding.initService(makeService());
      // Let initService park on the pending async call.
      await Promise.resolve();
      await Promise.resolve();
      expect(initSvcHandle).not.toEqual(null);

      // Unrelated service handle MUST still be deleted while initService is running.
      toBinding.SkipRuntime_deleteService(otherHandle);
      expect(toBinding.handles.getOpt(otherHandle)).toEqual(null);

      // Initializing service handle is protected during initService.
      toBinding.SkipRuntime_deleteService(initSvcHandle!);
      expect(toBinding.handles.getOpt(initSvcHandle!)).not.toEqual(null);

      releaseAsync();
      const instance = await initPromise;
      // Once initService finishes, the surviving handle can be deleted normally.
      toBinding.SkipRuntime_deleteService(initSvcHandle!);
      expect(toBinding.handles.getOpt(initSvcHandle!)).toEqual(null);
      await instance.close();
    });

    it("does not delete the committed ServiceDefinition handle if service closes right as reload merges", async () => {
      let reloadHandle: Handle<ServiceDefinition> | null = null;
      const serviceId = "svc-reload-race";
      const { toBinding, converter } = makeBinding({
        SkipRuntime_createService: (h) => {
          reloadHandle = h;
          return 1 as unknown as Pointer<Internal.Service>;
        },
        SkipRuntime_Runtime__reload: () => converter.exportJSON([[], []]),
        SkipRuntime_Runtime__merge: () => {
          // Simulate concurrent close marking service closed right as merge commits.
          toBinding.markServiceClosed(serviceId);
          return converter.exportJSON([]);
        },
        SkipRuntime_Runtime__closeResourceStreams: () => 0 as Handle<Error>,
      });
      toBinding.markServiceOpen(serviceId);
      const instance = new ServiceInstanceImpl(
        toBinding,
        null,
        new ServiceDefinition(makeService()),
        undefined,
        serviceId,
      );
      const changes: ChangeManager = {
        needInputReload: () => false,
        needResourceReload: () => LoadStatus.Same,
        needExternalServiceReload: () => false,
        needMapperReload: () => false,
        needReducerReload: () => false,
        needLazyComputeReload: () => false,
      };
      await instance.reload(makeService(), changes);
      expect(reloadHandle).not.toEqual(null);
      // Committed handle must remain registered for SkipRuntime_ServiceDefinition__shutdown.
      expect(toBinding.handles.getOpt(reloadHandle!)).not.toEqual(null);
      toBinding.deleteHandle(reloadHandle!);
    });
  });

  describe("Context.asyncCall parameter validation", () => {
    it("rejects reactive collections, non-JSON values, cycles, symbol keys, and non-enumerable properties", async () => {
      const { toBinding, converter } = makeBinding({
        SkipRuntime_NonEmptyIterator__next: () => null,
        SkipRuntime_Context__asyncCall: () =>
          converter.exportJSON({ status: "ok", value: 1 }),
      });

      class ParamAsync implements AsyncFunction<number, number> {
        constructor(readonly _param: unknown) {}

        compute(key: number): Promise<number> {
          return Promise.resolve(key);
        }
      }

      const eagerCol = new EagerCollectionImpl("col-1", toBinding);
      const cyclic: Record<string, unknown> = {};
      cyclic["self"] = cyclic;
      Object.freeze(cyclic);
      const sym = Symbol("hidden");
      const withSym = Object.freeze({ [sym]: 1 });
      const withHidden: Record<string, unknown> = {};
      Object.defineProperty(withHidden, "secret", {
        value: 1,
        enumerable: false,
      });
      Object.freeze(withHidden);

      const invalidCases: { label: string; param: unknown; match: RegExp }[] = [
        {
          label: "EagerCollection",
          param: eagerCol,
          match: /reactive collections/,
        },
        {
          label: "nested EagerCollection",
          param: Object.freeze({ col: eagerCol }),
          match: /reactive collections/,
        },
        {
          label: "bigint",
          param: 42n,
          match: /JSON-serializable/,
        },
        {
          label: "symbol",
          param: sym,
          match: /JSON-serializable/,
        },
        {
          label: "NaN",
          param: Number.NaN,
          match: /non-finite number/,
        },
        {
          label: "cyclic frozen object",
          param: cyclic,
          match: /cycles/,
        },
        {
          label: "symbol-keyed frozen object",
          param: withSym,
          match: /symbol-keyed/,
        },
        {
          label: "non-enumerable frozen object",
          param: withHidden,
          match: /non-enumerable/,
        },
      ];

      for (const tc of invalidCases) {
        const mapper: JSONMapper = {
          mapEntry: (_key, _values, ctx: Context) => {
            ctx.asyncCall(ParamAsync, 1, tc.param as never);
            return [];
          },
        };
        const mapperHandle = toBinding.register({
          name: "ValidateParamMapper",
          object: mapper,
          params: [],
        } as HandlerInfo<JSONMapper>);
        try {
          let caught: unknown = null;
          try {
            await toBinding.runAsync(() => {
              toBinding.SkipRuntime_Mapper__mapEntry(
                mapperHandle,
                converter.exportJSON(1),
                1 as unknown as Pointer<Internal.NonEmptyIterator>,
              );
              return converter.exportJSON([]);
            });
          } catch (err: unknown) {
            caught = err;
          }
          expect(caught).toBeA(Error);
          expect((caught as Error).message).toMatchRegex(tc.match);
        } finally {
          toBinding.deleteHandle(mapperHandle);
        }
      }

      // Valid deeply-frozen JSON parameter still succeeds.
      const validParam = Object.freeze({
        tag: "ok",
        nums: Object.freeze([1, 2]),
      });
      const okMapper: JSONMapper = {
        mapEntry: (_key, _values, ctx: Context) => [
          [1, ctx.asyncCall(ParamAsync, 1, validParam as never)],
        ],
      };
      const okHandle = toBinding.register({
        name: "ValidParamMapper",
        object: okMapper,
        params: [],
      } as HandlerInfo<JSONMapper>);
      try {
        await toBinding.runAsync(() => {
          toBinding.SkipRuntime_Mapper__mapEntry(
            okHandle,
            converter.exportJSON(1),
            1 as unknown as Pointer<Internal.NonEmptyIterator>,
          );
          return converter.exportJSON([]);
        });
      } finally {
        toBinding.deleteHandle(okHandle);
      }
    });

    it("rejects excessively deep or exponentially shared-DAG JSON in cloneJsonValue and validateAsyncFunctionParam", async () => {
      const { toBinding, converter } = makeBinding({
        SkipRuntime_Context__asyncCall: () =>
          converter.exportJSON({ status: "ok", value: 1 }),
        SkipRuntime_Runtime__update: () =>
          converter.exportJSON([]) as unknown as Pointer<Internal.CJSON>,
      });

      class DeepParamAsync implements AsyncFunction<number, number> {
        constructor(public readonly param: unknown) {}

        compute(): Promise<number> {
          return Promise.resolve(1);
        }
      }

      // 1. Deeply nested object (> 256 levels)
      let deep: Record<string, unknown> = Object.freeze({ leaf: 1 });
      for (let i = 0; i < 300; i++) {
        deep = Object.freeze({ next: deep });
      }

      // 2. Shared binary DAG (depth 22 -> 2^22 > 4M expanded nodes)
      let dag: unknown = 1;
      for (let i = 0; i < 22; i++) {
        dag = Object.freeze([dag, dag]);
      }

      // validateAsyncFunctionParam rejects both deep and DAG payloads
      for (const [label, payload, pattern] of [
        ["deep", deep, /maximum nesting depth/],
        ["dag", dag, /maximum node budget/],
      ] as const) {
        const mapper: JSONMapper = {
          mapEntry: (_key, _values, ctx: Context) => {
            ctx.asyncCall(DeepParamAsync, 1, payload as never);
            return [];
          },
        };
        const h = toBinding.register({
          name: `BoundParam_${label}`,
          object: mapper,
          params: [],
        } as HandlerInfo<JSONMapper>);
        try {
          let caught: unknown = null;
          try {
            await toBinding.runAsync(() => {
              toBinding.SkipRuntime_Mapper__mapEntry(
                h,
                converter.exportJSON(1),
                1 as unknown as Pointer<Internal.NonEmptyIterator>,
              );
              return converter.exportJSON([]);
            });
          } catch (err: unknown) {
            caught = err;
          }
          expect(caught).toBeA(SkipError);
          expect((caught as Error).message).toMatchRegex(pattern);
        } finally {
          toBinding.deleteHandle(h);
        }
      }

      // cloneJsonValue (via ServiceInstanceImpl.update) rejects both deep and DAG payloads
      const def = new ServiceDefinition(
        {
          inputs: { in: new InputDefinition([]) },
          resources: {},
          createGraph: (inputs) => inputs,
        },
        new Map(),
      );
      const instance = new ServiceInstanceImpl(toBinding, null, def);

      let deepUpdateErr: unknown = null;
      try {
        await instance.update("in", [["k", [deep as Json]]]);
      } catch (err: unknown) {
        deepUpdateErr = err;
      }
      expect(deepUpdateErr).toBeA(SkipError);
      expect((deepUpdateErr as Error).message).toMatchRegex(
        /maximum nesting depth/,
      );

      let dagUpdateErr: unknown = null;
      try {
        await instance.update("in", [["k", [dag as Json]]]);
      } catch (err: unknown) {
        dagUpdateErr = err;
      }
      expect(dagUpdateErr).toBeA(SkipError);
      expect((dagUpdateErr as Error).message).toMatchRegex(
        /maximum node budget/,
      );

      // cloneStrictJson (via Transaction.update) rejects both deep and DAG payloads
      const tx = instance.startTransaction();
      try {
        let txDeepErr: unknown = null;
        try {
          await tx.update("in", [["k", [deep as Json]]]);
        } catch (err: unknown) {
          txDeepErr = err;
        }
        expect(txDeepErr).toBeA(SkipError);
        expect((txDeepErr as Error).message).toMatchRegex(
          /maximum nesting depth/,
        );

        let txDagErr: unknown = null;
        try {
          await tx.update("in", [["k", [dag as Json]]]);
        } catch (err: unknown) {
          txDagErr = err;
        }
        expect(txDagErr).toBeA(SkipError);
        expect((txDagErr as Error).message).toMatchRegex(/maximum node budget/);
      } finally {
        await tx.abort();
      }
    });

    it("caps runPendingCalls concurrency and stops dequeuing on fail-fast rejection", async () => {
      const { toBinding } = makeBinding({});
      let inFlight = 0;
      let peakInFlight = 0;
      let completed = 0;
      const fn: AsyncFunction<Json, Json | null> = {
        async compute(input: Json) {
          inFlight++;
          if (inFlight > peakInFlight) peakInFlight = inFlight;
          await new Promise<void>((resolve) => setTimeout(resolve, 2));
          inFlight--;
          completed++;
          return (input as number) * 2;
        },
      };

      const total = 200;
      const pending = Array.from({ length: total }, (_, i) => ({
        callId: `c-${i}`,
        function: 1,
        input: i as Json,
      }));
      const state = {
        results: new Map<string, { ok: Json | null }>(),
        functions: new Map<number, AsyncFunction<Json, Json | null>>([[1, fn]]),
      };

      await toBinding.runPendingCalls(pending, state, null);
      expect(completed).toEqual(total);
      expect(peakInFlight).toBeGreaterThan(1);
      expect(peakInFlight).toBeLessThanOrEqual(64);
      expect(state.results.size).toEqual(total);
      expect(state.results.get("c-199")).toEqual({ ok: 398 });

      // Fail-fast rejection stops queued calls beyond the first batch from starting.
      let startedAfterFail = 0;
      const failingFn: AsyncFunction<Json, Json | null> = {
        async compute(input: Json) {
          startedAfterFail++;
          const idx = input as number;
          if (idx === 0) {
            throw new Error("boom-0");
          }
          await new Promise<void>((resolve) => setTimeout(resolve, 5));
          return idx;
        },
      };
      const state2 = {
        results: new Map<string, { ok: Json | null }>(),
        functions: new Map<number, AsyncFunction<Json, Json | null>>([
          [1, failingFn],
        ]),
      };
      let err: unknown = null;
      try {
        await toBinding.runPendingCalls(pending, state2, null);
      } catch (e: unknown) {
        err = e;
      }
      expect(err).toBeA(Error);
      expect((err as Error).message).toEqual("boom-0");
      expect(startedAfterFail).toBeLessThanOrEqual(64);
    });

    it("preserves reload generation across ServiceInstanceImpl.close() rollback and cleans up on irreversible close", async () => {
      let shouldFailClose = true;
      const { toBinding, converter } = makeBinding({
        SkipRuntime_initService: () => converter.exportJSON([]),
        SkipRuntime_Runtime__reload: () => converter.exportJSON([[], []]),
        SkipRuntime_Runtime__closeResourceStreams: () =>
          0 as unknown as Handle<Error>,
        SkipRuntime_closeService: () => {
          if (shouldFailClose) {
            const errHdl = toBinding.register(new Error("close failed"));
            return -(errHdl as unknown as number) as unknown as Handle<Error>;
          }
          return toBinding.register(Promise.resolve());
        },
      });

      const svc = {
        inputs: { in: new InputDefinition([]) },
        resources: {},
        createGraph: () => ({}),
      };
      const instance = await toBinding.initService(svc);
      const activeId = toBinding.getActiveServiceId();
      expect(activeId).not.toEqual(null);
      const serviceId = activeId!;
      expect(toBinding.getReloadGen(serviceId)).toEqual(0);

      const changes: ChangeManager = {
        needInputReload: () => false,
        needExternalServiceReload: () => false,
        needResourceReload: () => LoadStatus.Same,
        needMapperReload: () => false,
        needReducerReload: () => false,
        needLazyComputeReload: () => false,
      };
      await instance.reload(svc, changes);
      expect(toBinding.getReloadGen(serviceId)).toEqual(1);

      // Failing close() rolls back and must NOT clear #reloadGens.
      await expect(instance.close()).toBeRejectedWith("close failed");
      expect(toBinding.isServiceClosed(serviceId)).toEqual(false);
      expect(toBinding.getReloadGen(serviceId)).toEqual(1);

      // Subsequent successful close() commits teardown and clears #reloadGens.
      shouldFailClose = false;
      await instance.close();
      expect(toBinding.isServiceClosed(serviceId)).toEqual(true);
      expect(toBinding.getReloadGen(serviceId)).toEqual(0);
    });
  });
});
