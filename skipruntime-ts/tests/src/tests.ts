import type { AnySkipService } from "@skipruntime/core/internal.js";
import { expect, isEqual } from "earl";
import type {
  AbstractInputDefinition,
  AllInputDefs,
  AllSharedCollections,
  Context,
  Json,
  Mapper,
  EagerCollection,
  JsonObject,
  LazyCompute,
  LazyCollection,
  Values,
  SkipService,
  Resource,
  Entry,
  ExternalService,
  ServiceInstance,
  CollectionUpdate,
  NamedEagerCollections,
  SubscriptionID,
  Nullable,
  Reducer,
  ChangeManager,
} from "@skipruntime/core";
import {
  deepFreeze,
  LoadStatus,
  InputDefinition,
  SkipUnknownCollectionError,
} from "@skipruntime/core";
import { Count, Sum } from "@skipruntime/helpers";

import { it as mit, type TestContext } from "node:test";

import pg from "pg";
import { PostgresExternalService } from "@skip-adapter/postgres";

import { Kafka, logLevel as kafkaLogLevel } from "kafkajs";
import { KafkaExternalService } from "@skip-adapter/kafka";

async function withAlternateConsoleError(
  altConsoleError: (...messages: any[]) => void,
  f: () => Promise<void>,
): Promise<void> {
  const systemConsoleError = console.error;
  console.error = altConsoleError;
  try {
    await f();
  } finally {
    console.error = systemConsoleError;
  }
}

async function withRetries(
  f: () => Promise<void>,
  maxRetries: number = 5,
  init: number = 100,
  exponent: number = 1.5,
): Promise<void> {
  let retries = 0;
  // eslint-disable-next-line @typescript-eslint/no-unnecessary-condition
  while (true) {
    try {
      await timeout(init * exponent ** retries);
      await f();
      break;
    } catch (e: unknown) {
      if (retries < maxRetries) retries++;
      else throw e;
    }
  }
}

class Notifier {
  private updates: CollectionUpdate<Json, Json>[] = [];
  private sid: SubscriptionID;
  private resolver: Nullable<() => void> = null;
  closed: boolean = false;

  constructor(
    private service: ServiceInstance,
    instance: string,
    private log: boolean = false,
  ) {
    this.sid = service.subscribe(instance, {
      subscribed: () => {},
      notify: (update) => {
        if (this.log) console.log("NOTIFY", JSON.stringify(update));
        this.updates.push(update);
        if (this.resolver) this.resolver();
      },
      close: () => {
        if (this.log) console.log("CLOSED");
        this.closed = true;
      },
    });
  }

  check(
    checker: (updates: CollectionUpdate<Json, Json>[]) => void,
    clear: boolean = true,
  ): void {
    checker(this.updates);
    if (clear) this.updates = [];
  }

  checkInit<K extends Json, V extends Json>(values: Entry<K, V>[]) {
    this.check((updates) => {
      expect([
        updates.length,
        updates[0]!.isInitial ? true : false,
        updates[0]!.values,
      ]).toEqual([1, true, values]);
    });
  }

  checkUpdate<K extends Json, V extends Json>(values: Entry<K, V>[]) {
    this.check((updates) => {
      expect([
        updates.length,
        updates[0]?.isInitial ? true : false,
        updates[0]?.values,
      ]).toEqual([1, false, values]);
      return false;
    });
  }

  checkEmpty() {
    this.check((updates) => {
      expect(updates.length).toEqual(0);
    });
  }

  async waitNotification(
    checker: (updates: CollectionUpdate<Json, Json>[]) => boolean,
    timeout: number = 1000,
    clear: boolean = true,
  ) {
    if (checker(this.updates)) {
      if (clear) this.updates = [];
      return;
    }
    return new Promise<void>((resolve, reject) => {
      try {
        let rejected = false;
        const timeoutHdl = setTimeout(() => {
          rejected = true;
          this.resolver = null;
          reject(new Error("Timeout"));
        }, timeout);
        this.resolver = () => {
          if (rejected) return;
          if (checker(this.updates)) {
            clearTimeout(timeoutHdl);
            this.resolver = null;
            if (clear) this.updates = [];
            resolve();
          }
        };
      } catch (e: unknown) {
        reject(e as Error);
      }
    });
  }

  async wait<K extends Json, V extends Json>(
    values: [boolean, Entry<K, V>[]][],
    timeout: number = 1000,
  ) {
    return this.waitNotification((updates) => {
      const current = updates.map((u) => [
        u.isInitial ? true : false,
        u.values,
      ]);
      return isEqual(current, values);
    }, timeout);
  }

  close() {
    this.service.unsubscribe(this.sid);
  }
}

//// testMap1

class Map1 implements Mapper<string, number, string, number> {
  mapEntry(key: string, values: Values<number>): Iterable<[string, number]> {
    return Array([key, values.getUnique() + 2]);
  }
}

type Input_SN = { readonly input: EagerCollection<string, number> };

class Map1Resource implements Resource<Input_SN> {
  instantiate(collections: Input_SN): EagerCollection<string, number> {
    return collections.input.map(Map1);
  }
}

const map1Service = {
  inputs: { input: new InputDefinition<string, number>() },
  resources: { map1: Map1Resource },
  createGraph: (ic: Input_SN) => ic,
};

//// testMap2

class Map2 implements Mapper<string, number, string, number> {
  constructor(private readonly other: EagerCollection<string, number>) {}

  mapEntry(key: string, values: Values<number>): Iterable<[string, number]> {
    const result: [string, number][] = [];
    const other_values = this.other.getArray(key);
    for (const v of values.toArray()) {
      for (const other_v of other_values) {
        result.push([key, v + other_v]);
      }
    }
    return result;
  }
}

type Input_SN_SN = {
  readonly input1: EagerCollection<string, number>;
  readonly input2: EagerCollection<string, number>;
};

class Map2Resource implements Resource<Input_SN_SN> {
  instantiate(collections: Input_SN_SN): EagerCollection<string, number> {
    return collections.input1.map(Map2, collections.input2);
  }
}

const map2Service = {
  inputs: {
    input1: new InputDefinition<string, number>(),
    input2: new InputDefinition<string, number>(),
  },
  resources: { map2: Map2Resource },
  createGraph: (ic: Input_SN_SN) => ic,
};

//// testMap3

class Map3 implements Mapper<string, number, string, number> {
  mapEntry(key: string, values: Values<number>): Iterable<[string, number]> {
    return [[key, values.toArray().reduce((x, y) => x + y, 0)]];
  }
}

class Map3Resource implements Resource<Input_SN_SN> {
  instantiate(cs: Input_SN_SN): EagerCollection<string, number> {
    return cs.input1.map(Map2, cs.input2).map(Map3);
  }
}

const map3Service = {
  inputs: {
    input1: new InputDefinition<string, number>(),
    input2: new InputDefinition<string, number>(),
  },
  resources: { map3: Map3Resource },
  createGraph: (ic: Input_SN_SN) => ic,
};

//// test a one-to-one Mapper

class SquareValues implements Mapper<number, number, number, number> {
  mapEntry(k: number, vs: Values<number>): Iterable<[number, number]> {
    return vs.toArray().map((v) => [k, v * v]);
  }
}

class AddKeyAndValue implements Mapper<number, number, number, number> {
  mapEntry(k: number, vs: Values<number>): Iterable<[number, number]> {
    return vs.toArray().map((v) => [k, k + v]);
  }
}

type Input_NN = { readonly input: EagerCollection<number, number> };

class OneToOneMapperResource implements Resource<Input_NN> {
  instantiate(cs: Input_NN): EagerCollection<number, number> {
    return cs.input.map(SquareValues).map(AddKeyAndValue);
  }
}

const oneToOneMapperService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { valueMapper: OneToOneMapperResource },
  createGraph: (ic: Input_NN) => ic,
};

//// testSize

class SizeMapper implements Mapper<number, number, number, number> {
  constructor(private readonly other: EagerCollection<number, number>) {}

  mapEntry(key: number, values: Values<number>): Iterable<[number, number]> {
    return [[key, values.getUnique() + this.other.size()]];
  }
}

type Input_NN_NN = {
  readonly input1: EagerCollection<number, number>;
  readonly input2: EagerCollection<number, number>;
};

class SizeResource implements Resource<Input_NN_NN> {
  instantiate(cs: Input_NN_NN): EagerCollection<number, number> {
    return cs.input1.map(SizeMapper, cs.input2);
  }
}

const sizeService = {
  inputs: {
    input1: new InputDefinition<number, number>(),
    input2: new InputDefinition<number, number>(),
  },
  resources: { size: SizeResource },
  createGraph: (ic: Input_NN_NN) => ic,
};

//// testSlicedMap1

class SlicedMap1Resource implements Resource<Input_NN> {
  instantiate(cs: Input_NN): EagerCollection<number, number> {
    return cs.input
      .slices([1, 1], [3, 4], [7, 9], [20, 50], [42, 1337])
      .map(SquareValues)
      .take(7)
      .slices([0, 7], [8, 15], [19, 2000])
      .slice(0, 2000);
  }
}

const slicedMap1Service = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { slice: SlicedMap1Resource },
  createGraph: (ic: Input_NN) => ic,
};

//// testLazy

class TestLazyAdd implements LazyCompute<number, number> {
  constructor(private readonly other: EagerCollection<number, number>) {}

  compute(
    _selfHdl: LazyCollection<number, number>,
    key: number,
  ): Iterable<number> {
    return [this.other.getUnique(key) + 2];
  }
}

class MapLazy implements Mapper<number, number, number, number> {
  constructor(private readonly other: LazyCollection<number, number>) {}

  mapEntry(key: number, values: Values<number>): Iterable<[number, number]> {
    return Array([key, this.other.getUnique(key) - values.getUnique()]);
  }
}

class LazyResource implements Resource<Input_NN> {
  instantiate(cs: Input_NN, context: Context): EagerCollection<number, number> {
    const lazy = context.createLazyCollection(TestLazyAdd, cs.input);
    return cs.input.map(MapLazy, lazy);
  }
}

const lazyService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { lazy: LazyResource },
  createGraph: (ic: Input_NN) => ic,
};

//// testSharedLazy

type Lazy_NN = {
  readonly input: EagerCollection<number, number>;
  readonly lazy: LazyCollection<number, number>;
};

class SharedLazyResource implements Resource<Lazy_NN> {
  instantiate(cs: Lazy_NN): EagerCollection<number, number> {
    return cs.input.map(MapLazy, cs.lazy);
  }
}

const sharedLazyService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { lazy: SharedLazyResource },
  createGraph: (inputCollections: Input_NN, context: Context): Lazy_NN => {
    const lazy = context.createLazyCollection(
      TestLazyAdd,
      inputCollections.input,
    );
    return {
      ...inputCollections,
      lazy,
    };
  },
};

//// testMapReduce

class TestOddEven implements Mapper<number, number, number, number> {
  mapEntry(key: number, values: Values<number>): Iterable<[number, number]> {
    return Array([key % 2, values.getUnique()]);
  }
}

class MapReduceResource implements Resource<Input_NN> {
  instantiate(cs: Input_NN): EagerCollection<number, number> {
    return cs.input.mapReduce(TestOddEven)(Sum);
  }
}

const mapReduceService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { mapReduce: MapReduceResource },
  createGraph: (ic: Input_NN) => ic,
};

//// testUserMapReduce
class UserSum implements Reducer<number, number> {
  initial = 0;

  add(accum: Nullable<number>, value: number): number {
    return (accum ?? 0) + value;
  }

  remove(accum: number, value: number): Nullable<number> {
    return accum - value;
  }
}

class UserMapReduceResource implements Resource<Input_NN> {
  instantiate(cs: Input_NN): EagerCollection<number, number> {
    return cs.input.mapReduce(TestOddEven)(UserSum);
  }
}

const userMapReduceService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { userMapReduce: UserMapReduceResource },
  createGraph: (ic: Input_NN) => ic,
};

//// testCount

class CountResource implements Resource<Input_NN> {
  instantiate(cs: Input_NN): EagerCollection<number, number> {
    return cs.input.reduce(Count);
  }
}

const countService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { count: CountResource },
  createGraph: (ic: Input_NN) => ic,
};

//// testMerge1

class Merge1Resource implements Resource<Input_NN_NN> {
  instantiate(cs: Input_NN_NN): EagerCollection<number, number> {
    return cs.input1.merge(cs.input2);
  }
}

const merge1Service = {
  inputs: {
    input1: new InputDefinition<number, number>(),
    input2: new InputDefinition<number, number>(),
  },
  resources: { merge1: Merge1Resource },
  createGraph: (ic: Input_NN_NN) => ic,
};

function sorted(entries: Entry<Json, Json>[]): Entry<Json, Json>[] {
  for (const entry of entries) {
    entry[1].sort();
  }
  return entries;
}

