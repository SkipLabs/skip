import {
  SkipPersistenceError,
  canonicalJsonStringify,
  type Entry,
  type Json,
  type PivotStore,
  type Store,
  type TwoPhaseStore,
} from "@skipruntime/core";

/**
 * Minimal structural interface matching a FoundationDB transaction (`foundationdb` npm package).
 * Supports both `Buffer`/`Uint8Array` and `string` key/value encodings.
 */
export interface FdbTransactionLike {
  get(
    key: string | Uint8Array,
  ): Promise<string | Uint8Array | null | undefined>;
  set(key: string | Uint8Array, value: string | Uint8Array): void;
  clear(key: string | Uint8Array): void;
  clearRange?(start: string | Uint8Array, end: string | Uint8Array): void;
  getRangeAll(
    start: string | Uint8Array,
    end: string | Uint8Array,
    opts?: { limit?: number },
  ): Promise<[string | Uint8Array, string | Uint8Array][]>;
}

/**
 * Minimal structural interface matching a FoundationDB `Database` (`foundationdb` npm package).
 */
export interface FdbDatabaseLike {
  doTransaction<T>(fn: (tx: FdbTransactionLike) => Promise<T>): Promise<T>;
}

const COMMITTED_VALUE = "COMMITTED";

// FoundationDB hard protocol limits (10 KB key, 100 KB value, 10 MB tx budget
// with a conservative safety margin for conflict ranges and mutation framing).
const FDB_MAX_KEY_BYTES = 9_999;
const FDB_MAX_VALUE_BYTES = 100_000;
const FDB_STAGING_CHUNK_BYTES = 90_000;
const FDB_STAGING_CHUNK_BYTES_BASE64 = 70_000;
const FDB_MAX_TX_BYTES = 9_500_000;
const FDB_MUTATION_OVERHEAD_BYTES = 64;
const FDB_LOAD_PAGE_LIMIT = 1_000;

interface ChunkedPrepManifest {
  readonly __skipFdbChunks: number;
}

function isWellFormedUnicode(value: string): boolean {
  for (let i = 0; i < value.length; i++) {
    const code = value.charCodeAt(i);
    if (code >= 0xd800 && code <= 0xdbff) {
      if (i + 1 >= value.length) return false;
      const low = value.charCodeAt(i + 1);
      if (low < 0xdc00 || low > 0xdfff) return false;
      i++;
    } else if (code >= 0xdc00 && code <= 0xdfff) {
      return false;
    }
  }
  return true;
}

function validateTxId(txId: string): string {
  if (typeof txId !== "string" || txId.length === 0) {
    throw new SkipPersistenceError(
      "Transaction ID must be a non-empty string.",
    );
  }
  if (!isWellFormedUnicode(txId)) {
    throw new SkipPersistenceError(
      "Transaction ID contains unpaired UTF-16 surrogates.",
    );
  }
  return txId;
}

function decodeUtf8(val: string | Uint8Array): string {
  if (typeof val === "string") return val;
  return Buffer.from(val.buffer, val.byteOffset, val.byteLength).toString(
    "utf8",
  );
}

function encodeUtf8(val: string, binary: boolean): string | Buffer {
  return binary ? Buffer.from(val, "utf8") : val;
}

function utf8ByteLength(val: string): number {
  return Buffer.byteLength(val, "utf8");
}

function encodeNamespace(prefix: string): string {
  if (!isWellFormedUnicode(prefix)) {
    throw new SkipPersistenceError(
      "FoundationDB key prefix contains unpaired UTF-16 surrogates.",
    );
  }
  return encodeURIComponent(prefix);
}

function encodeSegment(segment: string): string {
  if (!isWellFormedUnicode(segment)) {
    throw new SkipPersistenceError(
      "FoundationDB key segment contains unpaired UTF-16 surrogates.",
    );
  }
  return encodeURIComponent(segment);
}

function txPrefix(prefix: string): string {
  return `${encodeNamespace(prefix)}\x00tx\x00`;
}

function txPrefixEnd(prefix: string): string {
  return `${encodeNamespace(prefix)}\x00tx\x01`;
}

function colPrefix(prefix: string, collection: string): string {
  return `${encodeNamespace(prefix)}\x00col\x00${encodeSegment(collection)}\x00`;
}

function colPrefixEnd(prefix: string, collection: string): string {
  return `${encodeNamespace(prefix)}\x00col\x00${encodeSegment(collection)}\x01`;
}

function prepPrefix(prefix: string, collection: string): string {
  return `${encodeNamespace(prefix)}\x00prep\x00${encodeSegment(collection)}\x00`;
}

function prepPrefixEnd(prefix: string, collection: string): string {
  return `${encodeNamespace(prefix)}\x00prep\x00${encodeSegment(collection)}\x01`;
}

function prepChunkPrefix(
  prefix: string,
  collection: string,
  txId: string,
): string {
  return `${encodeNamespace(prefix)}\x00prepchunk\x00${encodeSegment(collection)}\x00${encodeSegment(txId)}\x00`;
}

