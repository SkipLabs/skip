import {
  type AsyncFunction,
  type Context,
  type EagerCollection,
  type Json,
  type Mapper,
  type Resource,
  type Values,
  InputDefinition,
} from "@skipruntime/core";
import { runService, type SkipServer } from "@skipruntime/server";

type LookupResult = {
  readonly label: string;
  readonly [key: string]: Json | null;
};

class LookupLabel implements AsyncFunction<number, LookupResult | null> {
  constructor(
    private readonly prefix: string,
    private readonly version: number,
  ) {}

  async compute(key: number): Promise<LookupResult | null> {
    if (key < 0) return null;
    return { label: `${this.prefix}:${this.version}:${key}` };
  }
}

class TagAsync implements Mapper<number, string, number, string> {
  constructor(private readonly tag: string) {}

  mapEntry(
    key: number,
    values: Values<string>,
    context: Context,
  ): Iterable<[number, string]> {
    const res = context.asyncCall(LookupLabel, key, this.tag, 1);
    if (res === null) {
      return [[key, values.getUnique()]];
    }
    return [[key, `${values.getUnique()}:${res.label}`]];
  }
}

type Out = { readonly items: EagerCollection<number, string> };

class ItemsResource implements Resource<Out> {
  instantiate(collections: Out): EagerCollection<number, string> {
    return collections.items;
  }
}

export function start(): Promise<SkipServer> {
  return runService(
    {
      inputs: { items: new InputDefinition<number, string>([[1, ["a"]]]) },
      resources: { items: ItemsResource },
      createGraph: (ic): Out => ({
        items: ic.items.map(TagAsync, "v1"),
      }),
    },
    { streaming_port: 8080, control_port: 8081 },
  );
}