//// testMergeReduce

class OffsetMapper implements Mapper<number, number, number, number> {
  constructor(private offset: number) {}

  mapEntry(k: number, vs: Values<number>): Iterable<[number, number]> {
    return vs.toArray().map((v) => [k, v + this.offset]);
  }
}

class MergeMapReduceResource implements Resource<Input_NN_NN> {
  instantiate(cs: Input_NN_NN): EagerCollection<number, number> {
    return cs.input1.merge(cs.input2).mapReduce(OffsetMapper, 5)(Sum);
  }
}

class MergeReduceResource implements Resource<Input_NN_NN> {
  instantiate(cs: Input_NN_NN): EagerCollection<number, number> {
    return cs.input1.merge(cs.input2).reduce(Sum);
  }
}

const mergeReduceService = {
  inputs: {
    input1: new InputDefinition<number, number>(),
    input2: new InputDefinition<number, number>(),
  },
  resources: {
    mergeMapReduce: MergeMapReduceResource,
    mergeReduce: MergeReduceResource,
  },
  createGraph: (ic: Input_NN_NN) => ic,
};

// testJSONParams

// test `params` with nested structure
type StructuredParams = { x: number; y: { a: number; bs: number[] } };

class JsonParamsResource implements Resource<Input_NN> {
  private offset: number;

  constructor(params: Json) {
    if (typeof params != "object" || !("offsets" in params))
      throw new Error("Malformed resource params");
    const offsets: StructuredParams = params["offsets"] as StructuredParams;
    this.offset =
      offsets.x + offsets.y.a + offsets.y.bs.reduce((x, y) => x + y, 0);
  }

  instantiate(cs: Input_NN): EagerCollection<number, number> {
    return cs.input.map(OffsetMapper, this.offset);
  }
}
const jsonParamsService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { jsonParams: JsonParamsResource },
  createGraph: (ic: Input_NN) => ic,
};

// testJSONExtract

class JSONExtract
  implements
    Mapper<number, { value: JsonObject; pattern: string }, number, Json[]>
{
  mapEntry(
    key: number,
    values: Values<{ value: JsonObject; pattern: string }>,
    context: Context,
  ): Iterable<[number, Json[]]> {
    const value = values.getUnique();
    const result = context.jsonExtract(value.value, value.pattern);
    return Array([key, result]);
  }
}

type Input_NJP = {
  readonly input: EagerCollection<
    number,
    { value: JsonObject; pattern: string }
  >;
};

class JSONExtractResource implements Resource<Input_NJP> {
  instantiate(cs: Input_NJP): EagerCollection<number, Json[]> {
    return cs.input.map(JSONExtract);
  }
}

const jsonExtractService = {
  inputs: {
    input: new InputDefinition<
      number,
      { value: JsonObject; pattern: string }
    >(),
  },
  resources: { jsonExtract: JSONExtractResource },
  createGraph: (ic: Input_NJP) => ic,
};

// testBooleanRoundtrip - verifies boolean keys/values are not converted to numbers

type Input_BS = { readonly input: EagerCollection<boolean, string> };

class BooleanKeyResource implements Resource<Input_BS> {
  instantiate(cs: Input_BS): EagerCollection<boolean, string> {
    return cs.input;
  }
}

const booleanRoundtripService = {
  inputs: { input: new InputDefinition<boolean, string>() },
  resources: { booleanKey: BooleanKeyResource },
  createGraph: (ic: Input_BS) => ic,
};

// JS↔Skip numeric bridge edge-case service (see BRIDGE_EDGE_CASES.md)

class IdentityMapper implements Mapper<Json, Json, Json, Json> {
  mapEntry(key: Json, values: Values<Json>): Iterable<[Json, Json]> {
    return values.toArray().map((v) => [key, v]);
  }
}

type Input_JJ = { readonly input: EagerCollection<Json, Json> };

class IdentityResource implements Resource<Input_JJ> {
  instantiate(cs: Input_JJ): EagerCollection<Json, Json> {
    return cs.input.map(IdentityMapper);
  }
}

const identityService = {
  inputs: { input: new InputDefinition<Json, Json>() },
  resources: { identity: IdentityResource },
  createGraph: (ic: Input_JJ) => ic,
};

// testBooleanValueInObjectRoundtrip (#1540) - a boolean computed inside a
// mapper and nested in an object value must stay a JSON boolean on both the
// getAll read path and the subscription/notify (SSE) path, not become 0/1.

type BoolObj = { flag: boolean; n: number };

class BoolObjMapper implements Mapper<string, number, string, BoolObj> {
  mapEntry(key: string, values: Values<number>): Iterable<[string, BoolObj]> {
    const n = values.getUnique();
    return [[key, { flag: n > 0, n }]];
  }
}

// Spreads an object read back from the input collection, so any bool→number
// corruption on the read side (ObjectHandle/proxy get) propagates here too.
class BoolSpreadMapper implements Mapper<string, BoolObj, string, BoolObj> {
  mapEntry(key: string, values: Values<BoolObj>): Iterable<[string, BoolObj]> {
    const v = values.getUnique() as BoolObj;
    return [[key, { ...v, flag: v.n > 0 }]];
  }
}

type Input_BN = { readonly input: EagerCollection<string, number> };
type Input_BO = { readonly input: EagerCollection<string, BoolObj> };

class BoolObjResource implements Resource<Input_BN> {
  instantiate(cs: Input_BN): EagerCollection<string, BoolObj> {
    return cs.input.map(BoolObjMapper);
  }
}

class BoolSpreadResource implements Resource<Input_BO> {
  instantiate(cs: Input_BO): EagerCollection<string, BoolObj> {
    return cs.input.map(BoolSpreadMapper);
  }
}

const boolObjService = {
  inputs: { input: new InputDefinition<string, number>() },
  resources: { boolObj: BoolObjResource },
  createGraph: (ic: Input_BN) => ic,
};

const boolSpreadService = {
  inputs: { input: new InputDefinition<string, BoolObj>() },
  resources: { boolSpread: BoolSpreadResource },
  createGraph: (ic: Input_BO) => ic,
};

//// testResourceGCOnUnsubscribe (#88)

// Service for verifying that resource instances are garbage-collected after
// unsubscribe (the SSE disconnect path), not only after explicit
// closeResourceInstance. ttlMillis: 0 makes tombstoned resources eligible for
// sweeping on the next runtime activity (subscribe / instantiateResource /
// unsubscribe / closeResourceInstance), without waiting for the default 30s
// TTL. Note: input updates (service.update) deliberately do NOT trigger GC
// sweeps — see writeInCollection in Runtime.sk.
class GCMapper implements Mapper<string, number, string, number> {
  mapEntry(key: string, values: Values<number>): Iterable<[string, number]> {
    return Array([key, values.getUnique()]);
  }
}

class GCResource implements Resource<Input_SN> {
  instantiate(cs: Input_SN): EagerCollection<string, number> {
    return cs.input.map(GCMapper);
  }
}

const gcService = {
  inputs: { input: new InputDefinition<string, number>() },
  resources: { gcResource: GCResource },
  createGraph: (ic: Input_SN) => ic,
  gcConfig: () => ({ ttlMillis: 0 }),
};

//// testExternalService

async function timeout(ms: number) {
  return new Promise((resolve) => setTimeout(resolve, ms));
}

class MockExternal implements ExternalService {
  public subscribed: string[] = [];
  public initialized: string[] = [];
  public unsubscribed: string[] = [];

  async subscribe(
    instance: string,
    resource: string,
    params: { v1: string; v2: string },
    callbacks: {
      update: (updates: Entry<Json, Json>[], isInit: boolean) => Promise<void>;
      error: (error: unknown) => void;
    },
  ): Promise<void> {
    if (params.v1 === "error") {
      throw new Error(params.v2);
    }
    this.subscribed.push(instance);
    if (resource == "mock") {
      await this.mock(params, callbacks.update);
      this.initialized.push(instance);
    }
  }

  unsubscribe(instance: string) {
    this.unsubscribed.push(instance);
  }

  shutdown() {
    return Promise.resolve();
  }

  private async mock(
    params: { v1: string; v2: string },
    cb: (updates: Entry<Json, Json>[], isInit: boolean) => Promise<void>,
  ) {
    await cb(
      [
        [0, [10 + Number(params.v1)]],
        [1, [20 + Number(params.v2)]],
      ],
      false,
    );
  }
}

class MockExternalCheck implements Mapper<number, number, number, number[]> {
  constructor(private readonly external: EagerCollection<number, number>) {}

  mapEntry(key: number, values: Values<number>): Iterable<[number, number[]]> {
    const result = this.external.getUnique(key, { ifNone: NaN });
    if (Number.isNaN(result)) return [[key, values.toArray()]];
    if (result == 5) throw new Error("Something goes wrong.");
    return [[key, [...values, result]]];
  }
}

class MockExternalResource implements Resource<Input_NN_NN> {
  instantiate(
    cs: Input_NN_NN,
    context: Context,
  ): EagerCollection<number, number[]> {
    const v1 = cs.input2.getUnique(0).toString();
    const v2 = cs.input2.getUnique(1).toString();
    const external = context.useExternalResource<number, number>({
      service: "external",
      identifier: "mock",
      params: { v1, v2 },
    });
    return cs.input1.map(MockExternalCheck, external);
  }
}

// As the MockExternal as state: force to renew on each test
function testExternalService() {
  return {
    inputs: {
      input1: new InputDefinition<number, number>(),
      input2: new InputDefinition<number, number>(),
    },
    resources: { external: MockExternalResource },
    externalServices: { external: new MockExternal() },
    createGraph: (ic: Input_NN_NN) => ic,
  };
}

//// testMapWithNamedException
class NamedError extends Error {
  constructor(message: string) {
    super(message);
    this.name = "CustomError";
  }
}
class MapWithNamedException implements Mapper<string, number, string, number> {
  mapEntry(_key: string, _values: Values<number>): Iterable<[string, number]> {
    throw new NamedError("Something goes wrong.");
  }
}
class MapWithNamedExceptionResource implements Resource<Input_SN> {
  instantiate(collections: Input_SN): EagerCollection<string, number> {
    return collections.input.map(MapWithNamedException);
  }
}
const mapWithNamedExceptionService = {
  inputs: { input: new InputDefinition<string, number>() },
  resources: { mapWithNamedException: MapWithNamedExceptionResource },
  createGraph: (ic: Input_SN) => ic,
};

//// initServiceWithExternalService

type Col_N_NA = {
  readonly c: EagerCollection<number, number[]>;
};

class CResource implements Resource<Col_N_NA> {
  instantiate(cs: Col_N_NA): EagerCollection<number, number[]> {
    return cs.c;
  }
}

const initServiceWithExternalService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { display: CResource },
  externalServices: { external: new MockExternal() },
  createGraph: (is: Input_NN, context: Context): Col_N_NA => {
    const external = context.useExternalResource<number, number>({
      service: "external",
      identifier: "mock",
      params: { v1: 5, v2: 10 },
    });
    return {
      c: is.input.map(MockExternalCheck, external),
    };
  },
};

//// testMultipleResources

type Input1_SN = { readonly input1: EagerCollection<string, number> };

class Resource1 implements Resource<Input1_SN> {
  instantiate(collections: Input1_SN): EagerCollection<string, number> {
    return collections.input1;
  }
}

type Input2_SN = { readonly input2: EagerCollection<string, number> };

class Resource2 implements Resource<Input2_SN> {
  instantiate(collections: Input2_SN): EagerCollection<string, number> {
    return collections.input2;
  }
}

const multipleResourcesService: SkipService<
  {
    readonly input1: InputDefinition<string, number>;
    readonly input2: InputDefinition<string, number>;
  },
  Input_SN_SN
> = {
  inputs: {
    input1: new InputDefinition<string, number>(),
    input2: new InputDefinition<string, number>(),
  },
  resources: { resource1: Resource1, resource2: Resource2 },
  createGraph: (ic) => ic,
};

//// testPostgres

type PostgresRow = {
  id: number;
  x: number;
  flag: boolean;
  createdAt: string;
  updatedAt: string;
};

const isoDateFmt = /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z$/;

class PostgresRowExtract
  implements Mapper<number, PostgresRow, number, number>
{
  mapEntry(key: number, rows: Values<PostgresRow>): Iterable<[number, number]> {
    return rows.toArray().map((row) => {
      if (!isoDateFmt.test(row.createdAt))
        throw new Error(
          "Malformed timestamp string from postgres: " + row.createdAt,
        );
      if (!isoDateFmt.test(row.updatedAt))
        throw new Error(
          "Malformed timestamptz string from postgres: " + row.updatedAt,
        );
      return [key, row.x];
    });
  }
}

