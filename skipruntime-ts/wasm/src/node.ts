import type {
  AllInputDefs,
  AllSharedCollections,
  ServiceInstance,
  ServiceOptions,
  SkipService,
} from "@skipruntime/core";
import { isEnvEnabled } from "@skipruntime/core/binding.js";

import { initServiceFor } from "./skipruntime_init.js";
import { environment as createEnvironment } from "../skipwasm-std/sk_node.js";

export async function initService<
  InputDefs extends AllInputDefs<InputDefs>,
  ResourceInputs extends AllSharedCollections<ResourceInputs>,
>(
  service: SkipService<InputDefs, ResourceInputs>,
  options?: ServiceOptions,
): Promise<ServiceInstance> {
  const resolvedOptions: ServiceOptions = {
    ...options,
    checkReducers:
      options?.checkReducers ??
      isEnvEnabled(process.env["SKIP_CHECK_REDUCERS"]),
  };
  return await initServiceFor(createEnvironment, service, resolvedOptions);
}
