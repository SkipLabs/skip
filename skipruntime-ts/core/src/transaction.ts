import type { Json } from "../skiplang-json/index.js";
import type { Entry } from "./api.js";
import {
  SkipError,
  SkipNonUniqueValueError,
  SkipTransactionClosedError,
  SkipTransactionConflictError,
} from "./errors.js";
import { AsyncMutex, canonicalJsonStringify } from "./persistence.js";

export const MAX_TRANSACTION_TTL_MS = 2_147_483_647;

/**
 * Lifecycle state of a {@link Transaction}.
 */
export type TransactionState =
  | "open"
  | "committing"
  | "committed"
  | "aborted"
  | "expired";

/**
 * Options for {@link ServiceInstance.startTransaction}.
 */
export interface TransactionOptions {
  /**
   * Automatic expiration timeout in milliseconds after which an idle/uncommitted
   * transaction is aborted to prevent fork leaks. Set to `0` to disable.
   * Must be a finite number in `[0, 2_147_483_647]`. Defaults to `30_000`.
   */
  ttlMs?: number;
  /**
   * Optional lifecycle callback invoked once the transaction transitions to a
   * terminal state (`"committed"`, `"aborted"`, or `"expired"`).
   */
  onClose?: (id: string, state: TransactionState) => void;
}

/**
 * Options for {@link ServiceInstance.runTransaction}.
 */
export interface RunTransactionOptions extends TransactionOptions {
  /**
   * Maximum number of retry attempts when `commit()` fails with
   * {@link SkipTransactionConflictError}. Defaults to `5`.
   */
  maxRetries?: number;
}

/**
 * Optimistic Concurrency Control (OCC) transaction handle supporting
 * read-your-own-writes, read-set and write-write conflict validation at commit
 * time, and atomic 2PC persistence when backed by stores.
 */
export interface Transaction {
  /** Unique transaction identifier. */
  readonly id: string;
  /** Current lifecycle state of this transaction. */
  readonly state: TransactionState;
  /** Read all entries of a resource within the transaction snapshot (including own writes). */
  getAll<K extends Json, V extends Json>(
    resource: string,
    params?: Json,
  ): Promise<Entry<K, V>[]>;
  /** Read values for a single key of a resource within the transaction snapshot. */
  getArray<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params?: Json,
  ): Promise<V[]>;
  /** Read the unique value for a key of a resource within the transaction snapshot. */
  getUnique<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params?: Json,
  ): Promise<V>;
  /** Stage an input collection update inside the transaction. */
  update<K extends Json, V extends Json>(
    collection: string,
    entries: Entry<K, V>[],
  ): Promise<void>;
  /** Stage updates to multiple input collections inside the transaction. */
  updateAll(collections: {
    [name: string]: Entry<Json, Json>[];
  }): Promise<void>;
  /**
   * Validate the read-set and write-set against the latest committed state and
   * atomically commit all staged writes (through 2PC persistence if configured).
   * Throws {@link SkipTransactionConflictError} on conflict.
   */
  commit(): Promise<void>;
  /** Discard all staged writes and release transaction forks. Idempotent. */
  abort(): Promise<void>;
}

export interface TransactionReadRecord {
  readonly kind: "getAll" | "getArray";
  readonly resource: string;
  readonly params: Json;
  readonly key?: Json;
}

export interface TransactionForkTarget {
  getAll<K extends Json, V extends Json>(
    resource: string,
    params?: Json,
  ): Promise<Entry<K, V>[]>;
  getArray<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params?: Json,
  ): Promise<V[]>;
  applyUpdate(
    collection: string,
    entries: Entry<Json, Json>[],
  ): Promise<Entry<Json, Json>[]>;
  applyUpdateAll(
    collections: Record<string, Entry<Json, Json>[]>,
  ): Promise<Record<string, Entry<Json, Json>[]>>;
  cancelPendingAsync?(reason: Error): void;
  abortFork(): void;
}

export interface TransactionHost {
  readonly startSeq: number;
  readonly baseFork: TransactionForkTarget;
  readonly workFork: TransactionForkTarget;
  validateAndCommit(
    startSeq: number,
    baseFork: TransactionForkTarget,
    reads: readonly TransactionReadRecord[],
    writes: Record<string, Entry<Json, Json>[]>,
  ): Promise<void>;
  onClosed(txId: string): void;
}

function safeAbortFork(fork: TransactionForkTarget): void {
  try {
    fork.abortFork();
  } catch (_: unknown) {
    // Ignore cleanup errors.
  }
}

