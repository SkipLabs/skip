import { performance } from "node:perf_hooks";
import { pathToFileURL } from "node:url";

const mode = process.argv[2];
const nodeEntry = process.argv[3];
const quick = process.argv.includes("--quick");

if (!mode || !nodeEntry) {
  process.stderr.write(
    "Usage: node bench_skdb_wasm.mjs <float|int64> <path/to/sql/ts/dist/src/node.js> [--quick]\n",
  );
  process.exit(1);
}

const { createSkdb } = await import(pathToFileURL(nodeEntry).href);
const skdb = await createSkdb({ asWorker: false });

const rows = quick ? 2048 : 8192;
const iters = quick ? 10 : 50;

function emit(name, value, unit) {
  process.stdout.write(
    `METRIC ${JSON.stringify({
      name,
      value,
      unit,
      better: "lower",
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
} else {
  process.stderr.write(`Unknown skdb wasm mode: ${mode}\n`);
  process.exit(1);
}
