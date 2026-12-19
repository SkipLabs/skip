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
const DEFAULT_FINALIZED_TTL_MS = 7 * 24 * 60 * 60 * 1000;
const DEFAULT_PRUNE_BATCH_SIZE = 100;
const AUTO_PRUNE_INTERVAL = 64;

function padTimestamp(ts: number): string {
  const clamped = Math.max(0, Math.floor(ts));
  return String(clamped).padStart(16, "0");
}

function parseFinalizedState(raw: unknown): "COMMITTED" | "ABORTED" | null {
  if (typeof raw !== "string") return null;
  if (raw === COMMITTED_VALUE || raw.startsWith(`${COMMITTED_VALUE}:`)) {
    return COMMITTED_VALUE;
  }
  if (raw === ABORTED_VALUE || raw.startsWith(`${ABORTED_VALUE}:`)) {
    return ABORTED_VALUE;
  }
  return null;
}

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

function finalizedTsPrefix(collection: string): string {
  return `done_ts:${encodeURIComponent(collection)}:`;
}

function finalizedTsPrefixEnd(collection: string): string {
  return `done_ts:${encodeURIComponent(collection)};`;
}

function finalizedTsKey(collection: string, ts: number, txId: string): string {
  return `${finalizedTsPrefix(collection)}${padTimestamp(ts)}:${txId}`;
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
  /**
   * Retention window in milliseconds for `done:` finalization markers.
   * Defaults to 7 days. Set to `0` to disable TTL-based pruning.
   */
  finalizedTtlMs?: number;
  /**
   * Optional maximum number of retained `done:` finalization markers for this
   * collection. Oldest markers beyond this cap are pruned during sweeps.
   */
  maxFinalizedMarkers?: number;
  /** Optional clock returning epoch milliseconds (defaults to `Date.now`). */
  now?: () => number;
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
  readonly #finalizedTtlMs: number;
  readonly #maxFinalizedMarkers: number;
  readonly #now: () => number;
  readonly #opMutex = new AsyncMutex();
  #opsSincePrune = 0;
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
    this.#finalizedTtlMs = options.finalizedTtlMs ?? DEFAULT_FINALIZED_TTL_MS;
    this.#maxFinalizedMarkers = options.maxFinalizedMarkers ?? 0;
    this.#now = options.now ?? (() => Date.now());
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
          const state =
            parseFinalizedState(finalized) ??
            (typeof finalized === "string" ? finalized : "finalized");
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
    const markerState = { wrote: false };
    await this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const prepKey = `${preparedPrefix(this.#collection)}${txId}`;
      const doneKey = `${finalizedPrefix(this.#collection)}${txId}`;
      const now = this.#now();
      this.#db.transactionSync((txn) => {
        const raw: unknown = txn.getSync(prepKey);
        if (typeof raw !== "string") {
          const finalized: unknown = txn.getSync(doneKey);
          if (parseFinalizedState(finalized) === ABORTED_VALUE) {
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
        txn.putSync(doneKey, `${COMMITTED_VALUE}:${now}`);
        txn.putSync(finalizedTsKey(this.#collection, now, txId), txId);
        markerState.wrote = true;
      });
      // Always sync WAL even when prepKey was already consumed so a concurrent
      // or retried commit() never returns before durability is established.
      if (this.#sync) {
        await this.#db.syncWal();
      }
    });
    if (markerState.wrote) {
      await this.#maybeAutoPrune();
    }
  }

  /**
   * Discard the prepared staging record for `txId` and mark it aborted so a
   * delayed `prepare(txId)` cannot resurrect it. Idempotent.
   *
   * @param txId - Transaction identifier to abort.
   * @returns A promise that resolves once the abort is durable.
   */
  async abort(txId: string): Promise<void> {
    const markerState = { wrote: false };
    await this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const prepKey = `${preparedPrefix(this.#collection)}${txId}`;
      const doneKey = `${finalizedPrefix(this.#collection)}${txId}`;
      const now = this.#now();
      this.#db.transactionSync((txn) => {
        const existingDone = parseFinalizedState(txn.getSync(doneKey));
        if (existingDone !== null) {
          return;
        }
        txn.removeSync(prepKey);
        txn.putSync(doneKey, `${ABORTED_VALUE}:${now}`);
        txn.putSync(finalizedTsKey(this.#collection, now, txId), txId);
        markerState.wrote = true;
      });
      if (this.#sync) {
        await this.#db.syncWal();
      }
    });
    if (markerState.wrote) {
      await this.#maybeAutoPrune();
    }
  }

  /**
   * Prune expired or excess `done:` finalization markers for this collection.
   *
   * @param options - Optional pruning bounds.
   * @param options.cutoffMs - Optional cutoff timestamp in epoch ms (markers older than this are pruned).
   * @param options.limit - Maximum markers to delete in this sweep.
   * @returns The number of finalized markers deleted.
   */
  async pruneFinalized(
    options: { cutoffMs?: number; limit?: number } = {},
  ): Promise<number> {
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const limit = options.limit ?? DEFAULT_PRUNE_BATCH_SIZE;
      if (limit <= 0) return 0;
      const toDelete: [string, string][] = [];
      const seenTsKeys = new Set<string>();
      const tsPrefix = finalizedTsPrefix(this.#collection);

      const cutoff =
        options.cutoffMs ??
        (this.#finalizedTtlMs > 0 ? this.#now() - this.#finalizedTtlMs : null);
      if (cutoff !== null) {
        const endKey = `${tsPrefix}${padTimestamp(cutoff)}:`;
        const range = this.#db.getRange({
          start: tsPrefix,
          end: endKey,
        }) as Iterable<{ key: unknown; value: unknown }>;
        for (const item of range) {
          if (toDelete.length >= limit) break;
          if (
            typeof item.key === "string" &&
            typeof item.value === "string" &&
            item.key.startsWith(tsPrefix)
          ) {
            seenTsKeys.add(item.key);
            toDelete.push([
              item.key,
              `${finalizedPrefix(this.#collection)}${item.value}`,
            ]);
          }
        }
      }

      if (this.#maxFinalizedMarkers > 0 && toDelete.length < limit) {
        const remaining: [string, string][] = [];
        const range = this.#db.getRange({
          start: tsPrefix,
          end: finalizedTsPrefixEnd(this.#collection),
        }) as Iterable<{ key: unknown; value: unknown }>;
        for (const item of range) {
          if (
            typeof item.key === "string" &&
            typeof item.value === "string" &&
            item.key.startsWith(tsPrefix) &&
            !seenTsKeys.has(item.key)
          ) {
            remaining.push([
              item.key,
              `${finalizedPrefix(this.#collection)}${item.value}`,
            ]);
          }
        }
        const excess = remaining.length - this.#maxFinalizedMarkers;
        for (let i = 0; i < excess && toDelete.length < limit; i++) {
          toDelete.push(remaining[i]!);
        }
      }

      if (toDelete.length === 0) return 0;
      this.#db.transactionSync((txn) => {
        for (const [tsKey, doneKey] of toDelete) {
          txn.removeSync(tsKey);
          txn.removeSync(doneKey);
        }
      });
      if (this.#sync) {
        await this.#db.syncWal();
      }
      return toDelete.length;
    });
  }

  async #maybeAutoPrune(): Promise<void> {
    if (this.#finalizedTtlMs <= 0 && this.#maxFinalizedMarkers <= 0) {
      return;
    }
    this.#opsSincePrune++;
    const interval =
      this.#maxFinalizedMarkers > 0
        ? Math.min(AUTO_PRUNE_INTERVAL, this.#maxFinalizedMarkers)
        : AUTO_PRUNE_INTERVAL;
    if (this.#opsSincePrune < interval) {
      return;
    }
    this.#opsSincePrune = 0;
    try {
      await this.pruneFinalized();
    } catch (_: unknown) {
      // Best-effort pruning must not fail an already-committed transaction.
    }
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
