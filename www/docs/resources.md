# Services and Resources

The Skip framework supports end-to-end reactive programming: computations are evaluated reactively within each service, and data is pushed eagerly from reactive services to their consumers.

We've already seen the _intra_-service abstractions -- collections, mappers, and the like -- that make up a reactive service's computation graph (see the [getting started](getting_started.md) and [writing functions](functions.md) pages).

This page describes the concepts and abstractions that make up the _inter_-service communication layer.

## Overview

A Skip [reactive service](api/core/interfaces/SkipService) (`SkipService<InputDefs, ResourceInputs>`) describes a reactive computation from typed input collections to shared collections and parameterized output resources.

A service's inputs are its *input collections* — declared in `inputs` as [`InputDefinition<K, V>`](api/core/classes/InputDefinition) values whose key/value types determine the `InputCollections<InputDefs>` passed to `createGraph` — and its optional *external services* (dependencies on outside systems or APIs).

A service's outputs are its *resources* — constructors of type `ResourceClass<ResourceInputs, Json>` that accept `Json` request parameters, validate them, and implement `Resource<ResourceInputs>` to access or extend the shared computation graph produced by `createGraph`.
In this way, resources act as parameterized outputs; request parameters instantiate a resource to produce a *resource instance* containing the requested data.

For a concrete example, take the "active friends" resource from the getting-started [example](getting_started.md#the-anatomy-of-a-skip-service) service:

```typescript
// Define input collections and initial data (mocked for simplicity)
const inputs = {
  users: new InputDefinition<UserID, User>(/* ... */),
  groups: new InputDefinition<GroupID, Group>(/* ... */),
};

// Specify and run the reactive service
const service = {
  inputs,
  resources: { active_friends: ActiveFriends },
  createGraph: (input: ServiceInputs): ResourceInputs => {
    const users = input.users;
    const activeMembers = input.groups.map(ActiveMembers, users);
    return { users, activeMembers };
  },
};
await runService(service);
```

The service has two input collections `users` and `groups` (where here we have elided their population with initial data), no external dependencies (i.e. the service definition does not define the optional `externalServices` field), and one resource: `ActiveFriends`, defined as follows:

```typescript
class ActiveFriends implements Resource<ResourceInputs> {
  private readonly uid: UserID;

  constructor(params: Json) {
    if (typeof params != "number")
      throw new Error("Missing required number parameter 'uid'");
    this.uid = params;
  }

  instantiate(inputs: ResourceInputs): EagerCollection<GroupID, UserID> {
    const user = inputs.users.getUnique(this.uid);
    return inputs.activeMembers.map(FilterFriends, user);
  }
}
```

In this setup, the reactive service exposes routes for the `active_friends` resource, expecting the numeric user ID as the JSON request body (for example, `POST /v1/streams/active_friends` or `POST /v1/snapshot/active_friends` with body `0`).
When a request is made, the `constructor` is invoked with the parsed JSON value and then `instantiate(collections, context)` is called on the resulting object, extending the shared computation graph (which updates `inputs`) with additional reactive computation, getting the relevant `user` and filtering active users according to whether or not they are friends.
The eager collection returned by the `instantiate` function is the output served to the client for this request, reactively updating according to any changes to input data: users, groups, friend relationships, etc.

This _resource instance_ can be explicitly closed by the client, or it will be garbage collected by the Skip framework after a period of inactivity.

When a Skip service depends on the output of another Skip service, its "request" for a resource instance is made using the [`Context#useExternalResource`](api/core/interfaces/Context#useexternalresource) API via the second `context` parameter of `instantiate(collections, context)`.
After registering an external service `"myOtherService"` (as described [here](externals.md)) with some `"my_resource"`, a resource can pull that external resource directly inside `instantiate`:

```typescript
class ExternalResourceProxy implements Resource<ResourceInputs> {
  private readonly uid: UserID;

  constructor(params: Json) {
    if (typeof params != "number")
      throw new Error("Missing required number parameter 'uid'");
    this.uid = params;
  }

  instantiate(
    _collections: ResourceInputs,
    context: Context,
  ): EagerCollection<GroupID, UserID> {
    return context.useExternalResource<GroupID, UserID>({
      service: "myOtherService",
      identifier: "my_resource",
      params: this.uid,
    });
  }
}
```

This allows reactive computation to propagate seamlessly across multiple services.

## Exposing a `LazyCollection`

A [`LazyCollection`](api/core/interfaces/LazyCollection) computes entries on demand when specific keys are queried (via `getArray` or `getUnique`) and memoizes them until their dependencies change.
Because a `LazyCollection` does not maintain a materialized set of keys to iterate or stream, it cannot be returned directly from [`Resource#instantiate`](api/core/interfaces/Resource#instantiate), which must return an [`EagerCollection`](api/core/interfaces/EagerCollection).

You can still expose a lazy collection as a resource by pairing it with two auxiliary eager collections:

1. An **input eager collection** (`requested`) holding the keys that should be evaluated. Writing a key to `requested` (via `PATCH /v1/inputs/requested` or [`SkipServiceBroker#update`](api/helpers/classes/SkipServiceBroker#update)) requests that key; deleting it (writing `[]`) stops maintaining it.
2. An **output eager collection** produced by mapping over `requested` and looking up each key in the `LazyCollection`.

Because `createGraph` can return both eager and lazy collections in `ResourceInputs`, you can define the `LazyCollection` once in `createGraph` and materialize the output eager collection either in `createGraph` or inside `Resource#instantiate`:

```typescript
import {
  type Context,
  type EagerCollection,
  type Json,
  type LazyCollection,
  type LazyCompute,
  type Mapper,
  type Resource,
  type Values,
  InputDefinition,
} from "@skipruntime/core";
import { runService } from "@skipruntime/server";

// Define the lazy computation: compute and memoize values on demand for each key
class FibCompute implements LazyCompute<number, number> {
  compute(self: LazyCollection<number, number>, n: number): Iterable<number> {
    if (n <= 1) return [n];
    return [self.getUnique(n - 1) + self.getUnique(n - 2)];
  }
}

// Mapper over the auxiliary eager collection of requested keys that queries the LazyCollection
class LookupLazy<K extends Json, V extends Json>
  implements Mapper<K, boolean, K, V>
{
  constructor(private readonly lazy: LazyCollection<K, V>) {}

  mapEntry(key: K, _values: Values<boolean>): Iterable<[K, V]> {
    return this.lazy.getArray(key).map((v) => [key, v]);
  }
}

type ServiceInputs = {
  readonly requested: EagerCollection<number, boolean>;
};

type ResourceInputs = {
  readonly requested: EagerCollection<number, boolean>;
  readonly fib: LazyCollection<number, number>;
};

class FibResource implements Resource<ResourceInputs> {
  instantiate(collections: ResourceInputs): EagerCollection<number, number> {
    // Auxiliary output eager collection mapping requested keys to their lazily-computed values
    return collections.requested.map(LookupLazy, collections.fib);
  }
}

const service = {
  inputs: {
    // Auxiliary input eager collection holding keys to compute and expose
    requested: new InputDefinition<number, boolean>(),
  },
  resources: { fib: FibResource },
  createGraph: (inputs: ServiceInputs, context: Context): ResourceInputs => {
    const fib = context.createLazyCollection(FibCompute);
    return { requested: inputs.requested, fib };
  },
};

await runService(service);
```

Clients can then subscribe to or snapshot the `fib` resource and control which keys are materialized by updating the `requested` input collection:

```typescript
import { SkipServiceBroker } from "@skipruntime/helpers";

const broker = new SkipServiceBroker({
  host: "localhost",
  streaming_port: 8080,
  control_port: 8081,
});

// Request computation of keys 10 and 20
await broker.update<number, boolean>("requested", [
  [10, [true]],
  [20, [true]],
]);

// Read the computed results from the `fib` resource
const values = await broker.getAll<number, number>("fib", {});
// -> [[10, [55]], [20, [6765]]]

// Stop exposing key 10 by removing it from `requested`
await broker.deleteKey("requested", 10);
```

Because `LookupLazy` maps over `requested` and queries `collections.fib`, the Skip runtime automatically tracks the dependency between each requested key and any inputs read by `LazyCompute#compute`: if those upstream inputs change, the exposed output entries update reactively for all currently requested keys, while unrequested keys are never materialized in the resource.

## Resource HTTP API

Skip reactive services expose a REST API across two separate ports: a *streaming* port for public-facing data streaming, and a *control* port for stream creation/deletion and synchronous reads/writes.
This bifurcation makes it easier to redirect clients directly to streaming endpoints while avoiding exposing sensitive control routes publicly.

### Streaming API

The data streaming API (on port 8080 by default) consists of a single endpoint:

```
GET /v1/streams/:uuid
```

After instantiating a resource and receiving the corresponding UUID (via the control API), clients can query this endpoint to receive initial data and updates via server-sent events, as described [here](client.md).

### Control API

The control API (on port 8081 by default) surfaces resource instantiation/deletion operations and synchronous read/write operations.

Resource instantiation and deletion are controlled by two routes:

```
POST /v1/streams/:resource
DELETE /v1/streams/:uuid
```

The `POST` route instantiates the named resource parameterized by the JSON-encoded request body and returns a UUID identifying the resource, which can then be used in a query to the streaming API.
The `DELETE` route closes and tears down the resource instance identified by its `uuid` parameter, terminating any active streams.

Synchronous reads from reactive resources can either access the resource in its entirety or read the data for a single key, using routes:

```
POST /v1/snapshot/:resource
POST /v1/snapshot/:resource/lookup
```

The first route returns all of the entries in the named `resource`, using the parameters provided in the JSON-encoded request body.
It instantiates the resource if needed, then returns a JSON-encoded array of key/value entries, with each entry a tuple of the form `[key, [value1, value2, ...]]`.

The second route requires the request body to be a JSON-encoded value with a `key` field and a `params` field.
It instantiates the resource if needed, then returns a JSON-encoded array of all values associated to `key` in the resource.

Clients can update the input collections of a reactive service:

```
PATCH /v1/inputs/:collection
```

This route updates an input collection `collection` with the value(s) passed in its JSON-encoded request payload.
It updates multiple keys simultaneously with the data in the body of the request, which must be an array of `[K, V[]]` entries for the key/value types `K` and `V` of the input collection.

For example, with `string` keys and `number` values, a request body of `[["key1",[10,20]],["key2",[]],["key3",[50]]]` associates `key1` to the values `10` and `20`, deletes any values under `key2`, and associates `key3` to the value 50.

Finally, clients can check that the service is running normally:

```
GET /healthz
```

This route will return HTTP 200 if the service is healthy.
