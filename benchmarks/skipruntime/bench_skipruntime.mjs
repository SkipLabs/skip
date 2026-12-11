import { performance } from "node:perf_hooks";
import { pathToFileURL } from "node:url";

const runtimeKind = process.argv[2];
const runtimeEntry = process.argv[3];
const coreEntry = process.argv[4];
const helpersEntry = process.argv[5];
const quick = process.argv.includes("--quick");

if (!runtimeKind || !runtimeEntry || !coreEntry) {
  process.stderr.write(
    "Usage: node bench_skipruntime.mjs <wasm|native> <runtime-entry.js> <core-entry.js> [helpers-entry.js] [--quick]\n",
  );
  process.exit(1);
}

if (runtimeKind !== "wasm" && runtimeKind !== "native") {
  process.stderr.write(`Unknown skipruntime mode: ${runtimeKind}\n`);
  process.exit(1);
}

const { initService } = await import(pathToFileURL(runtimeEntry).href);
const { InputDefinition } = await import(pathToFileURL(coreEntry).href);

let SumReducer;
let CountReducer;
if (helpersEntry && helpersEntry !== "--quick") {
  const helpers = await import(pathToFileURL(helpersEntry).href);
  SumReducer = helpers.Sum;
  CountReducer = helpers.Count;
} else {
  SumReducer = class FallbackSum {
    initial = 0;
    add(accum, value) {
      return (accum ?? 0) + value;
    }
    remove(accum, value) {
      return accum - value;
    }
  };
  CountReducer = class FallbackCount {
    initial = 0;
    add(accum, _value) {
      return (accum ?? 0) + 1;
    }
    remove(accum, _value) {
      return accum - 1;
    }
  };
}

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

class ByGroupMapper {
  mapEntry(_key, values) {
    const out = [];
    for (const v of values) {
      if (v.active) {
        out.push([v.group, v.amount * v.weight]);
      }
    }
    return out;
  }
}

class EnrichGroupMapper {
  constructor(counts) {
    this.counts = counts;
  }

  mapEntry(group, values) {
    const total = values.getUnique();
    const countArr = this.counts.getArray(group);
    const count = countArr.length > 0 ? countArr[0] : 0;
    const avg = count > 0 ? total / count : 0;
    return [[group, { total, count, avg }]];
  }
}

class TotalsResource {
  instantiate(collections) {
    return collections.enriched;
  }
}

class GroupDetailResource {
  constructor(params) {
    this.group =
      params && typeof params === "object" && typeof params.group === "string"
        ? params.group
        : "grp_0";
  }

  instantiate(collections) {
    return collections.byGroup.slice(this.group, this.group);
  }
}

const numRecords = quick ? 2000 : 8000;
const numGroups = 64;
const queryRounds = quick ? 15 : 60;
const singleUpdates = quick ? 20 : 80;
const batchUpdates = quick ? 8 : 32;
const batchSize = 16;

const service = {
  inputs: {
    events: new InputDefinition(),
  },
  resources: {
    totals: TotalsResource,
    groupDetail: GroupDetailResource,
  },
  createGraph(inputs) {
    const byGroup = inputs.events.map(ByGroupMapper);
    const groupTotals = inputs.events.mapReduce(ByGroupMapper)(SumReducer);
    const groupCounts = inputs.events.mapReduce(ByGroupMapper)(CountReducer);
    const enriched = groupTotals.map(EnrichGroupMapper, groupCounts);
    return { byGroup, enriched };
  },
};

const initialEntries = [];
for (let i = 0; i < numRecords; i++) {
  initialEntries.push([
    i,
    [
      {
        group: `grp_${i % numGroups}`,
        amount: ((i * 37) % 1000) + 1,
        weight: ((i % 5) + 1) * 0.5,
        active: true,
      },
    ],
  ]);
}

const instance = await initService(service);
try {
  // 1. Batch ingest into reactive graph (map + mapReduce + join map)
  const tIngest0 = performance.now();
  await instance.update("events", initialEntries);
  const tIngest1 = performance.now();

  // Warmup and correctness check on reactive resource outputs
  const initialTotals = await instance.getAll("totals");
  if (initialTotals.length !== numGroups) {
    throw new Error(
      `Expected ${numGroups} groups in totals, got ${initialTotals.length}`,
    );
  }
  const sampleDetail = await instance.getAll("groupDetail", {
    group: "grp_0",
  });
  if (sampleDetail.length !== 1) {
    throw new Error(
      `Expected 1 entry for grp_0 detail, got ${sampleDetail.length}`,
    );
  }

  // 2. Fanout reactive resource reads (getAll + targeted getArray + sliced resource)
  let checksum = 0;
  const tQuery0 = performance.now();
  for (let r = 0; r < queryRounds; r++) {
    const allTotals = await instance.getAll("totals");
    checksum += allTotals.length;
    for (let g = 0; g < 8; g++) {
      const grp = `grp_${(r * 7 + g) % numGroups}`;
      const arr = await instance.getArray("totals", grp);
      if (arr.length > 0) {
        checksum += arr[0].count;
      }
    }
    const detail = await instance.getAll("groupDetail", {
      group: `grp_${r % numGroups}`,
    });
    checksum += detail.length;
  }
  const tQuery1 = performance.now();

  // 3. Incremental single-key and small-batch updates propagating through graph
  const tInc0 = performance.now();
  for (let u = 0; u < singleUpdates; u++) {
    const key = (u * 97) % numRecords;
    const grp = `grp_${(key + u) % numGroups}`;
    await instance.update("events", [
      [
        key,
        [
          {
            group: grp,
            amount: 500 + u,
            weight: 1.5,
            active: true,
          },
        ],
      ],
    ]);
  }
  for (let b = 0; b < batchUpdates; b++) {
    const batch = [];
    for (let k = 0; k < batchSize; k++) {
      const key = (b * batchSize * 13 + k * 7) % numRecords;
      batch.push([
        key,
        [
          {
            group: `grp_${(key + b) % numGroups}`,
            amount: 250 + b * 10 + k,
            weight: 2.0,
            active: true,
          },
        ],
      ]);
    }
    await instance.update("events", batch);
  }
  const postUpdate = await instance.getArray("totals", "grp_0");
  const tInc1 = performance.now();

  if (postUpdate.length !== 1 || checksum === -1) {
    throw new Error("Unexpected empty post-update totals entry");
  }

  emit("ingest_ms", tIngest1 - tIngest0, "ms");
  emit("fanout_query_ms", tQuery1 - tQuery0, "ms");
  emit("incremental_update_ms", tInc1 - tInc0, "ms");
} finally {
  await instance.close();
}
