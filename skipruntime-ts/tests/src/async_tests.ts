import { expect } from "earl";
import type {
  AllInputDefs,
  AllSharedCollections,
  AsyncFunction,
  ChangeManager,
  SkipService,
  Context,
  EagerCollection,
  Entry,
  ExternalService,
  LazyCollection,
  LazyCompute,
  Mapper,
  Resource,
  ServiceInstance,
  Store,
  Values,
} from "@skipruntime/core";
import { InputDefinition, LoadStatus } from "@skipruntime/core";

import { it as mit, type TestContext } from "node:test";

type Input_NN = { input: EagerCollection<number, number> };

/**
 * Counts how many times each (function, key) pair actually ran, so tests can check
 * that a resolved call is served from the cache on replay instead of running again.
 */
const asyncCallCounts = new Map<string, number>();

function countAsyncCall(fn: string, key: number): void {
  const id = `${fn}:${key}`;
  asyncCallCounts.set(id, (asyncCallCounts.get(id) ?? 0) + 1);
}

//// testAsyncCall

class DoubleAsync implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    countAsyncCall("Double", key);
    await new Promise((resolve) => setTimeout(resolve, 1));
    return key * 2;
  }
}

class MapWithAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    const doubled = ctx.asyncCall(DoubleAsync, key);
    return Array([key, values.getUnique() + doubled]);
  }
}

class AsyncCallResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncCallService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { asyncCall: AsyncCallResource },

  createGraph(inputCollections: Input_NN) {
    return { input: inputCollections.input.map(MapWithAsync) };
  },
};

//// testAsyncChained

class PlusOneAsync implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    countAsyncCall("PlusOne", key);
    await new Promise((resolve) => setTimeout(resolve, 1));
    return key + 1;
  }
}

/** Replaces the value by an async double of the key. */
class MapDoubleAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(DoubleAsync, key)]);
  }
}

/**
 * Calls async on the value produced upstream, so this call cannot even be known
 * until the first one has resolved and been written.
 */
class MapPlusOneAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(PlusOneAsync, values.getUnique())]);
  }
}

class AsyncChainedResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncChainedService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { chained: AsyncChainedResource },

  createGraph(inputCollections: Input_NN) {
    return {
      input: inputCollections.input.map(MapDoubleAsync).map(MapPlusOneAsync),
    };
  },
};

//// testAsyncFail

class FailAsync implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    countAsyncCall("Fail", key);
    await new Promise((resolve) => setTimeout(resolve, 1));
    throw new Error("Async call failed.");
  }
}

class MapFailAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(FailAsync, key)]);
  }
}

class AsyncFailResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncFailService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { fail: AsyncFailResource },

  createGraph(inputCollections: Input_NN) {
    return { input: inputCollections.input.map(MapFailAsync) };
  },
};

//// testAsyncDedup

type DedupInputs = {
  viewA: EagerCollection<number, number>;
  viewB: EagerCollection<number, number>;
};

/**
 * Two distinct mappers so Skip really builds two collections. The same mapper class
 * on the same input would be reused, and there would be nothing to deduplicate.
 */
class MapDedupA implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(DoubleAsync, key)]);
  }
}

class MapDedupB implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(DoubleAsync, key)]);
  }
}

class DedupAResource implements Resource<DedupInputs> {
  instantiate(collections: DedupInputs): EagerCollection<number, number> {
    return collections.viewA;
  }
}

class DedupBResource implements Resource<DedupInputs> {
  instantiate(collections: DedupInputs): EagerCollection<number, number> {
    return collections.viewB;
  }
}

const asyncDedupService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { dedupA: DedupAResource, dedupB: DedupBResource },

  createGraph(inputCollections: Input_NN) {
    return {
      viewA: inputCollections.input.map(MapDedupA),
      viewB: inputCollections.input.map(MapDedupB),
    };
  },
};

//// testAsyncIsolation

type TwoInputs = {
  inputA: EagerCollection<number, number>;
  inputB: EagerCollection<number, number>;
};

/**
 * Two distinct mappers, one per graph: the same class on two collections would be
 * fine, but keeping them apart makes the two graphs obviously independent.
 */
class MapIsoA implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(DoubleAsync, key)]);
  }
}

class MapIsoB implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(DoubleAsync, key)]);
  }
}

class IsoAResource implements Resource<TwoInputs> {
  instantiate(collections: TwoInputs): EagerCollection<number, number> {
    return collections.inputA;
  }
}

class IsoBResource implements Resource<TwoInputs> {
  instantiate(collections: TwoInputs): EagerCollection<number, number> {
    return collections.inputB;
  }
}

const asyncIsolationService = {
  inputs: {
    inputA: new InputDefinition<number, number>(),
    inputB: new InputDefinition<number, number>(),
  },
  resources: { isoA: IsoAResource, isoB: IsoBResource },

  createGraph(inputCollections: TwoInputs) {
    return {
      inputA: inputCollections.inputA.map(MapIsoA),
      inputB: inputCollections.inputB.map(MapIsoB),
    };
  },
};

//// testAsyncSwallowed

