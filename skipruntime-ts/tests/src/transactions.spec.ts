import { afterEach, describe, it } from "node:test";
import { expect } from "chai";
import * as fs from "node:fs";
import * as net from "node:net";
import * as os from "node:os";
import * as path from "node:path";
import {
  InputDefinition,
  SkipTransactionClosedError,
  SkipTransactionConflictError,
  type Context,
  type EagerCollection,
  type Json,
  type Mapper,
  type Resource,
  type ServiceInstance,
  type SkipService,
  type Values,
} from "@skipruntime/core";
import { SkipServiceBroker } from "@skipruntime/helpers";
import { runService } from "@skipruntime/server";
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

function getFreePort(): Promise<number> {
  return new Promise((resolve, reject) => {
    const srv = net.createServer();
    srv.unref();
    srv.on("error", reject);
    srv.listen(0, "127.0.0.1", () => {
      const addr = srv.address();
      const port = typeof addr === "object" && addr ? addr.port : 0;
      srv.close(() => resolve(port));
    });
  });
}

class DoubleMapper implements Mapper<string, number, string, number> {
  mapEntry(key: string, values: Values<number>): Iterable<[string, number]> {
    return [[key, values.getUnique() * 2]];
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

class ZeroParamResource
  implements Resource<Record<string, EagerCollection<Json, Json>>>
{
  readonly #ok: boolean;

  constructor(params: Json) {
    this.#ok = params === 0;
  }

  instantiate(
    collections: Record<string, EagerCollection<Json, Json>>,
    _context: Context,
  ): EagerCollection<Json, Json> {
    if (!this.#ok) {
      throw new Error("Expected falsy numeric param 0");
    }
    return collections["counters"]!;
  }
}

function makeCounterService() {
  return {
    inputs: {
      counters: new InputDefinition<string, number>([
        ["a", [0]],
        ["b", [0]],
      ]),
    },
    resources: {
      col: CollectionResource,
      zeroParam: ZeroParamResource,
    },
    createGraph: (inputs: { counters: EagerCollection<string, number> }) => ({
      counters: inputs.counters as unknown as EagerCollection<Json, Json>,
      doubled: inputs.counters.map(DoubleMapper) as unknown as EagerCollection<
        Json,
        Json
      >,
    }),
  };
}

function initTransactionTests(
  name: string,
  initService: (
    service: SkipService<
      Record<string, InputDefinition<Json, Json>>,
      Record<string, EagerCollection<Json, Json>>
    >,
  ) => Promise<ServiceInstance>,
): void {
  describe(`${name} OCC transactions`, () => {
    const dirsToClean: string[] = [];

    afterEach(() => {
      while (dirsToClean.length > 0) {
        const dir = dirsToClean.pop()!;
        fs.rmSync(dir, { recursive: true, force: true });
      }
    });

    it("supports read-your-own-writes including derived resources, commit, abort, and closed guards", async () => {
      const svc = await initService(
        makeCounterService() as unknown as SkipService<
          Record<string, InputDefinition<Json, Json>>,
          Record<string, EagerCollection<Json, Json>>
        >,
      );
      try {
        const tx = svc.startTransaction();
        expect(
          await tx.getUnique<string, number>("col", "a", "counters"),
        ).to.equal(0);

        await tx.update("counters", [["a", [7]]]);
        // Transaction sees its own write both in input and derived mapped resource.
        expect(
          await tx.getUnique<string, number>("col", "a", "counters"),
        ).to.equal(7);
        expect(
          await tx.getUnique<string, number>("col", "a", "doubled"),
        ).to.equal(14);
        // Main context does NOT see uncommitted write yet.
        expect(await svc.getArray("col", "a", "counters")).to.deep.equal([0]);

        await tx.commit();
        expect(await svc.getArray("col", "a", "counters")).to.deep.equal([7]);
        expect(await svc.getArray("col", "a", "doubled")).to.deep.equal([14]);

        // Operations after commit throw SkipTransactionClosedError.
        let closedErr: unknown = null;
        try {
          await tx.update("counters", [["a", [8]]]);
        } catch (e: unknown) {
          closedErr = e;
        }
        expect(closedErr).to.be.instanceOf(SkipTransactionClosedError);

        // Explicit abort discards writes.
        const tx2 = svc.startTransaction();
        await tx2.update("counters", [["a", [999]]]);
        await tx2.abort();
        expect(await svc.getArray("col", "a", "counters")).to.deep.equal([7]);
      } finally {
        await svc.close();
      }
    });

    it("detects read-write and write-write conflicts while allowing disjoint concurrent transactions", async () => {
      const svc = await initService(
        makeCounterService() as unknown as SkipService<
          Record<string, InputDefinition<Json, Json>>,
          Record<string, EagerCollection<Json, Json>>
        >,
      );
      try {
        // 1. Disjoint concurrent transactions both succeed.
        const d1 = svc.startTransaction();
        const d2 = svc.startTransaction();
        expect(
          await d1.getUnique<string, number>("col", "a", "counters"),
        ).to.equal(0);
        expect(
          await d2.getUnique<string, number>("col", "b", "counters"),
        ).to.equal(0);
        await d1.update("counters", [["a", [10]]]);
        await d2.update("counters", [["b", [20]]]);
        await d1.commit();
        await d2.commit();
        expect(await svc.getArray("col", "a", "counters")).to.deep.equal([10]);
        expect(await svc.getArray("col", "b", "counters")).to.deep.equal([20]);

        // 2. Read-write conflict: rw2 reads "a", rw1 updates "a" and commits -> rw2 must fail.
        const rw1 = svc.startTransaction();
        const rw2 = svc.startTransaction();
        expect(
          await rw2.getUnique<string, number>("col", "a", "counters"),
        ).to.equal(10);
        await rw1.update("counters", [["a", [11]]]);
        await rw1.commit();
        await rw2.update("counters", [["b", [99]]]);
        let rwErr: unknown = null;
        try {
          await rw2.commit();
        } catch (e: unknown) {
          rwErr = e;
        }
        expect(rwErr).to.be.instanceOf(SkipTransactionConflictError);
        // rw2's write to "b" was not applied.
        expect(await svc.getArray("col", "b", "counters")).to.deep.equal([20]);

        // 3. Write-write conflict (without reading): both write "a" -> second fails.
        const ww1 = svc.startTransaction();
        const ww2 = svc.startTransaction();
        await ww1.update("counters", [["a", [100]]]);
        await ww2.update("counters", [["a", [200]]]);
        await ww1.commit();
        let wwErr: unknown = null;
        try {
          await ww2.commit();
        } catch (e: unknown) {
          wwErr = e;
        }
        expect(wwErr).to.be.instanceOf(SkipTransactionConflictError);
        expect(await svc.getArray("col", "a", "counters")).to.deep.equal([100]);
      } finally {
        await svc.close();
      }
    });

    it("encodes undefined object fields as null in transaction keys to match CJSON", async () => {
      const svc = await initService({
        inputs: { items: new InputDefinition<Json, Json>([]) },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        const keyWithUndefined = {
          a: undefined as unknown as Json,
          b: 1,
        };
        await svc.update("items", [[keyWithUndefined, ["v1"]]]);

        const tx = svc.startTransaction();
        const found = await tx.getArray("col", keyWithUndefined, "items");
        expect(found).to.deep.equal(["v1"]);

        // Concurrent update via the CJSON-normalized key must trigger a read conflict.
        await svc.update("items", [[{ a: null, b: 1 }, ["v2"]]]);
        await tx.update("items", [["other", [42]]]);
        let conflictErr: unknown = null;
        try {
          await tx.commit();
        } catch (e: unknown) {
          conflictErr = e;
        }
        expect(conflictErr).to.be.instanceOf(SkipTransactionConflictError);
      } finally {
        await svc.close();
      }
    });

    it("handles prototype-named collections (__proto__, constructor) safely in transactions", async () => {
      const inputs = Object.fromEntries([
        ["__proto__", new InputDefinition<Json, Json>([])],
        ["constructor", new InputDefinition<Json, Json>([])],
      ]);
      const svc = await initService({
        inputs,
        resources: { col: CollectionResource },
        createGraph: (ins) => ins,
      });
      try {
        const tx = svc.startTransaction();
        await tx.update("__proto__", [["k1", ["v1"]]]);
        await tx.update("constructor", [["k2", ["v2"]]]);
        await tx.commit();

        expect(await svc.getArray("col", "k1", "__proto__")).to.deep.equal([
          "v1",
        ]);
        expect(await svc.getArray("col", "k2", "constructor")).to.deep.equal([
          "v2",
        ]);
      } finally {
        await svc.close();
      }
    });

    it("retries automatically in runTransaction under concurrent read-modify-write contention", async () => {
      const svc = await initService(
        makeCounterService() as unknown as SkipService<
          Record<string, InputDefinition<Json, Json>>,
          Record<string, EagerCollection<Json, Json>>
        >,
      );
      try {
        const increments = Array.from({ length: 5 }, () =>
          svc.runTransaction(
            async (tx) => {
              const cur = await tx.getUnique<string, number>(
                "col",
                "a",
                "counters",
              );
              await new Promise((r) => setTimeout(r, 5));
              await tx.update("counters", [["a", [cur + 1]]]);
              return cur + 1;
            },
            { maxRetries: 10 },
          ),
        );
        await Promise.all(increments);
        expect(await svc.getArray("col", "a", "counters")).to.deep.equal([5]);
      } finally {
        await svc.close();
      }
    });

    it("auto-aborts expired transactions after ttlMs", async () => {
      const svc = await initService(
        makeCounterService() as unknown as SkipService<
          Record<string, InputDefinition<Json, Json>>,
          Record<string, EagerCollection<Json, Json>>
        >,
      );
      try {
        const tx = svc.startTransaction({ ttlMs: 30 });
        await new Promise((r) => setTimeout(r, 80));
        let err: unknown = null;
        try {
          await tx.commit();
        } catch (e: unknown) {
          err = e;
        }
        expect(err).to.be.instanceOf(SkipTransactionClosedError);
      } finally {
        await svc.close();
      }
    });

    it("integrates OCC transactions with 2PC persistence (RocksDBPivotStore + SQLite) without touching stores on conflict", async () => {
      const dir = fs.mkdtempSync(path.join(os.tmpdir(), "skip-tx-2pc-"));
      dirsToClean.push(dir);
      const pivotPath = path.join(dir, "pivot.rocksdb");
      const sqlitePath = path.join(dir, "orders.sqlite");

      const pivot = new RocksDBPivotStore(pivotPath);
      const db = await openSqlite(sqlitePath);
      const sqlStore = new SqlTwoPhaseStore(fromNodeSqlite(db), {
        tableName: "orders",
      });
      const svc = await initService({
        pivotStore: pivot,
        inputs: {
          local: new InputDefinition([], "pivot"),
          orders: new InputDefinition([], sqlStore),
        },
        resources: { col: CollectionResource },
        createGraph: (inputs) => inputs,
      });
      try {
        await svc.updateAll({
          local: [["balance", [100]]],
          orders: [["count", [0]]],
        });

        const tx1 = svc.startTransaction();
        const tx2 = svc.startTransaction();
        const bal1 = await tx1.getUnique<string, number>(
          "col",
          "balance",
          "local",
        );
        const bal2 = await tx2.getUnique<string, number>(
          "col",
          "balance",
          "local",
        );
        await tx1.updateAll({
          local: [["balance", [bal1 - 40]]],
          orders: [["count", [1]]],
        });
        await tx2.updateAll({
          local: [["balance", [bal2 - 70]]],
          orders: [["count", [2]]],
        });

        await tx1.commit();

        // tx2 must fail with conflict BEFORE touching RocksDB or SQLite.
        let conflictErr: unknown = null;
        try {
          await tx2.commit();
        } catch (e: unknown) {
          conflictErr = e;
        }
        expect(conflictErr).to.be.instanceOf(SkipTransactionConflictError);

        expect(await pivot.load("local")).to.deep.equal([["balance", [60]]]);
        expect(await sqlStore.load()).to.deep.equal([["count", [1]]]);
        expect(await pivot.pendingCommits()).to.deep.equal([]);
        expect(await sqlStore.listPrepared()).to.deep.equal([]);
      } finally {
        await svc.close();
        pivot.close();
        db.close();
      }
    });
  });
}

initTransactionTests("Wasm", initWasmService);
initTransactionTests("Native", initNativeService);

describe("HTTP Server + SkipServiceBroker OCC transactions", () => {
  it("supports startTransaction, 409 conflict mapping, and runTransaction retries over HTTP", async () => {
    const controlPort = await getFreePort();
    const streamingPort = await getFreePort();
    const server = await runService(
      makeCounterService() as unknown as SkipService<
        Record<string, InputDefinition<Json, Json>>,
        Record<string, EagerCollection<Json, Json>>
      >,
      {
        control_port: controlPort,
        streaming_port: streamingPort,
        platform: "native",
      },
    );
    const broker = new SkipServiceBroker({
      host: "127.0.0.1",
      control_port: controlPort,
      streaming_port: streamingPort,
    });
    try {
      // 1. Manual startTransaction + read-your-own-writes + commit.
      const tx = await broker.startTransaction();
      expect(
        await tx.getUnique<string, number>("col", "a", "counters"),
      ).to.equal(0);
      await tx.update("counters", [["a", [10]]]);
      expect(
        await tx.getUnique<string, number>("col", "a", "doubled"),
      ).to.equal(20);
      await tx.commit();
      expect(
        await broker.getUnique<string, number>("col", "counters", "a"),
      ).to.equal(10);

      // 2. Manual conflict returns HTTP 409 mapped to SkipTransactionConflictError.
      const c1 = await broker.startTransaction();
      const c2 = await broker.startTransaction();
      expect(
        await c2.getUnique<string, number>("col", "a", "counters"),
      ).to.equal(10);
      await c1.update("counters", [["a", [11]]]);
      await c1.commit();
      await c2.update("counters", [["b", [99]]]);
      let conflictErr: unknown = null;
      try {
        await c2.commit();
      } catch (e: unknown) {
        conflictErr = e;
      }
      expect(conflictErr).to.be.instanceOf(SkipTransactionConflictError);

      // 3. 5 concurrent broker.runTransaction read-modify-write increments converge cleanly.
      await Promise.all(
        Array.from({ length: 5 }, () =>
          broker.runTransaction(
            async (t) => {
              const cur = await t.getUnique<string, number>(
                "col",
                "b",
                "counters",
              );
              await new Promise((r) => setTimeout(r, 5));
              await t.update("counters", [["b", [cur + 1]]]);
            },
            { maxRetries: 10 },
          ),
        ),
      );
      expect(
        await broker.getUnique<string, number>("col", "counters", "b"),
      ).to.equal(5);

      // 4. executeWithRetry rejects aborted transactions instead of returning success.
      let abortRetryErr: unknown = null;
      try {
        await broker.runTransaction(
          async (t) => {
            await t.abort();
            return "should-not-succeed";
          },
          { maxRetries: 0 },
        );
      } catch (e: unknown) {
        abortRetryErr = e;
      }
      expect(abortRetryErr).to.be.instanceOf(SkipTransactionClosedError);

      // 5. Invalid ttlMs returns 400; unknown collection returns 404 (not 410);
      //    commit replay is idempotent (200).
      const badTtlRes = await fetch(
        `http://127.0.0.1:${controlPort}/v1/transactions`,
        {
          method: "POST",
          headers: { "Content-Type": "application/json" },
          body: JSON.stringify({ ttlMs: -5 }),
        },
      );
      expect(badTtlRes.status).to.equal(400);

      const t4 = await broker.startTransaction();
      let unknownColErr: unknown = null;
      try {
        await t4.update("nonexistent_col", [["x", [1]]]);
      } catch (e: unknown) {
        unknownColErr = e;
      }
      expect(unknownColErr).to.be.instanceOf(Error);
      expect(unknownColErr).to.not.be.instanceOf(SkipTransactionClosedError);
      await t4.commit();
      // Idempotent HTTP commit replay returns 200.
      const replayRes = await fetch(
        `http://127.0.0.1:${controlPort}/v1/transactions/${encodeURIComponent(t4.id)}/commit`,
        { method: "POST" },
      );
      expect(replayRes.status).to.equal(200);

      // BrokerTransaction forwards falsy JSON params (0, false, "") and invokes onClose.
      const closedStates: [string, string][] = [];
      const t5 = await broker.startTransaction({
        onClose: (txId, finalState) => closedStates.push([txId, finalState]),
      });
      await t5.update("counters", []);
      expect(await t5.getAll("zeroParam", 0)).to.be.an("array");
      await t5.commit();
      expect(closedStates).to.deep.equal([[t5.id, "committed"]]);
    } finally {
      await server.close();
    }
  });
});
