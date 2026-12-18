import type { Json } from "../skiplang-json/index.js";
import {
  isTwoPhaseStore,
  type Entry,
  type InputDefinition,
  type InputStore,
  type NamedInputDefinitions,
  type PivotStore,
  type Store,
  type TwoPhaseStore,
} from "./api.js";
import { SkipPersistenceError } from "./errors.js";

const MAX_TIMEOUT_MS = 2_147_483_647;

/**
 * Deterministic JSON serialization with object keys recursively sorted in
 * standard UTF-16 code-unit order. Ensures equivalent JSON keys such as
 * `{ a: 1, b: 2 }` and `{ b: 2, a: 1 }` map to identical storage/lookup keys.
 *
 * @param value - JSON value to serialize canonically.
 * @returns Canonical JSON string representation.
 */
export function canonicalJsonStringify(value: Json | null): string {
  if (typeof value === "number" && !Number.isFinite(value)) {
    return Number.isNaN(value) ? "NaN" : value > 0 ? "Infinity" : "-Infinity";
  }
  if ((value as unknown) === undefined) {
    return "null";
  }
  if (value === null || typeof value !== "object") {
    return JSON.stringify(value);
  }
  if (Array.isArray(value)) {
    const parts: string[] = [];
    for (const item of value) {
      parts.push(
        (item as unknown) === undefined ? "null" : canonicalJsonStringify(item),
      );
    }
    return `[${parts.join(",")}]`;
  }
  const obj = value as Record<string, Json | null | undefined>;
  const keys = Object.keys(obj).sort();
  const parts: string[] = [];
  for (const key of keys) {
    const val = obj[key];
    if (val === undefined) continue;
    parts.push(`${JSON.stringify(key)}:${canonicalJsonStringify(val)}`);
  }
  return `{${parts.join(",")}}`;
}

/**
 * FIFO asynchronous mutex used to serialize persisted writes without blocking
 * concurrent reads or holding SKStore's global lock across `await`.
 */
export class AsyncMutex {
  #tail: Promise<void> = Promise.resolve();

  async runExclusive<T>(fn: () => Promise<T>): Promise<T> {
    const prev = this.#tail;
    let release!: () => void;
    this.#tail = new Promise<void>((resolve) => {
      release = resolve;
    });
    await prev;
    try {
      return await fn();
    } finally {
      release();
    }
  }
}

/**
 * Fair FIFO asynchronous read-write lock: allows multiple shared (non-persisted
 * concurrent fork) writes to proceed in parallel while serializing exclusive
 * operations (OCC transaction validation/commit, persisted 2PC writes, and
 * shutdown) strictly against both shared and exclusive callers.
 */
export class AsyncRWLock {
  #activeShared = 0;
  #activeExclusive = false;
  readonly #waiters: {
    readonly kind: "shared" | "exclusive";
    readonly grant: () => void;
  }[] = [];

  #dispatch(): void {
    while (this.#waiters.length > 0) {
      const next = this.#waiters[0]!;
      if (next.kind === "shared") {
        if (this.#activeExclusive) return;
        this.#waiters.shift();
        this.#activeShared++;
        next.grant();
      } else {
        if (this.#activeExclusive || this.#activeShared > 0) return;
        this.#waiters.shift();
        this.#activeExclusive = true;
        next.grant();
        return;
      }
    }
  }

  async runShared<T>(fn: () => Promise<T>): Promise<T> {
    if (!this.#activeExclusive && this.#waiters.length === 0) {
      this.#activeShared++;
    } else {
      await new Promise<void>((resolve) => {
        this.#waiters.push({ kind: "shared", grant: resolve });
      });
    }
    try {
      return await fn();
    } finally {
      this.#activeShared--;
      this.#dispatch();
    }
  }

  async runExclusive<T>(fn: () => Promise<T>): Promise<T> {
    if (
      !this.#activeExclusive &&
      this.#activeShared === 0 &&
      this.#waiters.length === 0
    ) {
      this.#activeExclusive = true;
    } else {
      await new Promise<void>((resolve) => {
        this.#waiters.push({ kind: "exclusive", grant: resolve });
      });
    }
    try {
      return await fn();
    } finally {
      this.#activeExclusive = false;
      this.#dispatch();
    }
  }
}

