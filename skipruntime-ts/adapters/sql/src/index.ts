import {
  AsyncMutex,
  SkipPersistenceError,
  canonicalJsonStringify,
  type Entry,
  type Json,
  type Store,
  type TwoPhaseStore,
} from "@skipruntime/core";

/**
 * Extensible SQL dialect descriptor.
 *
 * Implement this interface to target any SQL database (SQLite, PostgreSQL,
 * MySQL/MariaDB, Oracle, SQL Server, DuckDB, etc.). Built-in presets are
 * exported as {@link sqliteDialect}, {@link postgresDialect},
 * {@link mysqlDialect}, and {@link oracleDialect}.
 */
export interface SqlDialect {
  /** Human-readable dialect name (e.g. `"sqlite"`, `"postgres"`, `"oracle"`). */
  readonly name: string;
  /** Return the 1-based parameter placeholder (e.g. `"?"`, `"$1"`, `":1"`). */
  placeholder(index: number): string;
  /** Quote a SQL identifier safely for this dialect. */
  quoteIdent(ident: string): string;
  /** DDL statement to create the data table (`k`, `entry`). */
  createDataTableSql(quotedTable: string): string;
  /** DDL statement to create the prepared-transactions table (`tx_id`, `entries`). */
  createPreparedTableSql(quotedTable: string): string;
  /**
   * Single-statement upsert for `(k, entry)` using placeholders 1 (`k`) and 2 (`entry`),
   * or `null` to use the universal ANSI `DELETE` + `INSERT` fallback inside the transaction.
   */
  upsertDataSql(quotedTable: string): string | null;
  /**
   * Single-statement upsert for `(tx_id, entries)` using placeholders 1 (`tx_id`) and 2 (`entries`),
   * or `null` to use the universal ANSI `DELETE` + `INSERT` fallback inside the transaction.
   */
  upsertPreparedSql(quotedTable: string): string | null;
  /**
   * Optional single-statement atomic consume (`DELETE ... WHERE tx_id = $1 RETURNING entries`)
   * used during `SqlTwoPhaseStore.commit()` to prevent concurrent commits from
   * re-applying stale prepared batches.
   */
  deletePreparedReturningSql?(quotedTable: string): string | null;
  /**
   * Optional locked `SELECT entries ... FOR UPDATE` statement used during
   * `SqlTwoPhaseStore.commit()` when `deletePreparedReturningSql` is not used.
   */
  selectPreparedForUpdateSql?(quotedTable: string): string;
  /** Maximum character length of the primary key column `k` (e.g., 512 for MySQL VARCHAR(512)). */
  readonly maxKeyChars?: number;
  /** Maximum UTF-8 byte length of the primary key column `k` (e.g., 4000 for Oracle VARCHAR2(4000)). */
  readonly maxKeyBytes?: number;
  /** Maximum character length of `tx_id` (e.g., 255 for MySQL VARCHAR(255)). */
  readonly maxTxIdChars?: number;
  /** Maximum UTF-8 byte length of `tx_id` (e.g., 255 for Oracle VARCHAR2(255)). */
  readonly maxTxIdBytes?: number;
}

function quoteDouble(ident: string): string {
  return `"${ident.replace(/"/g, '""')}"`;
}

function quoteBacktick(ident: string): string {
  return `\`${ident.replace(/`/g, "``")}\``;
}

/** SQLite dialect preset (compatible with `node:sqlite`, `better-sqlite3`, LibSQL). */
export const sqliteDialect: SqlDialect = {
  name: "sqlite",
  placeholder: () => "?",
  quoteIdent: quoteDouble,
  createDataTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (k TEXT PRIMARY KEY, entry TEXT NOT NULL)`,
  createPreparedTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (tx_id TEXT PRIMARY KEY, entries TEXT NOT NULL)`,
  upsertDataSql: (t) =>
    `INSERT INTO ${t} (k, entry) VALUES (?, ?) ON CONFLICT(k) DO UPDATE SET entry = excluded.entry`,
  upsertPreparedSql: (t) =>
    `INSERT INTO ${t} (tx_id, entries) VALUES (?, ?) ON CONFLICT(tx_id) DO UPDATE SET entries = excluded.entries`,
};

/** PostgreSQL dialect preset (compatible with `pg`, CockroachDB). */
export const postgresDialect: SqlDialect = {
  name: "postgres",
  placeholder: (i) => `$${i}`,
  quoteIdent: quoteDouble,
  createDataTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (k TEXT PRIMARY KEY, entry TEXT NOT NULL)`,
  createPreparedTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (tx_id TEXT PRIMARY KEY, entries TEXT NOT NULL)`,
  upsertDataSql: (t) =>
    `INSERT INTO ${t} (k, entry) VALUES ($1, $2) ON CONFLICT (k) DO UPDATE SET entry = EXCLUDED.entry`,
  upsertPreparedSql: (t) =>
    `INSERT INTO ${t} (tx_id, entries) VALUES ($1, $2) ON CONFLICT (tx_id) DO UPDATE SET entries = EXCLUDED.entries`,
  deletePreparedReturningSql: (t) =>
    `DELETE FROM ${t} WHERE tx_id = $1 RETURNING entries`,
  selectPreparedForUpdateSql: (t) =>
    `SELECT entries FROM ${t} WHERE tx_id = $1 FOR UPDATE`,
};

