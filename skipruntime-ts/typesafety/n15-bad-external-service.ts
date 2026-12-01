import { InputDefinition } from "@skipruntime/core";
import { runService, type SkipServer } from "@skipruntime/server";

export function startBadExternal(): Promise<SkipServer> {
  return runService({
    inputs: { items: new InputDefinition<string, string>() },
    resources: {},
    externalServices: {
      api: 42,
    },
    createGraph: () => ({}),
  });
}