export interface ForkWriteOps {
  /**
   * Apply and validate the write inside a Skip fork.
   * May return CJSON-normalized entries per collection to be persisted instead
   * of the raw caller-supplied entries.
   */
  apply(): Promise<Record<string, Entry<Json, Json>[]> | undefined>;
  /** Commit the Skip fork into the main context (may replay async mappers during merge). */
  merge(): void | Promise<void>;
  /** Abort the Skip fork on pre-commit failure. */
  abort(): void;
}

export interface PersistenceOptions {
  /** Maximum retry attempts for idempotent secondary `commit(txId)` calls. Default: 3. */
  maxCommitRetries?: number;
  /** Base exponential backoff delay in ms between commit retries. Default: 50. */
  baseRetryDelayMs?: number;
  /** Interval in ms for background reconciliation of pending commits (0 disables timer). Default: 1000. */
  reconcileIntervalMs?: number;
}

interface PendingCommit {
  txId: string;
  pivotStatus: "committed" | "indeterminate";
  remainingStores: Set<TwoPhaseStore<Json, Json>>;
  merge: () => void | Promise<void>;
  abort: () => void;
  merged: boolean;
}

function sleep(ms: number): Promise<void> {
  if (ms <= 0) return Promise.resolve();
  return new Promise((resolve) => setTimeout(resolve, ms));
}

function safeAbort(abort: () => void): void {
  try {
    abort();
  } catch (_: unknown) {
    // Ignore cleanup failure so the original exception propagates.
  }
}

async function safeStoreAbort(
  store: TwoPhaseStore<Json, Json>,
  txId: string,
): Promise<void> {
  try {
    await store.abort(txId);
  } catch (_: unknown) {
    // Best-effort abort; startup recovery will also clean up unprepared/uncommitted txIds.
  }
}

async function safeMarkDone(pivot: PivotStore, txId: string): Promise<void> {
  try {
    await pivot.markDone(txId);
  } catch (_: unknown) {
    // Best-effort cleanup after durable commit and in-memory merge; startup
    // recovery will idempotently clean up any lingering pivot marker.
  }
}

/**
 * Coordinates JS-side persistence, 2PC with a RocksDB-style `PivotStore`,
 * startup recovery, and degraded-mode reconciliation without ever holding
 * `gGlobalLock()` across an `await`.
 */
export class PersistenceCoordinator {
  readonly #pivot?: PivotStore;
  readonly #stores = new Map<string, InputStore<Json, Json>>();
  readonly #writeMutex = new AsyncMutex();
  readonly #pendingCommits: PendingCommit[] = [];
  readonly #maxCommitRetries: number;
  readonly #baseRetryDelayMs: number;
  readonly #reconcileIntervalMs: number;
  #reconcileTimer: ReturnType<typeof setInterval> | null = null;
  #reconcilePromise: Promise<void> | null = null;
  #reconcileLock: (<T>(fn: () => Promise<T>) => Promise<T>) | null = null;
  #closed = false;

