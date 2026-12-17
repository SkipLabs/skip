# @skip-adapter/rocksdb

RocksDB persistence adapter for the Skip Framework, providing:

- `RocksDBPivotStore`: durable 2PC `PivotStore` (atomic `transactionSync` + WAL `syncWal`) hosting both the commit log and optional `"pivot"` input collections.
- `RocksDBStore`: single-collection non-2PC `Store`.
- `RocksDBTwoPhaseStore`: 2PC-capable `TwoPhaseStore` (`prepare`, idempotent `commit`/`abort`, `listPrepared`).

## Installation

```sh
npm i @skip-adapter/rocksdb
```

## Usage

```ts
import { InputDefinition } from "@skipruntime/core";
import { RocksDBPivotStore, RocksDBTwoPhaseStore } from "@skip-adapter/rocksdb";

const pivotStore = new RocksDBPivotStore("./data/pivot.rocksdb");
const ordersStore = new RocksDBTwoPhaseStore("./data/orders.rocksdb", {
  collection: "orders",
});

const service = {
  pivotStore,
  inputs: {
    local: new InputDefinition([], "pivot"),
    orders: new InputDefinition([], ordersStore),
  },
  resources: { /* ... */ },
  createGraph: (inputs) => inputs,
};
```
