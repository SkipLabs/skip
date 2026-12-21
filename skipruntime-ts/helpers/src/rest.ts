import type {
  Json,
  Entry,
  RunTransactionOptions,
  Transaction,
  TransactionOptions,
  TransactionState,
} from "@skipruntime/core";
import {
  SkipNonUniqueValueError,
  SkipFetchError,
  SkipTransactionClosedError,
  SkipTransactionConflictError,
  SkipUnknownCollectionError,
  executeWithRetry,
} from "@skipruntime/core";

/**
 * An entry point of a Skip reactive service.
 *
 * URLs for the service's control and streaming APIs can be constructed from an `Entrypoint`.
 */
export type Entrypoint = {
  /**
   * Hostname of the service.
   */
  host: string;

  /**
   * Port to use for the service's streaming interface.
   */
  streaming_port: number;

  /**
   * Port to use for the service's control interface.
   */
  control_port: number;

  /**
   * Flag that when set indicates that https should be used instead of http.
   */
  secured?: boolean;
};

function toHttp(entrypoint: Entrypoint) {
  if (entrypoint.secured)
    return `https://${entrypoint.host}:${entrypoint.control_port}`;
  return `http://${entrypoint.host}:${entrypoint.control_port}`;
}

// Generous enough not to give up on a slow (e.g. heavily loaded) service,
// while still bounding how long requests can hang.
const DEFAULT_TIMEOUT_MS = 10_000;

/**
 * Perform an HTTP fetch where input and output data is `Json`.
 *
 * @typeParam V - Type response is *assumed* to have.
 * @param url - URL from which to fetch.
 * @param method - HTTP method of request.
 * @param options - Optional parameters.
 * @param options.headers - Additional headers to add to request.
 * @param options.body - Data to convert to JSON and send in request body.
 * @param options.timeout - Timeout for request, in milliseconds. Defaults to 10000ms.
 * @returns Response parsed as JSON, and headers.
 */
export async function fetchJSON<V extends Json>(
  url: string,
  method: "POST" | "GET" | "PUT" | "PATCH" | "HEAD" | "DELETE" = "GET",
  options: {
    headers?: { [header: string]: string };
    body?: Json;
    timeout?: number;
  } = {
    headers: {},
    timeout: DEFAULT_TIMEOUT_MS,
  },
): Promise<[V | null, Headers]> {
  const body =
    options.body !== undefined ? JSON.stringify(options.body) : undefined;
  const response = await fetch(url, {
    method,
    body,
    headers: {
      "Content-Type": "application/json",
      Accept: "application/json",
      ...options.headers,
    },
    signal: AbortSignal.timeout(options.timeout ?? DEFAULT_TIMEOUT_MS),
  });
  if (!response.ok) {
    throw new SkipFetchError(`${response.status}: ${response.statusText}`);
  }
  const responseText = await response.text();
  const responseJSON =
    responseText.length > 0 && responseText != response.statusText
      ? JSON.parse(responseText)
      : null;
  return [responseJSON, response.headers];
}

/**
 * Wrapper providing a method-call interface to the Skip service HTTP APIs.
 *
 * Skip services, as started by `runService`, support an HTTP interface for reading from resources and writing to input collections.
 * `SkipServiceBroker` provides a method-call interface to the backing HTTP interface.
 *
 * @remarks
 * Because the broker talks to a remote service over HTTP, the `K` and `V` type
 * parameters on its read/write methods are caller-asserted and not validated at
 * runtime against the remote service's schema.
 */
export class SkipServiceBroker {
  private readonly entrypoint: string;

  /**
   * Construct a broker for a Skip service at the given entry point.
   *
   * @param entrypoint - Entry point of backing service.
   * @param timeout - Timeout for request, in milliseconds. Defaults to 10000ms.
   * @returns Method-call broker to service.
   */
  constructor(
    entrypoint: Entrypoint = {
      host: "localhost",
      streaming_port: 8080,
      control_port: 8081,
    },
    private timeout?: number,
  ) {
    this.entrypoint = toHttp(entrypoint);
  }

  /**
   * Read the entire contents of a resource.
   *
   * @typeParam K - Type of keys.
   * @typeParam V - Type of values.
   * @param resource - Name of resource, must be a key of the `resources` field of the `SkipService` running at `entrypoint`.
   * @param params - Resource instance parameters.
   * @returns All entries in resource.
   */
  async getAll<K extends Json, V extends Json>(
    resource: string,
    params: Json,
  ): Promise<Entry<K, V>[]> {
    const [data, _headers] = await fetchJSON<Entry<K, V>[]>(
      `${this.entrypoint}/v1/snapshot/${resource}`,
      "POST",
      { body: params, timeout: this.timeout },
    );
    return data ?? [];
  }