/**
 * Swallows whatever the async call throws and writes a sentinel instead. The suspension
 * is already recorded on the Skip side, so the write still aborts and replays, and
 * on replay the cache answers, so the sentinel never survives.
 */
class MapSwallowAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    try {
      return Array([key, ctx.asyncCall(DoubleAsync, key)]);
    } catch {
      return Array([key, 999]);
    }
  }
}

class SwallowResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncSwallowService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { swallow: SwallowResource },

  createGraph(inputCollections: Input_NN) {
    return { input: inputCollections.input.map(MapSwallowAsync) };
  },
};

//// testAsyncMultiInput

type TwoNumInputs = {
  input1: EagerCollection<number, number>;
  input2: EagerCollection<number, number>;
};

/**
 * Reads its own value and the matching one in a second collection, then calls async on
 * the sum. Reading input2 creates a dependency on it, so writing there re-runs this
 * mapper with a different sum -- and therefore a different CallId.
 */
class MapMultiInputAsync implements Mapper<number, number, number, number> {
  constructor(private readonly other: EagerCollection<number, number>) {}

  mapEntry(
    key: number,
    values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    const others = this.other.getArray(key);
    const sum = values.getUnique() + (others.length > 0 ? others[0]! : 0);
    return Array([key, ctx.asyncCall(DoubleAsync, sum)]);
  }
}

class MultiInputResource implements Resource<TwoNumInputs> {
  instantiate(collections: TwoNumInputs): EagerCollection<number, number> {
    return collections.input1;
  }
}

class MapConvergentMergeAsync
  implements Mapper<number, number, number, number>
{
  constructor(private readonly other: EagerCollection<number, number>) {}

  mapEntry(
    key: number,
    values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    const v1 = values.getUnique();
    const others = this.other.getArray(key);
    const v2 = others.length > 0 ? others[0]! : 0;
    if (v2 === 0) {
      return Array([key, ctx.asyncCall(GatedAsync, v1)]);
    }
    return Array([key, ctx.asyncCall(DoubleAsync, v1 + v2)]);
  }
}

const asyncConvergentMergeService = {
  inputs: {
    input1: new InputDefinition<number, number>(),
    input2: new InputDefinition<number, number>(),
  },
  resources: { multi: MultiInputResource },

  createGraph(inputCollections: TwoNumInputs) {
    return {
      input1: inputCollections.input1.map(
        MapConvergentMergeAsync,
        inputCollections.input2,
      ),
      input2: inputCollections.input2,
    };
  },
};

const asyncMultiInputService = {
  inputs: {
    input1: new InputDefinition<number, number>(),
    input2: new InputDefinition<number, number>(),
  },
  resources: { multi: MultiInputResource },

  createGraph(inputCollections: TwoNumInputs) {
    return {
      input1: inputCollections.input1.map(
        MapMultiInputAsync,
        inputCollections.input2,
      ),
      input2: inputCollections.input2,
    };
  },
};

//// testAsyncInResource

/**
 * The mapper is attached by the resource rather than in createGraph, so the cascade
 * that runs it starts from createResource, not from update -- a different write path.
 */
class AsyncInResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input.map(MapDoubleAsync);
  }
}

const asyncInResourceService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { inResource: AsyncInResource },

  createGraph(inputCollections: Input_NN) {
    return inputCollections;
  },
};

//// testAsyncInitialData

/**
 * Non-empty initialData: the async mapper runs during initService itself, so the
 * suspension has to make it out of SkipRuntime_initService for the replay to happen.
 */
class AsyncInitialDataResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncInitialDataService = {
  inputs: {
    input: new InputDefinition<number, number>([
      [1, [0]],
      [2, [0]],
    ]),
  },
  resources: { initialData: AsyncInitialDataResource },

  createGraph(inputCollections: Input_NN) {
    return { input: inputCollections.input.map(MapDoubleAsync) };
  },
};

//// testAsyncNonDeterministic

/**
 * Bumped on every mapper run, so each replay issues a call on a key never seen before:
 * the cache can never answer it and the write can only stop on the replay bound.
 */
let nonDeterministicRuns = 0;

class MapNonDeterministicAsync
  implements Mapper<number, number, number, number>
{
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    nonDeterministicRuns++;
    return Array([key, ctx.asyncCall(DoubleAsync, nonDeterministicRuns)]);
  }
}

class NonDeterministicResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncNonDeterministicService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { nonDeterministic: NonDeterministicResource },

  createGraph(inputCollections: Input_NN) {
    return { input: inputCollections.input.map(MapNonDeterministicAsync) };
  },
};

//// testAsyncDistinctConstructorsSameName

// Two distinct constructors that share the class name "Lookup" (e.g. exported by
// different modules). Async identity is derived from the constructor, so the two
// must not share a cached result even though their names and params are identical.
const LookupA = class Lookup implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    countAsyncCall("LookupA", key);
    await new Promise((resolve) => setTimeout(resolve, 1));
    return key + 10;
  }
};

const LookupB = class Lookup implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    countAsyncCall("LookupB", key);
    await new Promise((resolve) => setTimeout(resolve, 1));
    return key + 100;
  }
};

class MapSameNameAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    const a = ctx.asyncCall(LookupA, key);
    const b = ctx.asyncCall(LookupB, key);
    return Array([key, a + b]);
  }
}

class SameNameResource implements Resource<Input_NN> {
  instantiate(collections: Input_NN): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncSameNameService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { sameName: SameNameResource },

  createGraph(inputCollections: Input_NN) {
    return { input: inputCollections.input.map(MapSameNameAsync) };
  },
};

//// testAsyncConcurrentWriteIsolation

type TwoBadInputs = {
  input: EagerCollection<number, number>;
  bad: EagerCollection<number, number>;
};

// Returns a different value on every run, so a lost cache entry is observable:
// if a replay re-runs this call, the write's result changes.
let firstRuns = 0;

class FirstAsync implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    countAsyncCall("First", key);
    await new Promise((resolve) => setTimeout(resolve, 1));
    firstRuns++;
    return firstRuns * 10;
  }
}

// Blocks on a gate, so concurrent writes can overlap deterministically while
// an earlier write is parked mid-replay with pending calls.
let gateStarted: (() => void) | null = null;
let gateReleases: (() => void)[] = [];

function createGate(): Promise<void> {
  return new Promise<void>((resolve) => {
    gateStarted = resolve;
  });
}

function releaseGate(): void {
  const releases = gateReleases;
  gateReleases = [];
  for (const r of releases) {
    r();
  }
}

class GatedAsync implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    countAsyncCall("Gated", key);
    const notify = gateStarted;
    gateStarted = null;
    const done = new Promise<void>((resolve) => {
      gateReleases.push(resolve);
    });
    notify?.();
    await done;
    return key + 1;
  }
}

class MapChainedGatedAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([
      key,
      ctx.asyncCall(GatedAsync, ctx.asyncCall(FirstAsync, key)),
    ]);
  }
}

class MapBadAsync implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([key, ctx.asyncCall(FailAsync, key)]);
  }
}

class ConcurrentResource implements Resource<TwoBadInputs> {
  instantiate(collections: TwoBadInputs): EagerCollection<number, number> {
    return collections.input;
  }
}

const asyncConcurrentService = {
  inputs: {
    input: new InputDefinition<number, number>(),
    bad: new InputDefinition<number, number>(),
  },
  resources: { concurrent: ConcurrentResource },

  createGraph(inputCollections: TwoBadInputs) {
    return {
      input: inputCollections.input.map(MapChainedGatedAsync),
      bad: inputCollections.bad.map(MapBadAsync),
    };
  },
};

const asyncDisjointGatedService = {
  inputs: {
    inputA: new InputDefinition<number, number>(),
    inputB: new InputDefinition<number, number>(),
  },
  resources: { isoA: IsoAResource, isoB: IsoBResource },

  createGraph(inputCollections: TwoInputs) {
    return {
      inputA: inputCollections.inputA.map(MapChainedGatedAsync),
      inputB: inputCollections.inputB.map(MapIsoB),
    };
  },
};

class ReloadAllChanges implements ChangeManager {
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
    return true;
  }

  needReducerReload(_name: string): boolean {
    return false;
  }

  needLazyComputeReload(_name: string): boolean {
    return false;
  }
}

class MapReloadedPlusHundred implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    values: Values<number>,
    ctx: Context,
  ): Iterable<[number, number]> {
    return Array([
      key,
      values.getUnique() + ctx.asyncCall(DoubleAsync, key) + 100,
    ]);
  }
}

const asyncReloadedService = {
  inputs: {
    input: new InputDefinition<number, number>(),
    bad: new InputDefinition<number, number>(),
  },
  resources: { concurrent: ConcurrentResource },

  createGraph(inputCollections: TwoBadInputs) {
    return {
      input: inputCollections.input.map(MapReloadedPlusHundred),
      bad: inputCollections.bad.map(MapBadAsync),
    };
  },
};

//// testAsyncLazyComputeRejected

class LazyAsyncCompute implements LazyCompute<number, number> {
  compute(
    _self: LazyCollection<number, number>,
    key: number,
    ctx: Context,
  ): Iterable<number> {
    return [ctx.asyncCall(DoubleAsync, key)];
  }
}

class MapReadLazyAsync implements Mapper<number, number, number, number> {
  constructor(private readonly lazy: LazyCollection<number, number>) {}

  mapEntry(key: number, _values: Values<number>): Iterable<[number, number]> {
    return Array([key, this.lazy.getUnique(key)]);
  }
}

const asyncLazyComputeService = {
  inputs: { input: new InputDefinition<number, number>() },
  resources: { asyncCall: AsyncCallResource },

  createGraph(inputCollections: Input_NN, ctx: Context) {
    const lazy = ctx.createLazyCollection(LazyAsyncCompute);
    return {
      input: inputCollections.input.map(MapReadLazyAsync, lazy),
    };
  },
};

