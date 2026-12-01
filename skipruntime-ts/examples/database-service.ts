import {
  type EagerCollection,
  type Entry,
  type Json,
  type Resource,
  type SkipService,
  InputDefinition,
} from "@skipruntime/core";

export type User = {
  readonly name: string;
  readonly country: string;
  readonly [key: string]: Json | null;
};

type UsersInputs = {
  readonly users: InputDefinition<string, User>;
};

type UsersCollection = {
  readonly users: EagerCollection<string, User>;
};

export class UsersResource implements Resource<UsersCollection> {
  instantiate(collections: UsersCollection): EagerCollection<string, User> {
    return collections.users;
  }
}

export function serviceWithInitialData(
  users: Entry<string, User>[],
): SkipService<UsersInputs, UsersCollection> {
  return {
    inputs: { users: new InputDefinition(users) },
    resources: { users: UsersResource },
    createGraph: (ic) => ic,
  };
}
