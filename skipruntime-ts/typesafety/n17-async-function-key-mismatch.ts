import {
  type AsyncFunction,
  type Context,
  type EagerCollection,
  type Mapper,
  type Resource,
  type Values,
  InputDefinition,
} from "@skipruntime/core";
import { runService, type SkipServer } from "@skipruntime/server";

class NumericAsync implements AsyncFunction<number, number> {
  async compute(key: number): Promise<number> {
    return key * 2;
  }
}

class BadAsyncKeyMapper implements Mapper<string, number, string, number> {
  mapEntry(
    key: string,
    _values: Values<number>,
    context: Context,
  ): Iterable<[string, number]> {
    return [[key, context.asyncCall(NumericAsync, key)]];
  }
}

type Out = { readonly items: EagerCollection<string, number> };

class ItemsResource implements Resource<Out> {
  instantiate(collections: Out): EagerCollection<string, number> {
    return collections.items;
  }
}

export function start(): Promise<SkipServer> {
  return runService(
    {
      inputs: { items: new InputDefinition<string, number>([["a", [1]]]) },
      resources: { items: ItemsResource },
      createGraph: (ic): Out => ({
        items: ic.items.map(BadAsyncKeyMapper),
      }),
    },
    { streaming_port: 8080, control_port: 8081 },
  );
}