export function initAsyncTests(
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

  it("testAsyncCall", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncCallService);
    try {
      await service.update("input", [[1, [10]]]);
      // 10 + (1 * 2)
      expect(await service.getArray("asyncCall", 1)).toEqual([12]);
      expect(asyncCallCounts.get("Double:1")).toEqual(1);

      // A second key runs its own call. Key 1 is not invalidated, so its mapper
      // does not re-run. The cache itself is cleared after each write.
      await service.update("input", [[2, [100]]]);
      expect(await service.getArray("asyncCall", 2)).toEqual([104]);
      expect(asyncCallCounts.get("Double:1")).toEqual(1);
      expect(asyncCallCounts.get("Double:2")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncChained", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncChainedService);
    try {
      await service.update("input", [[2, [0]]]);
      // (2 * 2) + 1
      expect(await service.getArray("chained", 2)).toEqual([5]);
      // PlusOne ran on 4, which only exists once Double(2) resolved and was written.
      expect(asyncCallCounts.get("Double:2")).toEqual(1);
      expect(asyncCallCounts.get("PlusOne:4")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncFail", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncFailService);
    try {
      try {
        await service.update("input", [[2, [0]]]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(
          new RegExp(/^(?:Error: )?Async call failed.$/),
        );
      }
      // The write aborted, so nothing was committed for that key.
      expect(await service.getArray("fail", 2)).toEqual([]);
      // The failed call is not cached, and the write is not replayed after a failure.
      expect(asyncCallCounts.get("Fail:2")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncDedup", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncDedupService);
    try {
      await service.update("input", [[2, [0]]]);
      expect(await service.getArray("dedupA", 2)).toEqual([4]);
      expect(await service.getArray("dedupB", 2)).toEqual([4]);
      // Two mappers asked for the same call; seenCallIds recorded it once.
      expect(asyncCallCounts.get("Double:2")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncIsolation", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncIsolationService);
    try {
      await service.update("inputA", [
        [2, [0]],
        [7, [0]],
      ]);
      await service.update("inputB", [
        [3, [0]],
        [7, [0]],
      ]);

      // Each graph resolved its own keys, undisturbed by the other.
      expect(await service.getArray("isoA", 2)).toEqual([4]);
      expect(await service.getArray("isoB", 3)).toEqual([6]);
      expect(await service.getArray("isoA", 7)).toEqual([14]);
      expect(await service.getArray("isoB", 7)).toEqual([14]);

      // Within one write, a key is computed once.
      expect(asyncCallCounts.get("Double:2")).toEqual(1);
      expect(asyncCallCounts.get("Double:3")).toEqual(1);
      // Across two writes, it is not: the cache is scoped to one converging write.
      // If this ever drops to 1, the cache lifetime changed.
      // Mirrors doubleSevenCount == 2 in the prelude test.
      expect(asyncCallCounts.get("Double:7")).toEqual(2);
    } finally {
      await service.close();
    }
  });

  it("testAsyncSwallowed", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncSwallowService);
    try {
      await service.update("input", [[2, [0]]]);
      // The sentinel was written during the aborted pass, then discarded.
      expect(await service.getArray("swallow", 2)).toEqual([4]);
      expect(asyncCallCounts.get("Double:2")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncMultiInput", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncMultiInputService);
    try {
      // Phase 1: input2 is empty, so the sum is 10 and the async runs on it.
      await service.update("input1", [[1, [10]]]);
      expect(await service.getArray("multi", 1)).toEqual([20]);
      expect(asyncCallCounts.get("Double:10")).toEqual(1);

      // Phase 2: writing the other input re-runs the mapper with a new sum,
      // hence a new CallId and a new async call.
      await service.update("input2", [[1, [5]]]);
      expect(await service.getArray("multi", 1)).toEqual([30]);
      expect(asyncCallCounts.get("Double:15")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncInResource", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncInResourceService);
    try {
      // The key exists before the resource does: instantiating it runs the mapper,
      // which suspends inside createResource.
      await service.update("input", [[2, [0]]]);
      expect(await service.getArray("inResource", 2)).toEqual([4]);
      expect(asyncCallCounts.get("Double:2")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncInitialData", async () => {
    asyncCallCounts.clear();
    // The mapper suspends inside initService: it must come back with the pending
    // calls, be replayed, and converge before the service is returned.
    const service = await initService(asyncInitialDataService);
    try {
      expect(await service.getArray("initialData", 1)).toEqual([2]);
      expect(await service.getArray("initialData", 2)).toEqual([4]);
      expect(asyncCallCounts.get("Double:1")).toEqual(1);
      expect(asyncCallCounts.get("Double:2")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncNonDeterministic", async () => {
    asyncCallCounts.clear();
    nonDeterministicRuns = 0;
    const service = await initService(asyncNonDeterministicService);
    try {
      try {
        await service.update("input", [[2, [0]]]);
        throw new Error("Error was not thrown");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(/did not converge/);
      }
      // The write never converged, so it was aborted and nothing landed for that key.
      expect(await service.getArray("nonDeterministic", 2)).toEqual([]);
    } finally {
      await service.close();
    }
  });

  it("testAsyncDistinctConstructorsSameName", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncSameNameService);
    try {
      await service.update("input", [[1, [0]]]);
      // LookupA(1) + LookupB(1) = 11 + 101. If the two same-named constructors
      // shared a CallId, the second would be served from the first's cached
      // result and the sum would be 22.
      expect(await service.getArray("sameName", 1)).toEqual([112]);
      expect(asyncCallCounts.get("LookupA:1")).toEqual(1);
      expect(asyncCallCounts.get("LookupB:1")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  const waitForGate = (
    reachedGate: Promise<void>,
    write: Promise<void>,
  ): Promise<void> =>
    Promise.race([
      reachedGate,
      write.then(
        () => {
          throw new Error("write completed before reaching gate");
        },
        (err: unknown) => {
          throw err;
        },
      ),
    ]);

  it("testAsyncConcurrentWriteIsolation", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    const reachedGate = createGate();
    const service = await initService(asyncConcurrentService);
    let w1: Promise<void> | undefined;
    let w2: Promise<void> | undefined;
    try {
      // W1: input[1] -> First(1) -> Gated(10) -> 11. Gated blocks on the gate.
      w1 = service.update("input", [[1, [0]]]);
      await waitForGate(reachedGate, w1);
      expect(asyncCallCounts.get("Gated:10")).toEqual(1);
      // Start W2 on a different input while W1 is parked; W2 fails concurrently
      // and must not disturb W1's in-flight replay cache or result.
      w2 = service.update("bad", [[2, [0]]]);
      const w2Res = await w2.then(
        () => ({ ok: true as const }),
        (err: unknown) => ({ ok: false as const, err }),
      );
      releaseGate();
      await w1;
      expect(w2Res.ok).toEqual(false);
      if (!w2Res.ok) {
        expect(w2Res.err).toBeA(Error);
        expect((w2Res.err as Error).message).toMatchRegex(
          /^(?:Error: )?Async call failed\.$/,
        );
      }
      expect(await service.getArray("concurrent", 1)).toEqual([11]);
      // First(1) ran exactly once: W1's cache survived the concurrent write.
      expect(asyncCallCounts.get("First:1")).toEqual(1);
    } finally {
      releaseGate();
      await w1?.catch(() => {});
      await w2?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncDisjointConcurrentWrites", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    const reachedGate = createGate();
    const service = await initService(asyncDisjointGatedService);
    let w1: Promise<void> | undefined;
    try {
      // Two concurrent succeeding writes on disjoint collections run concurrently
      // and merge via DefaultForkSynchronizer without hitting ConcurrentFork().
      w1 = service.update("inputA", [[1, [0]]]);
      await waitForGate(reachedGate, w1);
      expect(asyncCallCounts.get("Gated:10")).toEqual(1);
      // W2 commits immediately while W1 is still parked on the gate.
      await service.update("inputB", [[2, [0]]]);
      expect(await service.getArray("isoB", 2)).toEqual([4]);
      releaseGate();
      await w1;
      expect(await service.getArray("isoA", 1)).toEqual([11]);
      expect(await service.getArray("isoB", 2)).toEqual([4]);
    } finally {
      releaseGate();
      await w1?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncConcurrentReloadAndUpdate", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    const reachedGate = createGate();
    const service = await initService(asyncConcurrentService);
    let w1: Promise<void> | undefined;
    try {
      w1 = service.update("input", [[1, [5]]]);
      await waitForGate(reachedGate, w1);
      // reload() commits while W1 is parked; when W1 resumes and attempts to
      // merge its stale fork, DefaultForkSynchronizer rejects it with
      // ConcurrentFork.
      await service.reload(asyncReloadedService, new ReloadAllChanges());
      releaseGate();
      const w1Res = await w1.then(
        () => ({ ok: true as const }),
        (err: unknown) => ({ ok: false as const, err }),
      );
      expect(w1Res.ok).toEqual(false);
      if (!w1Res.ok) {
        expect(w1Res.err).toBeA(Error);
        expect((w1Res.err as Error).message).toMatchRegex(
          /ConcurrentFork|concurrent forks/i,
        );
      }
      // Re-running the update after reload uses the reloaded service:
      // MapReloadedPlusHundred maps key 1 (val 5) -> 5 + 2 + 100 = 107.
      await service.update("input", [[1, [5]]]);
      expect(await service.getArray("concurrent", 1)).toEqual([107]);
    } finally {
      releaseGate();
      await w1?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncUpdateAll", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncMultiInputService);
    try {
      await service.updateAll({
        input1: [[1, [10]]],
        input2: [[1, [5]]],
      });
      // (10 + 5) * 2 = 30
      expect(await service.getArray("multi", 1)).toEqual([30]);
      expect(asyncCallCounts.get("Double:15")).toEqual(1);
    } finally {
      await service.close();
    }
  });

  it("testAsyncSameCollectionWriteOrdering", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    const service = await initService(asyncConcurrentService);
    let w1: Promise<void> | undefined;
    try {
      // Seed key 1 first so a concurrent delete mutates root on key 1.
      const seedGate = createGate();
      const seedP = service.update("input", [[1, [99]]]);
      await waitForGate(seedGate, seedP);
      releaseGate();
      await seedP;

      // W1 updates key 1 with value 0 (blocks on Gated(10) -> 11).
      const reachedGate = createGate();
      w1 = service.update("input", [[1, [0]]]);
      await waitForGate(reachedGate, w1);
      // W2 deletes key 1 on the same collection and commits while W1 is parked.
      // When W1 resumes, DefaultForkSynchronizer rejects W1's conflicting merge
      // with ForkConflict instead of silently overwriting W2's delete.
      await service.update("input", [[1, []]]);
      releaseGate();
      const w1Res = await w1.then(
        () => ({ ok: true as const }),
        (err: unknown) => ({ ok: false as const, err }),
      );
      expect(w1Res.ok).toEqual(false);
      if (!w1Res.ok) {
        expect(w1Res.err).toBeA(Error);
        expect((w1Res.err as Error).message).toMatchRegex(
          /Fork conflict|ConcurrentFork|concurrent forks/i,
        );
      }
      expect(await service.getArray("concurrent", 1)).toEqual([]);
    } finally {
      releaseGate();
      await w1?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncEntriesSnapshotOnMutation", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncCallService);
    try {
      const entries: Entry<number, number>[] = [[1, [10]]];
      const w = service.update("input", entries);
      // Mutate caller's array and values synchronously before replay finishes.
      entries[0]![1][0] = 999;
      entries.push([2, [888]]);
      await w;
      expect(await service.getArray("asyncCall", 1)).toEqual([12]);
      expect(await service.getArray("asyncCall", 2)).toEqual([]);
    } finally {
      await service.close();
    }
  });

  it("testAsyncCloseCancelsInFlightAndQueuedWrites", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    const reachedGate1 = createGate();
    const service = await initService(asyncConcurrentService);
    let closed = false;
    let w1: Promise<void> | undefined;
    let w2: Promise<void> | undefined;
    try {
      w1 = service.update("input", [[1, [0]]]);
      await waitForGate(reachedGate1, w1);
      const reachedGate2 = createGate();
      w2 = service.update("input", [[2, [0]]]);
      await waitForGate(reachedGate2, w2);
      const settled = Promise.allSettled([w1, w2]);
      await service.close();
      closed = true;
      const results = await settled;
      for (const r of results) {
        expect(r.status).toEqual("rejected");
        if (r.status === "rejected") {
          expect(r.reason).toBeA(Error);
          expect((r.reason as Error).message).toMatchRegex(
            /Service closed while async calls were pending/,
          );
        }
      }
    } finally {
      releaseGate();
      await w1?.catch(() => {});
      await w2?.catch(() => {});
      if (!closed) {
        await service.close();
      }
    }
  });

  it("testAsyncConvergentMergeResolvesNewAsyncCalls", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    const reachedGate = createGate();
    const service = await initService(asyncConvergentMergeService);
    let w1: Promise<void> | undefined;
    try {
      // W1 writes input1[1] = 10 and parks on GatedAsync(10) while input2[1] is absent.
      w1 = service.update("input1", [[1, [10]]]);
      await waitForGate(reachedGate, w1);

      // W2 writes disjoint collection input2[1] = 5 and merges first.
      await service.update("input2", [[1, [5]]]);

      // Release W1: during DefaultForkSynchronizer merge replay, input1[1]=10 now
      // sees input2[1]=5 and emits a brand-new DoubleAsync(15) call that was not
      // in W1's pre-merge asyncState. mergeAsync must resolve it and converge.
      releaseGate();
      await w1;

      expect(await service.getArray("multi", 1)).toEqual([30]);
      expect(asyncCallCounts.get("Double:15")).toEqual(1);
    } finally {
      releaseGate();
      await w1?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncPersistedConvergentMergeResolvesNewAsyncCalls", async () => {
    asyncCallCounts.clear();
    let releaseSave!: () => void;
    let markSaveEntered!: () => void;
    const saveEntered = new Promise<void>((resolve) => {
      markSaveEntered = resolve;
    });
    const saveGate = new Promise<void>((resolve) => {
      releaseSave = resolve;
    });
    const saved = new Map<number, number[]>();
    const gatedStore: Store<number, number> = {
      load(): Promise<Entry<number, number>[]> {
        return Promise.resolve(Array.from(saved.entries()));
      },
      async save(entries: Entry<number, number>[]): Promise<void> {
        markSaveEntered();
        await saveGate;
        for (const [k, vs] of entries) {
          if (vs.length === 0) saved.delete(k);
          else saved.set(k, [...vs]);
        }
      },
    };
    class MapPersistedConvergent
      implements Mapper<number, number, number, number>
    {
      constructor(private readonly other: EagerCollection<number, number>) {}

      mapEntry(
        key: number,
        values: Values<number>,
        ctx: Context,
      ): Iterable<[number, number]> {
        const v1 = values.getUnique();
        const others = this.other.getArray(key);
        const v2 = others.length > 0 ? others[0]! : 0;
        return Array([key, ctx.asyncCall(DoubleAsync, v1 + v2)]);
      }
    }
    let pushExt!: (
      entries: Entry<number, number>[],
      isInit: boolean,
    ) => Promise<void>;
    const extService: ExternalService = {
      subscribe(_instance, _resource, _params, callbacks) {
        pushExt = (entries, isInit) => callbacks.update(entries, isInit);
        return Promise.resolve();
      },
      unsubscribe() {},
      shutdown() {
        return Promise.resolve();
      },
    };
    const persistedService = {
      inputs: {
        input1: new InputDefinition<number, number>([], gatedStore),
      },
      externalServices: { ext: extService },
      resources: { multi: MultiInputResource },
      createGraph(
        inputCollections: { input1: EagerCollection<number, number> },
        ctx: Context,
      ) {
        const extCol = ctx.useExternalResource<number, number>({
          service: "ext",
          identifier: "side",
        });
        return {
          input1: inputCollections.input1.map(MapPersistedConvergent, extCol),
          input2: extCol,
        };
      },
    };
    const service = await initService(persistedService);
    let w1: Promise<void> | undefined;
    try {
      // W1 applies on its fork (resolving DoubleAsync(10)) and then pauses in
      // gatedStore.save(...) before merging into main.
      w1 = service.update("input1", [[1, [10]]]);
      await saveEntered;

      // While W1 is awaiting store I/O (holding #txCommitMutex), an external
      // CollectionWriter update advances main concurrently.
      await pushExt([[1, [5]]], false);

      // Let store.save() finish: merge() must run mergeAsync so the newly needed
      // DoubleAsync(15) call during DefaultForkSynchronizer merge converges cleanly.
      releaseSave();
      await w1;

      expect(await service.getArray("multi", 1)).toEqual([30]);
      expect(saved.get(1)).toEqual([10]);
      expect(asyncCallCounts.get("Double:15")).toEqual(1);
    } finally {
      releaseSave();
      await w1?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncCloseCancelsInFlightInstantiateResource", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    class GatedResource implements Resource<Input_NN> {
      instantiate(collections: Input_NN): EagerCollection<number, number> {
        return collections.input.map(MapChainedGatedAsync);
      }
    }
    const gatedResourceService = {
      inputs: {
        input: new InputDefinition<number, number>([[1, [0]]]),
      },
      resources: { gated: GatedResource },
      createGraph(inputCollections: Input_NN) {
        return { input: inputCollections.input };
      },
    };
    const reachedGate = createGate();
    const service = await initService(gatedResourceService);
    let closed = false;
    let req: Promise<Entry<number, number>[]> | undefined;
    try {
      req = service.getAll("gated");
      await waitForGate(
        reachedGate,
        req.then(() => undefined),
      );
      const settled = req.then(
        () => ({ ok: true as const }),
        (err: unknown) => ({ ok: false as const, err }),
      );
      await service.close();
      closed = true;
      const res = await settled;
      expect(res.ok).toEqual(false);
      if (!res.ok) {
        expect(res.err).toBeA(Error);
        expect((res.err as Error).message).toMatchRegex(
          /Service closed while async calls were pending/,
        );
      }
    } finally {
      releaseGate();
      await req?.catch(() => {});
      if (!closed) {
        await service.close();
      }
    }
  });

  it("testAsyncTransactionAbortCancelsInFlightUpdate", async () => {
    asyncCallCounts.clear();
    firstRuns = 0;
    const reachedGate = createGate();
    const service = await initService(asyncConcurrentService);
    let txUpdate: Promise<void> | undefined;
    try {
      const tx = service.startTransaction();
      txUpdate = tx.update("input", [[1, [0]]]);
      await waitForGate(reachedGate, txUpdate);
      const settled = txUpdate.then(
        () => ({ ok: true as const }),
        (err: unknown) => ({ ok: false as const, err }),
      );
      // Must not deadlock on tx.#opMutex while tx.update() is awaiting GatedAsync.
      await tx.abort();
      const res = await settled;
      expect(res.ok).toEqual(false);
      if (!res.ok) {
        expect(res.err).toBeA(Error);
        expect((res.err as Error).message).toMatchRegex(
          /was aborted while async calls were pending/,
        );
      }
      expect(tx.state).toEqual("aborted");
    } finally {
      releaseGate();
      await txUpdate?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncTransactionSnapshotsEntriesBeforeReplay", async () => {
    asyncCallCounts.clear();
    const reachedGate = createGate();
    class MapValPlusGated implements Mapper<number, number, number, number> {
      mapEntry(
        key: number,
        values: Values<number>,
        ctx: Context,
      ): Iterable<[number, number]> {
        return Array([
          key,
          values.getUnique() + ctx.asyncCall(GatedAsync, key),
        ]);
      }
    }
    const snapService = {
      inputs: { input: new InputDefinition<number, number>() },
      resources: { asyncCall: AsyncCallResource },
      createGraph(inputCollections: Input_NN) {
        return { input: inputCollections.input.map(MapValPlusGated) };
      },
    };
    const service = await initService(snapService);
    let txUpdate: Promise<void> | undefined;
    try {
      const tx = service.startTransaction();
      const entries: Entry<number, number>[] = [[1, [10]]];
      txUpdate = tx.update("input", entries);
      await waitForGate(reachedGate, txUpdate);
      // Mutate caller's entries array while tx.update() is parked on GatedAsync.
      entries[0]![1][0] = 9999;
      releaseGate();
      await txUpdate;
      // Read-your-own-writes and committed value must both reflect the snapshot (10 + (1 + 1) = 12).
      expect(await tx.getArray("asyncCall", 1)).toEqual([12]);
      const reachedCommitGate = createGate();
      const commitPromise = tx.commit();
      await waitForGate(reachedCommitGate, commitPromise);
      releaseGate();
      await commitPromise;
      expect(await service.getArray("asyncCall", 1)).toEqual([12]);
    } finally {
      releaseGate();
      await txUpdate?.catch(() => {});
      await service.close();
    }
  });

  it("testAsyncLazyComputeDoesNotInheritWriteContext", async () => {
    asyncCallCounts.clear();
    const service = await initService(asyncLazyComputeService);
    try {
      try {
        await service.update("input", [[1, [0]]]);
        throw new Error("expected LazyCompute asyncCall to reject");
      } catch (e: unknown) {
        expect(e).toBeA(Error);
        expect((e as Error).message).toMatchRegex(/outside of a write/);
      }
    } finally {
      await service.close();
    }
  });

  it("testAsyncReentrantMutatingCallsRejectedWithoutDeadlock", async () => {
    let activeService: ServiceInstance | null = null;
    let mode: "sync-update" | "async-update" | "reload" | "close" =
      "sync-update";
    const saved = new Map<number, number[]>();
    const memStore: Store<number, number> = {
      load: () => Promise.resolve(Array.from(saved.entries())),
      save: (entries) => {
        for (const [k, vs] of entries) {
          if (vs.length === 0) saved.delete(k);
          else saved.set(k, [...vs]);
        }
        return Promise.resolve();
      },
    };
    class ReentrantAsync implements AsyncFunction<number, number> {
      async compute(key: number): Promise<number> {
        const svc = activeService!;
        if (mode === "sync-update") {
          await svc.update("input", [[99, [1]]]);
        } else if (mode === "async-update") {
          await new Promise((resolve) => setTimeout(resolve, 1));
          await svc.update("input", [[99, [1]]]);
        } else if (mode === "reload") {
          await new Promise((resolve) => setTimeout(resolve, 1));
          await svc.reload(reentrantService, new ReloadAllChanges());
        } else {
          await new Promise((resolve) => setTimeout(resolve, 1));
          await svc.close();
        }
        return key;
      }
    }
    class MapReentrant implements Mapper<number, number, number, number> {
      mapEntry(
        key: number,
        _values: Values<number>,
        ctx: Context,
      ): Iterable<[number, number]> {
        return [[key, ctx.asyncCall(ReentrantAsync, key)]];
      }
    }
    const reentrantService = {
      inputs: { input: new InputDefinition<number, number>([], memStore) },
      resources: { asyncCall: AsyncCallResource },
      createGraph(inputCollections: Input_NN) {
        return { input: inputCollections.input.map(MapReentrant) };
      },
    };
    const service = await initService(reentrantService);
    activeService = service;
    try {
      for (const nextMode of [
        "sync-update",
        "async-update",
        "reload",
        "close",
      ] as const) {
        mode = nextMode;
        try {
          await service.update("input", [[1, [10]]]);
          throw new Error(`expected re-entrant ${nextMode} to reject`);
        } catch (e: unknown) {
          expect(e).toBeA(Error);
          expect((e as Error).message).toMatchRegex(/re-entrantly/);
        }
      }
    } finally {
      activeService = null;
      await service.close();
    }
  });

  // Embedded NUL bytes in AsyncFunction keys and parameters must not be
  // truncated across the native N-API Skip -> JS AsyncCache lookup boundary.
  it("Async call preserves embedded NUL bytes in keys and parameters", async () => {
    class TagAsync implements AsyncFunction<string, string> {
      constructor(private readonly tag: string) {}

      async compute(key: string): Promise<string> {
        await new Promise((resolve) => setTimeout(resolve, 1));
        return `${this.tag}:${key.length}:${key}`;
      }
    }
    class MapNulAsync implements Mapper<string, string, string, string> {
      mapEntry(
        key: string,
        _values: Values<string>,
        ctx: Context,
      ): Iterable<[string, string]> {
        const a = ctx.asyncCall(TagAsync, key, "p\u0000one");
        const b = ctx.asyncCall(TagAsync, key, "p\u0000two");
        return [[key, `${a}|${b}`]];
      }
    }
    type Input_SS = { input: EagerCollection<string, string> };
    class StrResource implements Resource<Input_SS> {
      instantiate(collections: Input_SS): EagerCollection<string, string> {
        return collections.input;
      }
    }
    const nulService = {
      inputs: { input: new InputDefinition<string, string>() },
      resources: { res: StrResource },
      createGraph(inputCollections: Input_SS) {
        return { input: inputCollections.input.map(MapNulAsync) };
      },
    };
    const service = await initService(nulService);
    try {
      await service.update("input", [
        ["k\u0000alpha", ["1"]],
        ["k\u0000beta", ["2"]],
      ]);
      const r1 = await service.getArray("res", "k\u0000alpha");
      const r2 = await service.getArray("res", "k\u0000beta");
      expect(r1).toEqual([
        "p\u0000one:7:k\u0000alpha|p\u0000two:7:k\u0000alpha",
      ]);
      expect(r2).toEqual(["p\u0000one:6:k\u0000beta|p\u0000two:6:k\u0000beta"]);
    } finally {
      await service.close();
    }
  });
}
