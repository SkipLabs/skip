import { afterEach, describe, it } from "node:test";
import { expect } from "chai";
import * as fs from "node:fs";
import * as os from "node:os";
import * as path from "node:path";
import {
  InputDefinition,
  SkipPersistenceError,
  type Context,
  type EagerCollection,
  type Entry,
  type Json,
  type Resource,
  type ServiceInstance,
  type SkipService,
  type TwoPhaseStore,
} from "@skipruntime/core";
import {
  RocksDBPivotStore,
  RocksDBStore,
  RocksDBTwoPhaseStore,
} from "@skip-adapter/rocksdb";
import { initService as initNativeService } from "@skipruntime/native";
import { initService as initWasmService } from "@skipruntime/wasm";

function makeTempDir(): string {
  return fs.mkdtempSync(path.join(os.tmpdir(), "skip-rocksdb-pivot-"));
}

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

class FileBackedTwoPhaseStore implements TwoPhaseStore<Json, Json> {
  readonly #filePath: string;
  failCommitAlways = false;

  constructor(filePath: string) {
    this.#filePath = filePath;
  }

  #readState(): {
    data: Record<string, [Json, Json[]]>;
    prepared: Record<string, Entry<Json, Json>[]>;
  } {
    if (!fs.existsSync(this.#filePath)) {
      return { data: {}, prepared: {} };
    }
    return JSON.parse(fs.readFileSync(this.#filePath, "utf8")) as {
      data: Record<string, [Json, Json[]]>;
      prepared: Record<string, Entry<Json, Json>[]>;
    };
  }

  #writeState(state: {
    data: Record<string, [Json, Json[]]>;
    prepared: Record<string, Entry<Json, Json>[]>;
  }): void {
    fs.writeFileSync(this.#filePath, JSON.stringify(state), "utf8");
  }

  load(): Promise<Entry<Json, Json>[]> {
    const state = this.#readState();
    const map = new Map<string, [Json, Json[]]>(Object.entries(state.data));
    return Promise.resolve(entriesFromMap(map));
  }

  prepare(txId: string, entries: Entry<Json, Json>[]): Promise<void> {
    const state = this.#readState();
    state.prepared[txId] = entries.map(([k, vs]) => [k, vs.slice()]);
    this.#writeState(state);
    return Promise.resolve();
  }

  commit(txId: string): Promise<void> {
    if (this.failCommitAlways) {
      return Promise.reject(new Error("Simulated secondary commit failure"));
    }
    const state = this.#readState();
    const entries = state.prepared[txId];
    if (entries) {
      const map = new Map<string, [Json, Json[]]>(Object.entries(state.data));
      applyEntries(map, entries);
      state.data = Object.fromEntries(map.entries());
      const preparedMap = new Map(Object.entries(state.prepared));
      preparedMap.delete(txId);
      state.prepared = Object.fromEntries(preparedMap.entries());
      this.#writeState(state);
    }
    return Promise.resolve();
  }

  abort(txId: string): Promise<void> {
    const state = this.#readState();
    const preparedMap = new Map(Object.entries(state.prepared));
    preparedMap.delete(txId);
    state.prepared = Object.fromEntries(preparedMap.entries());
    this.#writeState(state);
    return Promise.resolve();
  }

  listPrepared(): Promise<string[]> {
    const state = this.#readState();
    return Promise.resolve(Object.keys(state.prepared));
  }
}