const MAX_JSON_DEPTH = 256;
const MAX_JSON_NODES = 1_000_000;

function cloneJson<T extends Json | null>(
  value: T,
  depth = 0,
  budget = { nodes: 0 },
): T {
  if (depth > MAX_JSON_DEPTH) {
    throw new SkipError(
      `JSON value exceeds maximum nesting depth of ${MAX_JSON_DEPTH}.`,
    );
  }
  if (++budget.nodes > MAX_JSON_NODES) {
    throw new SkipError(
      `JSON value exceeds maximum node budget of ${MAX_JSON_NODES}.`,
    );
  }
  if (value === null || (value as unknown) === undefined) {
    return null as unknown as T;
  }
  if (typeof value !== "object") {
    return value;
  }
  if (Array.isArray(value)) {
    return value.map((item) =>
      cloneJson(item, depth + 1, budget),
    ) as unknown as T;
  }
  const copy: Record<string, Json | null> = {};
  for (const [k, v] of Object.entries(
    value as Record<string, Json | null | undefined>,
  )) {
    Object.defineProperty(copy, k, {
      value: cloneJson(v ?? null, depth + 1, budget),
      enumerable: true,
      writable: true,
      configurable: true,
    });
  }
  return copy as unknown as T;
}

function cloneStrictJson(
  value: unknown,
  seen = new Set<object>(),
  depth = 0,
  budget = { nodes: 0 },
): Json | null {
  if (depth > MAX_JSON_DEPTH) {
    throw new SkipError(
      `JSON value exceeds maximum nesting depth of ${MAX_JSON_DEPTH}.`,
    );
  }
  if (++budget.nodes > MAX_JSON_NODES) {
    throw new SkipError(
      `JSON value exceeds maximum node budget of ${MAX_JSON_NODES}.`,
    );
  }
  if (value === undefined) {
    throw new SkipError("Expected a JSON-serializable value, got undefined.");
  }
  if (value === null) {
    return null;
  }
  if (typeof value === "boolean" || typeof value === "string") {
    return value;
  }
  if (typeof value === "number") {
    if (!Number.isFinite(value)) {
      throw new RangeError(
        `Cannot export non-finite number '${String(value)}' to JSON.`,
      );
    }
    return value;
  }
  if (typeof value !== "object") {
    throw new SkipError(
      `Expected a JSON-serializable value, got ${typeof value}.`,
    );
  }
  if (seen.has(value)) {
    throw new SkipError("Cannot serialize cyclic object as JSON.");
  }
  seen.add(value);
  try {
    if (Array.isArray(value)) {
      const arr: (Json | null)[] = new Array<Json | null>(value.length);
      for (let i = 0; i < value.length; i++) {
        if (!(i in value)) {
          throw new SkipError(
            `Expected a JSON-serializable value at array index ${i}, got empty slot.`,
          );
        }
        const elem: unknown = value[i];
        arr[i] =
          elem === undefined
            ? null
            : cloneStrictJson(elem, seen, depth + 1, budget);
      }
      return arr as Json;
    }
    const proto: unknown = Object.getPrototypeOf(value);
    if (proto !== Object.prototype && proto !== null) {
      throw new SkipError(
        "Expected a plain JSON object, got non-plain object instance.",
      );
    }
    const out: { [k: string]: Json | null } = {};
    for (const [k, v] of Object.entries(value)) {
      Object.defineProperty(out, k, {
        value:
          v === undefined ? null : cloneStrictJson(v, seen, depth + 1, budget),
        enumerable: true,
        writable: true,
        configurable: true,
      });
    }
    return out as Json;
  } finally {
    seen.delete(value);
  }
}

export function validateTransactionTtlMs(ttlMs: number): number {
  if (
    typeof ttlMs !== "number" ||
    !Number.isFinite(ttlMs) ||
    ttlMs < 0 ||
    ttlMs > MAX_TRANSACTION_TTL_MS
  ) {
    throw new SkipError(
      `Invalid transaction ttlMs '${String(ttlMs)}': must be a finite number between 0 and ${MAX_TRANSACTION_TTL_MS}.`,
    );
  }
  return ttlMs;
}

/**
 * Internal OCC transaction implementation backed by a frozen `baseFork`
 * snapshot and a mutable `workFork` for read-your-own-writes.
 */