/** MySQL / MariaDB dialect preset (compatible with `mysql2/promise`). */
export const mysqlDialect: SqlDialect = {
  name: "mysql",
  placeholder: () => "?",
  quoteIdent: quoteBacktick,
  createDataTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (k VARCHAR(512) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin PRIMARY KEY, entry LONGTEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NOT NULL) ENGINE=InnoDB`,
  createPreparedTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (tx_id VARCHAR(255) CHARACTER SET utf8mb4 COLLATE utf8mb4_bin PRIMARY KEY, entries LONGTEXT CHARACTER SET utf8mb4 COLLATE utf8mb4_bin NOT NULL) ENGINE=InnoDB`,
  upsertDataSql: (t) =>
    `INSERT INTO ${t} (k, entry) VALUES (?, ?) ON DUPLICATE KEY UPDATE entry = VALUES(entry)`,
  upsertPreparedSql: (t) =>
    `INSERT INTO ${t} (tx_id, entries) VALUES (?, ?) ON DUPLICATE KEY UPDATE entries = VALUES(entries)`,
  selectPreparedForUpdateSql: (t) =>
    `SELECT entries FROM ${t} WHERE tx_id = ? FOR UPDATE`,
  maxKeyChars: 512,
  maxTxIdChars: 255,
};

/**
 * Oracle dialect preset (compatible with `oracledb`).
 *
 * Uses `:1`/`:2` bind variables, `VARCHAR2`/`CLOB`, and `MERGE INTO` upserts
 * binding `:2` directly to the `CLOB` target column (avoiding the 4000-byte
 * `SELECT :2 FROM dual` `VARCHAR2` limit).
 * For Oracle versions prior to 23ai where `CREATE TABLE IF NOT EXISTS` is not
 * supported, pre-create the tables and pass `autoCreateTables: false`.
 */