function prepChunkPrefixEnd(
  prefix: string,
  collection: string,
  txId: string,
): string {
  return `${encodeNamespace(prefix)}\x00prepchunk\x00${encodeSegment(collection)}\x00${encodeSegment(txId)}\x01`;
}

function prepChunkKey(
  prefix: string,
  collection: string,
  txId: string,
  index: number,
): string {
  return `${prepChunkPrefix(prefix, collection, txId)}${index}`;
}

function doneKey(prefix: string, collection: string, txId: string): string {
  return `${encodeNamespace(prefix)}\x00done\x00${encodeSegment(collection)}\x00${encodeSegment(txId)}`;
}

function doneTsPrefix(prefix: string, collection: string): string {
  return `${encodeNamespace(prefix)}\x00done_ts\x00${encodeSegment(collection)}\x00`;
}

function doneTsPrefixEnd(prefix: string, collection: string): string {
  return `${encodeNamespace(prefix)}\x00done_ts\x00${encodeSegment(collection)}\x01`;
}

function padFdbTimestamp(ts: number): string {
  const clamped = Math.max(0, Math.floor(ts));
  return String(clamped).padStart(16, "0");
}

function doneTsKey(
  prefix: string,
  collection: string,
  ts: number,
  txId: string,
): string {
  return `${doneTsPrefix(prefix, collection)}${padFdbTimestamp(ts)}\x00${encodeSegment(txId)}`;
}

const FDB_DONE_COMMITTED = "C";
const FDB_DONE_ABORTED = "A";
const FDB_DEFAULT_FINALIZED_TTL_MS = 7 * 24 * 60 * 60 * 1000;
const FDB_DEFAULT_PRUNE_BATCH_SIZE = 100;
const FDB_AUTO_PRUNE_INTERVAL = 64;

function parseFdbDoneState(raw: string): "C" | "A" | null {
  if (raw === FDB_DONE_COMMITTED || raw.startsWith(`${FDB_DONE_COMMITTED}:`)) {
    return FDB_DONE_COMMITTED;
  }
  if (raw === FDB_DONE_ABORTED || raw.startsWith(`${FDB_DONE_ABORTED}:`)) {
    return FDB_DONE_ABORTED;
  }
  return null;
}

function entryKey(prefix: string, collection: string, key: Json): string {
  return `${colPrefix(prefix, collection)}${canonicalJsonStringify(key)}`;
}

function toKeyBuffer(k: string | Uint8Array): Buffer {
  return typeof k === "string"
    ? Buffer.from(k, "utf8")
    : Buffer.from(k.buffer, k.byteOffset, k.byteLength);
}

function nextKeyAfter(
  rawKey: string | Uint8Array,
  binary: boolean,
): string | Buffer {
  if (binary) {
    const buf = toKeyBuffer(rawKey);
    return Buffer.concat([buf, Buffer.from([0])]);
  }
  return `${decodeUtf8(rawKey)}\x00`;
}

async function readRangePaginated(
  db: FdbDatabaseLike,
  startStr: string,
  endStr: string,
  binary: boolean,
): Promise<[string, string][]> {
  const results: [string, string][] = [];
  let cursor: string | Buffer = encodeUtf8(startStr, binary);
  const end = encodeUtf8(endStr, binary);
  const endBuf = toKeyBuffer(end);

  for (;;) {
    const batch = await db.doTransaction((tx) =>
      tx.getRangeAll(cursor, end, { limit: FDB_LOAD_PAGE_LIMIT }),
    );
    if (batch.length === 0) break;
    for (const [rawKey, rawVal] of batch) {
      results.push([decodeUtf8(rawKey), decodeUtf8(rawVal)]);
    }
    if (batch.length < FDB_LOAD_PAGE_LIMIT) break;
    const lastKey = batch[batch.length - 1]![0];
    const nextCursor = nextKeyAfter(lastKey, binary);
    if (Buffer.compare(toKeyBuffer(nextCursor), endBuf) >= 0) break;
    cursor = nextCursor;
  }
  return results;
}

function validateEntriesForFdb(
  prefix: string,
  collection: string,
  entries: Entry<Json, Json>[],
  extraTxBytes: number = 0,
): { totalCommitBytes: number } {
  let totalCommitBytes = extraTxBytes;
  for (const [key, values] of entries) {
    const dbKey = entryKey(prefix, collection, key);
    const keyBytes = utf8ByteLength(dbKey);
    if (keyBytes > FDB_MAX_KEY_BYTES) {
      throw new SkipPersistenceError(
        `FoundationDB key size (${keyBytes} bytes) exceeds 10 KB limit in collection '${collection}'.`,
      );
    }
    if (values.length === 0) {
      // Single-key clear adds both mutation key and write conflict range `[k, k+\0)`.
      totalCommitBytes += 3 * keyBytes + FDB_MUTATION_OVERHEAD_BYTES;
    } else {
      const valStr = JSON.stringify([key, values]);
      const valBytes = utf8ByteLength(valStr);
      if (valBytes > FDB_MAX_VALUE_BYTES) {
        throw new SkipPersistenceError(
          `FoundationDB value size (${valBytes} bytes) exceeds 100 KB limit in collection '${collection}'.`,
        );
      }
      // Single-key set adds mutation key+value plus write conflict range `[k, k+\0)`.
      totalCommitBytes += 3 * keyBytes + valBytes + FDB_MUTATION_OVERHEAD_BYTES;
    }
    if (totalCommitBytes > FDB_MAX_TX_BYTES) {
      throw new SkipPersistenceError(
        `FoundationDB transaction size (${totalCommitBytes} bytes) exceeds 10 MB limit in collection '${collection}'.`,
      );
    }
  }
  return { totalCommitBytes };
}

