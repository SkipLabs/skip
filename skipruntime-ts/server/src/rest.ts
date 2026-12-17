import express from "express";
import type { Express } from "express";
import {
  AsyncMutex,
  SkipUnknownCollectionError,
  SkipResourceInstanceInUseError,
  SkipRESTError,
  SkipTransactionClosedError,
  SkipTransactionConflictError,
} from "@skipruntime/core";
import type {
  CollectionUpdate,
  Entry,
  Json,
  ServiceInstance,
  Transaction,
  TransactionOptions,
} from "@skipruntime/core";

const MAX_REST_TX_TTL_MS = 3_600_000;
const MAX_ACTIVE_TRANSACTIONS = 1024;
const MAX_COMMIT_TOMBSTONES = 1024;

interface CommitTombstone {
  status: number;
  body?: Record<string, unknown>;
}

function isValidEntryArray(value: unknown): value is Entry<Json, Json>[] {
  if (!Array.isArray(value)) return false;
  for (const item of value) {
    if (!Array.isArray(item) || item.length !== 2 || !Array.isArray(item[1])) {
      return false;
    }
  }
  return true;
}

function isValidCollectionsPayload(
  value: unknown,
): value is { [name: string]: Entry<Json, Json>[] } {
  if (!value || typeof value !== "object" || Array.isArray(value)) {
    return false;
  }
  for (const entries of Object.values(value as Record<string, unknown>)) {
    if (!isValidEntryArray(entries)) {
      return false;
    }
  }
  return true;
}

