/**
 * This package provides functionality to take a reactive service definition and spawn the http servers to expose it through HTTP/SSE.
 *
 * @packageDocumentation
 */

import type {
  AllInputDefs,
  AllSharedCollections,
  SkipService,
} from "@skipruntime/core";
import {
  registerControlServiceRoutes,
  registerStreamingServiceRoutes,
} from "./rest.js";
import type { Request, Response, NextFunction } from "express";
import express from "express";

/**
 * A running Skip server.
 */
export type SkipServer = {
  /**
   * Stop accepting new connections, close existing connections, and halt a running service.
   */
  close: () => Promise<void>;
};

/**
 * Initialize and start a reactive Skip service.
 *
 * Calling `runService` will start a reactive service based on the `service` specification and `options`.
 * The service offers two interfaces over HTTP: a control API on `options.control_port`, and a streaming API on `options.streaming_port`.
 *
 * The service exposes resources and input collections specified by `service: SkipService`.
 * Resources can be read and input collections can be written.
 * Each input _collection_ has a _name_, and associates _keys_ to _values_.
 * Each resource has a _name_ and identifies a collection that associates _keys_ to _values_.
 *
 * The control API responds to the following HTTP requests:
 *
 * - `POST /v1/snapshot/:resource`:
 *   Synchronous read of an entire resource.
 *
 *  The body of the request must be a JSON-encoded value, which is passed as parameters to the resource constructor.
 *  Responds with the current contents of the named `resource` with the given parameters, instantiating the resource if needed.
 *  Data is returned as a JSON-encoded array of key/value entries, with each entry a tuple of the form `[key, [value1, value2, ...]]`.
 *
 * - `POST /v1/snapshot/:resource/lookup`:
 *   Synchronous read of a specific key in a resource.
 *
 *  The body of the request must be a JSON-encoded object with a `key` field and a `params` field.
 *  Responds with the values associated to `key` in the named `resource` with the given parameters, instantiating the resource if needed.
 *  Data is returned as a JSON-encoded array of values.
 *
 * - `PATCH /v1/inputs/:collection`:
 *   Partial write (update only the specified keys) of an input collection.
 *
 *   The `collection` must be the name of one of the service's input collections, that is, one of the keys of `service.inputs` (`InputDefs`).
 *   The body of the request must be a JSON-encoded value of type `CollectionUpdate.values`, that is `[Json, Json[]][]`: an array of entries each of which associates a key to an array of its new values.
 *   Updates the named `collection` with the key-values entries in the request body.
 *
 * - `PATCH /v1/inputs`:
 *   Atomic partial write across multiple input collections.
 *
 *   The body must be a JSON object mapping collection names to `[Json, Json[]][]` entry arrays.
 *
 * - `POST /v1/transactions`:
 *   Start an optimistic concurrency control (OCC) transaction.
 *
 *   Optional JSON body `{ ttlMs?: number }` controls idle auto-abort (default 30000 ms).
 *   Responds with HTTP 201 and `{ id: string }`.
 *
 * - `POST /v1/transactions/:txId/snapshot/:resource`:
 *   Transactional snapshot read of an entire resource (reflecting the transaction's own writes and recording the read in the transaction's read-set).
 *
 * - `POST /v1/transactions/:txId/snapshot/:resource/lookup`:
 *   Transactional snapshot lookup of a single key (`{ key, params }`) in a resource.
 *
 * - `PATCH /v1/transactions/:txId/inputs/:collection` and `PATCH /v1/transactions/:txId/inputs`:
 *   Stage writes inside the transaction without making them visible to other clients until commit.
 *
 * - `POST /v1/transactions/:txId/commit`:
 *   Validate the transaction's read-set and write-set and atomically commit (via 2PC when persisted).
 *   Returns HTTP 200 on success, HTTP 409 on optimistic concurrency conflict, or HTTP 404/410 if unknown or already closed.
 *
 * - `DELETE /v1/transactions/:txId`:
 *   Abort the transaction and discard all staged writes.
 *
 * - `POST /v1/streams/:resource`:
 *   Instantiate a resource and return a UUID to subscribe to updates.
 *
 *   Requires the request to have a `Content-Type: application/json` header.
 *   The body of the request must be a JSON-encoded value, which will be passed as parameters to the resource constructor.
 *   Instantiates the named `resource` with the given parameters and responds with a UUID that can be used to subscribe to updates.
 *
 * - `DELETE /v1/streams/:uuid`:
 *   Destroy a resource instance.
 *
 *   Destroys the resource instance identified by `uuid`.
 *   Under normal circumstances, resource instances are deleted automatically after some period of inactivity; this interface enables immediately deleting live streams under exceptional circumstances.
 *
 * - `GET /healthz`
 *   Check that the Skip service is running normally.
 *   Returns HTTP 200 if the service is healthy, for use in monitoring, deployments, and the like.
 *
 * The streaming API responds to the following HTTP requests:
 *
 * - `GET /v1/streams/:uuid`:
 *   Server-sent events endpoint to subscribe to updates of the resource instance represented by the UUID.
 *
 *   Requires the request to have an `Accept: text/event-stream` header.
 *   The `uuid` must have been obtained from a `POST /v1/streams` request, and not yet `DELETE`d.
 *   Provides an HTTP server-sent event stream of updates to the resource identified by `uuid`.
 *   Each event will be a serialization of a `CollectionUpdate` of the form:
 * ```
 *     event: (init | update)\n
 *     id: <watermark>\n
 *     data: <values>\n\n
 * ```
 *
 * - `GET /healthz`
 *   Check that the Skip service is running normally.
 *   Returns HTTP 200 if the service is healthy, for use in monitoring, deployments, and the like.
 *
 * @typeParam InputDefs - Definitions of the service's input collections (mapped to `InputCollections<InputDefs>` for `createGraph`).
 * @typeParam ResourceInputs - Named collections provided to resource computations.
 * @param service - The SkipService definition to run.
 * @param options - Service configuration options.
 * @param options.control_port - Port on which control service will listen.
 * @param options.streaming_port - Port on which streaming service will listen.
 * @param options.platform - Skip runtime platform to be used to run the service: `"wasm"` (the default), `"native"`, or `"auto"` (native with automatic fallback to Wasm).
 * @param options.no_cors - Disable CORS for the streaming endpoint.
 * @returns Object to manage the running server.
 */
