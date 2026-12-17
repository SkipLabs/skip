# @skip-adapter/sql

Dialect-extensible SQL persistence adapter for the Skip Framework, providing
`SqlStore` (`Store`) and `SqlTwoPhaseStore` (`TwoPhaseStore`) with zero external
ORM/query-builder dependencies.

Built-in dialect presets:

- `sqliteDialect` (`fromNodeSqlite` for Node 22 `node:sqlite` / Bun `bun:sqlite`)
- `postgresDialect` (`fromPgPool` for `pg`)
- `mysqlDialect` (`fromMysqlPool` for `mysql2/promise`)
- `oracleDialect` (`fromOracleConnection` for `oracledb`, with `autoCreateTables: false` support)

Any other SQL engine can implement the `SqlDialect` and `SqlExecutor` interfaces.

## Installation

```sh
npm i @skip-adapter/sql
```

## Usage

```ts
import { DatabaseSync } from "node:sqlite";
import { InputDefinition } from "@skipruntime/core";
import { SqlTwoPhaseStore, fromNodeSqlite } from "@skip-adapter/sql";

const db = new DatabaseSync("./data/orders.sqlite");
const ordersStore = new SqlTwoPhaseStore(fromNodeSqlite(db), {
  tableName: "orders",
});

const inputs = {
  orders: new InputDefinition([], ordersStore),
};
```
