import {
  RocksDatabase,
  type RocksDatabaseOptions,
} from "@harperfast/rocksdb-js";
import {
  AsyncMutex,
  SkipPersistenceError,
  canonicalJsonStringify,
  type Entry,
  type Json,
  type PivotStore,
  type Store,
  type TwoPhaseStore,
} from "@skipruntime/core";

const TX_PREFIX = "tx:";
const TX_PREFIX_END = "tx;";
const COMMITTED_VALUE = "COMMITTED";
const ABORTED_VALUE = "ABORTED";

function collectionPrefix(collection: string): string {
  return `col:${encodeURIComponent(collection)}:`;
}

function collectionPrefixEnd(collection: string): string {
  return `col:${encodeURIComponent(collection)};`;
}

function preparedPrefix(collection: string): string {
  return `prep:${encodeURIComponent(collection)}:`;
}

function preparedPrefixEnd(collection: string): string {
  return `prep:${encodeURIComponent(collection)};`;
}

function finalizedPrefix(collection: string): string {
  return `done:${encodeURIComponent(collection)}:`;
}

function entryKey(collection: string, key: Json): string {
  return `${collectionPrefix(collection)}${canonicalJsonStringify(key)}`;
}

/**
 * Configuration options for {@link RocksDBPivotStore}.
 */
export interface RocksDBPivotStoreOptions {
  /**
   * Whether to fsync the RocksDB WAL after each `recordCommit` and `markDone`.
   * Defaults to `true` for crash/power-loss durability.
   */
  sync?: boolean;
  /** Additional options forwarded to `RocksDatabase.open`. */
  rocksdbOptions?: RocksDatabaseOptions;
}

/**
 * RocksDB-backed {@link PivotStore} for durable 2PC persistence in the Skip
 * runtime.
 *
 * Uses a single atomic RocksDB transaction (`transactionSync`) followed by an
 * asynchronous WAL fsync (`syncWal`) in `recordCommit` so that both locally
 * hosted `"pivot"` collections and the `tx:<txId> = COMMITTED` commit record
 * are persisted atomically on disk.
 */
export class RocksDBPivotStore implements PivotStore {
  readonly #db: RocksDatabase;
  readonly #sync: boolean;
  #closed = false;

  constructor(path: string, options: RocksDBPivotStoreOptions = {}) {
    this.#db = RocksDatabase.open(path, options.rocksdbOptions);
    this.#sync = options.sync ?? true;
  }

