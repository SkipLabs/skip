import fs from "node:fs";
import { performance } from "node:perf_hooks";

const wasmPath = process.argv[2];
const benchCase = process.argv[3];
const quick = process.argv.includes("--quick");

if (!wasmPath || !benchCase) {
  process.stderr.write(
    "Usage: node bench_wasm_gc.mjs <wasm_path> <case> [--quick]\n",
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

if (benchCase === "wasm-minor-evac") {
  const churnAllocs = quick ? 400000 : 2000000;
  const evacRounds = quick ? 30 : 150;
  const nodesPerRound = 2048;

  // Warmup Wasm JIT on a throwaway instance.
  const warm = instantiate();
  warm.bench_minor_alloc_churn(20000);
  warm.bench_minor_evac_dag(3, 512);

  // Phase 1: nursery allocation churn.
  const inst1 = instantiate();
  const t0 = performance.now();
  const acc1 = inst1.bench_minor_alloc_churn(churnAllocs);
  const t1 = performance.now();
  const churnMs = t1 - t0;
  const churnMinors = inst1.bench_get_minor_gcs();

  // Phase 2: minor GC DAG evacuation with OLD->YOUNG edges.
  const inst2 = instantiate();
  const t2 = performance.now();
  const acc2 = inst2.bench_minor_evac_dag(evacRounds, nodesPerRound);
  const t3 = performance.now();
  const evacMs = t3 - t2;
  const evacMinors = inst2.bench_get_minor_gcs();
  const linearMb = inst2.bench_get_linear_used_bytes() / (1024 * 1024);

  if (acc1 === 0 && acc2 === 0) {
    process.stderr.write("unexpected zero\n");
  }
  if (churnMinors === 0 || evacMinors < evacRounds) {
    throw new Error(
      `Expected minor GCs (churn=${churnMinors}, evac=${evacMinors})`,
    );
  }

  emit("churn_ms", churnMs, "ms", "lower", 5.0);
  emit(
    "churn_ns_per_alloc",
    (churnMs * 1e6) / churnAllocs,
    "ns/op",
    "lower",
    5.0,
  );
  emit("evac_ms", evacMs, "ms", "lower", 5.0);
  emit("evac_us_per_gc", (evacMs * 1000) / evacRounds, "us/op", "lower", 5.0);
  emit("minor_gcs", churnMinors + evacMinors, "count", "info", 0.0);
  emit("linear_mem_mb", linearMb, "MB", "lower", 5.0);
} else if (benchCase === "wasm-major-mark") {
  const treeDepth = quick ? 15 : 17; // 65K vs 262K nodes
  const dagNodes = quick ? 60000 : 250000;
  const gcs = quick ? 3 : 10;

  // Warmup Wasm JIT on a throwaway instance.
  const warm = instantiate();
  warm.bench_major_tree_setup(11);
  warm.bench_major_collect(1);
  warm.bench_major_teardown();

  // Phase 1: zero-dup binary tree major mark/sweep.
  const instTree = instantiate();
  instTree.bench_major_tree_setup(treeDepth);
  const t0 = performance.now();
  const treeLive = instTree.bench_major_collect(gcs);
  const t1 = performance.now();
  instTree.bench_major_teardown();
  const treeMsPerGc = (t1 - t0) / gcs;

  // Phase 2: high-sharing DAG major mark/sweep.
  const instDag = instantiate();
  instDag.bench_major_dag_setup(dagNodes);
  const t2 = performance.now();
  const dagLive = instDag.bench_major_collect(gcs);
  const t3 = performance.now();
  instDag.bench_major_teardown();
  const dagMsPerGc = (t3 - t2) / gcs;

  emit("tree_ms_per_gc", treeMsPerGc, "ms/op", "lower", 5.0);
  emit("tree_live_mb", treeLive / (1024 * 1024), "MB", "info", 0.0);
  emit("dag_ms_per_gc", dagMsPerGc, "ms/op", "lower", 5.0);
  emit("dag_live_mb", dagLive / (1024 * 1024), "MB", "info", 0.0);
} else if (benchCase === "wasm-region-evac") {
  const enterExitIters = quick ? 5000 : 20000;
  const evacRounds = quick ? 10 : 40;
  const survivorNodes = 1500;
  const garbageBlobs = 60000; // >32 Immix blocks (~2.4 MiB) -> forces evac

  // Warmup Wasm JIT on a throwaway instance.
  const warm = instantiate();
  warm.bench_region_enter_exit(500);
  warm.bench_region_evac(2, 200, 60000);

  // Phase 1: @gc region enter/exit_void cycles.
  const inst1 = instantiate();
  const t0 = performance.now();
  const acc1 = inst1.bench_region_enter_exit(enterExitIters);
  const t1 = performance.now();
  const enterExitNs = ((t1 - t0) * 1e6) / enterExitIters;

  // Phase 2: @gc region multi-block survivor evacuation.
  const inst2 = instantiate();
  const t2 = performance.now();
  const acc2 = inst2.bench_region_evac(evacRounds, survivorNodes, garbageBlobs);
  const t3 = performance.now();
  const evacMs = t3 - t2;
  const regionEvacs = inst2.bench_get_region_evacs();
  const linearMb = inst2.bench_get_linear_used_bytes() / (1024 * 1024);

  if (acc1 === 0 && acc2 === 0) {
    process.stderr.write("unexpected zero\n");
  }
  if (regionEvacs < evacRounds) {
    throw new Error(
      `Expected >= ${evacRounds} region evacuations, got ${regionEvacs}`,
    );
  }

  emit("enter_exit_ns", enterExitNs, "ns/op", "lower", 5.0);
  emit("evac_ms", evacMs, "ms", "lower", 5.0);
  emit("ms_per_evac", evacMs / evacRounds, "ms/op", "lower", 5.0);
  emit("region_evacs", regionEvacs, "count", "info", 0.0);
  emit("linear_mem_mb", linearMb, "MB", "lower", 5.0);
} else if (benchCase === "wasm-linear-pressure") {
  const heapMb = 16;
  const rounds = quick ? 10 : 40;
  const garbagePerRound = 30000;

  // Warmup Wasm JIT on a throwaway instance.
  const warm = instantiate();
  warm.bench_linear_pressure(heapMb, 2, 10000);

  const inst = instantiate();
  const t0 = performance.now();
  const acc = inst.bench_linear_pressure(heapMb, rounds, garbagePerRound);
  const t1 = performance.now();
  const elapsedMs = t1 - t0;
  const majorGcs = inst.bench_get_major_gcs();
  const minorGcs = inst.bench_get_minor_gcs();
  const linearMb = inst.bench_get_linear_used_bytes() / (1024 * 1024);

  if (acc === 0) {
    process.stderr.write("unexpected zero\n");
  }
  if (majorGcs < 2) {
    throw new Error(
      `Expected tight-heap pressure to trigger major GCs, got ${majorGcs}`,
    );
  }

  emit("time_ms", elapsedMs, "ms", "lower", 5.0);
  emit("ms_per_round", elapsedMs / rounds, "ms/op", "lower", 5.0);
  emit("major_gcs", majorGcs, "count", "info", 0.0);
  emit("minor_gcs", minorGcs, "count", "info", 0.0);
  emit("linear_mem_mb", linearMb, "MB", "lower", 5.0);
} else {
  process.stderr.write(`Unknown wasm-gc benchmark case: ${benchCase}\n`);
  process.exit(1);
}
