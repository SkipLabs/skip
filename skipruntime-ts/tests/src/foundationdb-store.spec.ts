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
  type Json,
  type Resource,
  type ServiceInstance,
  type SkipService,
} from "@skipruntime/core";
import {
  FoundationDBPivotStore,
  FoundationDBStore,
  FoundationDBTwoPhaseStore,
  type FdbDatabaseLike,
  type FdbTransactionLike,
} from "@skip-adapter/foundationdb";
import { RocksDBPivotStore } from "@skip-adapter/rocksdb";
import {
  SqlTwoPhaseStore,
  fromNodeSqlite,
  type NodeSqliteDatabaseLike,
} from "@skip-adapter/sql";
import { initService as initNativeService } from "@skipruntime/native";
import { initService as initWasmService } from "@skipruntime/wasm";

type SqliteDb = NodeSqliteDatabaseLike & { close(): void };

async function openSqlite(filePath: string): Promise<SqliteDb> {
  try {
    const mod = await import("node:sqlite");
    return new mod.DatabaseSync(filePath);
  } catch (_: unknown) {
    const bunMod = (await import("bun:sqlite" as string)) as {
      Database: new (p: string) => SqliteDb;
    };
    return new bunMod.Database(filePath);
  }
}

function toBuf(v: string | Uint8Array): Buffer {
  return typeof v === "string"
    ? Buffer.from(v, "utf8")
    : Buffer.from(v.buffer, v.byteOffset, v.byteLength);
}

/**
 * ACID in-memory FoundationDB test double matching the `foundationdb` npm
 * package's `Database` / `Transaction` semantics (byte-ordered range scans,
 * isolated snapshots, and atomic commit/rollback).
 */
class FakeFdbDatabase implements FdbDatabaseLike {
  readonly #store = new Map<string, Buffer>();
  readonly #binary: boolean;

  constructor(binary: boolean = true) {
    this.#binary = binary;
  }