// Regression check for #1150: Postgres BOOLEAN columns must arrive in mappers
// as native JS booleans (true/false), not integers (0/1).
class PostgresBoolCheck
  implements Mapper<number, PostgresRow, number, boolean>
{
  mapEntry(
    key: number,
    rows: Values<PostgresRow>,
  ): Iterable<[number, boolean]> {
    return rows.toArray().map((row) => {
      const flag: unknown = row.flag;
      if (typeof flag !== "boolean")
        throw new Error(
          `Expected boolean for Postgres BOOLEAN column, got ${typeof flag} (${String(flag)})`,
        );
      if ((flag as unknown) !== true && (flag as unknown) !== false)
        throw new Error(`Unexpected non-strict boolean value: ${String(flag)}`);
      return [key, flag];
    });
  }
}

function makePostgresResources(table1: string, table2: string) {
  class PostgresBoolResource implements Resource<Input_NN> {
    instantiate(
      _collections: Input_NN,
      context: Context,
    ): EagerCollection<number, boolean> {
      return context
        .useExternalResource<number, PostgresRow>({
          service: "postgres",
          identifier: table1,
          params: { key: { col: "id", type: "INTEGER" } },
        })
        .map(PostgresBoolCheck);
    }
  }

  class PostgresResource implements Resource<Input_NN> {
    instantiate(
      collections: Input_NN,
      context: Context,
    ): EagerCollection<number, number> {
      const pg_data: EagerCollection<number, number> = context
        .useExternalResource<number, PostgresRow>({
          service: "postgres",
          identifier: table1,
          params: { key: { col: "id", type: "INTEGER" } },
        })
        .map(PostgresRowExtract);
      const pg_data2: EagerCollection<number, number> = context
        .useExternalResource<number, PostgresRow>({
          service: "postgres",
          identifier: table2,
          params: { key: { col: "id", type: "INTEGER" } },
        })
        .map(PostgresRowExtract);
      return collections.input
        .map(PointwiseSum, pg_data)
        .map(PointwiseSum, pg_data2);
    }
  }

  class PostgresResourceWithException implements Resource<Input_NN> {
    instantiate(
      _collections: Input_NN,
      context: Context,
    ): EagerCollection<number, number> {
      const pg_data: EagerCollection<number, number> = context
        .useExternalResource<number, PostgresRow>({
          service: "postgres",
          identifier: table1,
          params: { key: { col: "id", type: "INTEGER" } },
        })
        .map(PostgresRowExtract);
      return pg_data.map(NMapWithException);
    }
  }

  class StreamingPostgresResource implements Resource<Input_NN> {
    instantiate(
      _collections: Input_NN,
      context: Context,
    ): EagerCollection<number, number> {
      return context
        .useExternalResource<number, PostgresRow>({
          service: "postgres",
          identifier: table1,
          params: {
            key: { col: "id", type: "INTEGER" },
            syncHistoricData: false,
          },
        })
        .map(PostgresRowExtract);
    }
  }

  return {
    PostgresBoolResource,
    PostgresResource,
    PostgresResourceWithException,
    StreamingPostgresResource,
  };
}

class PointwiseSum implements Mapper<number, number, number, number> {
  constructor(private other: EagerCollection<number, number>) {}

  mapEntry(k: number, vs: Values<number>): Iterable<[number, number]> {
    return vs
      .toArray()
      .map((v) => [k, this.other.getArray(k).reduce((x, y) => x + y, v)]);
  }
}

class InputResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const pg_config = {
  host: "localhost",
  port: 5432,
  database: "postgres",
  user: "postgres",
  password: "secret",
};

const pgSetupTables = new Set<string>();

async function trySetupDB(
  service: PostgresExternalService,
  table1: string,
  table2: string,
  retries: number = 3,
): Promise<boolean> {
  if (retries <= 0) {
    return false;
  }
  if (!service.isConnected()) {
    await timeout(50);
    return await trySetupDB(service, table1, table2, retries - 1);
  }
  if (!pgSetupTables.has(table1)) {
    const setupClient = new pg.Client(pg_config);
    await setupClient.connect();
    try {
      await setupClient.query(`
DROP TABLE IF EXISTS ${table1};
CREATE TABLE ${table1} (id INTEGER PRIMARY KEY, x INTEGER, flag BOOLEAN NOT NULL DEFAULT false, "createdAt" TIMESTAMP DEFAULT CURRENT_TIMESTAMP, "updatedAt" TIMESTAMPTZ DEFAULT CURRENT_TIMESTAMP);
INSERT INTO ${table1} (id, x, flag) VALUES (1, 1, true), (2, 2, false), (3, 3, true);
DROP TABLE IF EXISTS ${table2};
CREATE TABLE ${table2} (id INTEGER, x INTEGER, flag BOOLEAN NOT NULL DEFAULT false, "createdAt" TIMESTAMP DEFAULT CURRENT_TIMESTAMP, "updatedAt" TIMESTAMPTZ DEFAULT CURRENT_TIMESTAMP);
INSERT INTO ${table2} (id, x, flag) VALUES (1, 100, true), (2, 100, false), (2, 100, true), (3, 100, false), (3, 100, true), (3, 100, false);`);
      pgSetupTables.add(table1);
    } finally {
      await setupClient.end();
    }
  }

  return true;
}

class ParseAndMultiply implements Mapper<string, string, string, number> {
  constructor(private other: EagerCollection<number, number>) {}

  mapEntry(key: string, values: Values<string>): Iterable<[string, number]> {
    const val = Number(values.getUnique());
    const otherVal = this.other.getUnique(val);
    return [[key, val * otherVal]];
  }
}

const kafka_config = {
  clientId: "skip-kafka-test",
  brokers: [{ host: "localhost", port: 9092 }],
  retry: { multiplier: 1.5 },
  logLevel: kafkaLogLevel.NOTHING,
};
function kafkaService(topic: string, suffix: string) {
  class KafkaResource implements Resource<Input_NN> {
    instantiate(
      collections: Input_NN,
      context: Context,
    ): EagerCollection<string, number> {
      return context
        .useExternalResource<string, string>({
          service: "kafka",
          identifier: topic,
          params: {},
        })
        .map(ParseAndMultiply, collections.input);
    }
  }
  const kafka = new KafkaExternalService({
    ...kafka_config,
    clientId: `skip-kafka-test-${suffix}`,
  });
  return {
    inputs: {
      input: new InputDefinition<number, number>([
        [1, [10]],
        [2, [20]],
        [3, [30]],
        [4, [40]],
        [5, [50]],
      ]),
    },
    resources: { resource: KafkaResource },
    externalServices: { kafka },
    createGraph: (ic: Input_NN) => ic,
  };
}

// Wrap service instantiation in a function so that the WASM and Native tests get ahold
// of separate DB clients and manage their lifecycle properly; normally you'd just
// construct a service object like the other tests in this file.
const postgresService = async (
  inresource: boolean,
  table1: string,
  table2: string,
) => {
  const postgres = new PostgresExternalService(pg_config);
  try {
    await withAlternateConsoleError(
      () => {},
      async () => {
        if (!(await trySetupDB(postgres, table1, table2))) {
          throw new Error("Failed to set up test Postgres DB");
        }
      },
    );
  } catch (e) {
    await postgres.shutdown();
    throw e;
  }

  const {
    PostgresBoolResource,
    PostgresResource,
    PostgresResourceWithException,
    StreamingPostgresResource,
  } = makePostgresResources(table1, table2);

  return {
    inputs: {
      input: new InputDefinition<number, number>([
        [1, [10]],
        [2, [20]],
        [3, [30]],
      ]),
    },
    resources: {
      resource: inresource ? PostgresResource : InputResource,
      boolResource: PostgresBoolResource,
      resourceWithException: PostgresResourceWithException,
      streamingResource: StreamingPostgresResource,
    },
    externalServices: { postgres },
    createGraph: (inputs: Input_NN, context: Context): Input_NN => {
      if (inresource) return inputs;
      const pg_data: EagerCollection<number, number> = context
        .useExternalResource<number, PostgresRow>({
          service: "postgres",
          identifier: table1,
          params: { key: { col: "id", type: "INTEGER" } },
        })
        .map(PostgresRowExtract);
      const pg_data2: EagerCollection<number, number> = context
        .useExternalResource<number, PostgresRow>({
          service: "postgres",
          identifier: table2,
          params: { key: { col: "id", type: "INTEGER" } },
        })
        .map(PostgresRowExtract);
      return {
        input: inputs.input
          .map(PointwiseSum, pg_data)
          .map(PointwiseSum, pg_data2),
      };
    },
  };
};

//// testLazyWithUseExternalService

class TestLazyWithUseExternalService implements LazyCompute<number, number> {
  compute(
    _selfHdl: LazyCollection<number, number>,
    key: number,
    context: Context,
  ): Iterable<number> {
    context.useExternalResource({
      service: "external",
      identifier: "mock",
      params: { v1: "param1", v2: "param1" },
    });
    return [key];
  }
}

class LazyWithUseExternalServiceResource implements Resource<Input_NN> {
  instantiate(cs: Input_NN, context: Context): EagerCollection<number, number> {
    const lazy = context.createLazyCollection(TestLazyWithUseExternalService);
    return cs.input.map(MapLazy, lazy);
  }
}

function lazyWithUseExternalServiceService() {
  return {
    inputs: { input: new InputDefinition<number, number>() },
    resources: { lazy: LazyWithUseExternalServiceResource },
    externalServices: { external: new MockExternal() },
    createGraph: (ic: Input_NN) => ic,
  };
}

//// testGetUniqueErrors

class LookupOtherMapper implements Mapper<string, string, string, number> {
  constructor(private readonly other: EagerCollection<string, number>) {}

  mapEntry(key: string, values: Values<string>): Iterable<[string, number]> {
    const target = values.getUnique();
    return [[key, this.other.getUnique(target)]];
  }
}

type Input_SS_SN = {
  readonly queries: EagerCollection<string, string>;
  readonly targets: EagerCollection<string, number>;
};

class LookupOtherResource implements Resource<Input_SS_SN> {
  instantiate(cs: Input_SS_SN): EagerCollection<string, number> {
    return cs.queries.map(LookupOtherMapper, cs.targets);
  }
}

const getUniqueErrorService = {
  inputs: {
    queries: new InputDefinition<string, string>(),
    targets: new InputDefinition<string, number>(),
  },
  resources: { lookup: LookupOtherResource },
  createGraph: (ic: Input_SS_SN) => ic,
};

//// testMapWithException

class MapWithException implements Mapper<string, number, string, number> {
  mapEntry(_key: string, _values: Values<number>): Iterable<[string, number]> {
    throw new Error("Something goes wrong.");
  }
}

class MapWithExceptionResource implements Resource<Input_SN> {
  instantiate(collections: Input_SN): EagerCollection<string, number> {
    return collections.input.map(MapWithException);
  }
}

const mapWithExceptionService = {
  inputs: { input: new InputDefinition<string, number>() },
  resources: { mapWithException: MapWithExceptionResource },
  createGraph: (ic: Input_SN) => ic,
};

//// testMapWithExceptionOnExternal

class NMapWithException implements Mapper<number, number, number, number> {
  mapEntry(k: number, values: Values<number>): Iterable<[number, number]> {
    for (const v of values) {
      if (v == 42) throw new Error("Something goes wrong.");
    }
    return values.toArray().map((v) => [k, v]);
  }
}

class MapWithExceptionOnExternalResource implements Resource<Input_SN> {
  instantiate(
    _cs: Input_SN,
    context: Context,
  ): EagerCollection<number, number> {
    const external = context.useExternalResource<number, number>({
      service: "external",
      identifier: "mock",
      params: { v1: 32, v2: 20 },
    });
    return external.map(NMapWithException);
  }
}

function mapWithExceptionOnExternalService() {
  return {
    inputs: { input: new InputDefinition<string, number>() },
    resources: { mapWithException: MapWithExceptionOnExternalResource },
    externalServices: { external: new MockExternal() },
    createGraph: (ic: Input_SN) => ic,
  };
}

// testInitServiceWithExternalServiceFailure

class NNResource implements Resource<Input_NN> {
  instantiate(cs: Input_NN): EagerCollection<number, number> {
    return cs.input;
  }
}

function initServiceWithExternalServiceFailure() {
  return {
    inputs: {},
    resources: { display: NNResource },
    externalServices: { external: new MockExternal() },
    createGraph: (_is: NamedEagerCollections, context: Context): Input_NN => {
      const external = context
        .useExternalResource<number, number>({
          service: "external",
          identifier: "mock",
          params: { v1: 32, v2: 20 },
        })
        .map(NMapWithException);
      return {
        input: external,
      };
    },
  };
}

function initServiceWithFaillingExternalService() {
  return {
    inputs: {},
    resources: { display: NNResource },
    externalServices: { external: new MockExternal() },
    createGraph: (_is: NamedEagerCollections, context: Context): Input_NN => {
      const external = context
        .useExternalResource<number, number>({
          service: "external",
          identifier: "mock",
          params: { v1: "error", v2: "Something goes wrong." },
        })
        .map(SquareValues);
      return {
        input: external,
      };
    },
  };
}