  /**
   * Atomically persist `txId` as committed together with any locally hosted
   * collection writes (`localWrites`), then fsync the WAL when `sync` is enabled.
   *
   * @param txId - Unique transaction identifier.
   * @param localWrites - Optional map of `"pivot"` collection names to normalized entries.
   * @returns A promise that resolves once the transaction is durable on disk.
   */
  async recordCommit(
    txId: string,
    localWrites?: Record<string, Entry<Json, Json>[]>,
  ): Promise<void> {
    this.#ensureOpen();
    this.#db.transactionSync((txn) => {
      if (localWrites) {
        for (const [collection, entries] of Object.entries(localWrites)) {
          for (const [key, values] of entries) {
            const dbKey = entryKey(collection, key);
            if (values.length === 0) {
              txn.removeSync(dbKey);
            } else {
              txn.putSync(dbKey, JSON.stringify([key, values]));
            }
          }
        }
      }
      txn.putSync(`${TX_PREFIX}${txId}`, COMMITTED_VALUE);
    });
    if (this.#sync) {
      await this.#db.syncWal();
    }
  }

  /**
   * Check whether `txId` is currently recorded as committed in the pivot log.
   *
   * @param txId - Transaction identifier to check.
   * @returns `true` if `txId` is recorded as committed, `false` otherwise.
   */
  async isCommitted(txId: string): Promise<boolean> {
    this.#ensureOpen();
    const val: unknown = this.#db.getSync(`${TX_PREFIX}${txId}`);
    if (val !== COMMITTED_VALUE) {
      return false;
    }
    if (this.#sync) {
      await this.#db.syncWal();
    }
    return true;
  }

  /**
   * Remove `txId` from the pending commit log once all secondary stores have
   * acknowledged commit.
   *
   * @param txId - Transaction identifier to mark done.
   * @returns A promise that resolves once the deletion is persisted.
   */
  async markDone(txId: string): Promise<void> {
    this.#ensureOpen();
    this.#db.removeSync(`${TX_PREFIX}${txId}`);
    if (this.#sync) {
      await this.#db.syncWal();
    }
  }

  /**
   * List all transaction IDs that were committed on the pivot but not yet
   * marked done.
   *
   * @returns Array of pending transaction IDs.
   */
  pendingCommits(): Promise<string[]> {
    this.#ensureOpen();
    const pending: string[] = [];
    const range = this.#db.getRange({
      start: TX_PREFIX,
      end: TX_PREFIX_END,
    }) as Iterable<{ key: unknown }>;
    for (const item of range) {
      if (typeof item.key === "string" && item.key.startsWith(TX_PREFIX)) {
        pending.push(item.key.slice(TX_PREFIX.length));
      }
    }
    return Promise.resolve(pending);
  }

  /**
   * Load all persisted entries for a locally hosted `"pivot"` collection.
   *
   * @param collection - Name of the collection to load.
   * @returns All persisted `[key, values]` entries for `collection`.
   */
  load(collection: string): Promise<Entry<Json, Json>[]> {
    this.#ensureOpen();
    const entries: Entry<Json, Json>[] = [];
    const range = this.#db.getRange({
      start: collectionPrefix(collection),
      end: collectionPrefixEnd(collection),
    }) as Iterable<{ value: unknown }>;
    for (const item of range) {
      if (typeof item.value === "string") {
        entries.push(JSON.parse(item.value) as Entry<Json, Json>);
      }
    }
    return Promise.resolve(entries);
  }

  /**
   * Close the underlying RocksDB database. Safe to call multiple times.
   */
  close(): void {
    if (this.#closed) return;
    this.#closed = true;
    this.#db.close();
  }

  #ensureOpen(): void {
    if (this.#closed) {
      throw new SkipPersistenceError("RocksDBPivotStore is closed.");
    }
  }
}

/**
 * Configuration options for {@link RocksDBStore} and {@link RocksDBTwoPhaseStore}.
 */
export interface RocksDBStoreOptions {
  /** Logical collection namespace inside the RocksDB instance. Defaults to `"default"`. */
  collection?: string;
  /**
   * Whether to fsync the RocksDB WAL after each mutating operation.
   * Defaults to `true`.
   */
  sync?: boolean;
  /** Additional options forwarded to `RocksDatabase.open` when a path is provided. */
  rocksdbOptions?: RocksDatabaseOptions;
}

/**
 * Simple single-collection RocksDB-backed {@link Store} (non-2PC).
 *
 * Accepts either a filesystem path (opening and owning a dedicated RocksDB
 * instance) or an existing `RocksDatabase` instance (shared across collections).
 *
 * @typeParam K - Type of keys.
 * @typeParam V - Type of values.
 */
