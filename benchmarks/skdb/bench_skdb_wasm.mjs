import { performance } from "node:perf_hooks";
import { pathToFileURL } from "node:url";

const mode = process.argv[2];
const nodeEntry = process.argv[3];
const quick = process.argv.includes("--quick");

if (!mode || !nodeEntry) {
  process.stderr.write(
    "Usage: node bench_skdb_wasm.mjs <float|int64|bulkingest> <path/to/sql/ts/dist/src/node.js> [--quick]\n",
  );
  process.exit(1);
}

const { createSkdb } = await import(pathToFileURL(nodeEntry).href);
const skdb = await createSkdb({ asWorker: false });

const rows = quick ? 2048 : 8192;
const iters = quick ? 10 : 50;

function emit(name, value, unit, better = "lower") {
  process.stdout.write(
    `METRIC ${JSON.stringify({
      name,
      value,
      unit,
      better,
      regression_pct: 5.0,
    })}\n`,
  );
}

if (mode === "float") {
  await skdb.exec("CREATE TABLE tf (id INTEGER PRIMARY KEY, f FLOAT);");
  const stmts = [];
  for (let i = 0; i < rows; i++) {
    // Full 17-digit mantissas exercising raw f64 vs text+parseFloat (PR #1720).
    const v = ((i + 1) * Math.PI) / 7.123456789012345;
    stmts.push(`INSERT INTO tf VALUES (${i}, ${v.toPrecision(17)});`);
  }
  await skdb.exec(stmts.join("\n"));

  // Warmup
  await skdb.exec("SELECT f FROM tf;");

  const samples = [];
  for (let r = 0; r < iters; r++) {
    const t0 = performance.now();
    const res = await skdb.exec("SELECT f FROM tf;");
    const t1 = performance.now();
    if (res.length !== rows) {
      throw new Error(`Expected ${rows} float rows, got ${res.length}`);
    }
    samples.push(t1 - t0);
  }
  samples.sort((a, b) => a - b);
  const med = samples[Math.floor(samples.length / 2)];

  const c0 = performance.now();
  for (let r = 0; r < iters; r++) {
    await skdb.exec("SELECT count(f) FROM tf;");
  }
  const c1 = performance.now();

  emit("select_float_ms", med, "ms");
  emit("us_per_row", (med * 1000.0) / rows, "us/op");
  emit("count_control_ms", (c1 - c0) / iters, "ms");
} else if (mode === "int64") {
  await skdb.exec("CREATE TABLE ti (id INTEGER PRIMARY KEY, i INTEGER);");
  const stmts = [];
  for (let i = 0; i < rows; i++) {
    // Out-of-int32-range timestamps (PR #1722).
    const v = 1700000000000 + i * 1009;
    stmts.push(`INSERT INTO ti VALUES (${i}, ${v});`);
  }
  await skdb.exec(stmts.join("\n"));

  // Warmup
  await skdb.exec("SELECT i FROM ti;");

  const samples = [];
  for (let r = 0; r < iters; r++) {
    const t0 = performance.now();
    const res = await skdb.exec("SELECT i FROM ti;");
    const t1 = performance.now();
    if (res.length !== rows) {
      throw new Error(`Expected ${rows} int64 rows, got ${res.length}`);
    }
    samples.push(t1 - t0);
  }
  samples.sort((a, b) => a - b);
  const med = samples[Math.floor(samples.length / 2)];

  emit("select_int64_ms", med, "ms");
  emit("us_per_row", (med * 1000.0) / rows, "us/op");
} else if (mode === "bulkingest") {
  // Large bulk load through the Wasm32 module with recurring primary keys
  // and a secondary UNIQUE column, measuring load throughput and process
  // RSS growth (a proxy for Wasm32 linear-memory growth on large streams).
  const nKeys = quick ? 2000 : 20000;
  await skdb.exec(
    "CREATE TABLE wi (id INTEGER PRIMARY KEY, grp INTEGER, val FLOAT, label TEXT, u TEXT UNIQUE);",
  );

  const stmts = [];
  for (let i = 0; i < nKeys; i++) {
    stmts.push(
      `INSERT INTO wi VALUES (${i}, ${i % 64}, ${(i * 1.5).toFixed(4)}, 'label_${i}', 'u_${i}');`,
    );
    if (i >= 64 && i % 7 === 0) {
      const j = i - 64;
      stmts.push(
        `UPDATE wi SET val = ${(j * 2.5).toFixed(4)}, label = 'label_${j}_v2', u = 'u_${j}_v2' WHERE id = ${j};`,
      );
    }
  }

  const rssBefore = process.memoryUsage().rss;
  const t0 = performance.now();
  await skdb.exec(stmts.join("\n"));
  const t1 = performance.now();
  const rssAfter = process.memoryUsage().rss;

  const countRes = await skdb.exec("SELECT count(*) FROM wi;");
  const countVal = Number(Object.values(countRes[0])[0]);
  if (countVal !== nKeys) {
    throw new Error(`Expected ${nKeys} rows after bulk load, got ${countVal}`);
  }

  const loadMs = t1 - t0;
  emit("bulk_load_ms", loadMs, "ms");
  emit(
    "bulk_rows_per_sec",
    (stmts.length / loadMs) * 1000.0,
    "rows/s",
    "higher",
  );
  emit("rss_growth_mb", (rssAfter - rssBefore) / (1024 * 1024), "MB");
} else {
  process.stderr.write(`Unknown skdb wasm mode: ${mode}\n`);
  process.exit(1);
}
