import fs from "node:fs";
import { performance } from "node:perf_hooks";

const wasmPath = process.argv[2];
const quick = process.argv.includes("--quick");

if (!wasmPath) {
  process.stderr.write(
    "Usage: node bench_wasm_obstack.mjs <wasm_path> [--quick]\n",
  );
  process.exit(1);
}

const bytes = fs.readFileSync(wasmPath);
const mod = new WebAssembly.Module(bytes);

function instantiate() {
  return new WebAssembly.Instance(mod, {
    env: {
      js_abort(code) {
        throw new Error(`Wasm aborted with code ${code}`);
      },
    },
  }).exports;
}

function emit(name, value, unit, better = "lower", regressionPct = 5.0) {
  process.stdout.write(
    `METRIC ${JSON.stringify({
      name,
      value,
      unit,
      better,
      regression_pct: regressionPct,
    })}\n`,
  );
}

const allocCount = quick ? 400000 : 1500000;
const extRootIters = quick ? 500000 : 2000000;
const nSmall = quick ? 120000 : 240000;
const nSparse = quick ? 60000 : 120000;
const nWide = quick ? 3000 : 6000;
const nStr = quick ? 10000 : 20000;

// Warmup Wasm JIT on a throwaway instance.
const warm = instantiate();
warm.bench_alloc_small(16, 20000);
warm.bench_alloc_small(32, 20000);
warm.bench_copy_external_root(5000);
warm.bench_copy_graph_setup(2000, 1000, 100, 500);
warm.bench_copy_graph_run();
warm.bench_copy_graph_teardown();

// Phase 1: 16-byte small-object obstack allocation latency.
const inst16 = instantiate();
const t0 = performance.now();
const acc16 = inst16.bench_alloc_small(16, allocCount);
const t1 = performance.now();
const alloc16Ns = ((t1 - t0) * 1e6) / allocCount;

// Phase 2: 32-byte small-object obstack allocation latency & linear footprint.
const inst32 = instantiate();
const t2 = performance.now();
const acc32 = inst32.bench_alloc_small(32, allocCount);
const t3 = performance.now();
const alloc32Ns = ((t3 - t2) * 1e6) / allocCount;
const alloc32FootprintMb =
  inst32.bench_get_last_footprint_bytes() / (1024 * 1024);
const alloc32Pages = inst32.bench_get_last_pages();

// Phase 3: SKIP_copy_with_pages external-root fast path.
const instExt = instantiate();
const t4 = performance.now();
const accExt = instExt.bench_copy_external_root(extRootIters);
const t5 = performance.now();
const copyExtRootNs = ((t5 - t4) * 1e6) / extRootIters;

// Phase 4: Multi-page mixed/sparse graph SKIP_copy_with_pages on linear memory.
const instCopy = instantiate();
const totalObjs = instCopy.bench_copy_graph_setup(nSmall, nSparse, nWide, nStr);
const copyPages = instCopy.bench_get_copy_inner_pages();
if (copyPages < 2) {
  throw new Error(
    `Expected >= 2 inner obstack pages to copy, got ${copyPages}`,
  );
}
const t6 = performance.now();
const accCopy = instCopy.bench_copy_graph_run();
const t7 = performance.now();
instCopy.bench_copy_graph_teardown();

const copyGraphMs = t7 - t6;
const copyMobjsS = totalObjs / (copyGraphMs / 1000) / 1e6;

if (acc16 === 0 && acc32 === 0 && accExt === 0 && accCopy === 0) {
  process.stderr.write("unexpected zero\n");
}

emit("alloc_16b_ns", alloc16Ns, "ns/op", "lower", 5.0);
emit("alloc_32b_ns", alloc32Ns, "ns/op", "lower", 5.0);
emit("alloc_32b_footprint_mb", alloc32FootprintMb, "MB", "lower", 1.0);
emit("alloc_32b_pages", alloc32Pages, "pages", "lower", 1.0);
emit("copy_ext_root_ns", copyExtRootNs, "ns/op", "lower", 5.0);
emit("copy_graph_ms", copyGraphMs, "ms", "lower", 5.0);
emit("copy_mobjs_s", copyMobjsS, "Mobjs/s", "higher", 5.0);
emit("copy_pages", copyPages, "pages", "info", 0.0);
