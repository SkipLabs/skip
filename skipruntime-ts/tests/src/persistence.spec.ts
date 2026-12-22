import { describe, it } from "node:test";
import { expect } from "chai";
import {
  AsyncMutex,
  canonicalJsonStringify,
  InputDefinition,
  PersistenceCoordinator,
  SkipPersistenceError,
  type Context,
  type EagerCollection,
  type Entry,
  type Json,
  type PivotStore,
  type Resource,
  type ServiceInstance,
  type SkipService,
  type Store,
  type TwoPhaseStore,
} from "@skipruntime/core";
import { initService as initNativeService } from "@skipruntime/native";
import { initService as initWasmService } from "@skipruntime/wasm";

function applyEntries(
  state: Map<string, [Json, Json[]]>,
  entries: Entry<Json, Json>[],
): void {
  for (const [key, values] of entries) {
    const k = JSON.stringify(key);
    if (values.length === 0) {
      state.delete(k);
    } else {
      state.set(k, [key, values.slice()]);
    }
  }
}

function entriesFromMap(
  state: Map<string, [Json, Json[]]>,
): Entry<Json, Json>[] {
  return Array.from(state.values()).map(([k, vs]) => [k, vs.slice()]);
}

class MemoryStore implements Store<Json, Json> {
  readonly data = new Map<string, [Json, Json[]]>();
  failNextSave = false;
  saveCalls = 0;

  constructor(initial: Entry<Json, Json>[] = []) {
    applyEntries(this.data, initial);
  }

  load(): Promise<Entry<Json, Json>[]> {
    return Promise.resolve(entriesFromMap(this.data));
  }

  save(entries: Entry<Json, Json>[]): Promise<void> {
    this.saveCalls++;
    if (this.failNextSave) {
      this.failNextSave = false;
      return Promise.reject(new Error("Simulated store save failure"));
    }
    applyEntries(this.data, entries);
    return Promise.resolve();
  }
}

class MemoryTwoPhaseStore implements TwoPhaseStore<Json, Json> {
  readonly data = new Map<string, [Json, Json[]]>();
  readonly prepared = new Map<string, Entry<Json, Json>[]>();
  failPrepare = false;
  failCommitCount = 0;
  failCommitAlways = false;
  prepareCalls = 0;
  commitCalls = 0;
  abortCalls = 0;

  constructor(initial: Entry<Json, Json>[] = []) {
    applyEntries(this.data, initial);
  }

  load(): Promise<Entry<Json, Json>[]> {
    return Promise.resolve(entriesFromMap(this.data));
  }

  prepare(txId: string, entries: Entry<Json, Json>[]): Promise<void> {
    this.prepareCalls++;
    if (this.failPrepare) {
      return Promise.reject(new Error("Simulated prepare failure"));
    }
    this.prepared.set(
      txId,
      entries.map(([k, vs]) => [k, vs.slice()]),
    );
    return Promise.resolve();
  }

  commit(txId: string): Promise<void> {
    this.commitCalls++;
    if (this.failCommitAlways) {
      return Promise.reject(new Error("Simulated persistent commit failure"));
    }
    if (this.failCommitCount > 0) {
      this.failCommitCount--;
      return Promise.reject(new Error("Simulated transient commit failure"));
    }
    const entries = this.prepared.get(txId);
    if (entries) {
      applyEntries(this.data, entries);
      this.prepared.delete(txId);
    }
    return Promise.resolve();
  }

  abort(txId: string): Promise<void> {
    this.abortCalls++;
    this.prepared.delete(txId);
    return Promise.resolve();
  }

  listPrepared(): Promise<string[]> {
    return Promise.resolve(Array.from(this.prepared.keys()));
  }
}

class MemoryPivotStore implements PivotStore {
  readonly committed = new Set<string>();
  readonly pending = new Set<string>();
  readonly collections = new Map<string, Map<string, [Json, Json[]]>>();
  failRecordCommit = false;
  recordCommitCalls = 0;
  markDoneCalls = 0;

  recordCommit(
    txId: string,
    localWrites?: Record<string, Entry<Json, Json>[]>,
  ): Promise<void> {
    this.recordCommitCalls++;
    if (this.failRecordCommit) {
      return Promise.reject(new Error("Simulated pivot commit failure"));
    }
    if (localWrites) {
      for (const [name, entries] of Object.entries(localWrites)) {
        let col = this.collections.get(name);
        if (!col) {
          col = new Map();
          this.collections.set(name, col);
        }
        applyEntries(col, entries);
      }
    }
    this.committed.add(txId);
    this.pending.add(txId);
    return Promise.resolve();
  }