export class TransactionImpl implements Transaction {
  readonly id: string;
  readonly startSeq: number;
  readonly #host: TransactionHost;
  readonly #reads = new Map<string, TransactionReadRecord>();
  readonly #writes = new Map<string, Map<string, Entry<Json, Json>>>();
  readonly #opMutex = new AsyncMutex();
  readonly #onClose?: (id: string, state: TransactionState) => void;
  #state: TransactionState = "open";
  #pendingClose: "aborted" | "expired" | null = null;
  #commitDone: Promise<void> | null = null;
  #ttlTimer: ReturnType<typeof setTimeout> | null = null;

  constructor(
    id: string,
    host: TransactionHost,
    options: TransactionOptions = {},
  ) {
    this.id = id;
    this.startSeq = host.startSeq;
    this.#host = host;
    this.#onClose = options.onClose;
    const ttlMs = validateTransactionTtlMs(options.ttlMs ?? 30_000);
    if (ttlMs > 0) {
      this.#ttlTimer = setTimeout(() => {
        void this.#closeWithState("expired");
      }, ttlMs);
      if (
        typeof this.#ttlTimer === "object" &&
        "unref" in this.#ttlTimer &&
        typeof this.#ttlTimer.unref === "function"
      ) {
        this.#ttlTimer.unref();
      }
    }
  }

  get state(): TransactionState {
    if (this.#state === "open" && this.#pendingClose !== null) {
      return this.#pendingClose;
    }
    return this.#state;
  }

  get isClosed(): boolean {
    return this.state !== "open";
  }

  async getAll<K extends Json, V extends Json>(
    resource: string,
    params: Json = {},
  ): Promise<Entry<K, V>[]> {
    const clonedParams = cloneJson(params);
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const result = await this.#host.workFork.getAll<K, V>(
        resource,
        clonedParams,
      );
      this.#ensureOpen();
      const readKey = JSON.stringify([
        "all",
        resource,
        canonicalJsonStringify(clonedParams),
      ]);
      if (!this.#reads.has(readKey)) {
        this.#reads.set(readKey, {
          kind: "getAll",
          resource,
          params: clonedParams,
        });
      }
      return result;
    });
  }

  async getArray<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params: Json = {},
  ): Promise<V[]> {
    const clonedKey = cloneJson(key);
    const clonedParams = cloneJson(params);
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const result = await this.#host.workFork.getArray<K, V>(
        resource,
        clonedKey,
        clonedParams,
      );
      this.#ensureOpen();
      const readKey = JSON.stringify([
        "arr",
        resource,
        canonicalJsonStringify(clonedParams),
        canonicalJsonStringify(clonedKey),
      ]);
      if (!this.#reads.has(readKey)) {
        this.#reads.set(readKey, {
          kind: "getArray",
          resource,
          params: clonedParams,
          key: clonedKey,
        });
      }
      return result;
    });
  }

  async getUnique<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params: Json = {},
  ): Promise<V> {
    const values = await this.getArray<K, V>(resource, key, params);
    if (values.length !== 1) {
      throw new SkipNonUniqueValueError(
        `Expected unique value for key ${JSON.stringify(key)} in resource '${resource}', found ${values.length}.`,
      );
    }
    return values[0]!;
  }

  async update<K extends Json, V extends Json>(
    collection: string,
    entries: Entry<K, V>[],
  ): Promise<void> {
    const snapshot = cloneStrictJson(entries) as Entry<Json, Json>[];
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const normalized = await this.#host.workFork.applyUpdate(
        collection,
        snapshot,
      );
      this.#ensureOpen();
      this.#recordWrites(collection, normalized);
    });
  }

  async updateAll(collections: {
    [name: string]: Entry<Json, Json>[];
  }): Promise<void> {
    const snapshot = cloneStrictJson(collections) as {
      [name: string]: Entry<Json, Json>[];
    };
    return this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      const normalized = await this.#host.workFork.applyUpdateAll(snapshot);
      this.#ensureOpen();
      for (const [col, entries] of Object.entries(normalized)) {
        this.#recordWrites(col, entries);
      }
    });
  }

  async commit(): Promise<void> {
    const run = this.#opMutex.runExclusive(async () => {
      this.#ensureOpen();
      this.#state = "committing";
      this.#clearTimer();
      const writesObj = Object.create(null) as Record<
        string,
        Entry<Json, Json>[]
      >;
      for (const [col, map] of this.#writes.entries()) {
        writesObj[col] = Array.from(map.values());
      }
      let committed = false;
      try {
        await this.#host.validateAndCommit(
          this.#host.startSeq,
          this.#host.baseFork,
          Array.from(this.#reads.values()),
          writesObj,
        );
        committed = true;
      } finally {
        this.#state = committed ? "committed" : "aborted";
        safeAbortFork(this.#host.baseFork);
        safeAbortFork(this.#host.workFork);
        this.#notifyClosed(this.#state);
      }
    });
    this.#commitDone = run.then(
      () => undefined,
      () => undefined,
    );
    return run;
  }

  abort(): Promise<void> {
    return this.#closeWithState("aborted");
  }

  #closeWithState(target: "aborted" | "expired"): Promise<void> {
    if (this.#state === "committing" && this.#commitDone !== null) {
      return this.#commitDone;
    }
    if (this.#state !== "open") {
      return Promise.resolve();
    }
    if (this.#pendingClose === null) {
      this.#pendingClose = target;
    }
    this.#clearTimer();
    const cancelReason = new SkipTransactionClosedError(
      `Transaction '${this.id}' ${target === "expired" ? "expired" : "was aborted"} while async calls were pending.`,
    );
    this.#host.baseFork.cancelPendingAsync?.(cancelReason);
    this.#host.workFork.cancelPendingAsync?.(cancelReason);
    return this.#opMutex.runExclusive(() => {
      if (this.#state !== "open") {
        return Promise.resolve();
      }
      const finalState = this.#pendingClose ?? target;
      this.#state = finalState;
      this.#clearTimer();
      safeAbortFork(this.#host.baseFork);
      safeAbortFork(this.#host.workFork);
      this.#notifyClosed(finalState);
      return Promise.resolve();
    });
  }

  #notifyClosed(finalState: TransactionState): void {
    try {
      this.#host.onClosed(this.id);
    } catch (_: unknown) {
      // Ignore host cleanup errors.
    }
    if (this.#onClose) {
      try {
        this.#onClose(this.id, finalState);
      } catch (_: unknown) {
        // Ignore user callback errors.
      }
    }
  }

  #recordWrites(collection: string, entries: Entry<Json, Json>[]): void {
    if (entries.length === 0) return;
    let colMap = this.#writes.get(collection);
    if (!colMap) {
      colMap = new Map();
      this.#writes.set(collection, colMap);
    }
    for (const entry of entries) {
      colMap.set(canonicalJsonStringify(entry[0]), entry);
    }
  }

  #ensureOpen(): void {
    const current = this.state;
    if (current !== "open") {
      throw new SkipTransactionClosedError(
        `Transaction '${this.id}' is already closed (${current}).`,
      );
    }
  }

  #clearTimer(): void {
    if (this.#ttlTimer !== null) {
      clearTimeout(this.#ttlTimer);
      this.#ttlTimer = null;
    }
  }
}