function splitUtf8Chunks(payload: string, maxChunkBytes: number): Buffer[] {
  const full = Buffer.from(payload, "utf8");
  const chunks: Buffer[] = [];
  for (let offset = 0; offset < full.length; offset += maxChunkBytes) {
    chunks.push(full.subarray(offset, offset + maxChunkBytes));
  }
  return chunks;
}

/**
 * Configuration options for {@link FoundationDBPivotStore}.
 */
export interface FoundationDBPivotStoreOptions {
  /** Key prefix namespace inside the FDB cluster. Defaults to `"skip/"`. */
  prefix?: string;
  /**
   * Whether to pass UTF-8 `Buffer` keys/values to the FDB client (default `true`,
   * matching `foundationdb`'s default raw Buffer encoding). Set to `false` if
   * using a string-encoded subspace (`db.withKeyEncoding(encoders.string)`).
   */
  binaryEncoding?: boolean;
}

/**
 * Configuration options for {@link FoundationDBStore} and {@link FoundationDBTwoPhaseStore}.
 */
export interface FoundationDBStoreOptions
  extends FoundationDBPivotStoreOptions {
  /** Logical collection namespace inside the FDB prefix. Defaults to `"default"`. */
  collection?: string;
  /**
   * Retention window in milliseconds for `done` finalization markers.
   * Defaults to 7 days. Set to `0` to disable TTL-based pruning.
   */
  finalizedTtlMs?: number;
  /**
   * Optional maximum number of retained `done` finalization markers for this
   * collection. Oldest markers beyond this cap are pruned during sweeps.
   */
  maxFinalizedMarkers?: number;
  /** Optional clock returning epoch milliseconds (defaults to `Date.now`). */
  now?: () => number;
}

/**
 * FoundationDB-backed {@link PivotStore} using FDB's distributed ACID
 * transactions to atomically persist both locally hosted `"pivot"` collections
 * and the `tx:<txId> = COMMITTED` commit log.
 */
export class FoundationDBPivotStore implements PivotStore {
  readonly #db: FdbDatabaseLike;
  readonly #prefix: string;
  readonly #binary: boolean;

  constructor(
    db: FdbDatabaseLike,
    options: FoundationDBPivotStoreOptions = {},
  ) {
    this.#db = db;
    this.#prefix = options.prefix ?? "skip/";
    encodeNamespace(this.#prefix);
    this.#binary = options.binaryEncoding ?? true;
  }

  /**
   * Atomically persist `txId` as committed together with any locally hosted
   * collection writes inside a single FoundationDB transaction.
   *
   * Idempotent under `commit_unknown_result` retries: checks whether `txId` is
   * already recorded as committed before applying `localWrites`.
   *
   * @param txId - Unique transaction identifier.
   * @param localWrites - Optional map of `"pivot"` collection names to normalized entries.
   * @returns A promise that resolves once the FDB transaction commits.
   */
  async recordCommit(
    txId: string,
    localWrites?: Record<string, Entry<Json, Json>[]>,
  ): Promise<void> {
    validateTxId(txId);
    const txKeyStr = `${txPrefix(this.#prefix)}${encodeSegment(txId)}`;
    const txKeyBytes = utf8ByteLength(txKeyStr);
    if (txKeyBytes > FDB_MAX_KEY_BYTES) {
      throw new SkipPersistenceError(
        `FoundationDB transaction key size (${txKeyBytes} bytes) exceeds 10 KB limit.`,
      );
    }
    let totalBytes =
      txKeyBytes +
      utf8ByteLength(COMMITTED_VALUE) +
      FDB_MUTATION_OVERHEAD_BYTES;
    if (localWrites) {
      for (const [collection, entries] of Object.entries(localWrites)) {
        const res = validateEntriesForFdb(
          this.#prefix,
          collection,
          entries,
          totalBytes,
        );
        totalBytes = res.totalCommitBytes;
      }
    }

    const txKey = encodeUtf8(txKeyStr, this.#binary);
    await this.#db.doTransaction(async (tx) => {
      const existing = await tx.get(txKey);
      if (existing != null && decodeUtf8(existing) === COMMITTED_VALUE) {
        return;
      }
      if (localWrites) {
        for (const [collection, entries] of Object.entries(localWrites)) {
          for (const [key, values] of entries) {
            const dbKey = encodeUtf8(
              entryKey(this.#prefix, collection, key),
              this.#binary,
            );
            if (values.length === 0) {
              tx.clear(dbKey);
            } else {
              tx.set(
                dbKey,
                encodeUtf8(JSON.stringify([key, values]), this.#binary),
              );
            }
          }
        }
      }
      tx.set(txKey, encodeUtf8(COMMITTED_VALUE, this.#binary));
    });
  }

  /**
   * Check whether `txId` is currently recorded as committed.
   *
   * @param txId - Transaction identifier to check.
   * @returns `true` if `txId` is recorded as committed, `false` otherwise.
   */
  async isCommitted(txId: string): Promise<boolean> {
    validateTxId(txId);
    const txKey = encodeUtf8(
      `${txPrefix(this.#prefix)}${encodeSegment(txId)}`,
      this.#binary,
    );
    return this.#db.doTransaction(async (tx) => {
      const raw = await tx.get(txKey);
      return raw != null && decodeUtf8(raw) === COMMITTED_VALUE;
    });
  }

  /**
   * Remove `txId` from the pending commit log once all secondary stores have
   * acknowledged commit.
   *
   * @param txId - Transaction identifier to mark done.
   * @returns A promise that resolves once the FDB transaction commits.
   */
  async markDone(txId: string): Promise<void> {
    validateTxId(txId);
    const txKey = encodeUtf8(
      `${txPrefix(this.#prefix)}${encodeSegment(txId)}`,
      this.#binary,
    );
    await this.#db.doTransaction((tx) => {
      tx.clear(txKey);
      return Promise.resolve();
    });
  }