export const oracleDialect: SqlDialect = {
  name: "oracle",
  placeholder: (i) => `:${i}`,
  quoteIdent: quoteDouble,
  createDataTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (k VARCHAR2(4000) PRIMARY KEY, entry CLOB NOT NULL)`,
  createPreparedTableSql: (t) =>
    `CREATE TABLE IF NOT EXISTS ${t} (tx_id VARCHAR2(255) PRIMARY KEY, entries CLOB NOT NULL)`,
  upsertDataSql: (t) =>
    `MERGE INTO ${t} dst USING (SELECT :1 AS k FROM dual) src ON (dst.k = src.k) WHEN MATCHED THEN UPDATE SET dst.entry = :2 WHEN NOT MATCHED THEN INSERT (k, entry) VALUES (src.k, :3)`,
  upsertPreparedSql: (t) =>
    `MERGE INTO ${t} dst USING (SELECT :1 AS tx_id FROM dual) src ON (dst.tx_id = src.tx_id) WHEN MATCHED THEN UPDATE SET dst.entries = :2 WHEN NOT MATCHED THEN INSERT (tx_id, entries) VALUES (src.tx_id, :3)`,
  selectPreparedForUpdateSql: (t) =>
    `SELECT entries FROM ${t} WHERE tx_id = :1 FOR UPDATE`,
  maxKeyBytes: 4000,
  maxTxIdBytes: 255,
};

/**
 * Minimal driver-agnostic SQL executor interface.
 */
export interface SqlExecutor {
  readonly dialect: SqlDialect;
  query<T = Record<string, unknown>>(
    sql: string,
    params?: readonly unknown[],
  ): Promise<T[]>;
  execute(sql: string, params?: readonly unknown[]): Promise<void>;
  transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T>;
}

/** Structural interface matching Node 22's built-in `node:sqlite` `DatabaseSync`. */
export interface NodeSqliteDatabaseLike {
  exec(sql: string): void;
  prepare(sql: string): {
    all(...params: unknown[]): unknown[];
    run(...params: unknown[]): unknown;
  };
}

/**
 * Wrap a Node 22 `node:sqlite` `DatabaseSync` instance as a {@link SqlExecutor}.
 *
 * Serializes all top-level calls on the single underlying connection via an
 * {@link AsyncMutex} and supports nested transactions via SQLite `SAVEPOINT`s.
 *
 * @param db - Open `DatabaseSync` instance.
 * @returns A {@link SqlExecutor} using {@link sqliteDialect}.
 */
export function fromNodeSqlite(db: NodeSqliteDatabaseLike): SqlExecutor {
  const connMutex = new AsyncMutex();
  let savepointSeq = 0;

  const runQuery = <T = Record<string, unknown>>(
    sql: string,
    params: readonly unknown[] = [],
  ): Promise<T[]> => {
    try {
      return Promise.resolve(db.prepare(sql).all(...params) as T[]);
    } catch (ex: unknown) {
      return Promise.reject(ex instanceof Error ? ex : new Error(String(ex)));
    }
  };

  const runExecute = (
    sql: string,
    params: readonly unknown[] = [],
  ): Promise<void> => {
    try {
      if (params.length === 0) {
        db.exec(sql);
      } else {
        db.prepare(sql).run(...params);
      }
      return Promise.resolve();
    } catch (ex: unknown) {
      return Promise.reject(ex instanceof Error ? ex : new Error(String(ex)));
    }
  };

  const txExecutor: SqlExecutor = {
    dialect: sqliteDialect,
    query: runQuery,
    execute: runExecute,
    async transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
      const sp = `skip_sp_${++savepointSeq}`;
      db.exec(`SAVEPOINT ${sp}`);
      try {
        const res = await fn(txExecutor);
        db.exec(`RELEASE SAVEPOINT ${sp}`);
        return res;
      } catch (ex: unknown) {
        try {
          db.exec(`ROLLBACK TO SAVEPOINT ${sp}`);
          db.exec(`RELEASE SAVEPOINT ${sp}`);
        } catch (_: unknown) {
          // Preserve original error.
        }
        throw ex;
      }
    },
  };

  return {
    dialect: sqliteDialect,
    query<T = Record<string, unknown>>(
      sql: string,
      params: readonly unknown[] = [],
    ): Promise<T[]> {
      return connMutex.runExclusive(() => runQuery<T>(sql, params));
    },
    execute(sql: string, params: readonly unknown[] = []): Promise<void> {
      return connMutex.runExclusive(() => runExecute(sql, params));
    },
    transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
      return connMutex.runExclusive(async () => {
        db.exec("BEGIN IMMEDIATE");
        try {
          const res = await fn(txExecutor);
          db.exec("COMMIT");
          return res;
        } catch (ex: unknown) {
          try {
            db.exec("ROLLBACK");
          } catch (_: unknown) {
            // Preserve original error.
          }
          throw ex;
        }
      });
    },
  };
}

/** Structural interface matching a `pg` `Pool` (from `node-postgres`). */
export interface PgClientLike {
  query(
    sql: string,
    params?: readonly unknown[],
  ): Promise<{ rows: Record<string, unknown>[] }>;
  release?(err?: Error | boolean): void;
}

export interface PgPoolLike {
  query(
    sql: string,
    params?: readonly unknown[],
  ): Promise<{ rows: Record<string, unknown>[] }>;
  connect(): Promise<PgClientLike>;
}

/**
 * Wrap a `pg` `Pool` as a {@link SqlExecutor} using {@link postgresDialect}.
 *
 * Supports nested transactions via `SAVEPOINT` and discards poisoned pool
 * connections (`release(true)`) if `ROLLBACK` fails.
 *
 * @param pool - `pg.Pool` instance.
 * @returns A {@link SqlExecutor} backed by `pool`.
 */
export function fromPgPool(pool: PgPoolLike): SqlExecutor {
  let savepointSeq = 0;

  const wrapClient = (client: PgClientLike): SqlExecutor => {
    const wrapped: SqlExecutor = {
      dialect: postgresDialect,
      async query<T = Record<string, unknown>>(
        sql: string,
        params: readonly unknown[] = [],
      ): Promise<T[]> {
        const res = await client.query(sql, params);
        return res.rows as T[];
      },
      async execute(
        sql: string,
        params: readonly unknown[] = [],
      ): Promise<void> {
        await client.query(sql, params);
      },
      async transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
        const sp = `skip_sp_${++savepointSeq}`;
        await client.query(`SAVEPOINT ${sp}`);
        try {
          const res = await fn(wrapped);
          await client.query(`RELEASE SAVEPOINT ${sp}`);
          return res;
        } catch (ex: unknown) {
          try {
            await client.query(`ROLLBACK TO SAVEPOINT ${sp}`);
            await client.query(`RELEASE SAVEPOINT ${sp}`);
          } catch (_: unknown) {
            // Preserve original error.
          }
          throw ex;
        }
      },
    };
    return wrapped;
  };

  return {
    dialect: postgresDialect,
    async query<T = Record<string, unknown>>(
      sql: string,
      params: readonly unknown[] = [],
    ): Promise<T[]> {
      const res = await pool.query(sql, params);
      return res.rows as T[];
    },
    async execute(sql: string, params: readonly unknown[] = []): Promise<void> {
      await pool.query(sql, params);
    },
    async transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
      const client = await pool.connect();
      let res: T;
      try {
        await client.query("BEGIN");
        res = await fn(wrapClient(client));
        await client.query("COMMIT");
      } catch (ex: unknown) {
        try {
          await client.query("ROLLBACK");
        } catch (_: unknown) {
          client.release?.(true);
          throw ex;
        }
        client.release?.();
        throw ex;
      }
      client.release?.();
      return res;
    },
  };
}

/** Structural interface matching a `mysql2/promise` connection or pool. */
export interface MysqlConnectionLike {
  execute(
    sql: string,
    params?: readonly unknown[],
  ): Promise<[unknown, unknown]>;
  query?(sql: string, params?: readonly unknown[]): Promise<[unknown, unknown]>;
  beginTransaction(): Promise<void>;
  commit(): Promise<void>;
  rollback(): Promise<void>;
  release?(): void;
  destroy?(): void;
}

export interface MysqlPoolLike {
  execute(
    sql: string,
    params?: readonly unknown[],
  ): Promise<[unknown, unknown]>;
  getConnection(): Promise<MysqlConnectionLike>;
}

/**
 * Wrap a `mysql2/promise` `Pool` as a {@link SqlExecutor} using {@link mysqlDialect}.
 *
 * Supports nested transactions via `SAVEPOINT` and destroys poisoned pool
 * connections if `rollback()` fails.
 *
 * @param pool - `mysql2/promise` pool instance.
 * @returns A {@link SqlExecutor} backed by `pool`.
 */
export function fromMysqlPool(pool: MysqlPoolLike): SqlExecutor {
  let savepointSeq = 0;

  const wrapConn = (conn: MysqlConnectionLike): SqlExecutor => {
    const wrapped: SqlExecutor = {
      dialect: mysqlDialect,
      async query<T = Record<string, unknown>>(
        sql: string,
        params: readonly unknown[] = [],
      ): Promise<T[]> {
        const [rows] = await conn.execute(sql, params);
        return rows as T[];
      },
      async execute(
        sql: string,
        params: readonly unknown[] = [],
      ): Promise<void> {
        await conn.execute(sql, params);
      },
      async transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
        const sp = `skip_sp_${++savepointSeq}`;
        const runTextSql = (sql: string) =>
          typeof conn.query === "function"
            ? conn.query(sql)
            : conn.execute(sql);
        await runTextSql(`SAVEPOINT ${sp}`);
        try {
          const res = await fn(wrapped);
          await runTextSql(`RELEASE SAVEPOINT ${sp}`);
          return res;
        } catch (ex: unknown) {
          try {
            await runTextSql(`ROLLBACK TO SAVEPOINT ${sp}`);
            await runTextSql(`RELEASE SAVEPOINT ${sp}`);
          } catch (_: unknown) {
            // Preserve original error.
          }
          throw ex;
        }
      },
    };
    return wrapped;
  };

  return {
    dialect: mysqlDialect,
    async query<T = Record<string, unknown>>(
      sql: string,
      params: readonly unknown[] = [],
    ): Promise<T[]> {
      const [rows] = await pool.execute(sql, params);
      return rows as T[];
    },
    async execute(sql: string, params: readonly unknown[] = []): Promise<void> {
      await pool.execute(sql, params);
    },
    async transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
      const conn = await pool.getConnection();
      let res: T;
      try {
        await conn.beginTransaction();
        res = await fn(wrapConn(conn));
        await conn.commit();
      } catch (ex: unknown) {
        try {
          await conn.rollback();
        } catch (rollbackErr: unknown) {
          // Never release a connection whose rollback failed back to the pool.
          if (typeof conn.destroy === "function") {
            conn.destroy();
          } else {
            console.error(
              "MySQL rollback failed and connection has no destroy() method; connection dropped to avoid returning a dirty transaction to the pool.",
              rollbackErr,
            );
          }
          throw ex;
        }
        conn.release?.();
        throw ex;
      }
      conn.release?.();
      return res;
    },
  };
}

// Matches `oracledb.OUT_FORMAT_OBJECT` (4002) and `oracledb.STRING` (2001) so
// rows are keyed objects and CLOB columns are fetched directly as JS strings
// while holding the connection mutex.
const ORACLE_OUT_FORMAT_OBJECT = 4002;
const ORACLE_TYPE_STRING = 2001;
const ORACLE_CLOB_FETCH_INFO = {
  ENTRY: { type: ORACLE_TYPE_STRING },
  ENTRIES: { type: ORACLE_TYPE_STRING },
} as const;

/** Structural interface matching an `oracledb` `Connection`. */
export interface OracleConnectionLike {
  execute(
    sql: string,
    binds?: readonly unknown[],
    options?: {
      autoCommit?: boolean;
      outFormat?: number;
      fetchInfo?: Record<string, { type: number }>;
    },
  ): Promise<{ rows?: unknown[] }>;
  commit(): Promise<void>;
  rollback(): Promise<void>;
}

/**
 * Wrap an `oracledb` `Connection` as a {@link SqlExecutor} using {@link oracleDialect}.
 *
 * Serializes all access to the single underlying Oracle connection via an
 * {@link AsyncMutex}, requests `OUT_FORMAT_OBJECT` on queries, and supports
 * nested transactions via `SAVEPOINT`.
 *
 * @param conn - Open `oracledb` connection.
 * @param dialect - Optional dialect override (defaults to {@link oracleDialect}).
 * @returns A {@link SqlExecutor} backed by `conn`.
 */
export function fromOracleConnection(
  conn: OracleConnectionLike,
  dialect: SqlDialect = oracleDialect,
): SqlExecutor {
  const connMutex = new AsyncMutex();
  let savepointSeq = 0;

  const txExec: SqlExecutor = {
    dialect,
    async query<T = Record<string, unknown>>(
      sql: string,
      params: readonly unknown[] = [],
    ): Promise<T[]> {
      const res = await conn.execute(sql, params, {
        autoCommit: false,
        outFormat: ORACLE_OUT_FORMAT_OBJECT,
        fetchInfo: ORACLE_CLOB_FETCH_INFO,
      });
      return (res.rows ?? []) as T[];
    },
    async execute(sql: string, params: readonly unknown[] = []): Promise<void> {
      await conn.execute(sql, params, { autoCommit: false });
    },
    async transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
      const sp = `skip_sp_${++savepointSeq}`;
      await conn.execute(`SAVEPOINT ${sp}`, [], { autoCommit: false });
      try {
        return await fn(txExec);
      } catch (ex: unknown) {
        try {
          await conn.execute(`ROLLBACK TO SAVEPOINT ${sp}`, [], {
            autoCommit: false,
          });
        } catch (_: unknown) {
          // Preserve original error.
        }
        throw ex;
      }
    },
  };

  return {
    dialect,
    query<T = Record<string, unknown>>(
      sql: string,
      params: readonly unknown[] = [],
    ): Promise<T[]> {
      return connMutex.runExclusive(async () => {
        const res = await conn.execute(sql, params, {
          autoCommit: false,
          outFormat: ORACLE_OUT_FORMAT_OBJECT,
          fetchInfo: ORACLE_CLOB_FETCH_INFO,
        });
        return (res.rows ?? []) as T[];
      });
    },
    execute(sql: string, params: readonly unknown[] = []): Promise<void> {
      return connMutex.runExclusive(async () => {
        await conn.execute(sql, params, { autoCommit: true });
      });
    },
    transaction<T>(fn: (tx: SqlExecutor) => Promise<T>): Promise<T> {
      return connMutex.runExclusive(async () => {
        try {
          const res = await fn(txExec);
          await conn.commit();
          return res;
        } catch (ex: unknown) {
          try {
            await conn.rollback();
          } catch (_: unknown) {
            // Preserve original error.
          }
          throw ex;
        }
      });
    },
  };
}

const SAFE_IDENT_RE = /^[A-Za-z_][A-Za-z0-9_]*$/;
const MAX_SQL_IDENT_LENGTH = 63;

function validateTableName(name: string): string {
  if (!SAFE_IDENT_RE.test(name)) {
    throw new SkipPersistenceError(
      `Invalid SQL table name '${name}': only ASCII letters, digits, and underscores are allowed.`,
    );
  }
  if (name.length > MAX_SQL_IDENT_LENGTH) {
    throw new SkipPersistenceError(
      `Invalid SQL table name '${name}': length ${name.length} exceeds ${MAX_SQL_IDENT_LENGTH} characters.`,
    );
  }
  return name;
}

function validateTxId(txId: string): void {
  if (typeof txId !== "string" || txId.length === 0) {
    throw new SkipPersistenceError(
      "Transaction ID must be a non-empty string.",
    );
  }
}

function readRowField(row: Record<string, unknown>, field: string): unknown {
  if (field in row) return row[field];
  const upper = field.toUpperCase();
  if (upper in row) return row[upper];
  return undefined;
}

async function readRowString(
  row: Record<string, unknown>,
  field: string,
  context: string,
): Promise<string> {
  const raw = readRowField(row, field);
  if (typeof raw === "string") {
    return raw;
  }
  // Support Oracle CLOB Lob objects (`lob.getData()`), destroying the Lob handle afterwards.
  if (
    typeof raw === "object" &&
    raw !== null &&
    "getData" in raw &&
    typeof (raw as { getData?: unknown }).getData === "function"
  ) {
    const lob = raw as { getData(): Promise<unknown>; destroy?(): void };
    try {
      const data = await lob.getData();
      if (typeof data === "string") {
        return data;
      }
    } finally {
      lob.destroy?.();
    }
  }
  throw new SkipPersistenceError(
    `Expected string column '${field}' in ${context}, got ${raw === null ? "null" : typeof raw}.`,
  );
}

const SQL_TX_COMMITTED = "COMMITTED";
const SQL_TX_ABORTED = "ABORTED";
const SQL_INSERT_RETRY_MAX_ATTEMPTS = 3;

function isUniqueConstraintError(err: unknown, depth: number = 0): boolean {
  if (depth > 3 || err === null || typeof err !== "object") {
    return false;
  }
  const rec = err as Record<string, unknown>;
  const code = typeof rec["code"] === "string" ? rec["code"] : undefined;
  if (
    code === "23505" ||
    code === "ER_DUP_ENTRY" ||
    code === "ORA-00001" ||
    code === "SQLITE_CONSTRAINT_PRIMARYKEY" ||
    code === "SQLITE_CONSTRAINT_UNIQUE"
  ) {
    return true;
  }
  const errno = rec["errno"];
  const errcode = rec["errcode"];
  const errorNum = rec["errorNum"];
  const sqlState = rec["sqlState"];
  if (
    errno === 1062 ||
    errcode === 1555 ||
    errcode === 2067 ||
    errorNum === 1 ||
    sqlState === "23000"
  ) {
    return true;
  }
  const msg = typeof rec["message"] === "string" ? rec["message"] : "";
  if (
    /ORA-00001|unique constraint failed|primary key constraint failed|duplicate key|unique constraint/i.test(
      msg,
    )
  ) {
    return true;
  }
  if ("cause" in rec && rec["cause"] !== undefined) {
    return isUniqueConstraintError(rec["cause"], depth + 1);
  }
  return false;
}

const utf8Encoder = new TextEncoder();

function validateDialectTxId(dialect: SqlDialect, txId: string): void {
  if (
    dialect.maxTxIdChars !== undefined &&
    txId.length > dialect.maxTxIdChars
  ) {
    throw new SkipPersistenceError(
      `Transaction ID length (${txId.length} chars) exceeds ${dialect.name} limit of ${dialect.maxTxIdChars} chars.`,
    );
  }
  if (dialect.maxTxIdBytes !== undefined) {
    const bytes = utf8Encoder.encode(txId).byteLength;
    if (bytes > dialect.maxTxIdBytes) {
      throw new SkipPersistenceError(
        `Transaction ID size (${bytes} bytes) exceeds ${dialect.name} limit of ${dialect.maxTxIdBytes} bytes.`,
      );
    }
  }
}

function validateDialectEntryKeys<K extends Json, V extends Json>(
  dialect: SqlDialect,
  entries: Entry<K, V>[],
): void {
  if (dialect.maxKeyChars === undefined && dialect.maxKeyBytes === undefined) {
    return;
  }
  for (const [key] of entries) {
    const keyStr = canonicalJsonStringify(key);
    if (
      dialect.maxKeyChars !== undefined &&
      keyStr.length > dialect.maxKeyChars
    ) {
      throw new SkipPersistenceError(
        `Serialized key length (${keyStr.length} chars) exceeds ${dialect.name} limit of ${dialect.maxKeyChars} chars.`,
      );
    }
    if (dialect.maxKeyBytes !== undefined) {
      const bytes = utf8Encoder.encode(keyStr).byteLength;
      if (bytes > dialect.maxKeyBytes) {
        throw new SkipPersistenceError(
          `Serialized key size (${bytes} bytes) exceeds ${dialect.name} limit of ${dialect.maxKeyBytes} bytes.`,
        );
      }
    }
  }
}

async function applyDataEntries<K extends Json, V extends Json>(
  tx: SqlExecutor,
  quotedDataTable: string,
  entries: Entry<K, V>[],
): Promise<void> {
  const d = tx.dialect;
  const upsertSql = d.upsertDataSql(quotedDataTable);
  const deleteSql = `DELETE FROM ${quotedDataTable} WHERE k = ${d.placeholder(1)}`;
  const insertSql = `INSERT INTO ${quotedDataTable} (k, entry) VALUES (${d.placeholder(1)}, ${d.placeholder(2)})`;

  for (const [key, values] of entries) {
    const keyStr = canonicalJsonStringify(key);
    if (values.length === 0) {
      await tx.execute(deleteSql, [keyStr]);
    } else {
      const entryStr = JSON.stringify([key, values]);
      if (upsertSql !== null) {
        const p3 = d.placeholder(3);
        const params =
          p3 !== d.placeholder(1) && upsertSql.includes(p3)
            ? [keyStr, entryStr, entryStr]
            : [keyStr, entryStr];
        await tx.execute(upsertSql, params);
      } else {
        await tx.execute(deleteSql, [keyStr]);
        await tx.execute(insertSql, [keyStr, entryStr]);
      }
    }
  }
}

/**
 * Configuration options for {@link SqlStore} and {@link SqlTwoPhaseStore}.
 */
export interface SqlStoreOptions {
  /** Data table name (must match `/^[A-Za-z_][A-Za-z0-9_]*$/`, max 63 chars). */
  tableName: string;
  /**
   * Staging table name for 2PC prepared transactions (only used by {@link SqlTwoPhaseStore}).
   * Defaults to `${tableName}_prepared` (max 63 chars, must differ from `tableName`).
   */
  preparedTableName?: string;
  /**
   * Whether to run `CREATE TABLE IF NOT EXISTS` automatically on first use.
   * Set to `false` when tables are managed externally (e.g. Oracle < 23ai or DBA migrations).
   * Defaults to `true`.
   */
  autoCreateTables?: boolean;
}

/**
 * Simple single-collection SQL {@link Store} (non-2PC).
 *
 * @typeParam K - Type of keys.
 * @typeParam V - Type of values.
 */
export class SqlStore<K extends Json = Json, V extends Json = Json>
  implements Store<K, V>
{
  readonly #executor: SqlExecutor;
  readonly #quotedDataTable: string;
  readonly #autoCreate: boolean;
  #initialized = false;
  #initPromise: Promise<void> | null = null;

  constructor(executor: SqlExecutor, options: SqlStoreOptions) {
    this.#executor = executor;
    this.#quotedDataTable = executor.dialect.quoteIdent(
      validateTableName(options.tableName),
    );
    this.#autoCreate = options.autoCreateTables ?? true;
  }

  #ensureSchema(): Promise<void> {
    if (this.#initialized) return Promise.resolve();
    if (this.#initPromise !== null) return this.#initPromise;
    const run = (async () => {
      if (this.#autoCreate) {
        await this.#executor.execute(
          this.#executor.dialect.createDataTableSql(this.#quotedDataTable),
        );
      }
      this.#initialized = true;
    })();
    this.#initPromise = run.catch((err: unknown) => {
      this.#initPromise = null;
      throw err;
    });
    return this.#initPromise;
  }

  /**
   * Load all persisted entries from the SQL data table.
   *
   * @returns All persisted `[key, values]` entries.
   */
  async load(): Promise<Entry<K, V>[]> {
    await this.#ensureSchema();
    const rows = await this.#executor.query(
      `SELECT entry FROM ${this.#quotedDataTable}`,
    );
    const result: Entry<K, V>[] = [];
    for (const row of rows) {
      const raw = await readRowString(row, "entry", "SqlStore.load()");
      result.push(JSON.parse(raw) as Entry<K, V>);
    }
    return result;
  }

  /**
   * Atomically persist a batch of entry updates/deletions inside a SQL transaction.
   *
   * @param entries - Entries to upsert (`values.length > 0`) or delete (`values.length === 0`).
   * @returns A promise that resolves once the SQL transaction commits.
   */
  async save(entries: Entry<K, V>[]): Promise<void> {
    validateDialectEntryKeys(this.#executor.dialect, entries);
    await this.#ensureSchema();
    await this.#executor.transaction((tx) =>
      applyDataEntries(tx, this.#quotedDataTable, entries),
    );
  }
}

