import {
  type Context,
  type EagerCollection,
  type Json,
  type Resource,
  InputDefinition,
} from "@skipruntime/core";
import { PolledExternalService, SkipServiceBroker } from "@skipruntime/helpers";
import { runService, type SkipServer } from "@skipruntime/server";

type ResourceInputs = {
  readonly items: EagerCollection<string, string>;
};

class Items implements Resource<ResourceInputs> {
  instantiate(
    ic: ResourceInputs,
    ctx: Context,
  ): EagerCollection<string, string> {
    const ext = ctx.useExternalResource<string, string>({
      service: "api",
      identifier: "items",
    });
    return ic.items.merge(ext);
  }
}

export function startWithExternal(): Promise<SkipServer> {
  return runService({
    inputs: { items: new InputDefinition<string, string>() },
    resources: { items: Items },
    externalServices: {
      api: new PolledExternalService({
        items: {
          url: "https://example.com/items",
          interval: 5000,
          conv: (data: Json) =>
            typeof data === "string" ? [["k", [data]]] : [],
        },
      }),
    },
    createGraph: (ic) => ic,
  });
}

export function useBroker(broker: SkipServiceBroker): Promise<void> {
  const _arr: Promise<string[]> = broker.getArray<string, string>(
    "items",
    {},
    "k",
  );
  const _all: Promise<[string, string[]][]> = broker.getAll<string, string>(
    "items",
    {},
  );
  const _uuid: Promise<string> = broker.getStreamUUID("items", {});
  void _arr;
  void _all;
  void _uuid;
  return broker.update("items", [["k", ["v"]]]);
}