  /**
   * Read the values a resource associates with a single key.
   *
   * @typeParam K - Type of keys.
   * @typeParam V - Type of values.
   * @param resource - Name of resource, must be a key of the `resources` field of the `SkipService` running at `entrypoint`.
   * @param params - Resource instance parameters.
   * @param key - Key to read.
   * @returns The values associated to the key.
   */
  async getArray<K extends Json, V extends Json>(
    resource: string,
    params: Json,
    key: K,
  ): Promise<V[]> {
    const [data, _headers] = await fetchJSON<V[]>(
      `${this.entrypoint}/v1/snapshot/${resource}/lookup`,
      "POST",
      { body: { key, params }, timeout: this.timeout },
    );
    return data ?? [];
  }

  /**
   * Read the single value a resource associates with a key.
   *
   * @typeParam K - Type of keys.
   * @typeParam V - Type of values.
   * @param resource - Name of resource, must be a key of the `resources` field of the `SkipService` running at `entrypoint`.
   * @param params - Resource instance parameters.
   * @param key - Key to read.
   * @returns The value associated to the key.
   * @throws {SkipNonUniqueValueError} when the key is associated to either zero or multiple values.
   */
  async getUnique<K extends Json, V extends Json>(
    resource: string,
    params: Json,
    key: K,
  ): Promise<V> {
    return this.getArray<K, V>(resource, params, key).then((values) => {
      if (values.length === 0)
        throw new SkipNonUniqueValueError(
          `Key ${JSON.stringify(key)} not found in resource '${resource}'.`,
        );
      if (values.length > 1)
        throw new SkipNonUniqueValueError(
          `Key ${JSON.stringify(key)} has ${values.length} values in resource '${resource}', expected 1.`,
        );
      if (values[0] === undefined)
        throw new SkipNonUniqueValueError(
          `Key ${JSON.stringify(key)} has an undefined value in resource '${resource}'.`,
        );
      return values[0];
    });
  }

  /**
   * Write multiple entries to a collection.
   *
   * @typeParam K - Type of keys.
   * @typeParam V - Type of values.
   * @param collection - Name of the input collection to update, must be a key of the `inputs` field (`InputDefs`) of the `SkipService` running at `entrypoint`.
   * @param entries - Entries to write.
   * @returns {void}
   */
  async update<K extends Json, V extends Json>(
    collection: string,
    entries: Entry<K, V>[],
  ): Promise<void> {
    await fetchJSON(`${this.entrypoint}/v1/inputs/${collection}`, "PATCH", {
      body: entries,
      timeout: this.timeout,
    });
  }

  /**
   * Write multiple entries to several collections atomically.
   *
   * The whole batch is applied in a single update: subscribers observe one
   * notification instead of one per collection, and no intermediate state in
   * which only part of the collections has been written. If any collection
   * cannot be written, none of them are.
   *
   * @param inputs - Entries to write, keyed by the name of the input collection to update; each name must be a key of the `Inputs` type parameter of the `SkipService` running at `entrypoint`.
   * @returns {void}
   */
  async updateAll(inputs: {
    [name: string]: Entry<Json, Json>[];
  }): Promise<void> {
    await fetchJSON(`${this.entrypoint}/v1/inputs`, "PATCH", {
      body: inputs,
      timeout: this.timeout,
    });
  }

  /**
   * Remove all values associated with a key in a collection.
   *
   * @typeParam K - Type of keys.
   * @param collection - Name of the input collection to update, must be a key of the `inputs` field (`InputDefs`) of the `SkipService` running at `entrypoint`.
   * @param key - Key of entry to delete.
   * @returns {void}
   */
  async deleteKey<K extends Json>(collection: string, key: K): Promise<void> {
    return await this.update(collection, [[key, []]]);
  }