// testResourceNotifications

const resourceNotificationsService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { resource: NNResource },
  createGraph: (ic: Input_NN) => ic,
};

// testResourceRecomputeNotifications
class Filter implements Mapper<number, number, number, number> {
  constructor(private readonly values: readonly number[]) {}

  mapEntry(id: number, values: Values<number>): Iterable<[number, number]> {
    return values
      .toArray()
      .flatMap((v) => (this.values.includes(v) ? [[id, v]] : []));
  }
}

class ValuesResource implements Resource<Input_NN_NN> {
  private readonly id: number;

  constructor(params: Json) {
    if (typeof params != "number")
      throw new Error("Missing required number parameter 'id'");
    this.id = params;
  }

  instantiate(inputs: Input_NN_NN): EagerCollection<number, number> {
    const ids = inputs.input1.getArray(this.id);
    return inputs.input2.map(Filter, ids);
  }
}

const resourceRecomputeNotificationsService = {
  inputs: {
    input1: new InputDefinition<number, number>([[1, [1, 2]]]),
    input2: new InputDefinition<number, number>([[1, [1]]]),
  },
  resources: { resource: ValuesResource },
  createGraph: (ic: Input_NN_NN) => ic,
};

class NoChanges implements ChangeManager {
  needInputReload(_name: string): boolean {
    return false;
  }

  needResourceReload(_name: string): LoadStatus {
    return LoadStatus.Same;
  }

  needExternalServiceReload(_name: string, _resource: string): boolean {
    return false;
  }

  needMapperReload(_name: string): boolean {
    return false;
  }

  needReducerReload(_name: string): boolean {
    return false;
  }

  needLazyComputeReload(_name: string): boolean {
    return false;
  }
}

type Changed = {
  inputs?: Set<string>;
  resources?: Map<string, LoadStatus>;
  mappers?: Set<string>;
  reducers?: Set<string>;
  lazyComputes?: Set<string>;
  externalService?: Set<string>;
};

class WithChanges implements ChangeManager {
  constructor(private readonly changes: Changed) {}

  needInputReload(name: string): boolean {
    return this.changes.inputs?.has(name) ?? false;
  }

  needResourceReload(name: string): LoadStatus {
    return this.changes.resources?.get(name) ?? LoadStatus.Same;
  }

  needExternalServiceReload(name: string, resource: string): boolean {
    const needReload = this.changes.externalService?.has(name);
    if (needReload !== undefined) return needReload;
    return this.changes.externalService?.has(`${name}/${resource}`) ?? false;
  }

  needMapperReload(name: string): boolean {
    return this.changes.mappers?.has(name) ?? false;
  }

  needReducerReload(name: string): boolean {
    return this.changes.reducers?.has(name) ?? false;
  }

  needLazyComputeReload(name: string): boolean {
    return this.changes.lazyComputes?.has(name) ?? false;
  }
}