  isCommitted(txId: string): Promise<boolean> {
    return Promise.resolve(this.committed.has(txId));
  }

  markDone(txId: string): Promise<void> {
    this.markDoneCalls++;
    this.pending.delete(txId);
    return Promise.resolve();
  }

  pendingCommits(): Promise<string[]> {
    return Promise.resolve(Array.from(this.pending));
  }

  load(collection: string): Promise<Entry<Json, Json>[]> {
    const col = this.collections.get(collection);
    return Promise.resolve(col ? entriesFromMap(col) : []);
  }
}

class CollectionResource
  implements Resource<Record<string, EagerCollection<Json, Json>>>
{
  private readonly name: string;

  constructor(params: Json) {
    this.name = typeof params === "string" ? params : "";
  }

  instantiate(
    collections: Record<string, EagerCollection<Json, Json>>,
    _context: Context,
  ): EagerCollection<Json, Json> {
    return collections[this.name]!;
  }
}

describe("PersistenceCoordinator unit tests", () => {
  it("distinguishes NaN, Infinity, -Infinity, null, and string tokens in canonicalJsonStringify", () => {
    const tokens = [
      canonicalJsonStringify(Number.NaN),
      canonicalJsonStringify(Number.POSITIVE_INFINITY),
      canonicalJsonStringify(Number.NEGATIVE_INFINITY),
      canonicalJsonStringify(null),
      canonicalJsonStringify("NaN"),
      canonicalJsonStringify("Infinity"),
      canonicalJsonStringify("-Infinity"),
    ];
    expect(new Set(tokens).size).to.equal(tokens.length);
    expect(canonicalJsonStringify([Number.NaN])).to.not.equal(
      canonicalJsonStringify([null]),
    );
    expect(canonicalJsonStringify({ a: Number.NaN })).to.not.equal(
      canonicalJsonStringify({ a: null }),
    );
    expect(
      canonicalJsonStringify({ b: 2, a: Number.POSITIVE_INFINITY }),
    ).to.equal(canonicalJsonStringify({ a: Number.POSITIVE_INFINITY, b: 2 }));
  });

  it("serializes AsyncMutex tasks in FIFO order", async () => {
    const mutex = new AsyncMutex();
    const order: number[] = [];
    const tasks = [1, 2, 3].map((n) =>
      mutex.runExclusive(async () => {
        order.push(n);
        await new Promise((r) => setTimeout(r, (4 - n) * 5));
        order.push(n * 10);
      }),
    );
    await Promise.all(tasks);
    expect(order).to.deep.equal([1, 10, 2, 20, 3, 30]);
  });

  it("rejects pivot collection without pivotStore", () => {
    const service = {
      inputs: { a: new InputDefinition([], "pivot") },
      resources: {},
      createGraph: (inputs: Record<string, EagerCollection<Json, Json>>) =>
        inputs,
    };
    expect(() => new PersistenceCoordinator(service)).to.throw(
      SkipPersistenceError,
    );
  });

  it("handles prototype-named pivot collections without dropping writes", async () => {
    const pivot = new MemoryPivotStore();
    const service = {
      pivotStore: pivot,
      inputs: Object.fromEntries([
        ["__proto__", new InputDefinition<Json, Json>([], "pivot")],
      ]),
      resources: {},
      createGraph: (inputs: Record<string, EagerCollection<Json, Json>>) =>
        inputs,
    };
    const coord = new PersistenceCoordinator(service);
    const collections = Object.fromEntries([
      ["__proto__", [["k1", ["v1"]]] as Entry<Json, Json>[]],
    ]);
    await coord.executeWrite(collections, {
      apply: () => Promise.resolve(collections),
      merge: () => {},
      abort: () => {},
    });
    expect(await pivot.load("__proto__")).to.deep.equal([["k1", ["v1"]]]);
  });

  it("rejects multiple TwoPhaseStore collections without pivotStore", () => {
    const service = {
      inputs: {
        a: new InputDefinition([], new MemoryTwoPhaseStore()),
        b: new InputDefinition([], new MemoryTwoPhaseStore()),
      },
      resources: {},
      createGraph: (inputs: Record<string, EagerCollection<Json, Json>>) =>
        inputs,
    };
    expect(() => new PersistenceCoordinator(service)).to.throw(
      SkipPersistenceError,
    );
  });

  it("rejects multi-collection atomic write involving a non-2PC Store", async () => {
    const pivot = new MemoryPivotStore();
    const service = {
      pivotStore: pivot,
      inputs: {
        a: new InputDefinition([], new MemoryStore()),
        b: new InputDefinition([], "pivot"),
      },
      resources: {},
      createGraph: (inputs: Record<string, EagerCollection<Json, Json>>) =>
        inputs,
    };
    const coord = new PersistenceCoordinator(service);
    let err: unknown = null;
    try {
      await coord.executeWrite(
        { a: [["k", [1]]], b: [["k", [2]]] },
        {
          apply: () => Promise.resolve(undefined),
          merge: () => {},
          abort: () => {},
        },
      );
    } catch (e: unknown) {
      err = e;
    }
    expect(err).to.be.instanceOf(SkipPersistenceError);
  });

  it("retries transient secondary commit failures with backoff", async () => {
    const pivot = new MemoryPivotStore();
    const s1 = new MemoryTwoPhaseStore();
    s1.failCommitCount = 2;
    const service = {
      pivotStore: pivot,
      inputs: { a: new InputDefinition([], s1) },
      resources: {},
      createGraph: (inputs: Record<string, EagerCollection<Json, Json>>) =>
        inputs,
    };
    const coord = new PersistenceCoordinator(service, {
      maxCommitRetries: 3,
      baseRetryDelayMs: 1,
      reconcileIntervalMs: 0,
    });
    let merged = false;
    await coord.executeWrite(
      { a: [["k1", [42]]] },
      {
        apply: () => Promise.resolve(undefined),
        merge: () => {
          merged = true;
        },
        abort: () => {},
      },
    );
    expect(merged).to.equal(true);
    expect(s1.commitCalls).to.equal(3);
    expect(await s1.load()).to.deep.equal([["k1", [42]]]);
    expect(await pivot.pendingCommits()).to.deep.equal([]);
    await coord.close();
  });

  it("rejects partial TwoPhaseStore, missing listPrepared, duplicate instances, and invalid options", () => {
    const pivot = new MemoryPivotStore();
    const shared = new MemoryTwoPhaseStore();
    const partialStore = {
      load: () => Promise.resolve([]),
      prepare: () => Promise.resolve(),
    } as unknown as TwoPhaseStore<Json, Json>;
    const noListPrepared = {
      load: () => Promise.resolve([]),
      prepare: () => Promise.resolve(),
      commit: () => Promise.resolve(),
      abort: () => Promise.resolve(),
    } as unknown as TwoPhaseStore<Json, Json>;

    expect(
      () =>
        new PersistenceCoordinator({
          pivotStore: pivot,
          inputs: { a: new InputDefinition([], partialStore) },
        }),
    ).to.throw(SkipPersistenceError);

    expect(
      () =>
        new PersistenceCoordinator({
          pivotStore: pivot,
          inputs: { a: new InputDefinition([], noListPrepared) },
        }),
    ).to.throw(SkipPersistenceError);

    expect(
      () =>
        new PersistenceCoordinator({
          pivotStore: pivot,
          inputs: {
            a: new InputDefinition([], shared),
            b: new InputDefinition([], shared),
          },
        }),
    ).to.throw(SkipPersistenceError);

    expect(
      () =>
        new PersistenceCoordinator(
          { pivotStore: pivot, inputs: {} },
          { maxCommitRetries: -1 },
        ),
    ).to.throw(SkipPersistenceError);
  });

  it("completes Phase 2 without aborting participants when pivot.recordCommit throws after persisting", async () => {
    const pivot = new MemoryPivotStore();
    const origRecordCommit = pivot.recordCommit.bind(pivot);
    pivot.recordCommit = async (txId, localWrites) => {
      await origRecordCommit(txId, localWrites);
      throw new Error("Simulated timeout after durable pivot commit");
    };
    const s1 = new MemoryTwoPhaseStore();
    const coord = new PersistenceCoordinator(
      {
        pivotStore: pivot,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext: new InputDefinition([], s1),
        },
      },
      { reconcileIntervalMs: 0 },
    );
    let merged = 0;
    let aborted = 0;
    await coord.executeWrite(
      { local: [["a", [1]]], ext: [["b", [2]]] },
      {
        apply: () => Promise.resolve(undefined),
        merge: () => {
          merged++;
        },
        abort: () => {
          aborted++;
        },
      },
    );
    expect(merged).to.equal(1);
    expect(aborted).to.equal(0);
    expect(s1.abortCalls).to.equal(0);
    expect(await s1.load()).to.deep.equal([["b", [2]]]);
    await coord.close();
  });

  it("never double-merges or wedges writes when pivot.markDone fails during drainPendingCommits", async () => {
    const pivot = new MemoryPivotStore();
    pivot.markDone = () =>
      Promise.reject(new Error("Simulated markDone error"));
    const s1 = new MemoryTwoPhaseStore();
    s1.failCommitAlways = true;
    const coord = new PersistenceCoordinator(
      {
        pivotStore: pivot,
        inputs: { a: new InputDefinition([], s1) },
      },
      { maxCommitRetries: 0, baseRetryDelayMs: 0, reconcileIntervalMs: 0 },
    );
    let mergeCalls = 0;
    let failed = false;
    try {
      await coord.executeWrite(
        { a: [["k1", [1]]] },
        {
          apply: () => Promise.resolve(undefined),
          merge: () => {
            mergeCalls++;
          },
          abort: () => {},
        },
      );
    } catch (_: unknown) {
      failed = true;
    }
    expect(failed).to.equal(true);
    expect(coord.hasPendingCommits()).to.equal(true);

    s1.failCommitAlways = false;
    await coord.drainPendingCommits();
    expect(mergeCalls).to.equal(1);
    expect(coord.hasPendingCommits()).to.equal(false);

    // Subsequent writes succeed cleanly despite markDone failing.
    await coord.executeWrite(
      { a: [["k2", [2]]] },
      {
        apply: () => Promise.resolve(undefined),
        merge: () => {
          mergeCalls++;
        },
        abort: () => {},
      },
    );
    expect(mergeCalls).to.equal(2);
    await coord.close();
  });
});