  /**
   * Create a resource instance UUID.
   *
   * @typeParam K - Type of keys.
   * @typeParam V - Type of values.
   * @param resource - Name of resource, must be a key of the `resources` field of the `SkipService` running at `entrypoint`.
   * @param params - Resource instance parameters.
   * @returns UUID that can be used to subscribe to updates to resource instance.
   */
  async getStreamUUID(resource: string, params: Json = {}): Promise<string> {
    const url = `${this.entrypoint}/v1/streams/${resource}`;
    const response = await fetch(url, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(params),
      signal: AbortSignal.timeout(this.timeout ?? DEFAULT_TIMEOUT_MS),
    });
    if (!response.ok) {
      throw new SkipFetchError(
        `Unable to connect to ${url}: ${response.status} - ${response.statusText}`,
      );
    }
    return await response.text();
  }

  /**
   * Close a resource instance and queue it for garbage collection.
   *
   * @remarks
   * Resource instances are automatically reclaimed by the runtime's garbage
   * collector. When a subscription ends (e.g. an SSE client disconnects) or
   * this method is called, the instance is tombstoned and destroyed once its
   * TTL expires (default: 30 seconds, configurable via `SkipService.gcConfig`)
   * and a subsequent runtime activity triggers a sweep. Sweeps are triggered
   * by `subscribe`, `instantiateResource`, `unsubscribe`, and
   * `closeResourceInstance` — not by input updates — so a fully idle service
   * does not sweep until the next such activity.
   *
   * This method accelerates cleanup for exceptional cases (e.g. immediate
   * teardown on server shutdown); it does not guarantee synchronous
   * destruction. For the normal SSE disconnect path, no manual cleanup is
   * needed — `unsubscribe` already queues the instance for GC.
   *
   * @param uuid - Resource instance UUID, as returned by {@link getStreamUUID}.
   * @returns {void}
   */
  async deleteUUID(uuid: string): Promise<void> {
    await fetchJSON(`${this.entrypoint}/v1/streams/${uuid}`, "DELETE", {
      timeout: this.timeout,
    });
  }

  /**
   * Start an optimistic concurrency control (OCC) transaction on the remote service.
   *
   * @param options - Optional transaction options (e.g. `ttlMs`).
   * @returns A {@link Transaction} handle backed by the remote HTTP control API.
   */
  async startTransaction(options?: TransactionOptions): Promise<Transaction> {
    const [res] = await fetchJSON<{ id: string }>(
      `${this.entrypoint}/v1/transactions`,
      "POST",
      {
        body: options?.ttlMs !== undefined ? { ttlMs: options.ttlMs } : {},
        timeout: this.timeout,
      },
    );
    if (!res || typeof res.id !== "string") {
      throw new SkipFetchError("Invalid response from POST /v1/transactions");
    }
    return new BrokerTransaction(
      this.entrypoint,
      res.id,
      this.timeout,
      options?.onClose,
    );
  }

  /**
   * Execute `fn` inside a remote OCC transaction, automatically committing and
   * retrying on {@link SkipTransactionConflictError} (HTTP 409).
   *
   * @param fn - Transactional callback receiving the {@link Transaction} handle.
   * @param options - Retry and TTL options.
   * @returns The value returned by `fn` on the committed attempt.
   */
  runTransaction<T>(
    fn: (tx: Transaction) => Promise<T>,
    options?: RunTransactionOptions,
  ): Promise<T> {
    return executeWithRetry((opts) => this.startTransaction(opts), fn, options);
  }
}

function mapBrokerTxError(
  ex: unknown,
  txId: string,
  options: {
    onClosed?: () => void;
    onConflict?: () => void;
    map404AsUnknownCollection?: boolean;
  } = {},
): never {
  if (ex instanceof SkipFetchError) {
    if (ex.message.startsWith("409:")) {
      options.onConflict?.();
      throw new SkipTransactionConflictError(
        `Transaction '${txId}' conflicted on commit.`,
      );
    }
    if (ex.message.startsWith("410:")) {
      options.onClosed?.();
      throw new SkipTransactionClosedError(
        `Transaction '${txId}' is closed or expired.`,
      );
    }
    if (
      options.map404AsUnknownCollection !== false &&
      ex.message.startsWith("404:")
    ) {
      throw new SkipUnknownCollectionError(
        `Unknown collection or resource for transaction '${txId}'.`,
      );
    }
  }
  throw ex;
}

class BrokerTransaction implements Transaction {
  #state: TransactionState = "open";
  #commitIndeterminate = false;
  #notifiedClosed = false;

  constructor(
    private readonly entrypoint: string,
    readonly id: string,
    private readonly timeout?: number,
    private readonly onClose?: (
      txId: string,
      finalState: TransactionState,
    ) => void,
  ) {}

  get state(): TransactionState {
    return this.#state;
  }