  async doTransaction<T>(
    fn: (tx: FdbTransactionLike) => Promise<T>,
  ): Promise<T> {
    const staged = new Map<string, Buffer>(this.#store);
    const tx: FdbTransactionLike = {
      get: (key) => {
        const val = staged.get(toBuf(key).toString("hex"));
        if (val === undefined) return Promise.resolve(null);
        return Promise.resolve(
          this.#binary ? Buffer.from(val) : val.toString("utf8"),
        );
      },
      set: (key, value) => {
        staged.set(toBuf(key).toString("hex"), toBuf(value));
      },
      clear: (key) => {
        staged.delete(toBuf(key).toString("hex"));
      },
      getRangeAll: (start, end, opts) => {
        const startBuf = toBuf(start);
        const endBuf = toBuf(end);
        const pairs: [Buffer, Buffer][] = [];
        for (const [hexKey, val] of staged.entries()) {
          const keyBuf = Buffer.from(hexKey, "hex");
          if (
            Buffer.compare(keyBuf, startBuf) >= 0 &&
            Buffer.compare(keyBuf, endBuf) < 0
          ) {
            pairs.push([keyBuf, Buffer.from(val)]);
          }
        }
        pairs.sort(([a], [b]) => Buffer.compare(a, b));
        const limited =
          opts?.limit !== undefined && opts.limit >= 0
            ? pairs.slice(0, opts.limit)
            : pairs;
        return Promise.resolve(
          limited.map(([k, v]) =>
            this.#binary ? [k, v] : [k.toString("utf8"), v.toString("utf8")],
          ),
        );
      },
    };

    const result = await fn(tx);
    // Atomic commit on success.
    this.#store.clear();
    for (const [k, v] of staged.entries()) {
      this.#store.set(k, v);
    }
    return result;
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

describe("@skip-adapter/foundationdb unit tests", () => {
  it("supports binary and string encodings, prefix isolation, and atomic pivot commits", async () => {
    for (const binaryEncoding of [true, false]) {
      const fdb = new FakeFdbDatabase(binaryEncoding);
      const pivotA = new FoundationDBPivotStore(fdb, {
        prefix: "svcA/",
        binaryEncoding,
      });
      const pivotB = new FoundationDBPivotStore(fdb, {
        prefix: "svcB/",
        binaryEncoding,
      });

      await pivotA.recordCommit("tx-1", {
        users: [
          ["u1", [{ name: "Alice" }]],
          ["u2", [{ name: "Bob" }]],
        ],
      });
      await pivotB.recordCommit("tx-b", {
        users: [["u9", [{ name: "Other" }]]],
      });

      expect(await pivotA.isCommitted("tx-1")).to.equal(true);
      expect(await pivotA.pendingCommits()).to.deep.equal(["tx-1"]);
      expect(await pivotB.pendingCommits()).to.deep.equal(["tx-b"]);
      expect(await pivotA.load("users")).to.deep.equal([
        ["u1", [{ name: "Alice" }]],
        ["u2", [{ name: "Bob" }]],
      ]);
      expect(await pivotB.load("users")).to.deep.equal([
        ["u9", [{ name: "Other" }]],
      ]);

      await pivotA.recordCommit("tx-2", { users: [["u2", []]] });
      await pivotA.markDone("tx-1");
      await pivotA.markDone("tx-2");
      expect(await pivotA.pendingCommits()).to.deep.equal([]);
      expect(await pivotA.load("users")).to.deep.equal([
        ["u1", [{ name: "Alice" }]],
      ]);
    }
  });

  it("handles FoundationDBStore and FoundationDBTwoPhaseStore idempotently", async () => {
    const fdb = new FakeFdbDatabase(true);
    const simple = new FoundationDBStore(fdb, { collection: "items" });
    await simple.save([
      ["k1", [1]],
      ["k2", [2]],
    ]);
    await simple.save([["k2", []]]);
    expect(await simple.load()).to.deep.equal([["k1", [1]]]);

    const twoPhase = new FoundationDBTwoPhaseStore(fdb, {
      collection: "orders",
    });
    await twoPhase.prepare("tx-ok", [["o1", [100]]]);
    await twoPhase.prepare("tx-abort", [["o2", [200]]]);
    expect(await twoPhase.load()).to.deep.equal([]);
    expect((await twoPhase.listPrepared()).sort()).to.deep.equal([
      "tx-abort",
      "tx-ok",
    ]);

    await twoPhase.commit("tx-ok");
    await twoPhase.commit("tx-ok"); // idempotent
    await twoPhase.abort("tx-abort");
    await twoPhase.abort("tx-abort"); // idempotent
    expect(await twoPhase.listPrepared()).to.deep.equal([]);
    expect(await twoPhase.load()).to.deep.equal([["o1", [100]]]);
  });

  it("enforces FDB size limits in prepare(), chunks >90KB staging payloads, and isolates prefixes", async () => {
    const fdb = new FakeFdbDatabase(true);
    const store = new FoundationDBTwoPhaseStore(fdb, {
      prefix: "skip/",
      collection: "orders",
    });

    // Reject final key > 10 KB during prepare().
    let keyErr: unknown = null;
    try {
      await store.prepare("tx-big-key", [["k".repeat(10_500), [1]]]);
    } catch (e: unknown) {
      keyErr = e;
    }
    expect(keyErr).to.be.instanceOf(Error);
    expect(await store.listPrepared()).to.deep.equal([]);

    // Reject single final value > 100 KB during prepare().
    let valErr: unknown = null;
    try {
      await store.prepare("tx-big-val", [["k", ["x".repeat(105_000)]]]);
    } catch (e: unknown) {
      valErr = e;
    }
    expect(valErr).to.be.instanceOf(Error);

    // Chunked staging (> 90 KB total across multiple valid entries) commits cleanly.
    const batch: [Json, Json[]][] = Array.from({ length: 12 }, (_, i) => [
      `k${i}`,
      ["v".repeat(10_000)],
    ]);
    await store.prepare("tx-chunked", batch);
    // Re-preparing identical payload is idempotent; divergent payload throws.
    await store.prepare("tx-chunked", batch);
    let divergentErr: unknown = null;
    try {
      await store.prepare("tx-chunked", [["other", [1]]]);
    } catch (e: unknown) {
      divergentErr = e;
    }
    expect(divergentErr).to.be.instanceOf(Error);
    expect(await store.listPrepared()).to.deep.equal(["tx-chunked"]);
    await store.commit("tx-chunked");
    expect(await store.listPrepared()).to.deep.equal([]);
    expect((await store.load()).length).to.equal(12);

    // Non-binary string encoding chunks 80 KB payloads safely under 100 KB base64 limit.
    const fdbStr = new FakeFdbDatabase(false);
    const strStore = new FoundationDBTwoPhaseStore(fdbStr, {
      prefix: "skip/",
      collection: "str_orders",
      binaryEncoding: false,
    });
    const batch80k: [Json, Json[]][] = Array.from({ length: 8 }, (_, i) => [
      `s${i}`,
      ["y".repeat(10_000)],
    ]);
    await strStore.prepare("tx-str-80k", batch80k);
    await strStore.commit("tx-str-80k");
    expect((await strStore.load()).length).to.equal(8);

    // Canonical JSON keys: { b: 2, a: 1 } overwrites { a: 1, b: 2 }.
    await store.prepare("tx-c1", [[{ a: 1, b: 2 }, [1]]]);
    await store.commit("tx-c1");
    await store.prepare("tx-c2", [[{ b: 2, a: 1 }, [2]]]);
    await store.commit("tx-c2");
    expect(
      (await store.load()).filter(([k]) => typeof k === "object"),
    ).to.deep.equal([[{ b: 2, a: 1 }, [2]]]);

    // Prefix isolation against namespace collision ("skip/" vs "skip/tx:").
    const p1 = new FoundationDBPivotStore(fdb, { prefix: "skip/" });
    const p2 = new FoundationDBPivotStore(fdb, { prefix: "skip/tx:" });
    await p1.recordCommit("col:c:1", { c: [["x", [1]]] });
    expect(await p2.pendingCommits()).to.deep.equal([]);
    expect(await p1.pendingCommits()).to.deep.equal(["col:c:1"]);

    // Durable finalization markers: commit() after abort() and prepare() after commit/abort fail.
    await store.prepare("tx-aborted-then-commit", [["z", [1]]]);
    await store.abort("tx-aborted-then-commit");
    let commitAfterAbortErr: unknown = null;
    try {
      await store.commit("tx-aborted-then-commit");
    } catch (e: unknown) {
      commitAfterAbortErr = e;
    }
    expect(commitAfterAbortErr).to.be.instanceOf(SkipPersistenceError);

    let prepareAfterCommitErr: unknown = null;
    try {
      await store.prepare("tx-c1", [["z", [2]]]);
    } catch (e: unknown) {
      prepareAfterCommitErr = e;
    }
    expect(prepareAfterCommitErr).to.be.instanceOf(SkipPersistenceError);
  });

  it("prunes expired and excess finalized done markers in FoundationDBTwoPhaseStore", async () => {
    const db = new FakeFdbDatabase(true);
    let clock = 1_000;
    const store = new FoundationDBTwoPhaseStore(db, {
      prefix: "prune/",
      collection: "orders",
      finalizedTtlMs: 500,
      maxFinalizedMarkers: 2,
      now: () => clock,
    });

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

    // tx-2 remains protected within TTL.
    let errTx2: unknown = null;
    try {
      await store.prepare("tx-2", [["k2", [2]]]);
    } catch (e: unknown) {
      errTx2 = e;
    }
    expect(errTx2).to.be.instanceOf(SkipPersistenceError);

    // Exceeding maxFinalizedMarkers=2 trims oldest markers while preserving newest ones.
    clock = 1_750;
    await store.prepare("tx-4", [["k4", [4]]]);
    await store.commit("tx-4");
    clock = 1_800;
    await store.prepare("tx-5", [["k5", [5]]]);
    await store.commit("tx-5");
    await store.pruneFinalized();

    let errTx5: unknown = null;
    try {
      await store.prepare("tx-5", [["k5", [9]]]);
    } catch (e: unknown) {
      errTx5 = e;
    }
    expect(errTx5).to.be.instanceOf(SkipPersistenceError);
  });
});

function initFoundationDB2PCTests(
  name: string,
  initService: (
    service: SkipService<
      Record<string, InputDefinition<Json, Json>>,
      Record<string, EagerCollection<Json, Json>>
    >,
  ) => Promise<ServiceInstance>,
): void {
  describe(`${name} FoundationDB 2PC integration`, () => {
    const dirsToClean: string[] = [];

    afterEach(() => {
      while (dirsToClean.length > 0) {
        const dir = dirsToClean.pop()!;
        fs.rmSync(dir, { recursive: true, force: true });
      }
    });

    it("runs heterogeneous 2PC with FoundationDBPivotStore + SQLite SqlTwoPhaseStore and recovers on restart", async () => {
      const dir = fs.mkdtempSync(path.join(os.tmpdir(), "skip-fdb-"));
      dirsToClean.push(dir);
      const sqlitePath = path.join(dir, "secondary.sqlite");
      const fdb = new FakeFdbDatabase(true);

      // Simulate post-pivot crash: tx-1 committed on FDB pivot + prepared on SQLite;
      // tx-orphan prepared on SQLite without FDB commit.
      const pivot1 = new FoundationDBPivotStore(fdb);
      const db1 = await openSqlite(sqlitePath);
      const sql1 = new SqlTwoPhaseStore(fromNodeSqlite(db1), {
        tableName: "orders",
      });
      try {
        await sql1.prepare("tx-1", [["o1", ["committed"]]]);
        await pivot1.recordCommit("tx-1", { local: [["k1", ["fdb-ok"]]] });
        await sql1.prepare("tx-orphan", [["o2", ["aborted"]]]);
      } finally {
        db1.close();
      }

      // Restart service: recover() commits tx-1 on SQLite and aborts tx-orphan.
      const pivot2 = new FoundationDBPivotStore(fdb);
      const db2 = await openSqlite(sqlitePath);
      const sql2 = new SqlTwoPhaseStore(fromNodeSqlite(db2), {
        tableName: "orders",
      });
      const svc = await initService({
        pivotStore: pivot2,
        inputs: {
          local: new InputDefinition([], "pivot"),
          orders: new InputDefinition([], sql2),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await pivot2.pendingCommits()).to.deep.equal([]);
        expect(await sql2.listPrepared()).to.deep.equal([]);
        expect(await svc.getAll("col", "local")).to.deep.equal([
          ["k1", ["fdb-ok"]],
        ]);
        expect(await svc.getAll("col", "orders")).to.deep.equal([
          ["o1", ["committed"]],
        ]);

        // Live 2PC write across FDB pivot + SQLite secondary.
        await svc.updateAll({
          local: [["k2", ["live-fdb"]]],
          orders: [["o3", ["live-sql"]]],
        });
        expect(await pivot2.load("local")).to.deep.equal([
          ["k1", ["fdb-ok"]],
          ["k2", ["live-fdb"]],
        ]);
        expect(await sql2.load()).to.deep.equal([
          ["o1", ["committed"]],
          ["o3", ["live-sql"]],
        ]);
      } finally {
        await svc.close();
        db2.close();
      }
    });

    it("runs heterogeneous 2PC with RocksDBPivotStore + FoundationDBTwoPhaseStore", async () => {
      const dir = fs.mkdtempSync(path.join(os.tmpdir(), "skip-fdb-rocks-"));
      dirsToClean.push(dir);
      const pivotPath = path.join(dir, "pivot.rocksdb");
      const fdb = new FakeFdbDatabase(true);

      const pivot1 = new RocksDBPivotStore(pivotPath);
      const fdbStore1 = new FoundationDBTwoPhaseStore(fdb, {
        collection: "accounts",
      });
      const svc1 = await initService({
        pivotStore: pivot1,
        inputs: {
          local: new InputDefinition([], "pivot"),
          accounts: new InputDefinition([], fdbStore1),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        await svc1.updateAll({
          local: [["p1", [1]]],
          accounts: [["acc1", [{ balance: 500 }]]],
        });
      } finally {
        await svc1.close();
        pivot1.close();
      }

      const pivot2 = new RocksDBPivotStore(pivotPath);
      const fdbStore2 = new FoundationDBTwoPhaseStore(fdb, {
        collection: "accounts",
      });
      const svc2 = await initService({
        pivotStore: pivot2,
        inputs: {
          local: new InputDefinition([], "pivot"),
          accounts: new InputDefinition([], fdbStore2),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await svc2.getAll("col", "local")).to.deep.equal([["p1", [1]]]);
        expect(await svc2.getAll("col", "accounts")).to.deep.equal([
          ["acc1", [{ balance: 500 }]],
        ]);
      } finally {
        await svc2.close();
        pivot2.close();
      }
    });
  });
}

initFoundationDB2PCTests("Wasm", initWasmService);
initFoundationDB2PCTests("Native", initNativeService);
