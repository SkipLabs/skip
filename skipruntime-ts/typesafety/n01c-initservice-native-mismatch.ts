import {
  type EagerCollection,
  type Resource,
  type ServiceInstance,
  InputDefinition,
} from "@skipruntime/core";
import { initService } from "@skipruntime/native";

type StrInputs = {
  readonly names: EagerCollection<string, string>;
};

class Names implements Resource<StrInputs> {
  instantiate(ic: StrInputs): EagerCollection<string, string> {
    return ic.names;
  }
}

export function startBadNative(): Promise<ServiceInstance> {
  return initService({
    inputs: { names: new InputDefinition<string, number>([["a", [1]]]) },
    resources: { names: Names },
    createGraph: (ic) => ic,
  });
}