/**
 * Helper executing a transactional callback with automatic retries on
 * {@link SkipTransactionConflictError}.
 *
 * @param start - Factory creating a fresh {@link Transaction} per attempt.
 * @param fn - User callback receiving the transaction handle.
 * @param options - Retry and TTL options.
 * @returns The value returned by `fn` on the committed attempt.
 */
export async function executeWithRetry<T>(
  start: (options?: TransactionOptions) => Transaction | Promise<Transaction>,
  fn: (tx: Transaction) => Promise<T>,
  options: RunTransactionOptions = {},
): Promise<T> {
  const maxRetries = options.maxRetries ?? 5;
  const startOptions: TransactionOptions = {
    ttlMs: options.ttlMs,
    onClose: options.onClose,
  };
  for (let attempt = 0; ; attempt++) {
    const tx = await start(startOptions);
    try {
      const result = await fn(tx);
      if (tx.state === "open") {
        await tx.commit();
        return result;
      }
      if (tx.state === "committed") {
        return result;
      }
      if (tx.state === "expired" && attempt < maxRetries) {
        try {
          await tx.abort();
        } catch (_: unknown) {
          // Ignore cleanup errors.
        }
        continue;
      }
      throw new SkipTransactionClosedError(
        `Transaction '${tx.id}' ended in state '${tx.state}' without committing.`,
      );
    } catch (ex: unknown) {
      const expired =
        ex instanceof SkipTransactionClosedError && tx.state === "expired";
      try {
        await tx.abort();
      } catch (_: unknown) {
        // Ignore cleanup errors.
      }
      if (
        (ex instanceof SkipTransactionConflictError || expired) &&
        attempt < maxRetries
      ) {
        continue;
      }
      throw ex;
    }
  }
}
