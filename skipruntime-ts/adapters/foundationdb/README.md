# @skip-adapter/foundationdb

FoundationDB persistence adapter for the Skip Framework, providing:

- `FoundationDBPivotStore`: distributed ACID `PivotStore` backed by FoundationDB transactions.
- `FoundationDBStore`: single-collection non-2PC `Store`.
- `FoundationDBTwoPhaseStore`: 2PC-capable `TwoPhaseStore` (`prepare`, idempotent `commit`/`abort`, `listPrepared`).

Accepts any FoundationDB `Database` instance matching the official `foundationdb`
npm package (`doTransaction`, `get`, `set`, `clear`, `getRangeAll`) without
requiring native `libfdb_c` headers at install time.

## Installation

```sh
npm i @skip-adapter/foundationdb foundationdb
```

## Usage

```ts
import fdb from "foundationdb";
import { InputDefinition } from "@skipruntime/core";
import { FoundationDBPivotStore } from "@skip-adapter/foundationdb";

fdb.setAPIVersion(730);
const db = fdb.open();
const pivotStore = new FoundationDBPivotStore(db, { prefix: "my-service/" });

const service = {
  pivotStore,
  inputs: {
    users: new InputDefinition([], "pivot"),
  },
  resources: { /* ... */ },
  createGraph: (inputs) => inputs,
};
```