/**
 * Dialect-extensible SQL {@link TwoPhaseStore} using a durable staging table
 * (`<tableName>_prepared`) and atomic SQL transactions on `commit(txId)`.
 *
 * Works across SQLite, PostgreSQL, MySQL/MariaDB, Oracle, and any custom
 * {@link SqlDialect} without requiring database-specific XA or `PREPARE TRANSACTION`
 * privileges.
 *
 * @typeParam K - Type of keys.
 * @typeParam V - Type of values.
 */
export class SqlTwoPhaseStore<K extends Json = Json, V extends Json = Json>
  implements TwoPhaseStore<K, V>
{
  readonly #executor: SqlExecutor;
  readonly #quotedDataTable: string;
  readonly #quotedPrepTable: string;
  readonly #autoCreate: boolean;
  #initialized = false;
  #initPromise: Promise<void> | null = null;

  constructor(executor: SqlExecutor, options: SqlStoreOptions) {
    this.#executor = executor;
    const dataName = validateTableName(options.tableName);
    const prepName = validateTableName(
      options.preparedTableName ?? `${dataName}_prepared`,
    );
    if (prepName.toLowerCase() === dataName.toLowerCase()) {
      throw new SkipPersistenceError(
        `preparedTableName '${prepName}' must differ from tableName '${dataName}'.`,
      );
    }
    this.#quotedDataTable = executor.dialect.quoteIdent(dataName);
    this.#quotedPrepTable = executor.dialect.quoteIdent(prepName);
    this.#autoCreate = options.autoCreateTables ?? true;
  }

  #ensureSchema(): Promise<void> {
    if (this.#initialized) return Promise.resolve();
    if (this.#initPromise !== null) return this.#initPromise;
    const run = (async () => {
      if (this.#autoCreate) {
        await this.#executor.execute(
          this.#executor.dialect.createDataTableSql(this.#quotedDataTable),
        );
        await this.#executor.execute(
          this.#executor.dialect.createPreparedTableSql(this.#quotedPrepTable),
        );
      }
      this.#initialized = true;
    })();
    this.#initPromise = run.catch((err: unknown) => {
      this.#initPromise = null;
      throw err;
    });
    return this.#initPromise;
  }

  /**
   * Load all committed entries from the SQL data table (prepared entries are excluded).
   *
   * @returns All committed `[key, values]` entries.
   */
  async load(): Promise<Entry<K, V>[]> {
    await this.#ensureSchema();
    const rows = await this.#executor.query(
      `SELECT entry FROM ${this.#quotedDataTable}`,
    );
    const result: Entry<K, V>[] = [];
    for (const row of rows) {
      const raw = await readRowString(row, "entry", "SqlTwoPhaseStore.load()");
      result.push(JSON.parse(raw) as Entry<K, V>);
    }
    return result;
  }

  /**
   * Durably stage `entries` under `txId` in the prepared table without making
   * them visible to `load()`.
   *
   * @param txId - Unique transaction identifier.
   * @param entries - Entries to stage for commit.
   * @returns A promise that resolves once the prepared row is durably committed.
   */
  async prepare(txId: string, entries: Entry<K, V>[]): Promise<void> {
    validateTxId(txId);
    const d = this.#executor.dialect;
    validateDialectTxId(d, txId);
    validateDialectEntryKeys(d, entries);
    await this.#ensureSchema();
    const payload = JSON.stringify(entries);
    for (let attempt = 0; attempt < SQL_INSERT_RETRY_MAX_ATTEMPTS; attempt++) {
      const state = { inInsert: false };
      try {
        await this.#executor.transaction(async (tx) => {
          const selectSql =
            d.selectPreparedForUpdateSql?.(this.#quotedPrepTable) ??
            `SELECT entries FROM ${this.#quotedPrepTable} WHERE tx_id = ${d.placeholder(1)}`;
          const rows = await tx.query(selectSql, [txId]);
          if (rows.length > 0) {
            const existing = await readRowString(
              rows[0]!,
              "entries",
              `SqlTwoPhaseStore.prepare('${txId}')`,
            );
            if (existing === SQL_TX_COMMITTED || existing === SQL_TX_ABORTED) {
              throw new SkipPersistenceError(
                `Cannot prepare transaction '${txId}': already finalized (${existing}).`,
              );
            }
            if (existing === payload) {
              return;
            }
            throw new SkipPersistenceError(
              `Conflicting prepare() payload for already-prepared transaction '${txId}'.`,
            );
          }
          state.inInsert = true;
          await tx.execute(
            `INSERT INTO ${this.#quotedPrepTable} (tx_id, entries) VALUES (${d.placeholder(1)}, ${d.placeholder(2)})`,
            [txId, payload],
          );
          state.inInsert = false;
        });
        return;
      } catch (err: unknown) {
        if (
          state.inInsert &&
          attempt + 1 < SQL_INSERT_RETRY_MAX_ATTEMPTS &&
          isUniqueConstraintError(err)
        ) {
          continue;
        }
        throw err;
      }
    }
  }

  /**
   * Atomically apply the prepared entries for `txId` into the data table and
   * record a durable finalization marker inside a single SQL transaction. Idempotent.
   *
   * @param txId - Transaction identifier to commit.
   * @returns A promise that resolves once the SQL transaction commits.
   */
  async commit(txId: string): Promise<void> {
    validateTxId(txId);
    const d = this.#executor.dialect;
    validateDialectTxId(d, txId);
    await this.#ensureSchema();
    await this.#executor.transaction(async (tx) => {
      const selectSql =
        d.selectPreparedForUpdateSql?.(this.#quotedPrepTable) ??
        `SELECT entries FROM ${this.#quotedPrepTable} WHERE tx_id = ${d.placeholder(1)}`;
      const rows = await tx.query(selectSql, [txId]);
      if (rows.length === 0) {
        return;
      }
      const raw = await readRowString(
        rows[0]!,
        "entries",
        `SqlTwoPhaseStore.commit('${txId}')`,
      );
      if (raw === SQL_TX_COMMITTED) {
        return;
      }
      if (raw === SQL_TX_ABORTED) {
        throw new SkipPersistenceError(
          `Cannot commit transaction '${txId}': already aborted.`,
        );
      }
      const entries = JSON.parse(raw) as Entry<K, V>[];
      await applyDataEntries(tx, this.#quotedDataTable, entries);
      await tx.execute(
        `UPDATE ${this.#quotedPrepTable} SET entries = ${d.placeholder(1)} WHERE tx_id = ${d.placeholder(2)}`,
        [SQL_TX_COMMITTED, txId],
      );
    });
  }

  /**
   * Discard the prepared staging payload for `txId` and record a durable
   * aborted marker so a delayed `prepare(txId)` cannot resurrect it. Idempotent.
   *
   * @param txId - Transaction identifier to abort.
   * @returns A promise that resolves once the abort marker is persisted.
   */
  async abort(txId: string): Promise<void> {
    validateTxId(txId);
    const d = this.#executor.dialect;
    validateDialectTxId(d, txId);
    await this.#ensureSchema();
    for (let attempt = 0; attempt < SQL_INSERT_RETRY_MAX_ATTEMPTS; attempt++) {
      const state = { inInsert: false };
      try {
        await this.#executor.transaction(async (tx) => {
          const selectSql =
            d.selectPreparedForUpdateSql?.(this.#quotedPrepTable) ??
            `SELECT entries FROM ${this.#quotedPrepTable} WHERE tx_id = ${d.placeholder(1)}`;
          const rows = await tx.query(selectSql, [txId]);
          if (rows.length > 0) {
            const raw = await readRowString(
              rows[0]!,
              "entries",
              `SqlTwoPhaseStore.abort('${txId}')`,
            );
            if (raw === SQL_TX_COMMITTED || raw === SQL_TX_ABORTED) {
              return;
            }
            await tx.execute(
              `UPDATE ${this.#quotedPrepTable} SET entries = ${d.placeholder(1)} WHERE tx_id = ${d.placeholder(2)}`,
              [SQL_TX_ABORTED, txId],
            );
          } else {
            state.inInsert = true;
            await tx.execute(
              `INSERT INTO ${this.#quotedPrepTable} (tx_id, entries) VALUES (${d.placeholder(1)}, ${d.placeholder(2)})`,
              [txId, SQL_TX_ABORTED],
            );
            state.inInsert = false;
          }
        });
        return;
      } catch (err: unknown) {
        if (
          state.inInsert &&
          attempt + 1 < SQL_INSERT_RETRY_MAX_ATTEMPTS &&
          isUniqueConstraintError(err)
        ) {
          continue;
        }
        throw err;
      }
    }
  }

  /**
   * List all transaction IDs currently staged in the prepared state.
   *
   * @returns Array of prepared transaction IDs.
   */
  async listPrepared(): Promise<string[]> {
    await this.#ensureSchema();
    const rows = await this.#executor.query(
      `SELECT tx_id, entries FROM ${this.#quotedPrepTable}`,
    );
    const txIds: string[] = [];
    for (const row of rows) {
      const rawEntries = await readRowString(
        row,
        "entries",
        "SqlTwoPhaseStore.listPrepared()",
      );
      if (rawEntries === SQL_TX_COMMITTED || rawEntries === SQL_TX_ABORTED) {
        continue;
      }
      const rawTxId = await readRowString(
        row,
        "tx_id",
        "SqlTwoPhaseStore.listPrepared()",
      );
      txIds.push(rawTxId);
    }
    return txIds;
  }
}