export function registerControlServiceRoutes(
  app: Express,
  service: ServiceInstance,
): { close: () => Promise<void> } {
  app.use(express.json({ strict: false }));

  // Streaming control API.
  app.post("/v1/streams/:resource", (req, res) => {
    const uuid = crypto.randomUUID();
    service
      .instantiateResource(uuid, req.params.resource, req.body as Json)
      .then(() => {
        const prefix = process.env["SKIP_RESOURCE_PREFIX"];
        res.status(201).send(prefix ? `${prefix}/${uuid}` : uuid);
      })
      .catch((e: unknown) => {
        console.log(e);
        res.status(500).json({ error: "Internal server error" });
      });
  });

  app.delete("/v1/streams/:uuid", (req, res) => {
    try {
      service.closeResourceInstance(req.params.uuid);
      res.sendStatus(200);
    } catch (e: unknown) {
      console.log(e);
      res.status(500).json({ error: "Internal server error" });
    }
  });

  // READS
  app.post("/v1/snapshot/:resource", (req, res) => {
    try {
      service
        .getAll(req.params.resource, req.body as Json)
        .then((data) => {
          res.status(200).json(data);
        })
        .catch((err: unknown) => {
          console.log(err);
          res.status(500).json({ error: "Internal server error" });
        });
    } catch (e: unknown) {
      console.log(e);
      res.status(500).json({ error: "Internal server error" });
    }
  });

  app.post("/v1/snapshot/:resource/lookup", (req, res) => {
    try {
      if (
        typeof req.body != "object" ||
        req.body === null ||
        !("key" in req.body) ||
        !("params" in req.body)
      )
        throw new SkipRESTError(
          `Invalid request body for synchronous lookup: ${JSON.stringify(req.body)}`,
        );
      service
        .getArray(req.params.resource, req.body.key, req.body.params as Json)
        .then((data) => {
          res.status(200).json(data);
        })
        .catch((err: unknown) => {
          console.log(err);
          res.status(500).json({ error: "Internal server error" });
        });
    } catch (e: unknown) {
      console.log(e);
      res.status(500).json({ error: "Internal server error" });
    }
  });

  // WRITES
  app.patch("/v1/inputs", (req, res) => {
    if (!isValidCollectionsPayload(req.body)) {
      res.status(400).json(`Bad request body ${JSON.stringify(req.body)}`);
      return;
    }

    service
      .updateAll(req.body)
      .then(() => res.sendStatus(200))
      .catch((e: unknown) => {
        if (e instanceof SkipUnknownCollectionError) {
          res.sendStatus(404);
        } else {
          console.error(e);
          res.status(500).json({ error: "Internal server error" });
        }
      });
  });

  app.patch("/v1/inputs/:collection", (req, res) => {
    if (!isValidEntryArray(req.body)) {
      res.status(400).json(`Bad request body ${JSON.stringify(req.body)}`);
      return;
    }

    service
      .update(req.params.collection, req.body)
      .then(() => res.sendStatus(200))
      .catch((e: unknown) => {
        if (e instanceof SkipUnknownCollectionError) {
          res.sendStatus(404);
        } else {
          console.error(e);
          res.status(500).json({ error: "Internal server error" });
        }
      });
  });

  // TRANSACTIONS (OCC)
  const transactions = new Map<string, Transaction>();
  const txLocks = new Map<string, AsyncMutex>();
  const inFlightCommits = new Map<string, Promise<CommitTombstone>>();
  const commitTombstones = new Map<string, CommitTombstone>();
  let closing = false;

  const sendTombstone = (
    res: express.Response,
    tombstone: CommitTombstone,
  ): void => {
    if (tombstone.body !== undefined) {
      res.status(tombstone.status).json(tombstone.body);
    } else {
      res.sendStatus(tombstone.status);
    }
  };

  const recordCommitTombstone = (
    txId: string,
    tombstone: CommitTombstone,
  ): void => {
    if (commitTombstones.size >= MAX_COMMIT_TOMBSTONES) {
      const oldest = commitTombstones.keys().next().value;
      if (oldest !== undefined) {
        commitTombstones.delete(oldest);
      }
    }
    commitTombstones.set(txId, tombstone);
  };

  const withTxLock = <T>(txId: string, fn: () => Promise<T>): Promise<T> => {
    const lock = txLocks.get(txId);
    if (!lock) return fn();
    return lock.runExclusive(fn);
  };

  const sendTxClosed = (res: express.Response): void => {
    res.status(410).json({
      error: "Transaction not found or already closed",
      code: "transaction_closed",
    });
  };

  const handleTxError = (res: express.Response, e: unknown): void => {
    if (e instanceof SkipTransactionConflictError) {
      res.status(409).json({ error: e.message, code: "transaction_conflict" });
    } else if (e instanceof SkipTransactionClosedError) {
      res.status(410).json({ error: e.message, code: "transaction_closed" });
    } else if (e instanceof SkipUnknownCollectionError) {
      res.status(404).json({ error: e.message, code: "unknown_collection" });
    } else if (e instanceof SkipRESTError) {
      res.status(400).json({ error: e.message, code: "bad_request" });
    } else {
      console.error(e);
      res.status(500).json({ error: "Internal server error" });
    }
  };

  app.post("/v1/transactions", (req, res) => {
    try {
      if (closing) {
        res.status(503).json({
          error: "Server is shutting down",
          code: "service_unavailable",
        });
        return;
      }
      if (transactions.size + inFlightCommits.size >= MAX_ACTIVE_TRANSACTIONS) {
        res.status(429).json({
          error: `Too many active transactions (limit: ${MAX_ACTIVE_TRANSACTIONS}).`,
          code: "too_many_transactions",
        });
        return;
      }
      const rawBody: unknown = req.body;
      const options: TransactionOptions = {};
      if (rawBody !== undefined && rawBody !== null) {
        if (typeof rawBody !== "object" || Array.isArray(rawBody)) {
          res.status(400).json({
            error: "Invalid request body for POST /v1/transactions",
            code: "bad_request",
          });
          return;
        }
        const bodyObj = rawBody as Record<string, unknown>;
        if ("ttlMs" in bodyObj && bodyObj["ttlMs"] !== undefined) {
          const ttlMs = bodyObj["ttlMs"];
          if (
            typeof ttlMs !== "number" ||
            !Number.isInteger(ttlMs) ||
            ttlMs <= 0 ||
            ttlMs > MAX_REST_TX_TTL_MS
          ) {
            res.status(400).json({
              error: `Invalid ttlMs ${JSON.stringify(ttlMs)}: must be an integer in (0, ${MAX_REST_TX_TTL_MS}].`,
              code: "bad_request",
            });
            return;
          }
          options.ttlMs = ttlMs;
        }
      }
      options.onClose = (id) => {
        transactions.delete(id);
        if (!inFlightCommits.has(id)) {
          txLocks.delete(id);
        }
      };
      const tx = service.startTransaction(options);
      transactions.set(tx.id, tx);
      txLocks.set(tx.id, new AsyncMutex());
      res.status(201).json({ id: tx.id });
    } catch (e: unknown) {
      handleTxError(res, e);
    }
  });

  app.post("/v1/transactions/:txId/snapshot/:resource", (req, res) => {
    const txId = req.params.txId;
    void withTxLock(txId, async () => {
      const tx = transactions.get(txId);
      if (!tx) {
        sendTxClosed(res);
        return;
      }
      try {
        const data = await tx.getAll(req.params.resource, req.body as Json);
        res.status(200).json(data);
      } catch (e: unknown) {
        if (e instanceof SkipTransactionClosedError) {
          transactions.delete(txId);
          txLocks.delete(txId);
        }
        handleTxError(res, e);
      }
    });
  });

  app.post("/v1/transactions/:txId/snapshot/:resource/lookup", (req, res) => {
    const txId = req.params.txId;
    if (
      typeof req.body !== "object" ||
      req.body === null ||
      !("key" in req.body) ||
      !("params" in req.body)
    ) {
      res.status(400).json({
        error: `Invalid request body for transactional lookup: ${JSON.stringify(req.body)}`,
        code: "bad_request",
      });
      return;
    }
    void withTxLock(txId, async () => {
      const tx = transactions.get(txId);
      if (!tx) {
        sendTxClosed(res);
        return;
      }
      try {
        const data = await tx.getArray(
          req.params.resource,
          (req.body as { key: Json }).key,
          (req.body as { params: Json }).params,
        );
        res.status(200).json(data);
      } catch (e: unknown) {
        if (e instanceof SkipTransactionClosedError) {
          transactions.delete(txId);
          txLocks.delete(txId);
        }
        handleTxError(res, e);
      }
    });
  });

  app.patch("/v1/transactions/:txId/inputs", (req, res) => {
    const txId = req.params.txId;
    if (!isValidCollectionsPayload(req.body)) {
      res.status(400).json(`Bad request body ${JSON.stringify(req.body)}`);
      return;
    }
    const payload = req.body;
    void withTxLock(txId, async () => {
      const tx = transactions.get(txId);
      if (!tx) {
        sendTxClosed(res);
        return;
      }
      try {
        await tx.updateAll(payload);
        res.sendStatus(200);
      } catch (e: unknown) {
        if (e instanceof SkipTransactionClosedError) {
          transactions.delete(txId);
          txLocks.delete(txId);
        }
        handleTxError(res, e);
      }
    });
  });

  app.patch("/v1/transactions/:txId/inputs/:collection", (req, res) => {
    const txId = req.params.txId;
    if (!isValidEntryArray(req.body)) {
      res.status(400).json(`Bad request body ${JSON.stringify(req.body)}`);
      return;
    }
    const payload = req.body;
    void withTxLock(txId, async () => {
      const tx = transactions.get(txId);
      if (!tx) {
        sendTxClosed(res);
        return;
      }
      try {
        await tx.update(req.params.collection, payload);
        res.sendStatus(200);
      } catch (e: unknown) {
        if (e instanceof SkipTransactionClosedError) {
          transactions.delete(txId);
          txLocks.delete(txId);
        }
        handleTxError(res, e);
      }
    });
  });

  app.post("/v1/transactions/:txId/commit", (req, res) => {
    const txId = req.params.txId;
    const pendingCommit = inFlightCommits.get(txId);
    if (pendingCommit) {
      void pendingCommit.then((outcome) => sendTombstone(res, outcome));
      return;
    }
    void withTxLock(txId, async () => {
      const existingPending = inFlightCommits.get(txId);
      if (existingPending) {
        sendTombstone(res, await existingPending);
        return;
      }
      const tombstone = commitTombstones.get(txId);
      if (tombstone) {
        sendTombstone(res, tombstone);
        return;
      }
      const tx = transactions.get(txId);
      if (!tx) {
        sendTxClosed(res);
        return;
      }
      const commitPromise = (async (): Promise<CommitTombstone> => {
        try {
          await tx.commit();
          const outcome: CommitTombstone = { status: 200 };
          recordCommitTombstone(txId, outcome);
          return outcome;
        } catch (e: unknown) {
          if (e instanceof SkipTransactionConflictError) {
            const outcome: CommitTombstone = {
              status: 409,
              body: { error: e.message, code: "transaction_conflict" },
            };
            recordCommitTombstone(txId, outcome);
            return outcome;
          }
          if (e instanceof SkipTransactionClosedError) {
            return {
              status: 410,
              body: { error: e.message, code: "transaction_closed" },
            };
          }
          if (e instanceof SkipUnknownCollectionError) {
            return {
              status: 404,
              body: { error: e.message, code: "unknown_collection" },
            };
          }
          if (e instanceof SkipRESTError) {
            return {
              status: 400,
              body: { error: e.message, code: "bad_request" },
            };
          }
          console.error(e);
          const outcome: CommitTombstone = {
            status: 500,
            body: {
              error: "Internal server error",
              code: "commit_outcome_unknown",
            },
          };
          recordCommitTombstone(txId, outcome);
          return outcome;
        }
      })();
      inFlightCommits.set(txId, commitPromise);
      transactions.delete(txId);
      try {
        const outcome = await commitPromise;
        sendTombstone(res, outcome);
      } finally {
        inFlightCommits.delete(txId);
        txLocks.delete(txId);
      }
    });
  });

  app.delete("/v1/transactions/:txId", (req, res) => {
    const txId = req.params.txId;
    void withTxLock(txId, async () => {
      const tx = transactions.get(txId);
      if (!tx) {
        sendTxClosed(res);
        return;
      }
      transactions.delete(txId);
      try {
        await tx.abort();
        res.sendStatus(200);
      } catch (e: unknown) {
        handleTxError(res, e);
      } finally {
        if (!inFlightCommits.has(txId)) {
          txLocks.delete(txId);
        }
      }
    });
  });

  app.get("/healthz", (_, res) => {
    res.sendStatus(200);
  });

  return {
    close: async () => {
      closing = true;
      await Promise.allSettled(Array.from(inFlightCommits.values()));
      const entries = Array.from(transactions.entries());
      await Promise.allSettled(
        entries.map(([id, tx]) =>
          withTxLock(id, async () => {
            transactions.delete(id);
            await tx.abort();
          }),
        ),
      );
      transactions.clear();
      txLocks.clear();
      inFlightCommits.clear();
      commitTombstones.clear();
    },
  };
}

