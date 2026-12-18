import { test, expect } from "@playwright/test";
import { tests, type Test } from "./tests.js";
import { createSkdb, type SKDB } from "skdb";
import { SKDBMemory } from "skdb/skdb_skdb.js";

function run(t: Test, asWorker: boolean) {
  test(t.name, async () => {
    const skdb = await createSkdb({ asWorker: asWorker });
    const res = await t.fun(skdb);
    t.check(res);
  });
}

tests(false).forEach((t) => {
  run(t, false);
});
tests(true).forEach((t) => {
  run(t, true);
});

const N = 765000; // we should be able to process this many rows without running out of address space

// this is to detect memory regression in wasm, it's not a behaviour
// test. running only in node as I saw timeout flakiness with firefox.
run(
  {
    name: "Write-csv memory regression test",
    fun: async (skdb: SKDB) => {
      test.slow();
      await skdb.exec(
        "CREATE TABLE no_pk_inserts (id INTEGER, client INTEGER, value INTEGER, skdb_access TEXT NOT NULL);",
        {},
      );

      const rows = ["^no_pk_inserts"];
      for (let i = 0; i < N; i++) {
        rows.push(`1\t${i},1,${i},read-write`);
      }
      rows.push(":10");
      /* eslint-disable-next-line @typescript-eslint/no-unsafe-call */
      (skdb as any).skdbSync.runLocal(["write-csv"], rows.join("\n") + "\n");

      return await skdb.exec("select count(*) as n from no_pk_inserts");
    },
    check: (res) => {
      expect(res).toEqual([{ n: N }]);
    },
  },
  false,
);

run(
  {
    name: "Write-csv LWW duplicate PK in same batch",
    fun: async (skdb: SKDB) => {
      await skdb.exec(
        "CREATE TABLE lww_pk (id INTEGER PRIMARY KEY, val INTEGER, skdb_access TEXT NOT NULL);",
        {},
      );
      const rows = [
        "^lww_pk",
        "1\t1,10,read-write",
        "1\t1,20,read-write",
        "1\t2,100,read-write",
        "1\t1,30,read-write",
        "0\t2,100,read-write",
        "1\t2,200,read-write",
        ":10",
      ];
      /* eslint-disable-next-line @typescript-eslint/no-unsafe-call */
      (skdb as any).skdbSync.runLocal(["write-csv"], rows.join("\n") + "\n");

      return await skdb.exec("select id, val from lww_pk order by id");
    },
    check: (res) => {
      expect(res).toEqual([
        { id: 1, val: 30 },
        { id: 2, val: 200 },
      ]);
    },
  },
  false,
);

test("SKDBMemory.restore validates pageids and copies TypedArray views without corruption", () => {
  const pageBitSize = 16; // 64 KiB pages for compact test memory
  const pageSize = 1 << pageBitSize;
  let buf = new ArrayBuffer(pageSize);
  const growDeltas: number[] = [];
  let reanchored = 0;
  const mem = new SKDBMemory(
    () => buf,
    (delta) => {
      growDeltas.push(delta);
      const next = new ArrayBuffer(buf.byteLength + delta * 65536);
      new Uint8Array(next).set(new Uint8Array(buf));
      buf = next;
      return (buf.byteLength - delta * 65536) / 65536;
    },
    () => {
      reanchored++;
    },
    pageSize,
    () => -1,
    pageBitSize,
  );

  // Reject NaN, Infinity, and non-integer pageids before mutating memory.
  for (const badId of [Number.NaN, Number.POSITIVE_INFINITY, 1.5]) {
    expect(() =>
      mem.restore([{ pageid: badId, content: new Uint8Array([1, 2, 3, 4]) }]),
    ).toThrow(/Invalid snapshot pageid/);
  }
  expect(growDeltas).toEqual([]);
  expect(reanchored).toBe(0);

  // Reject snapshots exceeding Wasm32 limit atomically without partial writes.
  expect(() =>
    mem.restore([
      { pageid: 0, content: new Uint8Array([0xaa, 0xbb, 0xcc, 0xdd]) },
      { pageid: 65535, content: new Uint8Array([0xee]) },
    ]),
  ).toThrow(/exceeds Wasm32 linear memory limit/);
  expect(new Uint8Array(buf, 0, 4)).toEqual(new Uint8Array([0, 0, 0, 0]));
  expect(growDeltas).toEqual([]);
  expect(reanchored).toBe(0);

  // Restore sliced Uint8Array (non-zero byteOffset, non-4-byte-aligned length)
  // past current buffer end: must grow, copy exact bytes, and reanchor heap_end.
  const backing = new Uint8Array([0xff, 0x11, 0x22, 0x33, 0x44, 0x55, 0xee]);
  const slice = backing.subarray(1, 6);
  mem.restore([{ pageid: 1, content: slice }]);
  expect(growDeltas).toEqual([1]);
  expect(reanchored).toBe(1);
  expect(new Uint8Array(buf, pageSize, 6)).toEqual(
    new Uint8Array([0x11, 0x22, 0x33, 0x44, 0x55, 0x00]),
  );
});
