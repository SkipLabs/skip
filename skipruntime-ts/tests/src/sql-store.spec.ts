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
import { RocksDBPivotStore } from "@skip-adapter/rocksdb";
import {
  SqlStore,
  SqlTwoPhaseStore,
  fromNodeSqlite,
  fromOracleConnection,
  mysqlDialect,
  oracleDialect,
  postgresDialect,
  sqliteDialect,
  type NodeSqliteDatabaseLike,
  type SqlDialect,
  type SqlExecutor,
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

function makeTempDir(): string {
  return fs.mkdtempSync(path.join(os.tmpdir(), "skip-sql-store-"));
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

describe("@skip-adapter/sql dialect & unit tests", () => {
  it("generates dialect-appropriate SQL for SQLite, Postgres, MySQL, and Oracle", () => {
    expect(sqliteDialect.placeholder(2)).to.equal("?");
    expect(sqliteDialect.upsertDataSql('"t"')).to.include("ON CONFLICT(k)");

    expect(postgresDialect.placeholder(2)).to.equal("$2");
    expect(postgresDialect.upsertDataSql('"t"')).to.include("VALUES ($1, $2)");

    expect(mysqlDialect.quoteIdent("orders")).to.equal("`orders`");
    expect(mysqlDialect.createDataTableSql("`t`")).to.include("utf8mb4_bin");
    expect(mysqlDialect.createDataTableSql("`t`")).to.include("ENGINE=InnoDB");
    expect(mysqlDialect.upsertDataSql("`t`")).to.include("ON DUPLICATE KEY");

    expect(postgresDialect.deletePreparedReturningSql?.('"t"')).to.include(
      "RETURNING entries",
    );

    expect(oracleDialect.placeholder(1)).to.equal(":1");
    expect(oracleDialect.createDataTableSql('"t"')).to.include("VARCHAR2");
    expect(oracleDialect.upsertDataSql('"t"')).to.include("MERGE INTO");
    expect(oracleDialect.upsertDataSql('"t"')).to.not.include(":2 AS entry");
  });

  it("rejects invalid SQL table names with SkipPersistenceError", async () => {
    const db = await openSqlite(":memory:");
    try {
      const exec = fromNodeSqlite(db);
      expect(
        () => new SqlStore(exec, { tableName: "users; DROP TABLE x" }),
      ).to.throw(SkipPersistenceError);
      expect(
        () =>
          new SqlTwoPhaseStore(exec, {
            tableName: "users",
            preparedTableName: "bad-name",
          }),
      ).to.throw(SkipPersistenceError);
      expect(
        () =>
          new SqlTwoPhaseStore(exec, {
            tableName: "users",
            preparedTableName: "USERS",
          }),
      ).to.throw(SkipPersistenceError);
      expect(() => new SqlStore(exec, { tableName: "a".repeat(64) })).to.throw(
        SkipPersistenceError,
      );
    } finally {
      db.close();
    }
  });

  it("supports custom dialects with ANSI DELETE+INSERT fallback and autoCreateTables: false", async () => {
    const executed: { sql: string; params: readonly unknown[] }[] = [];
    const customDialect: SqlDialect = {
      name: "custom-ansi",
      placeholder: (i) => `@p${i}`,
      quoteIdent: (id) => `[${id}]`,
      createDataTableSql: (t) => `CREATE TABLE ${t} (k TEXT, entry TEXT)`,
      createPreparedTableSql: (t) =>
        `CREATE TABLE ${t} (tx_id TEXT, entries TEXT)`,
      upsertDataSql: () => null,
      upsertPreparedSql: () => null,
    };

    const mockExec: SqlExecutor = {
      dialect: customDialect,
      query<T = Record<string, unknown>>(
        sql: string,
        params: readonly unknown[] = [],
      ): Promise<T[]> {
        executed.push({ sql, params });
        return Promise.resolve([]);
      },
      execute(sql: string, params: readonly unknown[] = []): Promise<void> {
        executed.push({ sql, params });
        return Promise.resolve();
      },
      transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
        return fn(mockExec);
      },
    };

    const store = new SqlTwoPhaseStore(mockExec, {
      tableName: "items",
      autoCreateTables: false,
    });
    await store.prepare("tx-1", [["k1", [1]]]);

    // No CREATE TABLE was executed because autoCreateTables is false.
    expect(executed.some((e) => e.sql.startsWith("CREATE TABLE"))).to.equal(
      false,
    );
    // prepare() checks for existing staging row then inserts using @p1/@p2 placeholders.
    expect(executed.map((e) => e.sql)).to.deep.equal([
      "SELECT entries FROM [items_prepared] WHERE tx_id = @p1",
      "INSERT INTO [items_prepared] (tx_id, entries) VALUES (@p1, @p2)",
    ]);
  });

  it("handles Oracle uppercase column names and 3-bind MERGE via fromOracleConnection", async () => {
    const oracleCalls: { sql: string; binds?: readonly unknown[] }[] = [];
    let committed = 0;
    const mockOracle = {
      execute(
        sql: string,
        binds?: readonly unknown[],
      ): Promise<{ rows?: unknown[] }> {
        oracleCalls.push({ sql, binds });
        if (sql.startsWith("SELECT entry FROM")) {
          return Promise.resolve({
            rows: [{ ENTRY: JSON.stringify(["k1", [42]]) }],
          });
        }
        if (sql.startsWith("SELECT tx_id, entries FROM")) {
          return Promise.resolve({
            rows: [
              { TX_ID: "tx-ora-1", ENTRIES: '[["k1",[1]]]' },
              { TX_ID: "tx-ora-done", ENTRIES: "COMMITTED" },
            ],
          });
        }
        return Promise.resolve({ rows: [] });
      },
      commit(): Promise<void> {
        committed++;
        return Promise.resolve();
      },
      rollback(): Promise<void> {
        return Promise.resolve();
      },
    };

    const exec = fromOracleConnection(mockOracle);
    const store = new SqlTwoPhaseStore(exec, {
      tableName: "orders",
      autoCreateTables: false,
    });
    expect(await store.load()).to.deep.equal([["k1", [42]]]);
    expect(await store.listPrepared()).to.deep.equal(["tx-ora-1"]);
    await store.prepare("tx-ora-2", [["k2", [99]]]);
    expect(
      oracleCalls.some(
        (c) =>
          c.sql.includes("SELECT entries FROM") && c.sql.includes("FOR UPDATE"),
      ),
    ).to.equal(true);
    expect(committed).to.equal(1);

    const kvStore = new SqlStore(exec, {
      tableName: "orders",
      autoCreateTables: false,
    });
    await kvStore.save([["k2", [99]]]);
    const mergeCall = oracleCalls.find((c) => c.sql.includes("MERGE INTO"));
    expect(mergeCall).to.not.equal(undefined);
    expect(mergeCall!.sql).to.include(":3");
    expect(mergeCall!.binds?.length).to.equal(3);
  });
});

describe("@skip-adapter/sql on-disk node:sqlite tests", () => {
  const dirsToClean: string[] = [];

  afterEach(() => {
    while (dirsToClean.length > 0) {
      const dir = dirsToClean.pop()!;
      fs.rmSync(dir, { recursive: true, force: true });
    }
  });

  it("persists SqlStore upserts and deletions across SQLite close and reopen", async () => {
    const dir = makeTempDir();
    dirsToClean.push(dir);
    const dbFile = path.join(dir, "simple.sqlite");

    const db1 = await openSqlite(dbFile);
    try {
      const store1 = new SqlStore(fromNodeSqlite(db1), { tableName: "users" });
      await store1.save([
        ["u1", [{ name: "Alice" }]],
        ["u2", [{ name: "Bob" }]],
      ]);
      await store1.save([["u2", []]]);
    } finally {
      db1.close();
    }

    const db2 = await openSqlite(dbFile);
    try {
      const store2 = new SqlStore(fromNodeSqlite(db2), { tableName: "users" });
      expect(await store2.load()).to.deep.equal([["u1", [{ name: "Alice" }]]]);
    } finally {
      db2.close();
    }
  });

  it("rejects late prepare after abort/commit and commit after abort in SqlTwoPhaseStore", async () => {
    const db = await openSqlite(":memory:");
    try {
      const store = new SqlTwoPhaseStore(fromNodeSqlite(db), {
        tableName: "finalized_orders",
      });
      // Abort before prepare (e.g. timed-out prepare) must block a delayed prepare.
      await store.abort("tx-late");
      let latePrepErr: unknown = null;
      try {
        await store.prepare("tx-late", [["k", [1]]]);
      } catch (ex: unknown) {
        latePrepErr = ex;
      }
      expect(latePrepErr).to.be.instanceOf(SkipPersistenceError);
      expect(await store.listPrepared()).to.deep.equal([]);

      // Commit after abort must fail with SkipPersistenceError.
      let commitAbortedErr: unknown = null;
      try {
        await store.commit("tx-late");
      } catch (ex: unknown) {
        commitAbortedErr = ex;
      }
      expect(commitAbortedErr).to.be.instanceOf(SkipPersistenceError);

      // Commit tx-1, overwrite with tx-2, then re-preparing tx-1 must fail (no resurrection).
      await store.prepare("tx-1", [["k", [1]]]);
      await store.commit("tx-1");
      await store.prepare("tx-2", [["k", [2]]]);
      await store.commit("tx-2");
      let resurrErr: unknown = null;
      try {
        await store.prepare("tx-1", [["k", [1]]]);
      } catch (ex: unknown) {
        resurrErr = ex;
      }
      expect(resurrErr).to.be.instanceOf(SkipPersistenceError);
      expect(await store.load()).to.deep.equal([["k", [2]]]);
      expect(await store.listPrepared()).to.deep.equal([]);
    } finally {
      db.close();
    }
  });

  it("validates dialect primary-key size limits in prepare() and save() for MySQL and Oracle", async () => {
    const noopExec = (dialect: SqlDialect): SqlExecutor => ({
      dialect,
      query: () => Promise.resolve([]),
      execute: () => Promise.resolve(),
      transaction: (fn) => fn(noopExec(dialect)),
    });
    const mysqlStore = new SqlTwoPhaseStore(noopExec(mysqlDialect), {
      tableName: "mysql_items",
      autoCreateTables: false,
    });
    let mysqlErr: unknown = null;
    try {
      await mysqlStore.prepare("tx-mysql", [["k".repeat(600), [1]]]);
    } catch (ex: unknown) {
      mysqlErr = ex;
    }
    expect(mysqlErr).to.be.instanceOf(SkipPersistenceError);

    const oracleStore = new SqlStore(noopExec(oracleDialect), {
      tableName: "oracle_items",
      autoCreateTables: false,
    });
    let oracleErr: unknown = null;
    try {
      await oracleStore.save([["k".repeat(4100), [1]]]);
    } catch (ex: unknown) {
      oracleErr = ex;
    }
    expect(oracleErr).to.be.instanceOf(SkipPersistenceError);
  });

  it("retries unique-constraint races on concurrent direct SqlTwoPhaseStore.prepare() calls", async () => {
    const cases: {
      name: string;
      dialect: SqlDialect;
      makeDupErr: () => Error;
    }[] = [
      {
        name: "postgres",
        dialect: postgresDialect,
        makeDupErr: () =>
          Object.assign(new Error("duplicate key value"), { code: "23505" }),
      },
      {
        name: "mysql",
        dialect: mysqlDialect,
        makeDupErr: () =>
          Object.assign(new Error("Duplicate entry"), {
            code: "ER_DUP_ENTRY",
            errno: 1062,
          }),
      },
      {
        name: "oracle",
        dialect: oracleDialect,
        makeDupErr: () =>
          Object.assign(new Error("ORA-00001: unique constraint violated"), {
            errorNum: 1,
          }),
      },
      {
        name: "sqlite",
        dialect: sqliteDialect,
        makeDupErr: () =>
          Object.assign(new Error("UNIQUE constraint failed: tx_id"), {
            errcode: 1555,
          }),
      },
    ];

    for (const tc of cases) {
      const makeRacyExecutor = (
        winningPayload: string,
      ): { executor: SqlExecutor; txCount: () => number } => {
        let attempts = 0;
        let committed = false;
        const exec: SqlExecutor = {
          dialect: tc.dialect,
          query: <T>() =>
            Promise.resolve(
              (committed ? [{ entries: winningPayload }] : []) as T[],
            ),
          execute: (sql) => {
            if (sql.includes("INSERT INTO")) {
              if (!committed) {
                committed = true;
                return Promise.reject(tc.makeDupErr());
              }
            }
            return Promise.resolve();
          },
          transaction: async (fn) => {
            attempts++;
            return fn(exec);
          },
        };
        return { executor: exec, txCount: () => attempts };
      };

      // 1. Identical payload: loser retries and succeeds idempotently.
      const sameRace = makeRacyExecutor(JSON.stringify([["k1", [1]]]));
      const sameStore = new SqlTwoPhaseStore(sameRace.executor, {
        tableName: "race_same",
        autoCreateTables: false,
      });
      await sameStore.prepare("tx-race", [["k1", [1]]]);
      expect(sameRace.txCount()).to.equal(2);

      // 2. Divergent payload: loser retries and throws SkipPersistenceError.
      const diffRace = makeRacyExecutor(JSON.stringify([["k1", [999]]]));
      const diffStore = new SqlTwoPhaseStore(diffRace.executor, {
        tableName: "race_diff",
        autoCreateTables: false,
      });
      let diffErr: unknown = null;
      try {
        await diffStore.prepare("tx-race", [["k1", [1]]]);
      } catch (ex: unknown) {
        diffErr = ex;
      }
      expect(diffErr).to.be.instanceOf(SkipPersistenceError);
      expect(diffRace.txCount()).to.equal(2);

      // 3. Concurrent abort won the insert: loser retries and sees ABORTED.
      const abortRace = makeRacyExecutor("ABORTED");
      const abortStore = new SqlTwoPhaseStore(abortRace.executor, {
        tableName: "race_abort",
        autoCreateTables: false,
      });
      let abortErr: unknown = null;
      try {
        await abortStore.prepare("tx-race", [["k1", [1]]]);
      } catch (ex: unknown) {
        abortErr = ex;
      }
      expect(abortErr).to.be.instanceOf(SkipPersistenceError);
      expect(abortRace.txCount()).to.equal(2);
    }

    // 4. Non-unique-constraint errors must not retry.
    let nonUniqueAttempts = 0;
    const failingExec: SqlExecutor = {
      dialect: postgresDialect,
      query: () => Promise.resolve([]),
      execute: () => Promise.reject(new Error("connection reset")),
      transaction: async (fn) => {
        nonUniqueAttempts++;
        return fn(failingExec);
      },
    };
    const failingStore = new SqlTwoPhaseStore(failingExec, {
      tableName: "race_fail",
      autoCreateTables: false,
    });
    let nonUniqueErr: unknown = null;
    try {
      await failingStore.prepare("tx-fail", [["k1", [1]]]);
    } catch (ex: unknown) {
      nonUniqueErr = ex;
    }
    expect(nonUniqueErr).to.be.instanceOf(Error);
    expect(nonUniqueAttempts).to.equal(1);
  });

  it("handles SqlTwoPhaseStore prepare/commit/abort idempotently across SQLite reopen", async () => {
    const dir = makeTempDir();
    dirsToClean.push(dir);
    const dbFile = path.join(dir, "twophase.sqlite");

    const db1 = await openSqlite(dbFile);
    try {
      const store1 = new SqlTwoPhaseStore(fromNodeSqlite(db1), {
        tableName: "ledger",
      });
      await store1.prepare("tx-1", [["a", [100]]]);
      await store1.prepare("tx-2", [["b", [200]]]);
      expect(await store1.load()).to.deep.equal([]);
      expect((await store1.listPrepared()).sort()).to.deep.equal([
        "tx-1",
        "tx-2",
      ]);
    } finally {
      db1.close();
    }

    const db2 = await openSqlite(dbFile);
    try {
      const store2 = new SqlTwoPhaseStore(fromNodeSqlite(db2), {
        tableName: "ledger",
      });
      expect((await store2.listPrepared()).sort()).to.deep.equal([
        "tx-1",
        "tx-2",
      ]);
      await store2.commit("tx-1");
      await store2.commit("tx-1"); // idempotent
      await store2.abort("tx-2");
      await store2.abort("tx-2"); // idempotent
      expect(await store2.listPrepared()).to.deep.equal([]);
      expect(await store2.load()).to.deep.equal([["a", [100]]]);

      // prepare() is idempotent for identical payload and rejects conflicting payload.
      await store2.prepare("tx-conflict", [["x", [1]]]);
      await store2.prepare("tx-conflict", [["x", [1]]]);
      let conflictErr: unknown = null;
      try {
        await store2.prepare("tx-conflict", [["x", [2]]]);
      } catch (e: unknown) {
        conflictErr = e;
      }
      expect(conflictErr).to.be.instanceOf(SkipPersistenceError);
      await store2.abort("tx-conflict");
    } finally {
      db2.close();
    }
  });
});

function initRocksDBPlusSqlite2PCTests(
  name: string,
  initService: (
    service: SkipService<
      Record<string, InputDefinition<Json, Json>>,
      Record<string, EagerCollection<Json, Json>>
    >,
  ) => Promise<ServiceInstance>,
): void {
  describe(`${name} heterogeneous 2PC (RocksDBPivotStore + node:sqlite SqlTwoPhaseStore)`, () => {
    const dirsToClean: string[] = [];

    afterEach(() => {
      while (dirsToClean.length > 0) {
        const dir = dirsToClean.pop()!;
        fs.rmSync(dir, { recursive: true, force: true });
      }
    });

    it("commits atomically across RocksDB pivot and SQLite secondary across restart", async () => {
      const dir = makeTempDir();
      dirsToClean.push(dir);
      const pivotPath = path.join(dir, "pivot.rocksdb");
      const sqlitePath = path.join(dir, "secondary.sqlite");

      const pivot1 = new RocksDBPivotStore(pivotPath);
      const db1 = await openSqlite(sqlitePath);
      const sql1 = new SqlTwoPhaseStore(fromNodeSqlite(db1), {
        tableName: "orders",
      });
      const svc1 = await initService({
        pivotStore: pivot1,
        inputs: {
          local: new InputDefinition([], "pivot"),
          orders: new InputDefinition([], sql1),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        await svc1.updateAll({
          local: [["k1", ["from-rocksdb"]]],
          orders: [["o1", [{ amount: 50 }]]],
        });
      } finally {
        await svc1.close();
        pivot1.close();
        db1.close();
      }

      const pivot2 = new RocksDBPivotStore(pivotPath);
      const db2 = await openSqlite(sqlitePath);
      const sql2 = new SqlTwoPhaseStore(fromNodeSqlite(db2), {
        tableName: "orders",
      });
      const svc2 = await initService({
        pivotStore: pivot2,
        inputs: {
          local: new InputDefinition([], "pivot"),
          orders: new InputDefinition([], sql2),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        expect(await svc2.getAll("col", "local")).to.deep.equal([
          ["k1", ["from-rocksdb"]],
        ]);
        expect(await svc2.getAll("col", "orders")).to.deep.equal([
          ["o1", [{ amount: 50 }]],
        ]);
      } finally {
        await svc2.close();
        pivot2.close();
        db2.close();
      }
    });

    it("recovers SQLite secondary after crash post-pivot commit and aborts orphaned prepared tx", async () => {
      const dir = makeTempDir();
      dirsToClean.push(dir);
      const pivotPath = path.join(dir, "pivot.rocksdb");
      const sqlitePath = path.join(dir, "secondary.sqlite");

      // Simulate post-pivot crash state on disk:
      // - tx-committed: committed on RocksDB pivot + prepared in SQLite -> must commit.
      // - tx-orphan: NOT on RocksDB pivot + prepared in SQLite -> must abort.
      const pivot1 = new RocksDBPivotStore(pivotPath);
      const db1 = await openSqlite(sqlitePath);
      const sql1 = new SqlTwoPhaseStore(fromNodeSqlite(db1), {
        tableName: "orders",
      });
      try {
        await sql1.prepare("tx-committed", [["o1", ["committed"]]]);
        await pivot1.recordCommit("tx-committed", {
          local: [["k1", ["committed"]]],
        });
        await sql1.prepare("tx-orphan", [["o2", ["should-abort"]]]);
      } finally {
        pivot1.close();
        db1.close();
      }

      // Restart: initService runs startup recovery before loadAll().
      const pivot2 = new RocksDBPivotStore(pivotPath);
      const db2 = await openSqlite(sqlitePath);
      const sql2 = new SqlTwoPhaseStore(fromNodeSqlite(db2), {
        tableName: "orders",
      });
      const svc2 = await initService({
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
        expect(await svc2.getAll("col", "local")).to.deep.equal([
          ["k1", ["committed"]],
        ]);
        expect(await svc2.getAll("col", "orders")).to.deep.equal([
          ["o1", ["committed"]],
        ]);
      } finally {
        await svc2.close();
        pivot2.close();
        db2.close();
      }
    });
  });
}

initRocksDBPlusSqlite2PCTests("Wasm", initWasmService);
initRocksDBPlusSqlite2PCTests("Native", initNativeService);