  #transitionClosed(finalState: "committed" | "aborted" | "expired"): void {
    this.#state = finalState;
    if (!this.#notifiedClosed && this.onClose) {
      this.#notifiedClosed = true;
      try {
        this.onClose(this.id, finalState);
      } catch (_: unknown) {
        // Ignore user callback errors.
      }
    }
  }

  #ensureOpen(): void {
    if (this.#state !== "open") {
      throw new SkipTransactionClosedError(
        `Transaction '${this.id}' is already closed (${this.#state}).`,
      );
    }
    if (this.#commitIndeterminate) {
      throw new SkipTransactionClosedError(
        `Transaction '${this.id}' has an indeterminate commit outcome; retry commit() or call abort().`,
      );
    }
  }

  #markExpiredIfOpen(): void {
    if (this.#state === "open") {
      this.#transitionClosed("expired");
    }
  }

  async getAll<K extends Json, V extends Json>(
    resource: string,
    params: Json = {},
  ): Promise<Entry<K, V>[]> {
    this.#ensureOpen();
    try {
      const [res] = await fetchJSON<Entry<K, V>[]>(
        `${this.entrypoint}/v1/transactions/${encodeURIComponent(this.id)}/snapshot/${encodeURIComponent(resource)}`,
        "POST",
        { body: params, timeout: this.timeout },
      );
      return res ?? [];
    } catch (ex: unknown) {
      mapBrokerTxError(ex, this.id, {
        onClosed: () => this.#markExpiredIfOpen(),
      });
    }
  }

  async getArray<K extends Json, V extends Json>(
    resource: string,
    key: K,
    params: Json = {},
  ): Promise<V[]> {
    this.#ensureOpen();
    try {
      const [res] = await fetchJSON<V[]>(
        `${this.entrypoint}/v1/transactions/${encodeURIComponent(this.id)}/snapshot/${encodeURIComponent(resource)}/lookup`,
        "POST",
        { body: { key, params }, timeout: this.timeout },
      );
      return res ?? [];
    } catch (ex: unknown) {
      mapBrokerTxError(ex, this.id, {
        onClosed: () => this.#markExpiredIfOpen(),
      });
    }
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
    this.#ensureOpen();
    try {
      await fetchJSON(
        `${this.entrypoint}/v1/transactions/${encodeURIComponent(this.id)}/inputs/${encodeURIComponent(collection)}`,
        "PATCH",
        { body: entries, timeout: this.timeout },
      );
    } catch (ex: unknown) {
      mapBrokerTxError(ex, this.id, {
        onClosed: () => this.#markExpiredIfOpen(),
      });
    }
  }

  async updateAll(collections: {
    [name: string]: Entry<Json, Json>[];
  }): Promise<void> {
    this.#ensureOpen();
    try {
      await fetchJSON(
        `${this.entrypoint}/v1/transactions/${encodeURIComponent(this.id)}/inputs`,
        "PATCH",
        { body: collections, timeout: this.timeout },
      );
    } catch (ex: unknown) {
      mapBrokerTxError(ex, this.id, {
        onClosed: () => this.#markExpiredIfOpen(),
      });
    }
  }

  async commit(): Promise<void> {
    if (this.#state !== "open") {
      throw new SkipTransactionClosedError(
        `Transaction '${this.id}' is already closed (${this.#state}).`,
      );
    }
    this.#state = "committing";
    try {
      await fetchJSON(
        `${this.entrypoint}/v1/transactions/${encodeURIComponent(this.id)}/commit`,
        "POST",
        { timeout: this.timeout },
      );
      this.#commitIndeterminate = false;
      this.#state = "committed";
      this.#transitionClosed("committed");
    } catch (ex: unknown) {
      try {
        mapBrokerTxError(ex, this.id, {
          map404AsUnknownCollection: false,
          onConflict: () => {
            this.#commitIndeterminate = false;
            this.#state = "aborted";
            this.#transitionClosed("aborted");
          },
          onClosed: () => {
            this.#commitIndeterminate = false;
            this.#state = "expired";
            this.#transitionClosed("expired");
          },
        });
      } finally {
        // On indeterminate network/timeout/5xx failure, keep the transaction
        // retryable for commit() / abort() while blocking reads/writes.
        if (this.#state === "committing") {
          this.#commitIndeterminate = true;
          this.#state = "open";
        }
      }
    }
  }

  async abort(): Promise<void> {
    if (this.#state !== "open") return;
    this.#transitionClosed("aborted");
    try {
      await fetchJSON(
        `${this.entrypoint}/v1/transactions/${encodeURIComponent(this.id)}`,
        "DELETE",
        { timeout: this.timeout },
      );
    } catch (_: unknown) {
      // Idempotent abort: ignore if already closed/expired on server.
    }
  }
}