  /**
   * List all transaction IDs currently pending reconciliation.
   *
   * @returns Array of pending transaction IDs.
   */
  async pendingCommits(): Promise<string[]> {
    const startStr = txPrefix(this.#prefix);
    const endStr = txPrefixEnd(this.#prefix);
    const pairs = await readRangePaginated(
      this.#db,
      startStr,
      endStr,
      this.#binary,
    );
    const pending: string[] = [];
    for (const [keyStr] of pairs) {
      if (keyStr.startsWith(startStr)) {
        pending.push(decodeURIComponent(keyStr.slice(startStr.length)));
      }
    }
    return pending;
  }

  /**
   * Load all persisted entries for a locally hosted `"pivot"` collection,
   * using paginated transactions to avoid FoundationDB's 5-second transaction limit.
   *
   * @param collection - Name of the collection to load.
   * @returns All persisted `[key, values]` entries for `collection`.
   */
  async load(collection: string): Promise<Entry<Json, Json>[]> {
    const startStr = colPrefix(this.#prefix, collection);
    const endStr = colPrefixEnd(this.#prefix, collection);
    const pairs = await readRangePaginated(
      this.#db,
      startStr,
      endStr,
      this.#binary,
    );
    return pairs.map(([, valStr]) => JSON.parse(valStr) as Entry<Json, Json>);
  }
}

/**
 * Simple single-collection FoundationDB {@link Store} (non-2PC).
 *
 * @typeParam K - Type of keys.
 * @typeParam V - Type of values.
 */
export class FoundationDBStore<K extends Json = Json, V extends Json = Json>
  implements Store<K, V>
{
  readonly #db: FdbDatabaseLike;
  readonly #prefix: string;
  readonly #collection: string;
  readonly #binary: boolean;

  constructor(db: FdbDatabaseLike, options: FoundationDBStoreOptions = {}) {
    this.#db = db;
    this.#prefix = options.prefix ?? "skip/";
    this.#collection = options.collection ?? "default";
    encodeNamespace(this.#prefix);
    encodeSegment(this.#collection);
    this.#binary = options.binaryEncoding ?? true;
  }

  /**
   * Load all persisted entries for this collection using paginated transactions.
   *
   * @returns All persisted `[key, values]` entries.
   */
  async load(): Promise<Entry<K, V>[]> {
    const startStr = colPrefix(this.#prefix, this.#collection);
    const endStr = colPrefixEnd(this.#prefix, this.#collection);
    const pairs = await readRangePaginated(
      this.#db,
      startStr,
      endStr,
      this.#binary,
    );
    return pairs.map(([, valStr]) => JSON.parse(valStr) as Entry<K, V>);
  }

  /**
   * Atomically persist a batch of entry updates/deletions inside a FoundationDB transaction.
   *
   * @param entries - Entries to upsert (`values.length > 0`) or delete (`values.length === 0`).
   * @returns A promise that resolves once the FDB transaction commits.
   */
  async save(entries: Entry<K, V>[]): Promise<void> {
    validateEntriesForFdb(
      this.#prefix,
      this.#collection,
      entries as Entry<Json, Json>[],
    );
    await this.#db.doTransaction((tx) => {
      for (const [key, values] of entries) {
        const dbKey = encodeUtf8(
          entryKey(this.#prefix, this.#collection, key),
          this.#binary,
        );
        if (values.length === 0) {
          tx.clear(dbKey);
        } else {
          tx.set(
            dbKey,
            encodeUtf8(JSON.stringify([key, values]), this.#binary),
          );
        }
      }
      return Promise.resolve();
    });
  }
}

/**
 * FoundationDB-backed {@link TwoPhaseStore} supporting durable 2PC (`prepare`,
 * idempotent `commit`, idempotent `abort`, and `listPrepared` recovery).
 *
 * Validates all FoundationDB key (10 KB), value (100 KB), and transaction
 * (10 MB) limits during `prepare()` so no uncommittable batch can pass Phase 1.
 * Automatically chunks staging payloads larger than 90 KB across staging keys.
 *
 * @typeParam K - Type of keys.
 * @typeParam V - Type of values.
 */
export class FoundationDBTwoPhaseStore<
  K extends Json = Json,
  V extends Json = Json,
> implements TwoPhaseStore<K, V>
{
  readonly #db: FdbDatabaseLike;
  readonly #prefix: string;
  readonly #collection: string;
  readonly #binary: boolean;
  readonly #finalizedTtlMs: number;
  readonly #maxFinalizedMarkers: number;
  readonly #now: () => number;
  #opsSincePrune = 0;

  constructor(db: FdbDatabaseLike, options: FoundationDBStoreOptions = {}) {
    this.#db = db;
    this.#prefix = options.prefix ?? "skip/";
    this.#collection = options.collection ?? "default";
    encodeNamespace(this.#prefix);
    encodeSegment(this.#collection);
    this.#binary = options.binaryEncoding ?? true;
    this.#finalizedTtlMs =
      options.finalizedTtlMs ?? FDB_DEFAULT_FINALIZED_TTL_MS;
    this.#maxFinalizedMarkers = options.maxFinalizedMarkers ?? 0;
    this.#now = options.now ?? (() => Date.now());
  }

  /**
   * Load all committed entries for this collection (prepared entries are excluded).
   *
   * @returns All committed `[key, values]` entries.
   */
  async load(): Promise<Entry<K, V>[]> {
    const startStr = colPrefix(this.#prefix, this.#collection);
    const endStr = colPrefixEnd(this.#prefix, this.#collection);
    const pairs = await readRangePaginated(
      this.#db,
      startStr,
      endStr,
      this.#binary,
    );
    return pairs.map(([, valStr]) => JSON.parse(valStr) as Entry<K, V>);
  }

  /**
   * Durably stage `entries` under `txId` without making them visible to `load()`.
   * Validates final key/value/transaction byte limits upfront so `commit(txId)`
   * cannot fail on FoundationDB size limits after the pivot commits.
   *
   * @param txId - Unique transaction identifier.
   * @param entries - Entries to stage for commit.
   * @returns A promise that resolves once the prepared record is committed.
   */
  async prepare(txId: string, entries: Entry<K, V>[]): Promise<void> {
    validateTxId(txId);
    const pKeyStr = `${prepPrefix(this.#prefix, this.#collection)}${encodeSegment(txId)}`;
    const pKeyBytes = utf8ByteLength(pKeyStr);
    if (pKeyBytes > FDB_MAX_KEY_BYTES) {
      throw new SkipPersistenceError(
        `FoundationDB prepared key size (${pKeyBytes} bytes) exceeds 10 KB limit.`,
      );
    }

    const payload = JSON.stringify(entries);
    const payloadBytes = utf8ByteLength(payload);

    // Account for clearing the staging key(s) during commit() (including write conflict ranges).
    let stagingClearBytes = 3 * pKeyBytes + FDB_MUTATION_OVERHEAD_BYTES;
    const chunkLimit = this.#binary
      ? FDB_STAGING_CHUNK_BYTES
      : FDB_STAGING_CHUNK_BYTES_BASE64;
    const chunks =
      payloadBytes > chunkLimit ? splitUtf8Chunks(payload, chunkLimit) : null;

    if (chunks !== null) {
      let prepareTxBytes = 3 * pKeyBytes + 64 + FDB_MUTATION_OVERHEAD_BYTES;
      for (let i = 0; i < chunks.length; i++) {
        const cKeyStr = prepChunkKey(this.#prefix, this.#collection, txId, i);
        const cKeyBytes = utf8ByteLength(cKeyStr);
        if (cKeyBytes > FDB_MAX_KEY_BYTES) {
          throw new SkipPersistenceError(
            `FoundationDB prepared chunk key size (${cKeyBytes} bytes) exceeds 10 KB limit.`,
          );
        }
        const encodedLen = this.#binary
          ? chunks[i]!.length
          : Math.ceil(chunks[i]!.length / 3) * 4;
        if (encodedLen > FDB_MAX_VALUE_BYTES) {
          throw new SkipPersistenceError(
            `FoundationDB prepared chunk size (${encodedLen} bytes) exceeds 100 KB limit.`,
          );
        }
        prepareTxBytes +=
          3 * cKeyBytes + encodedLen + FDB_MUTATION_OVERHEAD_BYTES;
        stagingClearBytes += 3 * cKeyBytes + FDB_MUTATION_OVERHEAD_BYTES;
      }
      if (prepareTxBytes > FDB_MAX_TX_BYTES) {
        throw new SkipPersistenceError(
          `FoundationDB prepare transaction size (${prepareTxBytes} bytes) exceeds 10 MB limit.`,
        );
      }
    } else {
      if (payloadBytes > FDB_MAX_VALUE_BYTES) {
        throw new SkipPersistenceError(
          `FoundationDB prepared value size (${payloadBytes} bytes) exceeds 100 KB limit.`,
        );
      }
      if (
        3 * pKeyBytes + payloadBytes + FDB_MUTATION_OVERHEAD_BYTES >
        FDB_MAX_TX_BYTES
      ) {
        throw new SkipPersistenceError(
          `FoundationDB prepare transaction size exceeds 10 MB limit.`,
        );
      }
    }

    const dKeyStr = doneKey(this.#prefix, this.#collection, txId);
    const dKeyBytes = utf8ByteLength(dKeyStr);
    if (dKeyBytes > FDB_MAX_KEY_BYTES) {
      throw new SkipPersistenceError(
        `FoundationDB finalized-marker key exceeds 10 KB limit for transaction '${txId}'.`,
      );
    }
    const dTsKeyStr = doneTsKey(this.#prefix, this.#collection, 0, txId);
    const dTsKeyBytes = utf8ByteLength(dTsKeyStr);
    if (dTsKeyBytes > FDB_MAX_KEY_BYTES) {
      throw new SkipPersistenceError(
        `FoundationDB finalized-index key exceeds 10 KB limit for transaction '${txId}'.`,
      );
    }
    stagingClearBytes +=
      3 * dKeyBytes +
      32 +
      FDB_MUTATION_OVERHEAD_BYTES +
      3 * dTsKeyBytes +
      utf8ByteLength(txId) +
      FDB_MUTATION_OVERHEAD_BYTES;

    // Validate every final entry key/value and the full commit() transaction budget.
    validateEntriesForFdb(
      this.#prefix,
      this.#collection,
      entries as Entry<Json, Json>[],
      stagingClearBytes,
    );

    const pKey = encodeUtf8(pKeyStr, this.#binary);
    const dKey = encodeUtf8(dKeyStr, this.#binary);
    await this.#db.doTransaction(async (tx) => {
      const doneRaw = await tx.get(dKey);
      if (doneRaw != null) {
        throw new SkipPersistenceError(
          `Cannot prepare transaction '${txId}': already finalized.`,
        );
      }
      const existing = await tx.get(pKey);
      if (existing != null) {
        const existingPayload = await this.#readStagedPayload(
          tx,
          txId,
          existing,
        );
        if (existingPayload === payload) {
          return;
        }
        throw new SkipPersistenceError(
          `Conflicting prepare() payload for already-prepared transaction '${txId}'.`,
        );
      }
      if (chunks !== null) {
        for (let i = 0; i < chunks.length; i++) {
          const cKey = encodeUtf8(
            prepChunkKey(this.#prefix, this.#collection, txId, i),
            this.#binary,
          );
          const chunkVal = this.#binary
            ? chunks[i]!
            : chunks[i]!.toString("base64");
          tx.set(cKey, chunkVal);
        }
        const manifest: ChunkedPrepManifest = {
          __skipFdbChunks: chunks.length,
        };
        tx.set(pKey, encodeUtf8(JSON.stringify(manifest), this.#binary));
      } else {
        tx.set(pKey, encodeUtf8(payload, this.#binary));
      }
    });
  }

  async #readStagedPayload(
    tx: FdbTransactionLike,
    txId: string,
    raw: string | Uint8Array,
  ): Promise<string> {
    const rawStr = decodeUtf8(raw);
    const parsed: unknown = JSON.parse(rawStr);
    if (
      typeof parsed === "object" &&
      parsed !== null &&
      !Array.isArray(parsed) &&
      "__skipFdbChunks" in parsed &&
      typeof (parsed as ChunkedPrepManifest).__skipFdbChunks === "number"
    ) {
      const chunkCount = (parsed as ChunkedPrepManifest).__skipFdbChunks;
      const parts: Buffer[] = [];
      for (let i = 0; i < chunkCount; i++) {
        const cKey = encodeUtf8(
          prepChunkKey(this.#prefix, this.#collection, txId, i),
          this.#binary,
        );
        const rawChunk = await tx.get(cKey);
        if (rawChunk == null) {
          throw new SkipPersistenceError(
            `Missing prepared chunk ${i}/${chunkCount} for transaction '${txId}'.`,
          );
        }
        parts.push(
          this.#binary
            ? toKeyBuffer(rawChunk)
            : Buffer.from(decodeUtf8(rawChunk), "base64"),
        );
      }
      return Buffer.concat(parts).toString("utf8");
    }
    return rawStr;
  }

  #clearChunks(tx: FdbTransactionLike, txId: string, chunkCount: number): void {
    if (typeof tx.clearRange === "function") {
      tx.clearRange(
        encodeUtf8(
          prepChunkPrefix(this.#prefix, this.#collection, txId),
          this.#binary,
        ),
        encodeUtf8(
          prepChunkPrefixEnd(this.#prefix, this.#collection, txId),
          this.#binary,
        ),
      );
      return;
    }
    for (let i = 0; i < chunkCount; i++) {
      tx.clear(
        encodeUtf8(
          prepChunkKey(this.#prefix, this.#collection, txId, i),
          this.#binary,
        ),
      );
    }
  }

  /**
   * Atomically apply the prepared entries for `txId` and delete the staging key(s)
   * inside a single FoundationDB transaction. Idempotent.
   *
   * @param txId - Transaction identifier to commit.
   * @returns A promise that resolves once the FDB transaction commits.
   */
  async commit(txId: string): Promise<void> {
    validateTxId(txId);
    const pKey = encodeUtf8(
      `${prepPrefix(this.#prefix, this.#collection)}${encodeSegment(txId)}`,
      this.#binary,
    );
    const dKey = encodeUtf8(
      doneKey(this.#prefix, this.#collection, txId),
      this.#binary,
    );
    const markerState = { wrote: false };
    await this.#db.doTransaction(async (tx) => {
      const doneRaw = await tx.get(dKey);
      if (doneRaw != null) {
        const status = parseFdbDoneState(decodeUtf8(doneRaw));
        if (status === FDB_DONE_ABORTED) {
          throw new SkipPersistenceError(
            `Cannot commit transaction '${txId}': already aborted.`,
          );
        }
        return;
      }
      const raw = await tx.get(pKey);
      if (raw == null) {
        return;
      }
      const parsed: unknown = JSON.parse(decodeUtf8(raw));
      let entries: Entry<K, V>[];
      let chunkCount = 0;
      if (
        typeof parsed === "object" &&
        parsed !== null &&
        !Array.isArray(parsed) &&
        "__skipFdbChunks" in parsed &&
        typeof (parsed as ChunkedPrepManifest).__skipFdbChunks === "number"
      ) {
        chunkCount = (parsed as ChunkedPrepManifest).__skipFdbChunks;
        const parts: Buffer[] = [];
        for (let i = 0; i < chunkCount; i++) {
          const cKey = encodeUtf8(
            prepChunkKey(this.#prefix, this.#collection, txId, i),
            this.#binary,
          );
          const rawChunk = await tx.get(cKey);
          if (rawChunk == null) {
            throw new SkipPersistenceError(
              `Missing prepared chunk ${i}/${chunkCount} for transaction '${txId}'.`,
            );
          }
          parts.push(
            this.#binary
              ? toKeyBuffer(rawChunk)
              : Buffer.from(decodeUtf8(rawChunk), "base64"),
          );
        }
        entries = JSON.parse(Buffer.concat(parts).toString("utf8")) as Entry<
          K,
          V
        >[];
      } else {
        entries = parsed as Entry<K, V>[];
      }

      for (const [key, values] of entries) {
        const dbKey = encodeUtf8(
          entryKey(this.#prefix, this.#collection, key),
          this.#binary,
        );
        if (values.length === 0) {
          tx.clear(dbKey);
        } else {
          tx.set(
            dbKey,
            encodeUtf8(JSON.stringify([key, values]), this.#binary),
          );
        }
      }
      tx.clear(pKey);
      if (chunkCount > 0) {
        this.#clearChunks(tx, txId, chunkCount);
      }
      const now = this.#now();
      tx.set(dKey, encodeUtf8(`${FDB_DONE_COMMITTED}:${now}`, this.#binary));
      tx.set(
        encodeUtf8(
          doneTsKey(this.#prefix, this.#collection, now, txId),
          this.#binary,
        ),
        encodeUtf8(txId, this.#binary),
      );
      markerState.wrote = true;
    });
    if (markerState.wrote) {
      await this.#maybeAutoPrune();
    }
  }

  /**
   * Discard the prepared staging key(s) for `txId`. Idempotent.
   *
   * @param txId - Transaction identifier to abort.
   * @returns A promise that resolves once the staging key(s) are cleared.
   */
  async abort(txId: string): Promise<void> {
    validateTxId(txId);
    const pKey = encodeUtf8(
      `${prepPrefix(this.#prefix, this.#collection)}${encodeSegment(txId)}`,
      this.#binary,
    );
    const dKey = encodeUtf8(
      doneKey(this.#prefix, this.#collection, txId),
      this.#binary,
    );
    const markerState = { wrote: false };
    await this.#db.doTransaction(async (tx) => {
      const doneRaw = await tx.get(dKey);
      if (doneRaw != null) {
        return;
      }
      const raw = await tx.get(pKey);
      let chunkCount = 0;
      if (raw != null) {
        try {
          const parsed: unknown = JSON.parse(decodeUtf8(raw));
          if (
            typeof parsed === "object" &&
            parsed !== null &&
            !Array.isArray(parsed) &&
            "__skipFdbChunks" in parsed &&
            typeof (parsed as ChunkedPrepManifest).__skipFdbChunks === "number"
          ) {
            chunkCount = (parsed as ChunkedPrepManifest).__skipFdbChunks;
          }
        } catch (_: unknown) {
          // Best-effort chunk cleanup even if manifest is malformed.
        }
      }
      tx.clear(pKey);
      if (chunkCount > 0) {
        this.#clearChunks(tx, txId, chunkCount);
      }
      const now = this.#now();
      tx.set(dKey, encodeUtf8(`${FDB_DONE_ABORTED}:${now}`, this.#binary));
      tx.set(
        encodeUtf8(
          doneTsKey(this.#prefix, this.#collection, now, txId),
          this.#binary,
        ),
        encodeUtf8(txId, this.#binary),
      );
      markerState.wrote = true;
    });
    if (markerState.wrote) {
      await this.#maybeAutoPrune();
    }
  }

  /**
   * Prune expired or excess `done` finalization markers for this collection in
   * a bounded transaction.
   *
   * @param options - Optional pruning bounds.
   * @param options.cutoffMs - Optional cutoff timestamp in epoch ms (markers older than this are pruned).
   * @param options.limit - Maximum markers to delete in this sweep.
   * @returns The number of finalized markers deleted.
   */
  async pruneFinalized(
    options: { cutoffMs?: number; limit?: number } = {},
  ): Promise<number> {
    const limit = options.limit ?? FDB_DEFAULT_PRUNE_BATCH_SIZE;
    if (limit <= 0) return 0;

    const tsPrefix = doneTsPrefix(this.#prefix, this.#collection);
    const cutoff =
      options.cutoffMs ??
      (this.#finalizedTtlMs > 0 ? this.#now() - this.#finalizedTtlMs : null);

    let pruned = 0;
    if (cutoff !== null) {
      const startKey = encodeUtf8(tsPrefix, this.#binary);
      const endKey = encodeUtf8(
        `${tsPrefix}${padFdbTimestamp(cutoff)}\x00`,
        this.#binary,
      );
      pruned += await this.#db.doTransaction(async (tx) => {
        const expired = await tx.getRangeAll(startKey, endKey, { limit });
        for (const [rawTsKey, rawTxId] of expired) {
          const txId = decodeUtf8(rawTxId);
          tx.clear(rawTsKey);
          tx.clear(
            encodeUtf8(
              doneKey(this.#prefix, this.#collection, txId),
              this.#binary,
            ),
          );
        }
        return expired.length;
      });
    }

    if (this.#maxFinalizedMarkers > 0 && pruned < limit) {
      const remainingLimit = limit - pruned;
      const startKey = encodeUtf8(tsPrefix, this.#binary);
      const endKey = encodeUtf8(
        doneTsPrefixEnd(this.#prefix, this.#collection),
        this.#binary,
      );
      pruned += await this.#db.doTransaction(async (tx) => {
        const batch = await tx.getRangeAll(startKey, endKey, {
          limit: this.#maxFinalizedMarkers + remainingLimit,
        });
        const excess = batch.length - this.#maxFinalizedMarkers;
        if (excess <= 0) return 0;
        const count = Math.min(excess, remainingLimit);
        for (let i = 0; i < count; i++) {
          const [rawTsKey, rawTxId] = batch[i]!;
          const txId = decodeUtf8(rawTxId);
          tx.clear(rawTsKey);
          tx.clear(
            encodeUtf8(
              doneKey(this.#prefix, this.#collection, txId),
              this.#binary,
            ),
          );
        }
        return count;
      });
    }

    return pruned;
  }

  async #maybeAutoPrune(): Promise<void> {
    if (this.#finalizedTtlMs <= 0 && this.#maxFinalizedMarkers <= 0) {
      return;
    }
    this.#opsSincePrune++;
    const interval =
      this.#maxFinalizedMarkers > 0
        ? Math.min(FDB_AUTO_PRUNE_INTERVAL, this.#maxFinalizedMarkers)
        : FDB_AUTO_PRUNE_INTERVAL;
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
  async listPrepared(): Promise<string[]> {
    const startStr = prepPrefix(this.#prefix, this.#collection);
    const endStr = prepPrefixEnd(this.#prefix, this.#collection);
    const pairs = await readRangePaginated(
      this.#db,
      startStr,
      endStr,
      this.#binary,
    );
    const txIds: string[] = [];
    for (const [keyStr] of pairs) {
      if (keyStr.startsWith(startStr)) {
        txIds.push(decodeURIComponent(keyStr.slice(startStr.length)));
      }
    }
    return txIds;
  }
}