export function registerStreamingServiceRoutes(
  app: Express,
  service: ServiceInstance,
) {
  app.get("/v1/streams/:uuid", (req, res) => {
    if (!req.accepts("text/event-stream")) {
      res.sendStatus(406);
      return;
    }
    try {
      const uuid = req.params.uuid;
      const subscriptionID = service.subscribe(uuid, {
        subscribed: () => {
          res.set("Content-Type", "text/event-stream");
          res.set("Connection", "keep-alive");
          res.set("Cache-Control", "no-cache");
          res.status(200);
          res.flushHeaders();
        },
        notify: (update: CollectionUpdate<string, Json>) => {
          if (update.isInitial) {
            res.write(`event: init\n`);
          } else {
            res.write(`event: update\n`);
          }
          res.write(`id: ${update.watermark.toString()}\n`);
          res.write(`data: ${JSON.stringify(update.values)}\n\n`);
        },
        close: () => {
          res.end();
        },
      });
      const heartbeat = setInterval(() => {
        res.write("event: update\ndata:[]\n\n");
      }, 30000);

      req.on("close", () => {
        clearInterval(heartbeat);
        service.unsubscribe(subscriptionID);
      });
    } catch (e: unknown) {
      console.log(e);
      if (e instanceof SkipUnknownCollectionError) {
        res.sendStatus(404);
      } else if (e instanceof SkipResourceInstanceInUseError) {
        res.sendStatus(409);
      } else {
        res.sendStatus(500);
      }
    }
  });

  app.get("/healthz", (_, res) => {
    res.sendStatus(200);
  });
}
