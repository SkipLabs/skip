import fs from "node:fs";
import { performance } from "node:perf_hooks";

const wasmPath = process.argv[2];
const quick = process.argv.includes("--quick");

const bytes = fs.readFileSync(wasmPath);
const mod = new WebAssembly.Module(bytes);
const inst = new WebAssembly.Instance(mod, {
  env: {
    js_abort(code) {
      throw new Error(`Wasm aborted with code ${code}`);
    },
  },
});

const { bench_intern_dag } = inst.exports;

const smallIters = quick ? 50 : 200;
const largeIters = quick ? 3 : 10;

// Warmup JIT
bench_intern_dag(5, 100);

const t0 = performance.now();
const acc1 = bench_intern_dag(smallIters, 100);
const t1 = performance.now();

const t2 = performance.now();
const acc2 = bench_intern_dag(largeIters, 10000);
const t3 = performance.now();

if (acc1 === 0 && acc2 === 0) {
  process.stderr.write("unexpected zero\n");
}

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

emit("intern_small_ms", t1 - t0, "ms");
emit("intern_large_ms", t3 - t2, "ms");