  constructor(
    service: {
      readonly inputs: NamedInputDefinitions;
      readonly pivotStore?: PivotStore;
    },
    options: PersistenceOptions = {},
  ) {
    this.#pivot = service.pivotStore;

    const maxCommitRetries = options.maxCommitRetries ?? 3;
    if (!Number.isInteger(maxCommitRetries) || maxCommitRetries < 0) {
      throw new SkipPersistenceError(
        `Invalid maxCommitRetries '${String(maxCommitRetries)}': must be a non-negative integer.`,
      );
    }
    const baseRetryDelayMs = options.baseRetryDelayMs ?? 50;
    if (
      !Number.isFinite(baseRetryDelayMs) ||
      baseRetryDelayMs < 0 ||
      baseRetryDelayMs > MAX_TIMEOUT_MS
    ) {
      throw new SkipPersistenceError(
        `Invalid baseRetryDelayMs '${String(baseRetryDelayMs)}': must be a finite non-negative number <= ${MAX_TIMEOUT_MS}.`,
      );
    }
    const reconcileIntervalMs = options.reconcileIntervalMs ?? 1000;
    if (
      !Number.isFinite(reconcileIntervalMs) ||
      reconcileIntervalMs < 0 ||
      reconcileIntervalMs > MAX_TIMEOUT_MS
    ) {
      throw new SkipPersistenceError(
        `Invalid reconcileIntervalMs '${String(reconcileIntervalMs)}': must be a finite non-negative number <= ${MAX_TIMEOUT_MS}.`,
      );
    }

    this.#maxCommitRetries = maxCommitRetries;
    this.#baseRetryDelayMs = baseRetryDelayMs;
    this.#reconcileIntervalMs = reconcileIntervalMs;

    let pivotCollections = 0;
    let twoPhaseCollections = 0;
    const seenTwoPhaseStores = new Set<TwoPhaseStore<Json, Json>>();
    const rawInputs: unknown = service.inputs;
    if (
      typeof rawInputs === "object" &&
      rawInputs !== null &&
      !Array.isArray(rawInputs)
    ) {
      for (const [name, rawDef] of Object.entries(
        rawInputs as NamedInputDefinitions,
      )) {
        const store = (rawDef as InputDefinition<Json, Json> | undefined)
          ?.store;
        if (store === undefined) continue;
        this.#stores.set(name, store);
        if (store === "pivot") {
          pivotCollections++;
        } else {
          const candidate = store as Partial<TwoPhaseStore<Json, Json>>;
          const hasPrepare = typeof candidate.prepare === "function";
          const hasCommit = typeof candidate.commit === "function";
          const hasAbort = typeof candidate.abort === "function";
          const hasListPrepared = typeof candidate.listPrepared === "function";
          if (hasPrepare || hasCommit || hasAbort || hasListPrepared) {
            if (!(hasPrepare && hasCommit && hasAbort && hasListPrepared)) {
              throw new SkipPersistenceError(
                `Partial TwoPhaseStore implementation for collection '${name}': prepare(), commit(), abort(), and listPrepared() must all be defined.`,
              );
            }
            const tpStore = store as TwoPhaseStore<Json, Json>;
            if (seenTwoPhaseStores.has(tpStore)) {
              throw new SkipPersistenceError(
                `TwoPhaseStore instance cannot be shared across multiple collections (duplicate on '${name}').`,
              );
            }
            seenTwoPhaseStores.add(tpStore);
            twoPhaseCollections++;
          }
        }
      }
    }

    if (pivotCollections > 0) {
      if (!this.#pivot) {
        throw new SkipPersistenceError(
          'Input collections configured with store "pivot" require `SkipService.pivotStore`.',
        );
      }
      if (typeof this.#pivot.load !== "function") {
        throw new SkipPersistenceError(
          'Input collections configured with store "pivot" require `PivotStore.load()` to be implemented.',
        );
      }
    }
    if (twoPhaseCollections > 1 && !this.#pivot) {
      throw new SkipPersistenceError(
        "Multiple TwoPhaseStore collections require `SkipService.pivotStore` as the durable commit coordinator.",
      );
    }
  }

  hasPersistedStores(): boolean {
    return this.#stores.size > 0;
  }

  isPersisted(collection: string): boolean {
    return this.#stores.has(collection);
  }

  hasPendingCommits(): boolean {
    return this.#pendingCommits.length > 0;
  }

  /**
   * Startup recovery protocol (runs during `initService`, before `loadAll()`):
   * - Inspects `pivot.pendingCommits()` and every secondary store's `listPrepared()`.
   * - Commits prepared transactions recorded as committed on the pivot; aborts all others.
   * - Marks reconciled pivot transactions as done.
   */
  async recover(): Promise<void> {
    if (!this.hasPersistedStores()) return;

    const pendingSet = new Set<string>(
      this.#pivot ? await this.#pivot.pendingCommits() : [],
    );

    const uniqueTwoPhaseStores = new Set<TwoPhaseStore<Json, Json>>();
    for (const store of this.#stores.values()) {
      if (store !== "pivot" && isTwoPhaseStore(store)) {
        uniqueTwoPhaseStores.add(store);
      }
    }

    // Reconcile prepared txIds on every secondary store.
    for (const store of uniqueTwoPhaseStores) {
      if (typeof store.listPrepared !== "function") {
        throw new SkipPersistenceError(
          "TwoPhaseStore must implement listPrepared() for crash-safe 2PC recovery.",
        );
      }
      const preparedTxIds = await store.listPrepared();
      for (const txId of preparedTxIds) {
        const committed = this.#pivot
          ? await this.#pivot.isCommitted(txId)
          : false;
        if (committed) {
          await this.#commitWithRetry(store, txId);
        } else {
          await store.abort(txId);
        }
      }
    }

    // Any remaining pending commits on the pivot have now been committed on all
    // secondary stores; mark them done.
    if (this.#pivot) {
      for (const txId of pendingSet) {
        await this.#pivot.markDone(txId);
      }
    }
  }

