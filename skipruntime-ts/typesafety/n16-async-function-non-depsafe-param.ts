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

class MutableParamAsync implements AsyncFunction<number, number> {
  constructor(private readonly cfg: { count: number }) {}

  async compute(key: number): Promise<number> {
    return key + this.cfg.count;
  }
}

class BadAsyncParamMapper implements Mapper<number, number, number, number> {
  mapEntry(
    key: number,
    _values: Values<number>,
    context: Context,
  ): Iterable<[number, number]> {
    return [[key, context.asyncCall(MutableParamAsync, key, { count: 1 })]];
  }
}

type Out = { readonly items: EagerCollection<number, number> };

class ItemsResource implements Resource<Out> {
  instantiate(collections: Out): EagerCollection<number, number> {
    return collections.items;
  }
}

export function start(): Promise<SkipServer> {
  return runService(
    {
      inputs: { items: new InputDefinition<number, number>([[1, [1]]]) },
      resources: { items: ItemsResource },
      createGraph: (ic): Out => ({
        items: ic.items.map(BadAsyncParamMapper),
      }),
    },
    { streaming_port: 8080, control_port: 8081 },
  );
}