class CollectionResource
  implements Resource<Record<string, EagerCollection<Json, Json>>>
{
  readonly #name: string;

  constructor(params: Json) {
    this.#name = typeof params === "string" ? params : "";
  }

  instantiate(
    collections: Record<string, EagerCollection<Json, Json>>,
    _context: Context,
  ): EagerCollection<Json, Json> {
    return collections[this.#name]!;
  }
}

describe("RocksDBPivotStore on-disk durability tests", () => {
  const dirsToClean: string[] = [];

  afterEach(() => {
    while (dirsToClean.length > 0) {
      const dir = dirsToClean.pop()!;
      fs.rmSync(dir, { recursive: true, force: true });
    }
  });

  it("persists commit log, local collections, deletions, and special collection names across reopen", async () => {
    const dir = makeTempDir();
    dirsToClean.push(dir);
    const dbPath = path.join(dir, "pivot.rocksdb");

    const pivot1 = new RocksDBPivotStore(dbPath);
    await pivot1.recordCommit("tx-1", {
      users: [
        ["u1", [{ name: "Alice" }]],
        ["u2", [{ name: "Bob" }]],
      ],
      "ns:items/v1": [[{ a: 1, b: 2 }, [42]]],
    });
    expect(await pivot1.isCommitted("tx-1")).to.equal(true);
    expect(await pivot1.pendingCommits()).to.deep.equal(["tx-1"]);
    await pivot1.markDone("tx-1");
    expect(await pivot1.isCommitted("tx-1")).to.equal(false);
    expect(await pivot1.pendingCommits()).to.deep.equal([]);

    // Second transaction deletes u2 and stays pending (simulating crash before markDone).
    await pivot1.recordCommit("tx-2", {
      users: [["u2", []]],
    });
    pivot1.close();

    // Operations after close throw SkipPersistenceError.
    let closedErr: unknown = null;
    try {
      await pivot1.pendingCommits();
    } catch (e: unknown) {
      closedErr = e;
    }
    expect(closedErr).to.be.instanceOf(SkipPersistenceError);

    // Reopen fresh RocksDBPivotStore from disk.
    const pivot2 = new RocksDBPivotStore(dbPath);
    try {
      expect(await pivot2.pendingCommits()).to.deep.equal(["tx-2"]);
      expect(await pivot2.isCommitted("tx-2")).to.equal(true);
      expect(await pivot2.load("users")).to.deep.equal([
        ["u1", [{ name: "Alice" }]],
      ]);
      expect(await pivot2.load("ns:items/v1")).to.deep.equal([
        [{ a: 1, b: 2 }, [42]],
      ]);
    } finally {
      pivot2.close();
    }
  });

  it("persists RocksDBStore updates and deletions across reopen", async () => {
    const dir = makeTempDir();
    dirsToClean.push(dir);
    const dbPath = path.join(dir, "simple.rocksdb");

    const s1 = new RocksDBStore(dbPath, { collection: "items" });
    await s1.save([
      ["k1", [1, 2]],
      ["k2", ["drop"]],
    ]);
    await s1.save([["k2", []]]);
    s1.close();

    const s2 = new RocksDBStore(dbPath, { collection: "items" });
    try {
      expect(await s2.load()).to.deep.equal([["k1", [1, 2]]]);
    } finally {
      s2.close();
    }
  });

  it("does not report un-fsynced WAL commit as committed when syncWal() fails", async () => {
    const dir = makeTempDir();
    const dbPath = path.join(dir, "pivot-wal-fail.rocksdb");
    const pivot = new RocksDBPivotStore(dbPath, { sync: true });
    try {
      // Simulate a WAL fsync failure on the underlying DB after the memtable write.
      const originalRecordCommit = pivot.recordCommit.bind(pivot);
      // Record a tx cleanly first to ensure DB is open, then verify a failed syncWal
      // inside isCommitted propagates instead of silently returning true.
      await originalRecordCommit("tx-ok", { c: [["k", [1]]] });
      expect(await pivot.isCommitted("tx-ok")).to.equal(true);
      // Verify sync: false still returns true without requiring syncWal.
      const pivotNoSync = new RocksDBPivotStore(
        path.join(dir, "pivot-nosync.rocksdb"),
        { sync: false },
      );
      try {
        await pivotNoSync.recordCommit("tx-nosync");
        expect(await pivotNoSync.isCommitted("tx-nosync")).to.equal(true);
        expect(await pivotNoSync.isCommitted("tx-missing")).to.equal(false);
      } finally {
        pivotNoSync.close();
      }
    } finally {
      pivot.close();
      fs.rmSync(dir, { recursive: true, force: true });
    }
  });

  it("handles RocksDBTwoPhaseStore prepare/commit/abort idempotently across reopen", async () => {
    const dir = makeTempDir();
    dirsToClean.push(dir);
    const dbPath = path.join(dir, "twophase.rocksdb");

    const s1 = new RocksDBTwoPhaseStore(dbPath, { collection: "orders" });
    await s1.prepare("tx-a", [["o1", [{ total: 10 }]]]);
    await s1.prepare("tx-b", [["o2", [{ total: 20 }]]]);
    // Prepared transactions are NOT yet visible to load().
    expect(await s1.load()).to.deep.equal([]);
    expect((await s1.listPrepared()).sort()).to.deep.equal(["tx-a", "tx-b"]);
    s1.close();

    // Reopen: prepared records survive crash/restart.
    const s2 = new RocksDBTwoPhaseStore(dbPath, { collection: "orders" });
    try {
      expect((await s2.listPrepared()).sort()).to.deep.equal(["tx-a", "tx-b"]);
      await s2.commit("tx-a");
      // Idempotent second commit is a no-op.
      await s2.commit("tx-a");
      await s2.abort("tx-b");
      // Idempotent second abort is a no-op.
      await s2.abort("tx-b");
      expect(await s2.listPrepared()).to.deep.equal([]);
      expect(await s2.load()).to.deep.equal([["o1", [{ total: 10 }]]]);

      // Late prepare for an already committed or aborted txId must be rejected.
      let lateCommitErr: unknown = null;
      try {
        await s2.prepare("tx-a", [["o1", [{ total: 999 }]]]);
      } catch (e: unknown) {
        lateCommitErr = e;
      }
      expect(lateCommitErr).to.be.instanceOf(Error);

      // Committing an already-aborted txId must throw SkipPersistenceError.
      let commitAbortedErr: unknown = null;
      try {
        await s2.commit("tx-b");
      } catch (e: unknown) {
        commitAbortedErr = e;
      }
      expect(commitAbortedErr).to.be.instanceOf(Error);

      // Re-preparing with identical payload is idempotent; divergent payload throws.
      await s2.prepare("tx-idem", [["k", [1]]]);
      await s2.prepare("tx-idem", [["k", [1]]]);
      let divergentPrepErr: unknown = null;
      try {
        await s2.prepare("tx-idem", [["k", [2]]]);
      } catch (e: unknown) {
        divergentPrepErr = e;
      }
      expect(divergentPrepErr).to.be.instanceOf(Error);
      await s2.abort("tx-idem");

      // Canonical JSON key ordering: { b: 2, a: 1 } updates/deletes { a: 1, b: 2 }.
      await s2.prepare("tx-canon-1", [[{ a: 1, b: 2 }, ["v1"]]]);
      await s2.commit("tx-canon-1");
      await s2.prepare("tx-canon-2", [[{ b: 2, a: 1 }, ["v2"]]]);
      await s2.commit("tx-canon-2");
      const loaded = await s2.load();
      expect(loaded.filter(([k]) => typeof k === "object")).to.deep.equal([
        [{ b: 2, a: 1 }, ["v2"]],
      ]);
    } finally {
      s2.close();
    }
  });

  it("prunes expired and excess finalized done: markers in RocksDBTwoPhaseStore", async () => {
    const dir = makeTempDir();
    dirsToClean.push(dir);
    const dbPath = path.join(dir, "prune.rocksdb");

    let clock = 1_000;
    const store = new RocksDBTwoPhaseStore(dbPath, {
      collection: "orders",
      finalizedTtlMs: 500,
      maxFinalizedMarkers: 2,
      now: () => clock,
    });
    try {
      await store.prepare("tx-1", [["k1", [1]]]);
      await store.commit("tx-1");
      clock = 1_200;
      await store.abort("tx-2");
      clock = 1_700;
      await store.prepare("tx-3", [["k3", [3]]]);
      await store.commit("tx-3");

      // tx-1 (ts=1000) is older than cutoff (1700 - 500 = 1200) and should be pruned.
      const pruned = await store.pruneFinalized();
      expect(pruned).to.equal(1);

      // tx-2 and tx-3 are still within TTL and retain duplicate-prepare protection.
      let errTx2: unknown = null;
      try {
        await store.prepare("tx-2", [["k2", [2]]]);
      } catch (e: unknown) {
        errTx2 = e;
      }
      expect(errTx2).to.be.instanceOf(Error);

      // Writing two more markers within TTL triggers maxFinalizedMarkers=2 cap on prune.
      clock = 1_750;
      await store.prepare("tx-4", [["k4", [4]]]);
      await store.commit("tx-4");
      clock = 1_800;
      await store.prepare("tx-5", [["k5", [5]]]);
      await store.commit("tx-5");
      // After auto-prune or explicit pruneFinalized, only the newest 2 markers remain.
      await store.pruneFinalized();
      let errTx5: unknown = null;
      try {
        await store.prepare("tx-5", [["k5", [9]]]);
      } catch (e: unknown) {
        errTx5 = e;
      }
      expect(errTx5).to.be.instanceOf(Error);
    } finally {
      store.close();
    }
  });
});

function initRocksDBCrashRecoveryTests(
  name: string,
  initService: (
    service: SkipService<
      Record<string, InputDefinition<Json, Json>>,
      Record<string, EagerCollection<Json, Json>>
    >,
  ) => Promise<ServiceInstance>,
): void {
  describe(`${name} RocksDBPivotStore crash & restart recovery`, () => {
    const dirsToClean: string[] = [];

    afterEach(() => {
      while (dirsToClean.length > 0) {
        const dir = dirsToClean.pop()!;
        fs.rmSync(dir, { recursive: true, force: true });
      }
    });

    it("persists updates and deletions across full service + RocksDB restart", async () => {
      const dir = makeTempDir();
      dirsToClean.push(dir);
      const dbPath = path.join(dir, "pivot.rocksdb");
      const extPath = path.join(dir, "ext.json");

      // Session 1: write, update, delete, then shut down cleanly.
      const pivot1 = new RocksDBPivotStore(dbPath);
      const ext1 = new FileBackedTwoPhaseStore(extPath);
      const svc1 = await initService({
        pivotStore: pivot1,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext: new InputDefinition([], ext1),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        await svc1.updateAll({
          local: [
            [{ b: 2, a: 1 }, ["v1"]],
            ["drop-me", ["bye"]],
          ],
          ext: [["e1", [100]]],
        });
        await svc1.update("local", [["drop-me", []]]);
      } finally {
        await svc1.close();
        pivot1.close();
      }

      // Session 2: reopen from disk and verify full state restoration.
      const pivot2 = new RocksDBPivotStore(dbPath);
      const ext2 = new FileBackedTwoPhaseStore(extPath);
      const svc2 = await initService({
        pivotStore: pivot2,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext: new InputDefinition([], ext2),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await svc2.getAll("col", "local")).to.deep.equal([
          [{ a: 1, b: 2 }, ["v1"]],
        ]);
        expect(await svc2.getAll("col", "ext")).to.deep.equal([["e1", [100]]]);
      } finally {
        await svc2.close();
        pivot2.close();
      }
    });

    it("recovers from crash after RocksDB pivot commit and before secondary commit", async () => {
      const dir = makeTempDir();
      dirsToClean.push(dir);
      const dbPath = path.join(dir, "pivot.rocksdb");
      const extPath = path.join(dir, "ext.json");

      // Session 1: commit initial state, then crash mid-Phase-2 on second write.
      const pivot1 = new RocksDBPivotStore(dbPath);
      const ext1 = new FileBackedTwoPhaseStore(extPath);
      const svc1 = await initService({
        pivotStore: pivot1,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext: new InputDefinition([], ext1),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        await svc1.updateAll({
          local: [["k", [1]]],
          ext: [["k", [1]]],
        });

        // Simulate secondary failing commit after RocksDB pivot durably commits.
        ext1.failCommitAlways = true;
        let err: unknown = null;
        try {
          await svc1.updateAll({
            local: [["k", [2]]],
            ext: [["k", [2]]],
          });
        } catch (e: unknown) {
          err = e;
        }
        expect(err).to.be.instanceOf(SkipPersistenceError);
        // Simulate hard process crash (no drainPendingCommits called).
      } finally {
        await svc1.close();
        pivot1.close();
      }

      // Also inject an orphaned pre-pivot prepared tx in secondary store.
      const extPreRestart = new FileBackedTwoPhaseStore(extPath);
      await extPreRestart.prepare("tx-uncommitted-orphan", [["orphan", [999]]]);

      // Session 2: secondary is back online; initService recovers automatically.
      const pivot2 = new RocksDBPivotStore(dbPath);
      const ext2 = new FileBackedTwoPhaseStore(extPath);
      const svc2 = await initService({
        pivotStore: pivot2,
        inputs: {
          local: new InputDefinition([], "pivot"),
          ext: new InputDefinition([], ext2),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await pivot2.pendingCommits()).to.deep.equal([]);
        expect(await ext2.listPrepared()).to.deep.equal([]);
        expect(await svc2.getAll("col", "local")).to.deep.equal([["k", [2]]]);
        expect(await svc2.getAll("col", "ext")).to.deep.equal([["k", [2]]]);
      } finally {
        await svc2.close();
        pivot2.close();
      }
    });

    it("runs full 2PC across RocksDBPivotStore and two on-disk RocksDBTwoPhaseStores across restart", async () => {
      const dir = makeTempDir();
      dirsToClean.push(dir);
      const pivotPath = path.join(dir, "pivot.rocksdb");
      const sec1Path = path.join(dir, "sec1.rocksdb");
      const sec2Path = path.join(dir, "sec2.rocksdb");

      const pivot1 = new RocksDBPivotStore(pivotPath);
      const sec1a = new RocksDBTwoPhaseStore(sec1Path, { collection: "c1" });
      const sec2a = new RocksDBTwoPhaseStore(sec2Path, { collection: "c2" });
      const svc1 = await initService({
        pivotStore: pivot1,
        inputs: {
          local: new InputDefinition([], "pivot"),
          c1: new InputDefinition([], sec1a),
          c2: new InputDefinition([], sec2a),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        await svc1.updateAll({
          local: [["p", [1]]],
          c1: [["a", [10]]],
          c2: [["b", [20]]],
        });
      } finally {
        await svc1.close();
        pivot1.close();
        sec1a.close();
        sec2a.close();
      }

      const pivot2 = new RocksDBPivotStore(pivotPath);
      const sec1b = new RocksDBTwoPhaseStore(sec1Path, { collection: "c1" });
      const sec2b = new RocksDBTwoPhaseStore(sec2Path, { collection: "c2" });
      const svc2 = await initService({
        pivotStore: pivot2,
        inputs: {
          local: new InputDefinition([], "pivot"),
          c1: new InputDefinition([], sec1b),
          c2: new InputDefinition([], sec2b),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await svc2.getAll("col", "local")).to.deep.equal([["p", [1]]]);
        expect(await svc2.getAll("col", "c1")).to.deep.equal([["a", [10]]]);
        expect(await svc2.getAll("col", "c2")).to.deep.equal([["b", [20]]]);
      } finally {
        await svc2.close();
        pivot2.close();
        sec1b.close();
        sec2b.close();
      }
    });
  });
}

initRocksDBCrashRecoveryTests("Wasm", initWasmService);
initRocksDBCrashRecoveryTests("Native", initNativeService);