export class RocksDBStore<K extends Json = Json, V extends Json = Json>
  implements Store<K, V>
{
  readonly #db: RocksDatabase;
  readonly #ownsDb: boolean;
  readonly #collection: string;
  readonly #sync: boolean;
  #closed = false;

  constructor(
    pathOrDb: string | RocksDatabase,
    options: RocksDBStoreOptions = {},
  ) {
    if (typeof pathOrDb === "string") {
      this.#db = RocksDatabase.open(pathOrDb, options.rocksdbOptions);
      this.#ownsDb = true;
    } else {
      this.#db = pathOrDb;
      this.#ownsDb = false;
    }
    this.#collection = options.collection ?? "default";
    this.#sync = options.sync ?? true;
  }

  /**
   * Load all persisted entries for this collection.
   *
   * @returns All persisted `[key, values]` entries.
   */
  load(): Promise<Entry<K, V>[]> {
    this.#ensureOpen();
    const entries: Entry<K, V>[] = [];
    const range = this.#db.getRange({
      start: collectionPrefix(this.#collection),
      end: collectionPrefixEnd(this.#collection),
    }) as Iterable<{ value: unknown }>;
    for (const item of range) {
      if (typeof item.value === "string") {
        entries.push(JSON.parse(item.value) as Entry<K, V>);
      }
    }
    return Promise.resolve(entries);
  }

  /**
   * Atomically persist a batch of entry updates/deletions to RocksDB.
   *
   * @param entries - Entries to upsert (`values.length > 0`) or delete (`values.length === 0`).
   * @returns A promise that resolves once the write is durable.
   */
  async save(entries: Entry<K, V>[]): Promise<void> {
    this.#ensureOpen();
    this.#db.transactionSync((txn) => {
      for (const [key, values] of entries) {
        const dbKey = entryKey(this.#collection, key);
        if (values.length === 0) {
          txn.removeSync(dbKey);
        } else {
          txn.putSync(dbKey, JSON.stringify([key, values]));
        }
      }
    });
    if (this.#sync) {
      await this.#db.syncWal();
    }
  }

  /**
   * Close the store (and underlying RocksDB database if owned by this store).
   */
  close(): void {
    if (this.#closed) return;
    this.#closed = true;
    if (this.#ownsDb) {
      this.#db.close();
    }
  }

  #ensureOpen(): void {
    if (this.#closed) {
      throw new SkipPersistenceError("RocksDBStore is closed.");
    }
  }
}

/**
 * RocksDB-backed {@link TwoPhaseStore} supporting durable 2PC (`prepare`,
 * idempotent `commit`, idempotent `abort`, and `listPrepared` recovery).
 *
 * Prepared batches are durably staged under `prep:<collection>:<txId>` until
 * `commit(txId)` atomically applies them to `col:<collection>:*`, deletes
 * the staging record, and records a finalization marker in a single RocksDB
 * transaction.
 *
 * @typeParam K - Type of keys.
 * @typeParam V - Type of values.
 */