  /**
   * Load persisted initial data for all persisted input collections.
   *
   * @returns A map from persisted collection name to its loaded entries.
   */
  async loadAll(): Promise<Map<string, Entry<Json, Json>[]>> {
    const result = new Map<string, Entry<Json, Json>[]>();
    for (const [name, store] of this.#stores.entries()) {
      if (store === "pivot") {
        if (!this.#pivot?.load) {
          throw new SkipPersistenceError(
            `Cannot load pivot collection '${name}': PivotStore.load() is not implemented.`,
          );
        }
        result.set(name, await this.#pivot.load(name));
      } else {
        result.set(name, await store.load());
      }
    }
    return result;
  }

  /**
   * Execute a write touching one or more persisted collections using the
   * appropriate durability protocol (single-store, pivot-only, or 2PC).
   *
   * @param collections - Map of collection names to entries being written.
   * @param forkOps - Callbacks driving the in-memory Skip fork lifecycle.
   * @returns A promise that resolves once the write has durably committed.
   */
  async executeWrite(
    collections: Record<string, Entry<Json, Json>[]>,
    forkOps: ForkWriteOps,
  ): Promise<void> {
    return this.#writeMutex.runExclusive(async () => {
      if (this.#closed) {
        throw new SkipPersistenceError("PersistenceCoordinator is closed.");
      }
      if (this.#pendingCommits.length > 0) {
        throw new SkipPersistenceError(
          `Persisted writes are blocked while ${this.#pendingCommits.length} committed transaction(s) await secondary store reconciliation.`,
        );
      }

      // Validate participant configuration before opening the Skip fork.
      let simpleCount = 0;
      let totalParticipants = 0;
      let hasLocalCollection = false;
      for (const name of Object.keys(collections)) {
        const store = this.#stores.get(name);
        if (store === undefined) continue;
        if (store === "pivot") {
          if (!hasLocalCollection) {
            hasLocalCollection = true;
            totalParticipants++;
          }
        } else if (isTwoPhaseStore(store)) {
          totalParticipants++;
        } else {
          simpleCount++;
          totalParticipants++;
        }
      }

      if (simpleCount > 0 && totalParticipants > 1) {
        throw new SkipPersistenceError(
          "Cannot atomically update multiple persisted collections when a non-2PC Store is involved.",
        );
      }

      // Step 1: Validate in Skip fork and obtain CJSON-normalized entries.
      const effectiveCollections =
        (await this.#applyInFork(forkOps)) ?? collections;

      const localWrites = Object.create(null) as Record<
        string,
        Entry<Json, Json>[]
      >;
      let hasLocalWrites = false;
      const twoPhaseWrites: {
        store: TwoPhaseStore<Json, Json>;
        entries: Entry<Json, Json>[];
      }[] = [];
      const simpleWrites: {
        store: Store<Json, Json>;
        entries: Entry<Json, Json>[];
      }[] = [];

      for (const [name, entries] of Object.entries(effectiveCollections)) {
        const store = this.#stores.get(name);
        if (store === undefined) continue;
        if (store === "pivot") {
          localWrites[name] = entries;
          hasLocalWrites = true;
        } else if (isTwoPhaseStore(store)) {
          twoPhaseWrites.push({ store, entries });
        } else {
          simpleWrites.push({ store, entries });
        }
      }

      // Case 0: No persisted collections touched after apply().
      if (
        simpleWrites.length === 0 &&
        twoPhaseWrites.length === 0 &&
        !hasLocalWrites
      ) {
        await forkOps.merge();
        return;
      }

      // Case 1: Single simple (non-2PC) Store.
      if (simpleWrites.length === 1) {
        const { store, entries } = simpleWrites[0]!;
        try {
          await store.save(entries);
        } catch (ex: unknown) {
          safeAbort(() => forkOps.abort());
          throw ex;
        }
        await forkOps.merge();
        return;
      }

      // Case 2: Pivot-only write (no secondary TwoPhaseStores).
      if (twoPhaseWrites.length === 0 && hasLocalWrites) {
        const pivot = this.#pivot!;
        const txId = crypto.randomUUID();
        try {
          await pivot.recordCommit(txId, localWrites);
        } catch (ex: unknown) {
          let verified: boolean | null;
          try {
            verified = await pivot.isCommitted(txId);
          } catch (_: unknown) {
            verified = null;
          }
          if (verified === false) {
            safeAbort(() => forkOps.abort());
            throw ex;
          }
          if (verified === null) {
            this.#pendingCommits.push({
              txId,
              pivotStatus: "indeterminate",
              remainingStores: new Set(),
              merge: () => forkOps.merge(),
              abort: () => forkOps.abort(),
              merged: false,
            });
            this.#startReconcileTimer();
            const detail = ex instanceof Error ? ex.message : String(ex);
            throw new SkipPersistenceError(
              `Pivot commit outcome for transaction '${txId}' is indeterminate: ${detail}`,
            );
          }
        }
        await forkOps.merge();
        await safeMarkDone(pivot, txId);
        return;
      }

      // Case 3: 2PC write across one or more TwoPhaseStores (and optional PivotStore).
      await this.#executeTwoPhaseWrite(
        twoPhaseWrites,
        hasLocalWrites ? localWrites : undefined,
        forkOps,
      );
    });
  }

  setReconcileLock(lock: <T>(fn: () => Promise<T>) => Promise<T>): void {
    this.#reconcileLock = lock;
  }

  /**
   * Attempt to finish any secondary commits (or indeterminate pivot outcomes)
   * that previously failed. Once resolved, merges (or aborts) the Skip fork,
   * marks the transaction done on the pivot (best-effort), and unblocks
   * subsequent persisted writes.
   *
   * @returns A promise that resolves once all pending commits are reconciled.
   */
  drainPendingCommits(): Promise<void> {
    if (this.#closed) {
      return Promise.resolve();
    }
    if (this.#reconcilePromise !== null) {
      return this.#reconcilePromise;
    }
    if (this.#pendingCommits.length === 0) {
      return Promise.resolve();
    }
    const runLocked = <T>(fn: () => Promise<T>): Promise<T> =>
      this.#reconcileLock ? this.#reconcileLock(fn) : fn();
    const run = (async () => {
      while (this.#pendingCommits.length > 0) {
        const pending = this.#pendingCommits[0]!;
        if (pending.pivotStatus === "indeterminate") {
          const committed = await this.#pivot!.isCommitted(pending.txId);
          if (!committed) {
            for (const store of Array.from(pending.remainingStores)) {
              await store.abort(pending.txId);
              pending.remainingStores.delete(store);
            }
            await runLocked(() => {
              safeAbort(pending.abort);
              this.#pendingCommits.shift();
              return Promise.resolve();
            });
            continue;
          }
          pending.pivotStatus = "committed";
        }
        for (const store of Array.from(pending.remainingStores)) {
          await store.commit(pending.txId);
          pending.remainingStores.delete(store);
        }
        await runLocked(async () => {
          if (!pending.merged) {
            await pending.merge();
            pending.merged = true;
          }
          this.#pendingCommits.shift();
        });
        if (this.#pivot) {
          await safeMarkDone(this.#pivot, pending.txId);
        }
      }
      this.#stopReconcileTimer();
    })();
    this.#reconcilePromise = run.finally(() => {
      this.#reconcilePromise = null;
    });
    return this.#reconcilePromise;
  }

  async close(): Promise<void> {
    this.#closed = true;
    this.#stopReconcileTimer();
    if (this.#reconcilePromise !== null) {
      try {
        await this.#reconcilePromise;
      } catch (_: unknown) {
        // Ignore reconciliation error during shutdown.
      }
    }
    await this.#writeMutex.runExclusive(() => {
      for (const pending of this.#pendingCommits) {
        if (!pending.merged) {
          safeAbort(() => pending.abort());
        }
      }
      this.#pendingCommits.length = 0;
      return Promise.resolve();
    });
  }

  async #applyInFork(
    forkOps: ForkWriteOps,
  ): Promise<Record<string, Entry<Json, Json>[]> | undefined> {
    try {
      return await forkOps.apply();
    } catch (ex: unknown) {
      safeAbort(() => forkOps.abort());
      throw ex;
    }
  }

  async #executeTwoPhaseWrite(
    twoPhaseWrites: {
      store: TwoPhaseStore<Json, Json>;
      entries: Entry<Json, Json>[];
    }[],
    localWrites: Record<string, Entry<Json, Json>[]> | undefined,
    forkOps: ForkWriteOps,
  ): Promise<void> {
    const txId = crypto.randomUUID();

    // Phase 1 — prepare on all secondary stores (fork already applied).
    // Track every store whose prepare() was invoked so an ambiguous error after
    // remote persistence still receives a best-effort abort().
    const attemptedStores: TwoPhaseStore<Json, Json>[] = [];
    try {
      for (const { store, entries } of twoPhaseWrites) {
        attemptedStores.push(store);
        await store.prepare(txId, entries);
      }
    } catch (ex: unknown) {
      await Promise.all(attemptedStores.map((s) => safeStoreAbort(s, txId)));
      safeAbort(() => forkOps.abort());
      throw ex;
    }

    // Step 3: Pivot commit (point of no return).
    if (this.#pivot) {
      try {
        await this.#pivot.recordCommit(txId, localWrites);
      } catch (ex: unknown) {
        // Verify commit outcome before ever aborting prepared participants: an
        // ambiguous network/timeout error may have succeeded on the pivot.
        let verified: boolean | null;
        try {
          verified = await this.#pivot.isCommitted(txId);
        } catch (_: unknown) {
          verified = null;
        }
        if (verified === false) {
          await Promise.all(
            attemptedStores.map((s) => safeStoreAbort(s, txId)),
          );
          safeAbort(() => forkOps.abort());
          throw ex;
        }
        if (verified === null) {
          this.#pendingCommits.push({
            txId,
            pivotStatus: "indeterminate",
            remainingStores: new Set(twoPhaseWrites.map((w) => w.store)),
            merge: () => forkOps.merge(),
            abort: () => forkOps.abort(),
            merged: false,
          });
          this.#startReconcileTimer();
          const detail = ex instanceof Error ? ex.message : String(ex);
          throw new SkipPersistenceError(
            `Pivot commit outcome for transaction '${txId}' is indeterminate; participants left prepared for reconciliation: ${detail}`,
          );
        }
        // verified === true: pivot committed durably; continue to Phase 2.
      }
    }

    // Step 4: Phase 2 — idempotent commit on secondary stores (with retries).
    const remainingStores = new Set<TwoPhaseStore<Json, Json>>();
    let lastError: unknown = null;
    for (const { store } of twoPhaseWrites) {
      try {
        await this.#commitWithRetry(store, txId);
      } catch (ex: unknown) {
        remainingStores.add(store);
        lastError = ex;
      }
    }

    if (remainingStores.size === 0) {
      await forkOps.merge();
      if (this.#pivot) {
        await safeMarkDone(this.#pivot, txId);
      }
      return;
    }

    // Pivot already committed (or single 2PC store failed commit): never abort
    // the fork or rollback the pivot. Enter degraded write-blocked mode until
    // secondary commit succeeds via reconciliation or startup recovery.
    this.#pendingCommits.push({
      txId,
      pivotStatus: "committed",
      remainingStores,
      merge: () => forkOps.merge(),
      abort: () => forkOps.abort(),
      merged: false,
    });
    this.#startReconcileTimer();

    const detail =
      lastError instanceof Error ? lastError.message : String(lastError);
    throw new SkipPersistenceError(
      `Transaction '${txId}' committed on pivot but failed to commit on ${remainingStores.size} secondary store(s): ${detail}`,
    );
  }

  async #commitWithRetry(
    store: TwoPhaseStore<Json, Json>,
    txId: string,
  ): Promise<void> {
    for (let attempt = 0; ; attempt++) {
      try {
        await store.commit(txId);
        return;
      } catch (ex: unknown) {
        if (attempt >= this.#maxCommitRetries) {
          throw ex;
        }
        const delay = this.#baseRetryDelayMs * Math.pow(2, attempt);
        await sleep(delay);
      }
    }
  }

  #startReconcileTimer(): void {
    if (
      this.#closed ||
      this.#reconcileTimer !== null ||
      this.#reconcileIntervalMs <= 0
    ) {
      return;
    }
    this.#reconcileTimer = setInterval(() => {
      void this.drainPendingCommits().catch(() => {
        // Retry on next interval.
      });
    }, this.#reconcileIntervalMs);
    if (
      typeof this.#reconcileTimer === "object" &&
      "unref" in this.#reconcileTimer &&
      typeof this.#reconcileTimer.unref === "function"
    ) {
      this.#reconcileTimer.unref();
    }
  }

  #stopReconcileTimer(): void {
    if (this.#reconcileTimer !== null) {
      clearInterval(this.#reconcileTimer);
      this.#reconcileTimer = null;
    }
  }
}