function initPersistenceIntegrationTests(
  name: string,
  initService: (
    service: SkipService<
      Record<string, InputDefinition<Json, Json>>,
      Record<string, EagerCollection<Json, Json>>
    >,
  ) => Promise<ServiceInstance>,
): void {
  describe(`${name} persistence integration`, () => {
    it("loads and saves a single simple Store and aborts fork on save failure", async () => {
      const store = new MemoryStore([["init", [1]]]);
      const service = await initService({
        inputs: { items: new InputDefinition([], store) },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await service.getAll("col", "items")).to.deep.equal([
          ["init", [1]],
        ]);

        await service.update("items", [["k1", [10]]]);
        expect(await service.getAll("col", "items")).to.deep.equal([
          ["init", [1]],
          ["k1", [10]],
        ]);
        expect(await store.load()).to.deep.equal([
          ["init", [1]],
          ["k1", [10]],
        ]);

        store.failNextSave = true;
        let failed = false;
        try {
          await service.update("items", [["k2", [20]]]);
        } catch (_: unknown) {
          failed = true;
        }
        expect(failed).to.equal(true);
        // Fork was aborted: k2 is not visible in Skip or store.
        expect(await service.getAll("col", "items")).to.deep.equal([
          ["init", [1]],
          ["k1", [10]],
        ]);
      } finally {
        await service.close();
      }
    });

    it("executes atomic multi-store 2PC across pivot + two secondary stores", async () => {
      const pivot = new MemoryPivotStore();
      const s1 = new MemoryTwoPhaseStore();
      const s2 = new MemoryTwoPhaseStore();

      const service = await initService({
        pivotStore: pivot,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext1: new InputDefinition([], s1),
          ext2: new InputDefinition([], s2),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        await service.updateAll({
          local: [["a", [1]]],
          ext1: [["b", [2]]],
          ext2: [["c", [3]]],
        });
        expect(await service.getAll("col", "local")).to.deep.equal([
          ["a", [1]],
        ]);
        expect(await service.getAll("col", "ext1")).to.deep.equal([["b", [2]]]);
        expect(await service.getAll("col", "ext2")).to.deep.equal([["c", [3]]]);
        expect(await pivot.load("local")).to.deep.equal([["a", [1]]]);
        expect(await s1.load()).to.deep.equal([["b", [2]]]);
        expect(await s2.load()).to.deep.equal([["c", [3]]]);
        expect(await pivot.pendingCommits()).to.deep.equal([]);

        // Failure during prepare of s2 aborts s1, leaves pivot & Skip untouched.
        s2.failPrepare = true;
        let prepFailed = false;
        try {
          await service.updateAll({
            local: [["a", [100]]],
            ext1: [["b", [200]]],
            ext2: [["c", [300]]],
          });
        } catch (_: unknown) {
          prepFailed = true;
        }
        s2.failPrepare = false;
        expect(prepFailed).to.equal(true);
        expect(s1.abortCalls).to.equal(1);
        expect(await s1.listPrepared()).to.deep.equal([]);
        expect(await service.getAll("col", "local")).to.deep.equal([
          ["a", [1]],
        ]);
        expect(await service.getAll("col", "ext1")).to.deep.equal([["b", [2]]]);

        // Failure during pivot.recordCommit aborts both s1 and s2 & Skip fork.
        pivot.failRecordCommit = true;
        let pivotFailed = false;
        try {
          await service.updateAll({
            local: [["a", [101]]],
            ext1: [["b", [201]]],
            ext2: [["c", [301]]],
          });
        } catch (_: unknown) {
          pivotFailed = true;
        }
        pivot.failRecordCommit = false;
        expect(pivotFailed).to.equal(true);
        expect(await s1.listPrepared()).to.deep.equal([]);
        expect(await s2.listPrepared()).to.deep.equal([]);
        expect(await service.getAll("col", "local")).to.deep.equal([
          ["a", [1]],
        ]);
        expect(await service.getAll("col", "ext2")).to.deep.equal([["c", [3]]]);
      } finally {
        await service.close();
      }
    });

    it("blocks subsequent writes on secondary commit failure after pivot commit and reconciles via drainPendingCommits", async () => {
      const pivot = new MemoryPivotStore();
      const s1 = new MemoryTwoPhaseStore();
      const s2 = new MemoryTwoPhaseStore();

      const service = await initService({
        pivotStore: pivot,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext1: new InputDefinition([], s1),
          ext2: new InputDefinition([], s2),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        // Initial committed write.
        await service.updateAll({
          local: [["k", [1]]],
          ext1: [["k", [1]]],
          ext2: [["k", [1]]],
        });

        // Secondary s2 fails commit persistently after pivot has committed.
        s2.failCommitAlways = true;
        let commitErr: unknown = null;
        try {
          await service.updateAll({
            local: [["k", [2]]],
            ext1: [["k", [2]]],
            ext2: [["k", [2]]],
          });
        } catch (e: unknown) {
          commitErr = e;
        }
        expect(commitErr).to.be.instanceOf(SkipPersistenceError);

        // Pivot committed and remains pending; Skip readers still see old consistent state.
        expect((await pivot.pendingCommits()).length).to.equal(1);
        expect(await service.getAll("col", "local")).to.deep.equal([
          ["k", [1]],
        ]);

        // Subsequent persisted writes are blocked until pending commit is drained.
        let blockedErr: unknown = null;
        try {
          await service.update("local", [["k", [3]]]);
        } catch (e: unknown) {
          blockedErr = e;
        }
        expect(blockedErr).to.be.instanceOf(SkipPersistenceError);

        // Bring s2 back online and drain pending commits.
        s2.failCommitAlways = false;
        await service.drainPendingCommits();

        // Now s2 committed, Skip fork merged, pivot marked done, writes unblocked.
        expect(await pivot.pendingCommits()).to.deep.equal([]);
        expect(await s2.load()).to.deep.equal([["k", [2]]]);
        expect(await service.getAll("col", "local")).to.deep.equal([
          ["k", [2]],
        ]);
        expect(await service.getAll("col", "ext2")).to.deep.equal([["k", [2]]]);

        await service.update("local", [["k", [3]]]);
        expect(await service.getAll("col", "local")).to.deep.equal([
          ["k", [3]],
        ]);
      } finally {
        await service.close();
      }
    });

    it("recovers committed and uncommitted prepared transactions on startup", async () => {
      const pivot = new MemoryPivotStore();
      const s1 = new MemoryTwoPhaseStore([["base", [0]]]);

      // Simulate crash state before startup:
      // - tx-committed: recorded on pivot + prepared on s1 -> must be committed.
      // - tx-orphaned: NOT on pivot + prepared on s1 -> must be aborted.
      await s1.prepare("tx-committed", [["k_ok", [100]]]);
      await pivot.recordCommit("tx-committed", { local: [["p_ok", [200]]] });
      await s1.prepare("tx-orphaned", [["k_bad", [999]]]);

      const service = await initService({
        pivotStore: pivot,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext1: new InputDefinition([], s1),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await pivot.pendingCommits()).to.deep.equal([]);
        expect(await s1.listPrepared()).to.deep.equal([]);
        expect(await service.getAll("col", "local")).to.deep.equal([
          ["p_ok", [200]],
        ]);
        expect(await service.getAll("col", "ext1")).to.deep.equal([
          ["base", [0]],
          ["k_ok", [100]],
        ]);
      } finally {
        await service.close();
      }
    });

    it("serializes concurrent persisted writes without await while reads remain unblocked", async () => {
      const pivot = new MemoryPivotStore();
      const service = await initService({
        pivotStore: pivot,
        inputs: {
          local: new InputDefinition([], "pivot"),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        // Fire 5 concurrent updates to the SAME key without awaiting between them.
        const writes = [1, 2, 3, 4, 5].map((v) =>
          service.update("local", [["shared", [v]]]),
        );
        const midRead = service.getAll("col", "local");
        await Promise.all([...writes, midRead]);

        expect(await service.getAll("col", "local")).to.deep.equal([
          ["shared", [5]],
        ]);
        expect(await pivot.load("local")).to.deep.equal([["shared", [5]]]);
      } finally {
        await service.close();
      }
    });

    it("normalizes entries through CJSON before passing them to stores", async () => {
      const store = new MemoryStore();
      const service = await initService({
        inputs: { items: new InputDefinition([], store) },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        // Insert with unsorted object keys and undefined field value.
        const mutableVal: Record<string, Json> = { z: 1, a: 2 };
        await service.update("items", [
          [{ b: 2, a: 1 }, [mutableVal, { x: undefined as unknown as Json }]],
        ]);
        // Mutating caller object after update must not affect persisted data.
        mutableVal["z"] = 999;

        const saved = await store.load();
        expect(saved.length).to.equal(1);
        const [savedKey, savedValues] = saved[0]!;
        expect(Object.keys(savedKey as Record<string, Json>)).to.deep.equal([
          "a",
          "b",
        ]);
        expect(savedValues).to.deep.equal([{ a: 2, z: 1 }, { x: null }]);

        // Updating the same logical key with keys in a different order must
        // match the same canonicalized key in the store.
        await service.update("items", [[{ a: 1, b: 2 }, ["updated"]]]);
        expect(await store.load()).to.deep.equal([
          [{ a: 1, b: 2 }, ["updated"]],
        ]);
      } finally {
        await service.close();
      }
    });
    it("blocks non-persisted writes during degraded mode so pending mixed 2PC fork can still drain", async () => {
      const pivot = new MemoryPivotStore();
      const s1 = new MemoryTwoPhaseStore();
      const service = await initService({
        pivotStore: pivot,
        inputs: {
          persisted: new InputDefinition([], s1),
          ephemeral: new InputDefinition([]),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        s1.failCommitAlways = true;
        let mixedErr: unknown = null;
        try {
          await service.updateAll({
            persisted: [["p1", [1]]],
            ephemeral: [["e1", [1]]],
          });
        } catch (ex: unknown) {
          mixedErr = ex;
        }
        expect(mixedErr).to.be.instanceOf(SkipPersistenceError);

        // Non-persisted writes must also be blocked while the mixed 2PC fork is pending.
        let ephErr: unknown = null;
        try {
          await service.update("ephemeral", [["e1", [2]]]);
        } catch (ex: unknown) {
          ephErr = ex;
        }
        expect(ephErr).to.be.instanceOf(SkipPersistenceError);

        // Once the secondary store recovers, drainPendingCommits() merges cleanly.
        s1.failCommitAlways = false;
        await service.drainPendingCommits();
        expect(await service.getAll("col", "persisted")).to.deep.equal([
          ["p1", [1]],
        ]);
        expect(await service.getAll("col", "ephemeral")).to.deep.equal([
          ["e1", [1]],
        ]);
      } finally {
        await service.close();
      }
    });
  });
}

initPersistenceIntegrationTests("Wasm", initWasmService);
initPersistenceIntegrationTests("Native", initNativeService);