export async function runService<
  InputDefs extends AllInputDefs<InputDefs>,
  ResourceInputs extends AllSharedCollections<ResourceInputs>,
>(
  service: SkipService<InputDefs, ResourceInputs>,
  options: {
    streaming_port: number;
    control_port: number;
    platform?: "auto" | "wasm" | "native";
    no_cors?: boolean;
  } = {
    streaming_port: 8080,
    control_port: 8081,
    platform: "wasm",
    no_cors: false,
  },
): Promise<SkipServer> {
  const isMissingNativeModule = (err: unknown): boolean => {
    if (typeof err !== "object" || err === null || !("code" in err)) {
      return false;
    }
    const code = (err as { code?: unknown }).code;
    if (code !== "ERR_MODULE_NOT_FOUND" && code !== "MODULE_NOT_FOUND") {
      return false;
    }
    const isNativeSpec = (spec: string) =>
      spec === "@skipruntime/native" ||
      spec.startsWith("@skipruntime/native/") ||
      spec.includes("skip_runtime.node");
    const specifier = (err as { specifier?: unknown }).specifier;
    if (typeof specifier === "string") {
      return isNativeSpec(specifier);
    }
    const message = (err as { message?: unknown }).message;
    if (typeof message === "string") {
      const match = /Cannot find (?:package|module) '([^']+)'/.exec(message);
      if (match?.[1] !== undefined) {
        return isNativeSpec(match[1]);
      }
    }
    return true;
  };
  const nativeModuleSpec = "@skipruntime/native";
  let runtime: typeof import("@skipruntime/wasm");
  if (options.platform == "auto") {
    try {
      runtime = (await import(
        /* @vite-ignore */ /* webpackIgnore: true */ nativeModuleSpec
      )) as typeof import("@skipruntime/wasm");
    } catch (nativeErr: unknown) {
      if (!isMissingNativeModule(nativeErr)) {
        console.error(
          'Error loading native Skip runtime for "auto" platform: ',
          nativeErr,
        );
        throw nativeErr;
      }
      try {
        runtime = await import("@skipruntime/wasm");
      } catch (wasmErr: unknown) {
        console.error(
          'Error loading Skip runtime for "auto" platform (neither native nor wasm available): ',
          nativeErr,
          wasmErr,
        );
        // eslint-disable-next-line preserve-caught-error -- AggregateError preserves both errors in .errors
        throw new AggregateError(
          [nativeErr, wasmErr],
          'Error loading Skip runtime for "auto" platform (neither native nor wasm available)',
        );
      }
    }
  } else if (options.platform == "native") {
    try {
      runtime = (await import(
        /* @vite-ignore */ /* webpackIgnore: true */ nativeModuleSpec
      )) as typeof import("@skipruntime/wasm");
    } catch (e) {
      console.error(
        'Error loading Skip runtime for specified "native" platform: ',
        e,
      );
      throw e;
    }
  } else {
    try {
      runtime = await import("@skipruntime/wasm");
    } catch (e) {
      console.error(
        'Error loading Skip runtime for specified "wasm" platform: ',
        e,
      );
      throw e;
    }
  }
  const instance = await runtime.initService(service).catch((e: unknown) => {
    console.error("Service could not be initialized; reason: ", e);
    throw e;
  });

  const controlApp = express();
  controlApp.use(logger_middleware);
  const controlRoutes = registerControlServiceRoutes(controlApp, instance);
  const controlHttpServer = controlApp.listen(options.control_port, () => {
    console.log(
      `Skip control service listening on port ${options.control_port.toString()}`,
    );
  });

  const streamingApp = express();
  streamingApp.use(logger_middleware);
  if (options.no_cors) {
    streamingApp.use(no_cors);
  }
  registerStreamingServiceRoutes(streamingApp, instance);

  const streamingHttpServer = streamingApp.listen(
    options.streaming_port,
    () => {
      console.log(
        `Skip streaming service listening on port ${options.streaming_port.toString()}`,
      );
    },
  );

  const closeHttpServer = (
    srv: ReturnType<typeof controlApp.listen>,
    graceMs = 1000,
  ): Promise<void> =>
    new Promise<void>((resolve) => {
      const maybeClose = srv as {
        closeIdleConnections?: () => void;
        closeAllConnections?: () => void;
      };
      maybeClose.closeIdleConnections?.();
      const timer = setTimeout(() => {
        maybeClose.closeAllConnections?.();
      }, graceMs);
      timer.unref();
      srv.close(() => {
        clearTimeout(timer);
        resolve();
      });
    });

  return {
    close: async () => {
      try {
        await closeHttpServer(controlHttpServer);
      } finally {
        try {
          await controlRoutes.close();
        } finally {
          try {
            await instance.close();
          } finally {
            await closeHttpServer(streamingHttpServer);
          }
        }
      }
    },
  };
}

function no_cors(req: Request, res: Response, next: NextFunction) {
  res.header("Access-Control-Allow-Credentials", "true");
  res.header("Access-Control-Allow-Methods", "GET,OPTIONS");
  res.header("Access-Control-Allow-Origin", "*");
  if (req.method.toUpperCase() == "OPTIONS") {
    res.statusCode = 204;
    res.setHeader("Content-Length", "0");
    res.end();
  } else {
    next();
  }
}

function logger_middleware(req: Request, res: Response, next: NextFunction) {
  const start = Date.now();
  console.log(
    JSON.stringify({
      event: "request",
      host: req.headers.host,
      method: req.method,
      path: req.originalUrl,
    }),
  );
  res.on("finish", () => {
    console.log(
      JSON.stringify({
        event: "response",
        host: req.headers.host,
        method: req.method,
        path: req.originalUrl,
        status: res.statusCode,
        duration_ms: Date.now() - start,
      }),
    );
  });
  next();
}