export function initTests(
  category: string,
  initService: <
    InputDefs extends AllInputDefs<InputDefs>,
    ResourceInputs extends AllSharedCollections<ResourceInputs>,
  >(
    service: SkipService<InputDefs, ResourceInputs>,
  ) => Promise<ServiceInstance>,
) {
  const it = (
    title: string,
    fn?: (t: TestContext) => Promise<void> | void,
  ): void => {
    if (fn === undefined) {
      void mit.todo(`${title}[${category}]`);
    } else {
      void mit(`${title}[${category}]`, { timeout: 30000 }, fn);
    }
  };

  it("testLegacyInitialDataServiceRejected", async () => {
    const legacyService = {
      initialData: { input: [] },
      resources: {},
      createGraph: (inputCollections: NamedEagerCollections) =>
        inputCollections,
    } as unknown as AnySkipService;
    try {
      const service = await initService(legacyService);
      await service.close();
      throw new Error("Error was not thrown");
    } catch (e: unknown) {
      expect(e).toBeA(Error);
      expect((e as Error).message).toMatchRegex(
        new RegExp(/`SkipService.initialData` has been replaced by `inputs`/),
      );
    }
  });

  it("testNonInputDefinitionInputRejected", async () => {
    const invalidService: AnySkipService = {
      // `AbstractInputDefinition` is nominal, so a forged input definition
      // needs a cast (as untyped JavaScript callers could produce); the
      // runtime must still reject it since it carries no initial data.
      inputs: { input: {} as unknown as AbstractInputDefinition },
      resources: {},
      createGraph: (inputCollections: NamedEagerCollections) =>
        inputCollections,
    };
    try {
      const service = await initService(invalidService);
      await service.close();
      throw new Error("Error was not thrown");
    } catch (e: unknown) {
      expect(e).toBeA(Error);
      expect((e as Error).message).toMatchRegex(
        new RegExp(/Input definition 'input' must be an `InputDefinition`/),
      );
    }
  });

  it("testForeignCollectionRejected", async () => {
    // `AbstractEagerCollection` is nominal, so a forged collection needs a
    // cast (as untyped JavaScript callers could produce); only collections
    // created by the runtime can be merged into the computation graph.
    const forged = {} as unknown as EagerCollection<Json, Json>;
    const forgingService = {
      inputs: { input: new InputDefinition<Json, Json>() },
      resources: {},
      createGraph: (inputCollections: {
        readonly input: EagerCollection<Json, Json>;
      }) => ({
        output: inputCollections.input.merge(forged),
      }),
    };
    try {
      const service = await initService(forgingService);
      await service.close();
      throw new Error("Error was not thrown");
    } catch (e: unknown) {
      expect(e).toBeA(Error);
      expect((e as Error).message).toMatchRegex(
        new RegExp(/Expected an eager collection created by the Skip runtime/),
      );
    }
  });

  it("testMap1", async () => {
    const service = await initService(map1Service);
    try {
      await service.update("input", [["1", [10]]]);
      expect(await service.getArray("map1", "1")).toEqual([12]);
    } finally {
      await service.close();
    }
  });

  it("testMap2", async () => {
    const service = await initService(map2Service);
    try {
      const resource = "map2";
      await service.update("input1", [["1", [10]]]);
      await service.update("input2", [["1", [20]]]);
      expect(await service.getArray(resource, "1")).toEqual([30]);
      await service.update("input1", [["2", [3]]]);
      await service.update("input2", [["2", [7]]]);
      expect(await service.getAll(resource)).toEqual([
        ["1", [30]],
        ["2", [10]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testUpdateFailure", async () => {
    const service = await initService(map1Service);
    try {
      const resource = "map1";
      try {
        await service.update("input1", [["1", [10]]]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(SkipUnknownCollectionError);
        expect((e as Error).message).toEqual("Unknown input 'input1'");
      }
      expect(await service.getAll(resource)).toEqual([]);
    } finally {
      await service.close();
    }
  });

  it("testUpdateAll1", async () => {
    const service = await initService(map2Service);
    try {
      const resource = "map2";
      const constantResourceId1 = "unsafe.identifier.1";
      await service.instantiateResource(constantResourceId1, resource, {});
      const notifier = new Notifier(service, constantResourceId1);
      notifier.checkInit([]);
      await service.updateAll({
        input1: [["1", [10]]],
        input2: [["1", [20]]],
      });
      const values1: Entry<string, number>[] = [["1", [30]]];
      notifier.checkUpdate(values1);
      expect(await service.getAll(resource)).toEqual(values1);
      await service.updateAll({
        input1: [["2", [3]]],
        input2: [["2", [7]]],
      });
      const values2: Entry<string, number>[] = [["2", [10]]];
      notifier.checkUpdate(values2);
      expect(await service.getArray(resource, "2")).toEqual([10]);
      notifier.close();
    } finally {
      await service.close();
    }
  });

  it("testUpdateAllFailure", async () => {
    const service = await initService(map2Service);
    try {
      const resource = "map2";
      try {
        await service.updateAll({
          input1: [["1", [10]]],
          input2: [["1", [20]]],
          input3: [["1", [30]]],
        });
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(SkipUnknownCollectionError);
        expect((e as Error).message).toEqual("Unknown input 'input3'");
      }
      expect(await service.getAll(resource)).toEqual([]);
    } finally {
      await service.close();
    }
  });

  it("testMap3", async () => {
    const service = await initService(map3Service);
    try {
      const resource = "map3";
      await service.update("input1", [["1", [1, 2, 3]]]);
      await service.update("input2", [["1", [10]]]);
      expect(await service.getArray(resource, "1")).toEqual([36]);
      await service.update("input1", [["2", [3]]]);
      await service.update("input2", [["2", [7]]]);
      expect(await service.getAll(resource)).toEqual([
        ["1", [36]],
        ["2", [10]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testUpdateAll2", async () => {
    const service = await initService(map3Service);
    try {
      const resource = "map3";
      await service.updateAll({
        input1: [["1", [1, 2, 3]]],
        input2: [["1", [10]]],
      });
      expect(await service.getArray(resource, "1")).toEqual([36]);
      await service.updateAll({
        input1: [["2", [3]]],
        input2: [["2", [7]]],
      });
      expect(await service.getAll(resource)).toEqual([
        ["1", [36]],
        ["2", [10]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("valueMapper", async () => {
    const service = await initService(oneToOneMapperService);
    try {
      const resource = "valueMapper";
      await service.update("input", [
        [1, [1]],
        [2, [2]],
        [5, [5]],
        [10, [10]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [1, [2]],
        [2, [6]],
        [5, [30]],
        [10, [110]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testSize", async () => {
    const service = await initService(sizeService);
    try {
      const resource = "size";
      await service.update("input1", [
        [1, [0]],
        [2, [2]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [1, [0]],
        [2, [2]],
      ]);
      await service.update("input2", [
        [1, [10]],
        [2, [5]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [1, [2]],
        [2, [4]],
      ]);
      await service.update("input2", [[1, []]]);
      expect(await service.getAll(resource)).toEqual([
        [1, [1]],
        [2, [3]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testSlicedMap1", async () => {
    const service = await initService(slicedMap1Service);
    try {
      const resource = "slice";
      // Inserts [[0, 0], ..., [30, 30]
      const values = Array.from(
        { length: 31 },
        (_, i): Entry<number, number> => {
          return [i, [i]];
        },
      );
      await service.update("input", values);
      expect(await service.getAll(resource)).toEqual([
        [1, [1]],
        [3, [9]],
        [4, [16]],
        [7, [49]],
        [8, [64]],
        [9, [81]],
        [20, [400]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testLazy", async () => {
    const service = await initService(lazyService);
    try {
      const resource = "lazy";
      await service.update("input", [
        [0, [10]],
        [1, [20]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [2]],
      ]);
      await service.update("input", [[2, [4]]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [2]],
        [2, [2]],
      ]);
      await service.update("input", [[2, []]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [2]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testSharedLazy", async () => {
    const service = await initService(sharedLazyService);
    try {
      const resource = "lazy";
      await service.update("input", [
        [0, [10]],
        [1, [20]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [2]],
      ]);
      await service.update("input", [[2, [4]]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [2]],
        [2, [2]],
      ]);
      await service.update("input", [[2, []]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [2]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testMapReduce", async () => {
    const service = await initService(mapReduceService);
    try {
      const resource = "mapReduce";
      await service.update("input", [
        [0, [1]],
        [1, [1]],
        [2, [1]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [1]],
      ]);
      await service.update("input", [[3, [2]]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [3]],
      ]);
      await service.update("input", [
        [0, [2]],
        [1, [2]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [3]],
        [1, [4]],
      ]);

      await service.update("input", [[3, []]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [3]],
        [1, [2]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testUserMapReduce", async () => {
    const service = await initService(userMapReduceService);
    try {
      const resource = "userMapReduce";
      await service.update("input", [
        [0, [1]],
        [1, [1]],
        [2, [1]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [1]],
      ]);
      await service.update("input", [[3, [2]]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [2]],
        [1, [3]],
      ]);
      await service.update("input", [
        [0, [2]],
        [1, [2]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [3]],
        [1, [4]],
      ]);

      await service.update("input", [[3, []]]);
      expect(await service.getAll(resource)).toEqual([
        [0, [3]],
        [1, [2]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testCount", async () => {
    const service = await initService(countService);
    try {
      const resource = "count";
      await service.update("input", [
        [0, []],
        [1, [1]],
        [2, [1, 2]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [1, [1]],
        [2, [2]],
      ]);
      await service.update("input", [[3, [1, 2, 3]]]);
      expect(await service.getAll(resource)).toEqual([
        [1, [1]],
        [2, [2]],
        [3, [3]],
      ]);
      await service.update("input", [
        [0, [5]],
        [1, [5, 6]],
        [3, []],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [1]],
        [1, [2]],
        [2, [2]],
        [3, [0]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testMerge1", async () => {
    const service = await initService(merge1Service);
    try {
      const resource = "merge1";
      await service.update("input1", [[1, [10]]]);
      await service.update("input2", [[1, [20]]]);
      expect(sorted(await service.getAll(resource))).toEqual([[1, [10, 20]]]);
      await service.update("input1", [[2, [3]]]);
      await service.update("input2", [[2, [7]]]);
      expect(sorted(await service.getAll(resource))).toEqual([
        [1, [10, 20]],
        [2, [3, 7]],
      ]);
      await service.update("input1", [[1, []]]);
      expect(sorted(await service.getAll(resource))).toEqual([
        [1, [20]],
        [2, [3, 7]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testMergeReduce", async () => {
    const service = await initService(mergeReduceService);
    try {
      const resource = "mergeReduce";
      await service.update("input1", [[1, [10]]]);
      await service.update("input2", [[1, [20]]]);
      expect(await service.getAll(resource)).toEqual([[1, [30]]]);
      await service.update("input1", [[2, [3]]]);
      await service.update("input2", [[2, [7]]]);
      expect(await service.getAll(resource)).toEqual([
        [1, [30]],
        [2, [10]],
      ]);
      await service.update("input1", [[1, []]]);
      expect(await service.getAll(resource)).toEqual([
        [1, [20]],
        [2, [10]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testMergeMapReduce", async () => {
    const service = await initService(mergeReduceService);
    try {
      const resource = "mergeMapReduce";
      await service.update("input1", [[1, [10]]]);
      await service.update("input2", [[1, [20]]]);
      expect(await service.getAll(resource)).toEqual([[1, [40]]]);
      await service.update("input1", [[2, [3]]]);
      await service.update("input2", [[2, [7]]]);
      expect(await service.getAll(resource)).toEqual([
        [1, [40]],
        [2, [20]],
      ]);
      await service.update("input1", [[1, []]]);
      expect(await service.getAll(resource)).toEqual([
        [1, [25]],
        [2, [20]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testJSONParams", async () => {
    const service = await initService(jsonParamsService);
    try {
      const resource = "jsonParams";
      const plus15_params = { x: 1, y: { a: 2, bs: [3, 4, 5] } };
      const plus42_params = {
        x: 7,
        y: { a: 7, bs: [14, 14], extra_garbage: "not used by resource" },
      };
      await service.update("input", [[1, [1]]]);
      expect(
        await service.getAll(resource, { offsets: plus15_params }),
      ).toEqual([[1, [16]]]);
      expect(
        await service.getAll(resource, { offsets: plus42_params }),
      ).toEqual([[1, [43]]]);
      await service.update("input", [[2, [2]]]);
      expect(
        await service.getAll(resource, { offsets: plus15_params }),
      ).toEqual([
        [1, [16]],
        [2, [17]],
      ]);
      expect(
        await service.getAll(resource, { offsets: plus42_params }),
      ).toEqual([
        [1, [43]],
        [2, [44]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testJSONExtract", async () => {
    const service = await initService(jsonExtractService);
    try {
      const resource = "jsonExtract";
      await service.update("input", [
        [
          0,
          [
            {
              value: { x: [1, 2, 3], "y[0]": [4, 5, 6, null] },
              pattern: '{x[]: var1, ?"y[0]": var2}',
            },
          ],
        ],
        [
          1,
          [
            {
              value: { x: [1, 2, 3], y: [4, 5, 6, null] },
              pattern: "{x[]: var1, ?y[0]: var2}",
            },
          ],
        ],
        [
          2,
          [
            {
              value: { x: 1, y: 2 },
              pattern: "{%: var, x:var<int>}",
            },
          ],
        ],
      ]);
      //
      expect(await service.getAll(resource)).toEqual([
        [
          0,
          [
            [
              [{ var2: [4, 5, 6, null] }, { var1: 1 }],
              [{ var2: [4, 5, 6, null] }, { var1: 2 }],
              [{ var2: [4, 5, 6, null] }, { var1: 3 }],
            ],
          ],
        ],
        [
          1,
          [
            [
              [{ var2: 4 }, { var1: 1 }],
              [{ var2: 4 }, { var1: 2 }],
              [{ var2: 4 }, { var1: 3 }],
            ],
          ],
        ],
        [2, [[[{ var: 1 }, { var: 2 }]]]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testBooleanRoundtrip", async () => {
    const service = await initService(booleanRoundtripService);
    const resource = "booleanKey";
    // Store entries with boolean keys
    await service.update("input", [
      [false, ["value-for-false"]],
      [true, ["value-for-true"]],
    ]);
    const entries = await service.getAll(resource);
    // Verify we get exactly 2 entries
    expect(entries.length).toEqual(2);
    // Verify that keys are actual booleans, not numbers (0/1)
    for (const [key, values] of entries) {
      expect(typeof key).toEqual("boolean");
      expect(key === false || key === true).toEqual(true);
      // Verify the values are correct
      if (key === false) {
        expect(values).toEqual(["value-for-false"]);
      } else {
        expect(values).toEqual(["value-for-true"]);
      }
    }
    await service.close();
  });

  it("testBooleanValueInObjectRoundtrip", async () => {
    const service = await initService(boolObjService);
    try {
      await service.update("input", [
        ["a", [1]],
        ["b", [-1]],
      ]);
      // getAll (REST-style read) path
      const entries = await service.getAll("boolObj");
      expect(entries.length).toEqual(2);
      for (const [, values] of entries) {
        for (const v of values as BoolObj[]) {
          expect(typeof v.flag).toEqual("boolean");
        }
      }
      // subscription/notify (SSE) path
      const instanceId = "boolObj.1";
      await service.instantiateResource(instanceId, "boolObj", {});
      const notifier = new Notifier(service, instanceId);
      await notifier.waitNotification(
        (updates) => updates.length > 0,
        1000,
        false,
      );
      notifier.check((updates) => {
        for (const update of updates) {
          for (const [, values] of update.values as [Json, Json[]][]) {
            for (const v of values as BoolObj[]) {
              expect(typeof v.flag).toEqual("boolean");
            }
          }
        }
      });
      notifier.close();
      service.closeResourceInstance(instanceId);
    } finally {
      await service.close();
    }
  });

  it("testBooleanSpreadRoundtrip", async () => {
    const service = await initService(boolSpreadService);
    try {
      await service.update("input", [
        ["a", [{ flag: true, n: 1 }]],
        ["b", [{ flag: false, n: -1 }]],
      ]);
      const entries = await service.getAll("boolSpread");
      expect(entries.length).toEqual(2);
      for (const [, values] of entries) {
        for (const v of values as BoolObj[]) {
          expect(typeof v.flag).toEqual("boolean");
        }
      }
      const instanceId = "boolSpread.1";
      await service.instantiateResource(instanceId, "boolSpread", {});
      const notifier = new Notifier(service, instanceId);
      await notifier.waitNotification(
        (updates) => updates.length > 0,
        1000,
        false,
      );
      notifier.check((updates) => {
        for (const update of updates) {
          for (const [, values] of update.values as [Json, Json[]][]) {
            for (const v of values as BoolObj[]) {
              expect(typeof v.flag).toEqual("boolean");
            }
          }
        }
      });
      notifier.close();
      service.closeResourceInstance(instanceId);
    } finally {
      await service.close();
    }
  });

  it("testExternal", async () => {
    const serviceDef = testExternalService();
    const mockExternal = serviceDef.externalServices.external;
    const resource = "external";
    const service = await initService(serviceDef);
    try {
      await service.update("input1", [
        [0, [10]],
        [1, [20]],
      ]);
      await service.update("input2", [
        [0, [5]],
        [1, [10]],
      ]);
      const constantResourceId1 = "unsafe.identifier.1";
      await service.instantiateResource(constantResourceId1, resource, {});
      const updates: CollectionUpdate<Json, Json>[] = [];
      const sid = service.subscribe(constantResourceId1, {
        subscribed: () => {},
        notify: (update) => {
          updates.push(update);
        },
        close: () => {},
      });
      const constantResourceId2 = "unsafe.identifier.2";
      await service.instantiateResource(constantResourceId2, resource, {});
      try {
        expect(mockExternal.subscribed.length).toEqual(1);
        expect(mockExternal.initialized).toEqual(mockExternal.subscribed);
        expect(await service.getAll(resource)).toEqual([
          [0, [[10, 15]]],
          [1, [[20, 30]]],
        ]);
        await service.update("input2", [
          [0, [6]],
          [1, [11]],
        ]);
        expect(mockExternal.initialized).toEqual(mockExternal.subscribed);
        expect(await service.getAll(resource)).toEqual([
          [0, [[10, 16]]],
          [1, [[20, 31]]],
        ]);
        expect(updates.map((update) => update.values)).toEqual([
          [
            [0, [[10, 15]]],
            [1, [[20, 30]]],
          ],
          [
            [0, [[10, 16]]],
            [1, [[20, 31]]],
          ],
        ]);
        const subscribed = [...mockExternal.subscribed];
        const unsubscribed = [...mockExternal.unsubscribed];
        try {
          await service.update("input2", [
            [0, [-5]],
            [1, [0]],
          ]);
          throw new Error("Error was not thrown");
        } catch (e: unknown) {
          expect(e).toBeA(Error);
          expect((e as Error).message).toMatchRegex(
            new RegExp(/^(?:Error: )?Something goes wrong.$/),
          );
        }
        const set = new Set(subscribed);
        for (const s of mockExternal.subscribed) {
          if (!set.has(s)) unsubscribed.push(s);
        }
        expect(unsubscribed.sort()).toEqual(mockExternal.unsubscribed.sort());
      } finally {
        service.unsubscribe(sid);
        service.closeResourceInstance(constantResourceId1);
        service.closeResourceInstance(constantResourceId2);
      }
    } finally {
      await service.close();
      expect(mockExternal.unsubscribed.sort()).toEqual(
        mockExternal.subscribed.sort(),
      );
    }
  });

  it("testInitServiceWithExternalService", async () => {
    const resource = "display";
    const service = await initService(initServiceWithExternalService);
    try {
      await service.update("input", [
        [0, [10]],
        [1, [20]],
      ]);
      const constantResourceId = "unsafe.identifier";
      await service.instantiateResource(constantResourceId, resource, {});
      const updates: CollectionUpdate<Json, Json>[] = [];
      const sid = service.subscribe(constantResourceId, {
        subscribed: () => {},
        notify: (update) => {
          updates.push(update);
        },
        close: () => {},
      });
      try {
        expect(await service.getAll(resource)).toEqual([
          [0, [[10, 15]]],
          [1, [[20, 30]]],
        ]);
        await service.update("input", [
          [0, [20]],
          [1, [30]],
        ]);
        expect(await service.getAll(resource)).toEqual([
          [0, [[20, 15]]],
          [1, [[30, 30]]],
        ]);
        expect(updates.map((update) => update.values)).toEqual([
          [
            [0, [[10, 15]]],
            [1, [[20, 30]]],
          ],
          [
            [0, [[20, 15]]],
            [1, [[30, 30]]],
          ],
        ]);
      } finally {
        service.unsubscribe(sid);
        service.closeResourceInstance(constantResourceId);
      }
    } finally {
      await service.close();
    }
  });

  it("testMultipleResources", async () => {
    const service = await initService(multipleResourcesService);
    try {
      await service.update("input1", [["1", [10]]]);
      expect(await service.getArray("resource1", "1")).toEqual([10]);
      await service.update("input2", [["1", [20]]]);
      expect(await service.getArray("resource2", "1")).toEqual([20]);
      await service.update("input1", [["1", [30]]]);
      expect(await service.getArray("resource1", "1")).toEqual([30]);
      await service.update("input2", [["1", [40]]]);
      expect(await service.getArray("resource2", "1")).toEqual([40]);
    } finally {
      await service.close();
    }
  });

  const suffix = category.toLowerCase();
  const pgTable1 = `skip_test_${suffix}`;
  const pgTable2 = `skip_test2_${suffix}`;

  const testPostgres = async function (ctx: TestContext, inresource: boolean) {
    let service;
    const pgClient = new pg.Client(pg_config);
    try {
      service = await initService(
        await postgresService(inresource, pgTable1, pgTable2),
      );
      await pgClient.connect();
    } catch {
      if ("CIRCLECI" in process.env || "BUILDKITE" in process.env) {
        throw new Error("Failed to set up CI environment with Postgres.");
      }
      console.warn(
        "Skipping testPostgres since no local PostgreSQL instance found;",
      );
      console.warn("To test properly, run the following then retry:");
      console.warn("\tdocker pull postgres:latest");
      console.warn(
        "\tdocker run --name skip-postgres-container -e POSTGRES_USER=postgres -e POSTGRES_PASSWORD=secret -p 5432:5432 -d postgres",
      );
      if (service) await service.close();
      ctx.skip();
      return;
    }
    try {
      const resource = "resource";
      const instanceId = "unsafe.fixed.resource.ident.1";
      await service.update("input", [
        [1, [10]],
        [2, [20]],
        [3, [30]],
      ]);
      await service.instantiateResource(instanceId, resource, {});
      const notifier = new Notifier(service, instanceId);
      notifier.checkInit([
        [1, [111]],
        [2, [222]],
        [3, [333]],
      ]);
      await pgClient.query(`UPDATE ${pgTable1} SET x = 1000 WHERE id = 1;`);
      await pgClient.query(`DELETE FROM ${pgTable1} WHERE id = 2;`);
      await notifier.wait([
        [false, [[1, [1110]]]],
        [false, [[2, [220]]]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [1, [1110]],
        [2, [220]],
        [3, [333]],
      ]);
      const streamingResource = "streamingResource";
      const instanceId2 = "unsafe.fixed.resource.ident.2";

      await service.instantiateResource(instanceId2, streamingResource, {});
      const notifier2 = new Notifier(service, instanceId2);
      notifier2.checkInit([]);

      await pgClient.query(`INSERT INTO ${pgTable1} (id, x) VALUES (5, 5);`);
      await notifier2.wait([[false, [[5, [5]]]]]);
      expect(await service.getAll(streamingResource)).toEqual([[5, [5]]]);

      await pgClient.query(`TRUNCATE ${pgTable1};`);
      await Promise.all([
        notifier2.wait([[false, [[5, []]]]]),
        notifier.wait([
          [
            false,
            [
              [1, [110]],
              [3, [330]],
            ],
          ],
        ]),
      ]);
      expect(await service.getAll(streamingResource)).toEqual([]);
      expect(await service.getAll(resource)).toEqual([
        [1, [110]],
        [2, [220]],
        [3, [330]],
      ]);
      notifier.close();

      await pgClient.query(`INSERT INTO ${pgTable1} (id, x) VALUES (6, 6);`);
      await notifier2.wait([[false, [[6, [6]]]]]);
      expect(await service.getAll(streamingResource)).toEqual([[6, [6]]]);
      notifier2.close();

      await pgClient.query(
        `INSERT INTO ${pgTable1} (id, x, flag) VALUES (7, 7, true);`,
      );
      const boolResource = "boolResource";
      const boolInstanceId = "unsafe.fixed.resource.ident.bool";
      await service.instantiateResource(boolInstanceId, boolResource, {});
      const boolNotifier = new Notifier(service, boolInstanceId);
      boolNotifier.checkInit([
        [6, [false]],
        [7, [true]],
      ]);
      const initBools = await service.getAll<number, boolean>(boolResource);
      expect(initBools).toEqual([
        [6, [false]],
        [7, [true]],
      ]);
      for (const [, vals] of initBools) {
        for (const v of vals) {
          expect(typeof v).toEqual("boolean");
        }
      }
      expect((initBools[0]![1][0] as unknown) === false).toEqual(true);
      expect((initBools[1]![1][0] as unknown) === true).toEqual(true);

      await pgClient.query(`UPDATE ${pgTable1} SET flag = false WHERE id = 7;`);
      await boolNotifier.wait([[false, [[7, [false]]]]]);
      const updatedBools = await service.getAll<number, boolean>(boolResource);
      expect(updatedBools).toEqual([
        [6, [false]],
        [7, [false]],
      ]);
      for (const [, vals] of updatedBools) {
        for (const v of vals) {
          expect(typeof v).toEqual("boolean");
        }
      }
      expect((updatedBools[1]![1][0] as unknown) === false).toEqual(true);
      boolNotifier.close();

      await service.instantiateResource(
        "unsafe.fixed.resource.ident.3",
        "resourceWithException",
        {},
      );

      const errorMessages: any[] = [];
      await withAlternateConsoleError(
        (...msgs) => msgs.forEach((x) => errorMessages.push(x)),
        async () => {
          await pgClient.query(
            `INSERT INTO ${pgTable1} (id, x) VALUES (42, 42);`,
          );
          await withRetries(
            () => {
              expect(errorMessages).toHaveLength(2);
              return Promise.resolve();
            },
            5,
            20,
          );
          expect(errorMessages[0]).toEqual(
            `Uncaught error triggered by Postgres adapter update (key 42, table ${pgTable1}):`,
          );
          expect(errorMessages[1]).toBeA(Error);
          expect((errorMessages[1] as Error).message).toMatchRegex(
            /^(?:Error: )?Something goes wrong.$/,
          );
        },
      );
    } finally {
      await pgClient.query(`
DROP TABLE IF EXISTS ${pgTable1};
CREATE TABLE ${pgTable1} (id INTEGER PRIMARY KEY, x INTEGER, flag BOOLEAN NOT NULL DEFAULT false, "createdAt" TIMESTAMP DEFAULT CURRENT_TIMESTAMP, "updatedAt" TIMESTAMPTZ DEFAULT CURRENT_TIMESTAMP);
INSERT INTO ${pgTable1} (id, x, flag) VALUES (1, 1, true), (2, 2, false), (3, 3, true);`);
      await pgClient.end();
      await service.close();
    }
  };

  it("testPostgresInResource", async (t) => {
    await testPostgres(t, true);
  });

  it("testPostgresInService", async (t) => {
    await testPostgres(t, false);
  });

  it("testKafka", async (t) => {
    const resourceId = "unsafe.fixed.resource.ident";
    const kafkaTopic = `skip-test-topic-${suffix}`;
    const kafkaTopic2 = `skip-test-topic2-${suffix}`;
    let service;
    let producer;
    try {
      const kafkaClient = new Kafka({
        ...kafka_config,
        clientId: `skip-test-producer-${suffix}`,
        brokers: ["localhost:9092"],
        retry: { retries: 3, maxRetryTime: 1000 },
      });
      const admin = kafkaClient.admin();
      await admin.connect();
      try {
        await admin.createTopics({
          topics: [{ topic: kafkaTopic }, { topic: kafkaTopic2 }],
        });
      } finally {
        await admin.disconnect();
      }
      service = await initService(kafkaService(kafkaTopic, suffix));
      producer = kafkaClient.producer();
      await producer.connect();
    } catch {
      if ("CIRCLECI" in process.env || "BUILDKITE" in process.env) {
        throw new Error("Failed to set up CI environment with Kafka.");
      }
      console.warn("Skipping testKafka since no local Kafka cluster found;");
      console.warn("To test properly, run the following then retry:");
      console.warn("\tdocker pull apache/kafka:latest");
      console.warn(
        "\tdocker run -d --name=skip-kafka-container -p 9092:9092 apache/kafka",
      );
      if (service) await service.close();
      t.skip();
      return;
    }
    try {
      await service.instantiateResource(resourceId, "resource", {});
      expect(await service.getAll("resource")).toEqual([]);

      const messages = Array.from({ length: 5 }, () => {
        const noise = Math.floor(Math.random() * 1_000_000_000);
        return { key: String(noise), value: String(1 + (noise % 5)) };
      });
      await producer.send({ topic: kafkaTopic, messages });
      await producer.send({ topic: kafkaTopic2, messages });
      await withRetries(async () => {
        for (const { key, value } of messages) {
          const expected = 10 * Number(value) ** 2;
          expect(await service.getArray("resource", key)).toEqual([expected]);
        }
      }, 10);
    } finally {
      await producer.disconnect();
      service.closeResourceInstance(resourceId);
      await service.close();
    }
  });

  it("testLazyWithUseExternalService", async () => {
    const service = await initService(lazyWithUseExternalServiceService());
    try {
      await service.instantiateResource(
        "unsafe.fixed.resource.ident",
        "lazy",
        {},
      );
      try {
        await service.update("input", [
          [0, [10]],
          [1, [20]],
        ]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(
          new RegExp(
            /^(?:Error: )?useExternalResource is not allowed in a lazy computation graph.$/,
          ),
        );
      }
    } finally {
      await service.close();
    }
  });

  it("testMapWithException", async () => {
    const service = await initService(mapWithExceptionService);
    try {
      await service.instantiateResource(
        "unsafe.fixed.resource.ident",
        "mapWithException",
        {},
      );
      try {
        await service.update("input", [
          [0, [10]],
          [1, [20]],
        ]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(
          new RegExp(/^(?:Error: )?Something goes wrong.$/),
        );
      } finally {
        await service.close();
      }
    } finally {
      await service.close();
    }
  });

  if (category === "Native") {
    it("testMapWithNamedException", async () => {
      const service = await initService(mapWithNamedExceptionService);
      try {
        await service.instantiateResource(
          "unsafe.fixed.resource.ident",
          "mapWithNamedException",
          {},
        );
        try {
          await service.update("input", [[0, [10]]]);
          throw new Error("Error was not thrown");
        } catch (e: unknown) {
          expect(e).toBeA(Error);
          // The native addon (HandleJSException) reads the error type from
          // the JS error's "name" property and prefixes it to the message.
          // The wasm backend uses a different translation path, so this is
          // native-only.
          expect((e as Error).message).toMatchRegex(
            new RegExp(/CustomError: Something goes wrong\./),
          );
        } finally {
          await service.close();
        }
      } finally {
        await service.close();
      }
    });
  }

  it("testInitServiceWithExternalServiceFailure", async () => {
    try {
      const service = await initService(
        initServiceWithExternalServiceFailure(),
      );
      await service.close();
      throw new Error("Error was not thrown");
    } catch (e: unknown) {
      expect(e).toBeA(Error);
      expect((e as Error).message).toMatchRegex(
        new RegExp(/^(?:Error: )?Something goes wrong.$/),
      );
    }
  });

  it("testMapWithExceptionOnExternal", async () => {
    const service = await initService(mapWithExceptionOnExternalService());
    try {
      await service.instantiateResource(
        "unsafe.fixed.resource.ident",
        "mapWithException",
        {},
      );
      throw new Error("Error was not thrown");
    } catch (e: unknown) {
      expect(e).toBeA(Error);
      expect((e as Error).message).toMatchRegex(
        new RegExp(/^(?:Error: )?Something goes wrong.$/),
      );
    } finally {
      await service.close();
    }
  });

  it("testResourceNotifications", async () => {
    let service;
    try {
      service = await initService(resourceNotificationsService);
      const resource = "resource";
      const instanceId = "unsafe.fixed.resource.ident.1";
      await service.instantiateResource(instanceId, resource, {});
      const notifier = new Notifier(service, instanceId);
      notifier.checkInit([]);
      let values: Entry<number, number>[] = [
        [0, [10]],
        [1, [20]],
      ];
      await service.update("input", values);
      notifier.checkUpdate(values);
      values = [
        [0, []],
        [1, []],
      ];
      await service.update("input", values);
      notifier.checkUpdate(values);
      values = [
        [0, [23, 43]],
        [1, [54, 56]],
      ];
      await service.update("input", values);
      notifier.checkUpdate(values);
      service.closeResourceInstance(instanceId);
    } finally {
      if (service) await service.close();
    }
  });

  it("testResourceRecomputeNotifications", async () => {
    let service;
    try {
      service = await initService(resourceRecomputeNotificationsService);
      const resource = "resource";
      const instanceId = "unsafe.fixed.resource.ident.1";
      await service.instantiateResource(instanceId, resource, 1);
      const notifier = new Notifier(service, instanceId);
      notifier.checkInit([[1, [1]]]);
      await service.update("input1", [[1, [1]]]);
      notifier.checkInit([[1, [1]]]);
      await service.update("input1", [[1, []]]);
      notifier.checkInit([]);
      await service.update("input1", [[1, [2]]]);
      notifier.checkInit([]);
      await service.update("input1", [[1, [1, 2]]]);
      notifier.checkInit([[1, [1]]]);
      service.closeResourceInstance(instanceId);
    } finally {
      if (service) await service.close();
    }
  });

  it("testReload1", async () => {
    const service = await initService(map1Service);
    try {
      const resource = "map1";
      await service.update("input", [
        ["1", [10]],
        ["2", [1]],
      ]);
      expect(await service.getArray(resource, "1")).toEqual([12]);
      expect(await service.getArray(resource, "2")).toEqual([3]);
      const instanceId = "unsafe.fixed.resource.ident.1";
      await service.instantiateResource(instanceId, resource, 1);
      const notifier = new Notifier(service, instanceId);
      notifier.checkInit([
        ["1", [12]],
        ["2", [3]],
      ]);
      await service.reload(map1Service, new NoChanges());
      notifier.checkEmpty();
      expect(await service.getArray(resource, "1")).toEqual([12]);
      expect(await service.getArray(resource, "2")).toEqual([3]);
      // In-place mapper swap produces O(|delta|) notifications: when the
      // reloaded mapper computes identical outputs, no notification is emitted.
      await service.reload(
        map1Service,
        new WithChanges({ mappers: new Set(["Map1"]) }),
      );
      notifier.checkEmpty();
      expect(await service.getArray(resource, "1")).toEqual([12]);
      expect(await service.getArray(resource, "2")).toEqual([3]);
      // When the reloaded mapper produces different outputs, subscribers
      // receive an incremental update with the changed entries.
      class Map1V2 implements Mapper<string, number, string, number> {
        mapEntry(
          key: string,
          values: Values<number>,
        ): Iterable<[string, number]> {
          return Array([key, values.getUnique() + 3]);
        }
      }
      Object.defineProperty(Map1V2, "name", { value: "Map1" });
      class Map1V2Resource implements Resource<Input_SN> {
        instantiate(collections: Input_SN): EagerCollection<string, number> {
          return collections.input.map(Map1V2);
        }
      }
      const map1ServiceV2 = {
        inputs: { input: new InputDefinition<string, number>() },
        resources: { map1: Map1V2Resource },
        createGraph: (ic: Input_SN) => ic,
      };
      await service.reload(
        map1ServiceV2,
        new WithChanges({ mappers: new Set(["Map1"]) }),
      );
      notifier.checkUpdate([
        ["1", [13]],
        ["2", [4]],
      ]);
      expect(await service.getArray(resource, "1")).toEqual([13]);
      expect(await service.getArray(resource, "2")).toEqual([4]);
      await service.reload(
        map1Service,
        new WithChanges({ mappers: new Set(["Map1"]) }),
      );
      notifier.checkUpdate([
        ["1", [12]],
        ["2", [3]],
      ]);
      expect(await service.getArray(resource, "1")).toEqual([12]);
      expect(await service.getArray(resource, "2")).toEqual([3]);
      await service.reload(
        map1Service,
        new WithChanges({
          resources: new Map([[resource, LoadStatus.Changed]]),
        }),
      );
      notifier.checkEmpty();
      expect(await service.getArray(resource, "1")).toEqual([12]);
      expect(await service.getArray(resource, "2")).toEqual([3]);
      await service.reload(
        map1Service,
        new WithChanges({
          resources: new Map([[resource, LoadStatus.Incompatible]]),
        }),
      );
      expect(notifier.closed).toBeTruthy();
      expect(await service.getArray(resource, "1")).toEqual([12]);
      expect(await service.getArray(resource, "2")).toEqual([3]);
    } finally {
      await service.close();
    }
  });
  it("testReload2", async () => {
    const serviceDef = testExternalService();
    const mockExternal = serviceDef.externalServices.external;
    const resource = "external";
    const service = await initService(serviceDef);
    try {
      await service.update("input1", [
        [0, [10]],
        [1, [20]],
      ]);
      await service.update("input2", [
        [0, [5]],
        [1, [10]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [[10, 15]]],
        [1, [[20, 30]]],
      ]);
      const instanceId = "unsafe.fixed.resource.ident.1";
      await service.instantiateResource(instanceId, resource, {});
      const notifier = new Notifier(service, instanceId);
      notifier.checkInit([
        [0, [[10, 15]]],
        [1, [[20, 30]]],
      ]);
      await service.reload(serviceDef, new NoChanges());
      notifier.checkEmpty();
      expect(await service.getAll(resource)).toEqual([
        [0, [[10, 15]]],
        [1, [[20, 30]]],
      ]);
      const subscribed = [...mockExternal.subscribed];
      await service.reload(
        serviceDef,
        new WithChanges({
          externalService: new Set(["external"]),
        }),
      );
      expect(mockExternal.unsubscribed).toEqual(subscribed);
      notifier.checkUpdate([
        [0, [[10, 15]]],
        [1, [[20, 30]]],
      ]);
      expect(await service.getAll(resource)).toEqual([
        [0, [[10, 15]]],
        [1, [[20, 30]]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testGetUniqueErrors", async () => {
    const service = await initService(getUniqueErrorService);
    try {
      await service.instantiateResource(
        "unsafe.fixed.resource.ident",
        "lookup",
        {},
      );
      await service.update("targets", [
        ["ok", [1]],
        ["dup", [1, 2]],
      ]);
      // Missing key in target collection
      try {
        await service.update("queries", [["q1", ["missing"]]]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(
          /Key "missing" not found in collection '.*targets.*'\./,
        );
      }
      // Duplicate values for key in target collection
      try {
        await service.update("queries", [["q2", ["dup"]]]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(
          /Key "dup" has 2 values in collection '.*targets.*', expected 1\./,
        );
      }
      // Multiple values in mapper Values.getUnique
      try {
        await service.update("queries", [["q3", ["ok", "ok"]]]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(
          /Multiple values found for key "q3", expected 1\./,
        );
      }
    } finally {
      await service.close();
    }
  });

  it("testInitServiceWithFaillingExternalService", async () => {
    try {
      const service = await initService(
        initServiceWithFaillingExternalService(),
      );
      await service.close();
      throw new Error("Error was not thrown");
    } catch (e: unknown) {
      expect(e).toBeA(Error);
      expect((e as Error).message).toMatchRegex(
        new RegExp(/^(?:Error: )?Something goes wrong.$/),
      );
    }
  });

  it("testConcurrentWritesDisjointWithInFlightExternal", async () => {
    const gate = {
      tag: null as string | null,
      started: null as (() => void) | null,
      release: null as (() => void) | null,
    };

    const armGate = (tag: string): Promise<void> => {
      gate.tag = tag;
      gate.release = null;
      return new Promise<void>((resolve) => {
        gate.started = resolve;
      });
    };

    class GatedCountingExternal implements ExternalService {
      public subscribeCount = 0;
      public unsubscribeCount = 0;
      public paramsSeen: string[] = [];
      public unsubscribedTags: string[] = [];
      private readonly instanceTags = new Map<string, string>();

      async subscribe(
        instance: string,
        _resource: string,
        params: { tag: string },
        callbacks: {
          update: (
            updates: Entry<Json, Json>[],
            isInit: boolean,
          ) => Promise<void>;
          error: (error: unknown) => void;
        },
      ): Promise<void> {
        this.subscribeCount++;
        this.paramsSeen.push(params.tag);
        this.instanceTags.set(instance, params.tag);
        if (params.tag === gate.tag) {
          gate.tag = null;
          const notify = gate.started;
          gate.started = null;
          const wait = new Promise<void>((resolve) => {
            gate.release = resolve;
          });
          notify?.();
          await wait;
        }
        await callbacks.update([[0, [Number(params.tag) * 10]]], true);
      }

      unsubscribe(instance: string) {
        this.unsubscribeCount++;
        const tag = this.instanceTags.get(instance);
        if (tag !== undefined) {
          this.unsubscribedTags.push(tag);
        }
      }

      shutdown() {
        return Promise.resolve();
      }
    }

    type ConcurrentCols = {
      local: EagerCollection<string, number>;
      extTrigger: EagerCollection<number, string>;
    };

    class LocalResource implements Resource<ConcurrentCols> {
      instantiate(cs: ConcurrentCols): EagerCollection<string, number> {
        return cs.local;
      }
    }

    class ExtResource implements Resource<ConcurrentCols> {
      instantiate(
        cs: ConcurrentCols,
        context: Context,
      ): EagerCollection<number, number> {
        const tag = cs.extTrigger.getUnique(0);
        return context.useExternalResource<number, number>({
          service: "slow",
          identifier: "item",
          params: { tag },
        });
      }
    }

    const slowExt = new GatedCountingExternal();
    const service = await initService({
      inputs: {
        local: new InputDefinition<string, number>([["init", [1]]]),
        extTrigger: new InputDefinition<number, string>([[0, ["1"]]]),
      },
      resources: {
        local: LocalResource,
        ext: ExtResource,
      },
      externalServices: { slow: slowExt },
      createGraph: (ic: ConcurrentCols) => ic,
    });

    let pExt: Promise<void> | undefined;
    try {
      await service.instantiateResource("r_local", "local", {});
      await service.instantiateResource("r_ext", "ext", {});
      expect(await service.getAll("ext", {})).toEqual([[0, [10]]]);
      expect(slowExt.subscribeCount).toEqual(1);
      expect(slowExt.unsubscribeCount).toEqual(0);

      // Hold extTrigger's fork deterministically in subscribe(tag="2") while
      // disjoint local updates commit and advance main's tick.
      const reachedGate = armGate("2");
      pExt = service.update("extTrigger", [[0, ["2"]]]);
      await Promise.race([
        reachedGate,
        pExt.then(
          () => {
            throw new Error("pExt completed before reaching gate");
          },
          (err: unknown) => {
            throw err;
          },
        ),
      ]);

      await Promise.all([
        service.update("local", [
          ["a", [10]],
          ["b", [20]],
        ]),
        service.update("local", [["c", [30]]]),
        service.updateAll({ local: [["d", [40]]] }),
      ]);

      gate.release?.();
      await pExt;

      const localEntries = await service.getAll("local", {});
      expect(localEntries).toEqual([
        ["a", [10]],
        ["b", [20]],
        ["c", [30]],
        ["d", [40]],
        ["init", [1]],
      ]);
      expect(await service.getAll("ext", {})).toEqual([[0, [20]]]);

      // External chain must NOT be re-triggered by disjoint local writes or fork sync,
      // and the superseded tag="1" subscription must be unsubscribed exactly once.
      expect(slowExt.subscribeCount).toEqual(2);
      expect(slowExt.unsubscribeCount).toEqual(1);
      expect(slowExt.unsubscribedTags).toEqual(["1"]);
      expect(slowExt.paramsSeen).toEqual(["1", "2"]);

      // Further disjoint concurrent local writes must not touch the external service at all
      await Promise.all([
        service.update("local", [["e", [50]]]),
        service.update("local", [["f", [60]]]),
      ]);
      expect(slowExt.subscribeCount).toEqual(2);
      expect(slowExt.unsubscribeCount).toEqual(1);
    } finally {
      gate.release?.();
      await pExt?.catch(() => {});
      await service.close();
    }
  });

  it("testConcurrentWritesSameKeyConflict", async () => {
    const gate = {
      tag: null as string | null,
      started: null as (() => void) | null,
      release: null as (() => void) | null,
    };

    const armGate = (tag: string): Promise<void> => {
      gate.tag = tag;
      gate.release = null;
      return new Promise<void>((resolve) => {
        gate.started = resolve;
      });
    };

    class GatedExternal implements ExternalService {
      public subscribeCount = 0;
      public unsubscribeCount = 0;
      public unsubscribedTags: string[] = [];
      private readonly instanceTags = new Map<string, string>();

      async subscribe(
        instance: string,
        _resource: string,
        params: { tag: string },
        callbacks: {
          update: (
            updates: Entry<Json, Json>[],
            isInit: boolean,
          ) => Promise<void>;
          error: (error: unknown) => void;
        },
      ): Promise<void> {
        this.subscribeCount++;
        this.instanceTags.set(instance, params.tag);
        if (params.tag === gate.tag) {
          gate.tag = null;
          const notify = gate.started;
          gate.started = null;
          const wait = new Promise<void>((resolve) => {
            gate.release = resolve;
          });
          notify?.();
          await wait;
        }
        await callbacks.update([[0, [Number(params.tag)]]], true);
      }

      unsubscribe(instance: string) {
        this.unsubscribeCount++;
        const tag = this.instanceTags.get(instance);
        if (tag !== undefined) {
          this.unsubscribedTags.push(tag);
        }
      }

      shutdown() {
        return Promise.resolve();
      }
    }

    type ConflictCols = {
      local: EagerCollection<string, number>;
      extTrigger: EagerCollection<number, string>;
    };

    class LocalResource implements Resource<ConflictCols> {
      instantiate(cs: ConflictCols): EagerCollection<string, number> {
        return cs.local;
      }
    }

    class ExtResource implements Resource<ConflictCols> {
      instantiate(
        cs: ConflictCols,
        context: Context,
      ): EagerCollection<number, number> {
        const tag = cs.extTrigger.getUnique(0);
        return context.useExternalResource<number, number>({
          service: "slow",
          identifier: "item",
          params: { tag },
        });
      }
    }

    const gatedExt = new GatedExternal();
    const service = await initService({
      inputs: {
        local: new InputDefinition<string, number>([["shared", [0]]]),
        extTrigger: new InputDefinition<number, string>([[0, ["1"]]]),
      },
      resources: {
        local: LocalResource,
        ext: ExtResource,
      },
      externalServices: { slow: gatedExt },
      createGraph: (ic: ConflictCols) => ic,
    });

    let p1: Promise<void> | undefined;
    try {
      await service.instantiateResource("r_local", "local", {});
      await service.instantiateResource("r_ext", "ext", {});
      expect(await service.getAll("ext", {})).toEqual([[0, [1]]]);

      // Fork 1 updates both extTrigger (parked on gate) and local["shared"] = [100].
      // While Fork 1 is parked, Fork 2 commits local["shared"] = [200].
      // Fork 1's merge must fail with ForkConflict, unsubscribe its aborted
      // tag="2" external subscription, and leave both local and ext intact.
      const reachedGate = armGate("2");
      p1 = service.updateAll({
        extTrigger: [[0, ["2"]]],
        local: [["shared", [100]]],
      });
      await Promise.race([
        reachedGate,
        p1.then(
          () => {
            throw new Error("p1 completed before reaching gate");
          },
          (err: unknown) => {
            throw err;
          },
        ),
      ]);
      await service.update("local", [["shared", [200]]]);
      gate.release?.();

      let rejected = false;
      try {
        await p1;
      } catch (e: unknown) {
        rejected = true;
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(/Fork conflict/);
      }
      expect(rejected).toEqual(true);

      // Aborted Fork 1's external subscription (tag="2") must be unsubscribed.
      expect(gatedExt.subscribeCount).toEqual(2);
      expect(gatedExt.unsubscribeCount).toEqual(1);
      expect(gatedExt.unsubscribedTags).toEqual(["2"]);
      expect(await service.getAll("local", {})).toEqual([["shared", [200]]]);
      expect(await service.getAll("ext", {})).toEqual([[0, [1]]]);

      // Service remains healthy for subsequent writes
      await service.update("local", [["after", [300]]]);
      expect(await service.getAll("local", {})).toEqual([
        ["after", [300]],
        ["shared", [200]],
      ]);
    } finally {
      gate.release?.();
      await p1?.catch(() => {});
      await service.close();
    }
  });

  it("testConcurrentReloadRejectsWithConcurrentFork", async () => {
    const gate = {
      tag: null as string | null,
      started: null as (() => void) | null,
      release: null as (() => void) | null,
    };

    const armGate = (tag: string): Promise<void> => {
      gate.tag = tag;
      gate.release = null;
      return new Promise<void>((resolve) => {
        gate.started = resolve;
      });
    };

    class GatedReloadExternal implements ExternalService {
      async subscribe(
        _instance: string,
        _resource: string,
        params: { tag: string },
        callbacks: {
          update: (
            updates: Entry<Json, Json>[],
            isInit: boolean,
          ) => Promise<void>;
          error: (error: unknown) => void;
        },
      ): Promise<void> {
        if (params.tag === gate.tag) {
          gate.tag = null;
          const notify = gate.started;
          gate.started = null;
          const wait = new Promise<void>((resolve) => {
            gate.release = resolve;
          });
          notify?.();
          await wait;
        }
        await callbacks.update([[0, [Number(params.tag)]]], true);
      }

      unsubscribe(_instance: string) {}

      shutdown() {
        return Promise.resolve();
      }
    }

    type ReloadCols = {
      local: EagerCollection<string, number>;
    };

    class LocalResource implements Resource<ReloadCols> {
      instantiate(cs: ReloadCols): EagerCollection<string, number> {
        return cs.local;
      }
    }

    class ReloadExtResource implements Resource<ReloadCols> {
      constructor(private readonly tag: string) {}

      instantiate(
        _cs: ReloadCols,
        context: Context,
      ): EagerCollection<number, number> {
        return context.useExternalResource<number, number>({
          service: "slow",
          identifier: "item",
          params: { tag: this.tag },
        });
      }
    }

    class V1ExtResource extends ReloadExtResource {
      constructor() {
        super("1");
      }
    }

    class V2ExtResource extends ReloadExtResource {
      constructor() {
        super("2");
      }
    }

    const ext = new GatedReloadExternal();
    const makeService = (
      extRes: typeof V1ExtResource | typeof V2ExtResource,
    ) => ({
      inputs: {
        local: new InputDefinition<string, number>([["k", [1]]]),
      },
      resources: {
        local: LocalResource,
        ext: extRes,
      },
      externalServices: { slow: ext },
      createGraph: (ic: ReloadCols) => ic,
    });

    const service = await initService(makeService(V1ExtResource));
    let reloadP: Promise<void> | undefined;
    try {
      await service.instantiateResource("r_ext", "ext", {});
      expect(await service.getAll("ext", {})).toEqual([[0, [1]]]);

      // Park reload() while subscribing to tag="2", advance main with a
      // concurrent local write, then release reload: it must fail with
      // ConcurrentFork rather than silently discarding the reloaded graph.
      const reachedGate = armGate("2");
      reloadP = service.reload(
        makeService(V2ExtResource),
        new WithChanges({
          resources: new Map([["ext", LoadStatus.Changed]]),
        }),
      );
      await Promise.race([
        reachedGate,
        reloadP.then(
          () => {
            throw new Error("reloadP completed before reaching gate");
          },
          (err: unknown) => {
            throw err;
          },
        ),
      ]);
      await service.update("local", [["k", [42]]]);
      gate.release?.();

      let rejected = false;
      try {
        await reloadP;
      } catch (e: unknown) {
        rejected = true;
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(
          /ConcurrentFork|concurrent forks/i,
        );
      }
      expect(rejected).toEqual(true);
      expect(await service.getAll("local", {})).toEqual([["k", [42]]]);
    } finally {
      gate.release?.();
      await reloadP?.catch(() => {});
      await service.close();
    }
  });

  // JS↔Skip numeric bridge edge-case tests (see BRIDGE_EDGE_CASES.md)

  it("testNumericBridgeRejectsNonFinite", async () => {
    const service = await initService(identityService);
    try {
      for (const [key, bad] of [
        ["nan_val", Number.NaN],
        ["pos_inf", Number.POSITIVE_INFINITY],
        ["neg_inf", Number.NEGATIVE_INFINITY],
      ] as const) {
        await expect(() =>
          service.update("input", [[key, [bad]]]),
        ).toBeRejectedWith(RangeError, /non-finite/i);
      }
      // Service remains healthy after rejected updates.
      await service.update("input", [["ok", [42]]]);
      expect(await service.getAll("identity")).toEqual([["ok", [42]]]);
    } finally {
      await service.close();
    }
  });

  it("testNumericBridgeBoundaryRoundtrip", async () => {
    const service = await initService(identityService);
    try {
      // Safe integers, signed Int64 boundaries, and finite integer-valued
      // doubles outside signed Int64 range (which must route to CJFloat rather
      // than overflowing createCJInt).
      const entries: [string, number][] = [
        ["zero", 0],
        ["max_safe_int", Number.MAX_SAFE_INTEGER],
        ["min_safe_int", Number.MIN_SAFE_INTEGER],
        ["int64_min", -9223372036854775808],
        ["max_double_below_int64_max", 9223372036854774784],
        ["int64_upper_bound", 9223372036854775808],
        ["below_int64_min", -9223372036854777856],
        ["large_pos_float", 1e20],
        ["large_neg_float", -1e20],
        ["max_value", Number.MAX_VALUE],
        ["neg_max_value", -Number.MAX_VALUE],
      ];
      await service.update(
        "input",
        entries.map(([k, v]) => [k, [v]]),
      );
      const result = new Map(await service.getAll("identity"));
      for (const [k, expected] of entries) {
        expect(result.get(k)).toEqual([expected]);
      }
    } finally {
      await service.close();
    }
  });

  it("testFrozenGetArrayAndDeepFreezeParams", async () => {
    type Photo = { readonly id: string; readonly groupId: string };
    type PhotoInputs = {
      readonly photos: EagerCollection<string, Photo>;
      readonly allowedGroups: EagerCollection<string, string>;
    };

    class GroupFilterMapper implements Mapper<string, Photo, string, Photo> {
      constructor(private readonly allowed: readonly string[]) {}

      mapEntry(key: string, values: Values<Photo>): Iterable<[string, Photo]> {
        const photo = values.getUnique();
        return this.allowed.includes(photo.groupId) ? [[key, photo]] : [];
      }
    }

    class GetArrayFilterResource implements Resource<PhotoInputs> {
      instantiate(inputs: PhotoInputs): EagerCollection<string, Photo> {
        const allowed = inputs.allowedGroups.getArray("active");
        expect(Object.isFrozen(allowed)).toEqual(true);
        return inputs.photos.map(GroupFilterMapper, allowed);
      }
    }

    class DeepFreezeFilterResource implements Resource<PhotoInputs> {
      private readonly groups: readonly string[];

      constructor(params: Json) {
        if (!Array.isArray(params)) {
          throw new Error("Expected string[] params");
        }
        this.groups = params as string[];
      }

      instantiate(inputs: PhotoInputs): EagerCollection<string, Photo> {
        return inputs.photos.map(
          GroupFilterMapper,
          deepFreeze(Object.freeze([...this.groups])),
        );
      }
    }

    const service = await initService({
      inputs: {
        photos: new InputDefinition<string, Photo>([
          ["p1", [{ id: "p1", groupId: "g1" }]],
          ["p2", [{ id: "p2", groupId: "g2" }]],
          ["p3", [{ id: "p3", groupId: "g3" }]],
        ]),
        allowedGroups: new InputDefinition<string, string>([
          ["active", ["g1", "g2"]],
        ]),
      },
      resources: {
        byGetArray: GetArrayFilterResource,
        byDeepFreeze: DeepFreezeFilterResource,
      },
      createGraph: (ic: PhotoInputs) => ic,
    });

    try {
      expect(await service.getAll("byGetArray", {})).toEqual([
        ["p1", [{ id: "p1", groupId: "g1" }]],
        ["p2", [{ id: "p2", groupId: "g2" }]],
      ]);
      expect(await service.getAll("byDeepFreeze", ["g2", "g3"])).toEqual([
        ["p2", [{ id: "p2", groupId: "g2" }]],
        ["p3", [{ id: "p3", groupId: "g3" }]],
      ]);

      await service.update("allowedGroups", [["active", ["g3"]]]);
      expect(await service.getAll("byGetArray", {})).toEqual([
        ["p3", [{ id: "p3", groupId: "g3" }]],
      ]);
    } finally {
      await service.close();
    }
  });

  it("testResourceGCOnUnsubscribe", async () => {
    const service = await initService(gcService);
    try {
      await service.update("input", [
        ["a", [1]],
        ["b", [2]],
      ]);

      // Warm up: run full instantiate→subscribe→unsubscribe cycles to
      // stabilize one-time allocations (JIT, internal caches, SKStore
      // metadata) before measuring persistent size.
      for (let i = 0; i < 3; i++) {
        const uuid = `warmup-${i}`;
        await service.instantiateResource(uuid, "gcResource", {});
        const sid = service.subscribe(uuid, {
          subscribed: () => {},
          notify: () => {},
          close: () => {},
        });
        service.unsubscribe(sid);
        // Let the millisecond clock advance so the next sweep sees the
        // tombstone as expired (ttlMillis: 0 requires time - tombstone > 0).
        await timeout(5);
      }

      const baseline = service.getSkipPersistentSize();

      // Simulate SSE connect/disconnect cycles:
      // instantiate → subscribe → unsubscribe (disconnect).
      // unsubscribe() tombstones the resource; the NEXT instantiateResource
      // calls checkGarbage, which sweeps the expired tombstone (ttlMillis: 0).
      const CYCLES = 10;
      for (let i = 0; i < CYCLES; i++) {
        const uuid = `cycle-${i}`;
        await service.instantiateResource(uuid, "gcResource", {});
        const sid = service.subscribe(uuid, {
          subscribed: () => {},
          notify: () => {},
          close: () => {},
        });
        // Simulate SSE client disconnect.
        service.unsubscribe(sid);
        await timeout(5);
      }

      // One final instantiateResource sweeps the last cycle's tombstone.
      await service.instantiateResource("final-sweep", "gcResource", {});
      await timeout(5);

      // Structural assertion: resources from earlier cycles were destroyed
      // by the GC after unsubscribe + subsequent activity. Subscribing to a
      // destroyed resource instance must throw SkipUnknownCollectionError.
      // Verify both the first cycle (swept long ago) and the last cycle
      // (swept by final-sweep's instantiateResource).
      for (const uuid of ["cycle-0", `cycle-${CYCLES - 1}`]) {
        let threw = false;
        try {
          service.subscribe(uuid, {
            subscribed: () => {},
            notify: () => {},
            close: () => {},
          });
        } catch (e) {
          threw = true;
          expect(e).toBeA(SkipUnknownCollectionError);
        }
        expect(threw).toEqual(true);
      }

      // Memory assertion: persistent-size growth is bounded, not linear in
      // CYCLES. With ttlMillis: 0, at most one or two tombstones are pending
      // at any time. The tolerance is generous to absorb allocator behavior
      // and measurement noise while still catching unbounded (linear) growth.
      // Note: this measures Skip's persistent live bytes, not WASM linear
      // memory (which is high-water-mark and never shrinks — see #89).
      const after = service.getSkipPersistentSize();
      const growth = after - baseline;
      expect(growth).toBeLessThan(1_000_000);
    } finally {
      await service.close();
    }
  });
}
