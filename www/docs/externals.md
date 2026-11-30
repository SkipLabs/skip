# External data sources

## Overview

Skip is designed to carefully track computation and data dependencies, so that your service's outputs can be efficiently updated if (and only if!) any inputs they depend on change.
However, when those inputs come from external systems or services it is crucial to ensure that your reactive service still produces up-to-date results.

Skip provides mechanisms to do so easily, whether those external systems are other reactive Skip services or non-reactive systems like databases or external APIs.

The core of these mechanisms is the [`ExternalService` type](api/core/interfaces/ExternalService), which provides a generic interface which can be implemented to wrap arbitrary external systems for use in your Skip service.
Each Skip reactive service can specify any number of `ExternalService`s, which can then be brought into the reactive computation graph as an `EagerCollection` with [`Context#useExternalResource`](api/core/interfaces/Context#useexternalresource).

Skip provides several `ExternalService` implementations:

 * [`SkipExternalService`](api/helpers/classes/SkipExternalService), which is used to connect reactive Skip services together.
 * [`PostgresExternalService`](api/adapters/postgres/classes/PostgresExternalService), which allows to subscribe to reactive updates from a PostgreSQL database.
 * [`KafkaExternalService`](api/adapters/kafka/classes/KafkaExternalService), which allows to connect to and consume messages from a Kafka cluster.
 * [`PolledExternalService`](api/helpers/classes/PolledExternalService), which polls non-reactive HTTP endpoints with configurable parameter encoding, refresh interval, and the like.

If your use case falls outside of these defaults, you can define your own custom external service by providing another `ExternalService` implementation with the required behavior.

## External Skip services

Skip reactive services are designed to interoperate simply and easily: services push their changes reactively from the bottom up, eagerly propagating updates through a distributed system.

To receive data from another Skip service, specify it in the `externalServices` field of your `SkipService`, for example as follows:

```typescript
const service = {
  inputs: ...,
  resources: ...,
  createGraph: ...,
  externalServices: {
    myOtherService: SkipExternalService.direct({
      host: "my.other.service.net",
      streaming_port: 8080,
      control_port: 8081,
    }),
  },
};

await runService(service);
```

This instantiates a new service, with a dependency on a service named `myOtherService` running at the specified ports of `my.other.service.net`.
That dependency can then be referenced anywhere with access to the Skip context (e.g. in `createGraph`, mapper functions, or resource `instantiate` functions) as follows:

```typescript
// Pull in data from external resource:
const externalData : EagerCollection<K, V> = context.useExternalResource({
  service: "myOtherService", // References this service's `externalServices` field
  identifier: "my_resource", // References the other service's `resources` field
  params: {foo: bar, ...}  // Passed to other service's Resource constructor
});

// Use the same as any other reactive eager collection:
externalData.map(...);
externalData.getArray(...);
```

This simple setup underlies one of the main strengths of the Skip framework: by receiving data from dependencies, computing any local changes, and pushing updates to dependents, multiple Skip services combine to implement an end-to-end reactive system.
Encapsulating external reactive dependencies as eager collections, that complex system is defined with simple declarative logic over the "current" state without explicit management of updates/changes.

## Non-Skip services

Of course, unless your application is built from the ground up using the Skip framework, it is likely that your application depends on some non-reactive external system: REST APIs, databases, external HTTP endpoints, and the like.

These external services are provided in Skip framework packages for convenience but they can be customized, added to, or reimplemented as needed for a given use case; nothing beyond the public API is used in their implementations.

### PostgreSQL

One common use case for Skip is to reactively update and push results in response to updates in a relational database.
Skip makes this easy for PostgreSQL users, providing an adapter `PostgresExternalService` that can subscribe to updates from a Postgres database and expose them as an eager collection within your Skip reactive logic.

A complete example is available [here](https://github.com/SkipLabs/skip/tree/main/examples/hackernews/reactive_service); a basic usage is to specify a Skip service with a Postgres external service, i.e.

```typescript
const service = {
  inputs: ...,
  resources: ...,
  createGraph: ...,
  externalServices: {
    postgres: new PostgresExternalService({ host, port,  ... }),
    ...,
  },
}
```

and subscribe to a table (e.g. `create table t (id serial primary key, value text)`) as an EagerCollection, which can be mapped over or otherwise used in reactive logic.

```typescript
const t: EagerCollection<number, { id: number, value: string }> =
  context.useExternalResource({
    service: "postgres",
    identifier: "t",
    params: { key: { col: "id", type: "SERIAL" } },
  });
```

PostgreSQL rows are converted into JavaScript objects keyed by column names using the [`pg-types`](https://www.npmjs.com/package/pg-types) package, which can be customized according to its documentation if further control is needed over the JavaScript representation of Postgres data.

### Kafka

Many backend systems use distributed event streaming and messaging systems to handle real time data.
Skip can process Kafka message streams, allowing to reactively compute over incoming events, with Kafka "topics" treated as external resources.

An example can be seen [here](https://github.com/SkipLabs/skip/tree/main/examples/chatroom/reactive_service); a basic usage is to specify a Skip service with a Kafka external service, i.e.

```typescript
const service = {
  inputs: ...,
  resources: ...,
  createGraph: ...,
  externalServices: {
    kafka: new KafkaExternalService({ clientId, brokers, ... }),
    ...,
  },
}
```

and consume messages into a reactive collection as follows:

```typescript
const myKafkaTopic: EagerCollection<string, string> =
  context.useExternalResource({
    service: "kafka",
    identifier: "my-kafka-topic",
    params: {},
  });
```

By default, Kafka messages are imported into the Skip runtime as their string key and value, but a `KafkaExternalService` can be parameterized by a `messageProcessor` which allows to customize the interpretation of Kafka `{ key: string; value: string; topic: string }` messages as Skip runtime data, for example by performing type conversions or customizing key structure.

### Polling
Many existing systems operate on a pull-based request/response paradigm, so some work is required to adapt them to Skip's eager push-based paradigm.

The simplest option is *polling*, sending periodic requests to pull data from external sources and feed it into the reactive system.
To specify a polled external dependency, specify it in your service definition, e.g. as follows

```typescript
const service = {
  inputs: ...,
  resources: ...,
  createGraph: ...,
  externalServices: {
    myExternalService: new PolledExternalService({
      my_resource: {
        // HTTP endpoint
        url: "https://api.example.com/my_resource",
        // Polling interval, in milliseconds (may also be a function of params and latest response)
        interval: 5000,
        // Convert the JSON response into `Entry<Json, Json>[]` key/values entries
        conv: (data: Json) => {
          if (!Array.isArray(data)) {
            throw new Error("Expected JSON array from polled endpoint");
          }
          return data.map((v, k) => [k, v === null ? [] : [v]]);
        },
      },
    }),
  },
};
await runService(service);
```

Although the underlying data source is non-reactive, this external service can be used identically to reactive external Skip services as in the previous section, e.g.

```typescript
// Pull in data from external resource:
const externalData : EagerCollection<K, V> = context.useExternalResource({
  service: "myExternalService",
  identifier: "my_resource",
  params: {foo: bar, ...}
});

// Use the same as any other reactive eager collection:
externalData.map(...);
externalData.getArray(...);
```

When the external resource is "used" in this fashion, Skip queries the HTTP endpoint with the given query `params` periodically, updating `externalData` with the results and allowing it to be used as if it were a reactive resource.
The frequency of those requests is an important consideration, depending on the latency requirements of the application as well as the load capacity of the external system.

### Custom external resources/services

If more control is required or your external system does not fit this form, then the `ExternalService` interface can be extended to define arbitrary logic for `subscribe`/`unsubscribe`-ing from external resources. `PolledExternalService` is one such extension.

For example, your service can keep track of open resources and combine requests to the external service if it supports batched requests, reducing request load and potentially allowing more optimized execution in the non-reactive system.
Similarly, an external relational database may support some limited form of reactivity/listening, such as PostgreSQL's `pg_notify`; in that case, a custom Skip `ExternalService` can interpret those updates into a form suitable for use within the Skip framework.
The [`PostgresExternalService` implementation](https://github.com/SkipLabs/skip/blob/main/skipruntime-ts/adapters/postgres/src/index.ts) is an example of how to approach this.

To implement a custom [`ExternalService`](api/core/interfaces/ExternalService), provide three methods:

- `subscribe(instance, resource, params, callbacks)`: register a subscription for the runtime-assigned `instance` identifier. Deliver the initial state with `await callbacks.update(entries, true)` (`isInit = true` replaces the entire collection, removing any key omitted from `entries`), then push subsequent incremental changes with `callbacks.update(entries, false)` (`isInit = false` updates only the listed keys, and an empty value array `[key, []]` deletes `key`). Report asynchronous failures through `callbacks.error(err)`.
- `unsubscribe(instance)`: stop delivering updates for `instance` and release per-subscription listeners, timers, or streams.
- `shutdown()`: tear down all active subscriptions and close any shared connections when the Skip service shuts down.

The example below implements a custom `ExternalService` for an event-driven key-value store that supports fetching an initial snapshot and watching incremental changes (with an optional `prefix` parameter and an `isConnected()` helper for monitoring):

```typescript
import type { Entry, ExternalService, Json } from "@skipruntime/core";

export type KvChangeEvent = {
  key: string;
  // `null` indicates that the key was deleted
  value: Json | null;
};

export interface KvStoreClient {
  isConnected(): boolean;
  snapshot(namespace: string): Promise<Array<[string, Json]>>;
  watch(
    namespace: string,
    onChange: (event: KvChangeEvent) => void,
    onError: (error: unknown) => void,
  ): () => void;
  close(): Promise<void>;
}

function extractPrefix(params: Json): string | undefined {
  if (
    typeof params === "object" &&
    params !== null &&
    !Array.isArray(params) &&
    typeof params["prefix"] === "string"
  ) {
    return params["prefix"];
  }
  return undefined;
}

export class KvExternalService implements ExternalService {
  private readonly subscriptions = new Map<string, () => void>();
  private closing = false;

  constructor(private readonly client: KvStoreClient) {}

  isConnected(): boolean {
    return !this.closing && this.client.isConnected();
  }

  async subscribe(
    instance: string,
    resource: string,
    params: Json,
    callbacks: {
      update: (updates: Entry<Json, Json>[], isInit: boolean) => Promise<void>;
      error: (error: unknown) => void;
    },
  ): Promise<void> {
    if (this.closing) {
      throw new Error(
        `Cannot subscribe to instance '${instance}': service is shutting down`,
      );
    }

    const prefix = extractPrefix(params);
    const matches = (key: string) =>
      prefix === undefined || key.startsWith(prefix);

    this.unsubscribe(instance);
    const state = { active: true, stop: () => {} };
    const cleanup = () => {
      state.active = false;
      state.stop();
    };
    this.subscriptions.set(instance, cleanup);

    try {
      // Load initial state and replace the collection contents (`isInit = true`)
      const snapshot = await this.client.snapshot(resource);
      if (!state.active) return;

      const initialEntries: Entry<Json, Json>[] = snapshot
        .filter(([key]) => matches(key))
        .map(([key, value]) => [key, [value]]);
      await callbacks.update(initialEntries, true);
      if (!state.active) return;

      // Push incremental updates and deletions (`isInit = false`)
      state.stop = this.client.watch(
        resource,
        (event) => {
          if (!state.active || !matches(event.key)) return;
          const values: Json[] = event.value === null ? [] : [event.value];
          callbacks
            .update([[event.key, values]], false)
            .catch((err: unknown) => {
              if (state.active) callbacks.error(err);
            });
        },
        (err) => {
          if (state.active) callbacks.error(err);
        },
      );
    } catch (err: unknown) {
      if (this.subscriptions.get(instance) === cleanup) {
        this.subscriptions.delete(instance);
      }
      cleanup();
      throw err;
    }
  }

  unsubscribe(instance: string): void {
    const cleanup = this.subscriptions.get(instance);
    if (cleanup) {
      this.subscriptions.delete(instance);
      cleanup();
    }
  }

  async shutdown(): Promise<void> {
    this.closing = true;
    for (const cleanup of this.subscriptions.values()) {
      cleanup();
    }
    this.subscriptions.clear();
    await this.client.close();
  }
}
```

Once implemented, register the custom service under `externalServices` in your [`SkipService`](api/core/interfaces/SkipService) and consume its resources via [`Context#useExternalResource`](api/core/interfaces/Context#useexternalresource) just like any built-in external service:

```typescript
import type {
  Context,
  EagerCollection,
  Mapper,
  Resource,
  Values,
} from "@skipruntime/core";
import { runService } from "@skipruntime/server";
import {
  KvExternalService,
  type KvStoreClient,
} from "./kv-external-service.js";

type FlagConfig = {
  enabled: boolean;
  rollout: number;
};

class ActiveFlagMapper
  implements Mapper<string, FlagConfig, string, number>
{
  mapEntry(
    key: string,
    values: Values<FlagConfig>,
  ): Iterable<[string, number]> {
    const flag = values.getUnique();
    return flag.enabled ? [[key, flag.rollout]] : [];
  }
}

type ResourceInputs = {
  readonly activeFlags: EagerCollection<string, number>;
};

class ActiveFlagsResource implements Resource<ResourceInputs> {
  instantiate(collections: ResourceInputs): EagerCollection<string, number> {
    return collections.activeFlags;
  }
}

export async function startFlagService(kvClient: KvStoreClient): Promise<void> {
  const service = {
    inputs: {},
    externalServices: {
      kv: new KvExternalService(kvClient),
    },
    resources: {
      activeFlags: ActiveFlagsResource,
    },
    createGraph: (
      _inputs: Record<string, never>,
      context: Context,
    ): ResourceInputs => {
      const flags = context.useExternalResource<string, FlagConfig>({
        service: "kv",
        identifier: "flags",
        params: { prefix: "feature:" },
      });
      return {
        activeFlags: flags.map(ActiveFlagMapper),
      };
    },
  };

  await runService(service);
}
```

`context.useExternalResource` can be called in `createGraph` for shared external collections (as above) or inside `Resource#instantiate` when the external resource `identifier` or `params` depend on per-request resource parameters.
Note that because `unsubscribe` may be called while an asynchronous `subscribe` is still awaiting its initial snapshot, guarding callbacks with a per-instance `active` flag ensures that unsubscribed instances do not push stale updates or leak watchers.