export class RocksDBTwoPhaseStore<K extends Json = Json, V extends Json = Json>
  implements TwoPhaseStore<K, V>
{
  readonly #db: RocksDatabase;
  readonly #ownsDb: boolean;
  readonly #collection: string;
  readonly #sync: boolean;
  readonly #opMutex = new AsyncMutex();
  #closed = false;

  constructor(
    pathOrDb: string | RocksDatabase,
    options: RocksDBStoreOptions = {},
  ) {
    if (typeof pathOrDb === "string") {
      this.#db = RocksDatabase.open(pathOrDb, options.rocksdbOptions);
      this.#ownsDb = true;
    } else {
      this.#db = pathOrDb;
      this.#ownsDb = false;
    }
    this.#collection = options.collection ?? "default";
    this.#sync = options.sync ?? true;
  }

  /**
   * Load all committed entries for this collection (prepared entries are excluded).
   *
   * @returns All committed `[key, values]` entries.
   */
  load(): Promise<Entry<K, V>[]> {
    this.#ensureOpen();
    const entries: Entry<K, V>[] = [];
    const range = this.#db.getRange({
      start: collectionPrefix(this.#collection),
      end: collectionPrefixEnd(this.#collection),
    }) as Iterable<{ value: unknown }>;
    for (const item of range) {
      if (typeof item.value === "string") {
        entries.push(JSON.parse(item.value) as Entry<K, V>);
      }
    }
    return Promise.resolve(entries);
  }

  /**
   * Durably stage `entries` under `txId` without making them visible to `load()`.
   * Rejects late `prepare()` calls for transactions that have already been
   * committed or aborted.
   *
   * @param txId - Unique transaction identifier.
   * @param entries - Entries to stage for commit.
   * @returns A promise that resolves once the prepared record is durable.
   */
  async prepare(txId: string, entries: Entry<K, V>[]): Promise<void> {
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const prepKey = `${preparedPrefix(this.#collection)}${txId}`;
      const doneKey = `${finalizedPrefix(this.#collection)}${txId}`;
      const payload = JSON.stringify(entries);
      this.#db.transactionSync((txn) => {
        const finalized: unknown = txn.getSync(doneKey);
        if (finalized !== undefined && finalized !== null) {
          const state = typeof finalized === "string" ? finalized : "finalized";
          throw new SkipPersistenceError(
            `Cannot prepare transaction '${txId}': already finalized (${state}).`,
          );
        }
        const existing: unknown = txn.getSync(prepKey);
        if (typeof existing === "string") {
          if (existing === payload) {
            return;
          }
          throw new SkipPersistenceError(
            `Conflicting prepare() payload for already-prepared transaction '${txId}'.`,
          );
        }
        txn.putSync(prepKey, payload);
      });
      if (this.#sync) {
        await this.#db.syncWal();
      }
    });
  }

  /**
   * Atomically apply the prepared entries for `txId` and remove the staging
   * record. Idempotent: calling `commit(txId)` after it already committed is a
   * no-op, while still ensuring WAL durability when `sync` is enabled.
   * Rejects committing a transaction previously finalized as aborted.
   *
   * @param txId - Transaction identifier to commit.
   * @returns A promise that resolves once the commit is durable.
   */
  async commit(txId: string): Promise<void> {
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const prepKey = `${preparedPrefix(this.#collection)}${txId}`;
      const doneKey = `${finalizedPrefix(this.#collection)}${txId}`;
      this.#db.transactionSync((txn) => {
        const raw: unknown = txn.getSync(prepKey);
        if (typeof raw !== "string") {
          const finalized: unknown = txn.getSync(doneKey);
          if (finalized === ABORTED_VALUE) {
            throw new SkipPersistenceError(
              `Cannot commit transaction '${txId}': already aborted.`,
            );
          }
          return;
        }
        const entries = JSON.parse(raw) as Entry<K, V>[];
        for (const [key, values] of entries) {
          const dbKey = entryKey(this.#collection, key);
          if (values.length === 0) {
            txn.removeSync(dbKey);
          } else {
            txn.putSync(dbKey, JSON.stringify([key, values]));
          }
        }
        txn.removeSync(prepKey);
        txn.putSync(doneKey, COMMITTED_VALUE);
      });
      // Always sync WAL even when prepKey was already consumed so a concurrent
      // or retried commit() never returns before durability is established.
      if (this.#sync) {
        await this.#db.syncWal();
      }
    });
  }

  /**
   * Discard the prepared staging record for `txId` and mark it aborted so a
   * delayed `prepare(txId)` cannot resurrect it. Idempotent.
   *
   * @param txId - Transaction identifier to abort.
   * @returns A promise that resolves once the abort is durable.
   */
  async abort(txId: string): Promise<void> {
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const prepKey = `${preparedPrefix(this.#collection)}${txId}`;
      const doneKey = `${finalizedPrefix(this.#collection)}${txId}`;
      this.#db.transactionSync((txn) => {
        if (txn.getSync(doneKey) === COMMITTED_VALUE) {
          return;
        }
        txn.removeSync(prepKey);
        txn.putSync(doneKey, ABORTED_VALUE);
      });
      if (this.#sync) {
        await this.#db.syncWal();
      }
    });
  }

  /**
   * List all transaction IDs currently staged in the prepared state.
   *
   * @returns Array of prepared transaction IDs.
   */
  listPrepared(): Promise<string[]> {
    this.#ensureOpen();
    const prefix = preparedPrefix(this.#collection);
    const txIds: string[] = [];
    const range = this.#db.getRange({
      start: prefix,
      end: preparedPrefixEnd(this.#collection),
    }) as Iterable<{ key: unknown }>;
    for (const item of range) {
      if (typeof item.key === "string" && item.key.startsWith(prefix)) {
        txIds.push(item.key.slice(prefix.length));
      }
    }
    return Promise.resolve(txIds);
  }

  /**
   * Close the store (and underlying RocksDB database if owned by this store).
   */
  close(): void {
    if (this.#closed) return;
    this.#closed = true;
    if (this.#ownsDb) {
      this.#db.close();
    }
  }

  #ensureOpen(): void {
    if (this.#closed) {
      throw new SkipPersistenceError("RocksDBTwoPhaseStore is closed.");
    }
  }
}
