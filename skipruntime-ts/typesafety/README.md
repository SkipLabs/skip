# Skip Service API Type-Safety Probes

Positive and negative TypeScript probes exercising the `SkipService<InputDefs, ResourceInputs>` API (`InputCollections`, `AllInputDefs`, `AllSharedCollections`, `ResourceClass<ResourceInputs, Json>`, `asLeader`, `asFollower`, `initService`, `ServiceInstance`, `Watermark`, `SubscriptionID`, and sealed nominal abstract bases).

This directory is excluded from npm workspaces because the negative probes intentionally violate type safety:
- `bin/check-ts.sh` runs `npm run typecheck` and `npm run lint` (`tsc -p scripts/tsconfig.json`, `scripts/check.ts`, `scripts/check-runtime-semantics.ts`, `scripts/check-invariants.ts`, their unit tests, and ESLint over `scripts/`) to verify that all positive probes compile cleanly, all `tsc`-enforced negative probes fail type-checking, JS runtime-semantics invariants hold on type-level encodings, inline `// INVARIANT:` comments remain intact, and the `tsc` column in the tables below matches the live `tsc` run.
- `bin/check-tscert.sh` (`make check-tscert`, run by the CircleCI `check-ts` job) installs the commit-pinned `@cristianoc/tscert` CLI from the isolated lockfile in `skipruntime-ts/typesafety/tscert/` and runs `npm run typecheck:tscert` (`node scripts/check-tscert.ts`) to verify all positive probes, confirm all negative probes are refused, and drift-check the TScert column in the tables below against the live run.

The CI `check-ts` job (`make check-ts` + `make check-tscert`) is the live source of truth for the tables below; `scripts/check.ts` and `scripts/check-tscert.ts` fail CI if any probe is missing or if any verdict disagrees with the actual run.

## Positive Probes

Every positive probe passes `tsc --strict` and verifies (`check`) under [TScert](https://github.com/cristianoc/TScert/pull/439).

Note on `p05`/`p05b`/`p06`: when defining a service as a standalone unannotated `const service = { ... }` (rather than inline in `runService({ ... })`), TypeScript has no contextual type for `createGraph`, so `createGraph`'s parameter and return types must be annotated explicitly.

| Probe | `tsc --strict` | TScert | Coverage |
| --- | --- | --- | --- |
| `p01-matched-inferred.ts` | pass | verified | Inferred `runService`, pass-through `(ic) => ic`, `Resource.instantiate` and `Mapper.mapEntry` omitting `_context` |
| `p02-derived-graph.ts` | pass | verified | `Mapper`, `LazyCompute`, `Reducer`, runtime-validated `Resource(params: Json)`, and indexed `JsonObject` record |
| `p03-asleader-asfollower.ts` | pass | verified | `asLeader`, `asFollower` with `collections`, and `asFollower` with `lazies` |
| `p04-initservice.ts` | pass | verified | `@skipruntime/wasm` `initService`, `ServiceInstance.subscribe`/`unsubscribe`/`reload`, `Watermark`, and `SubscriptionID` |
| `p04b-initservice-native.ts` | pass | verified | `@skipruntime/native` `initService`, `ServiceInstance.subscribe`/`unsubscribe`/`reload`, `Watermark`, and `SubscriptionID` |
| `p05-unannotated-const-service.ts` | pass | verified | Function-local unannotated `const service` passed to `asLeader` and `asFollower` |
| `p05b-unannotated-module-const-service.ts` | pass | verified | Module-level unannotated `const service` passed to `asLeader` and `asFollower` |
| `p06-collection-named-length.ts` | pass | verified | Collection legitimately named `length` accepted in `InputDefs` and `ResourceInputs` (arrays rejected via `keyof T & string`) |
| `p07-asfollower-empty-resource-inputs.ts` | pass | verified | `asFollower` with `collections: []` on `SkipService<Record<string, never>, Record<string, never>>` |
| `p08-external-service-and-broker.ts` | pass | verified | `SkipService.externalServices` with `PolledExternalService`, `Context.useExternalResource`, `EagerCollection.merge`, and `SkipServiceBroker` |
| `p09-async-function.ts` | pass | verified | `AsyncFunction<K, V \| null>`, `Context.asyncCall` with `readonly DepSafe[]` params, and `DepSafeOf<V>` result |

## Negative Probes

Every negative probe is refused under TScert (either in Lean proof `search` or at the `source` gate). Under `tsc --strict` (verified across TS 5.7–7.0):
- Probes marked `reject` fail type-checking across TypeScript 5.7–7.0 (enforced by `scripts/check.ts`).
- Probes marked `pass (method bivariance)` pass plain `tsc` because `Mapper`, `Reducer`, `LazyCompute`, and `Resource` keep method syntax for `this`-receiver soundness (and `tsc` checks interface methods bivariantly); TScert refuses all of them in Lean.
- Probes marked `pass (implicit index signature)` pass plain `tsc` because TypeScript grants implicit index signatures to object type aliases; TScert refuses them in Lean.

| Probe | `tsc --strict` | TScert | Fault |
| --- | --- | --- | --- |
| `n01a-input-type-mismatch-annotated.ts` | reject | refused (`search`) | `InputDefinition<string, number>` into annotated `EagerCollection<string, string>` `createGraph` |
| `n01b-input-type-mismatch-inferred.ts` | reject | refused (`search`) | `InputDefinition<string, number>` flowing via `(ic) => ic` into `Resource<{ names: EagerCollection<string, string> }>` |
| `n01c-initservice-native-mismatch.ts` | reject | refused (`search`) | `InputDefinition<string, number>` into `Resource<{ names: EagerCollection<string, string> }>` via `@skipruntime/native` `initService` |
| `n02-extra-resource-field.ts` | pass (method bivariance) | refused (`search`) | Resource reading `c.extra` absent from `createGraph` output |
| `n03-narrow-mapper-on-json.ts` | pass (method bivariance) | refused (`search`) | `Mapper<string, number, ...>` applied to `EagerCollection<string, Json>` |
| `n04-narrow-reducer-on-json.ts` | pass (method bivariance) | refused (`search`) | `Reducer<number, number>` applied to `EagerCollection<string, Json>` |
| `n05-non-inputdef.ts` | reject | refused (`search`) | Non-`InputDefinition` value (`42`) in `inputs` |
| `n06-non-collection-output.ts` | reject | refused (`source`) | Non-collection output (`{ count: 42 }`) with `Resource<{ count: number }>` |
| `n06b-non-collection-output-bare.ts` | reject | refused (`search`) | Non-collection output (`{ count: 42 }`) with empty `resources` |
| `n07-unvalidated-resource-params.ts` | reject | refused (`search`) | Resource constructor requiring narrow `{ userId: number }` instead of `Json` |
| `n08-asfollower-typo.ts` | reject | refused (`search`) | Unknown collection name in `asFollower(..., { collections: ["typo_not_names"] })` |
| `n08b-asfollower-lazy-in-collections.ts` | reject | refused (`search`) | Lazy collection name placed in `asFollower` `collections` instead of `lazies` |
| `n08c-asfollower-wrong-lazy-type.ts` | reject | refused (`search`) | `asFollower` `lazies` factory returning mismatched `LazyCollection<K, V>` |
| `n08d-asfollower-missing-eager.ts` | reject | refused (`search`) | `asFollower` `collections` omitting an eager shared collection |
| `n08e-asfollower-empty-collections.ts` | reject | refused (`search`) | `asFollower` with `collections: []` on a service with an eager shared collection |
| `n08f-asfollower-sentinel-bypass.ts` | reject | refused (`search`) | Passing `missingEagerCollections: "ages"` cannot bypass the uninhabited branded `FollowerCoverage` sentinel |
| `n09-default-inputdef-to-narrow.ts` | pass (method bivariance) | refused (`search`) | Default `new InputDefinition()` (`Json`) flowing into narrow `Resource` |
| `n09b-explicit-json-inputdef-to-narrow.ts` | pass (method bivariance) | refused (`search`) | Explicit `new InputDefinition<Json, Json>()` flowing into narrow `Resource` |
| `n10-open-resources-param.ts` | pass (implicit index signature) | refused (`search`) | Open record parameter passed as `resources` (may hold extra non-`ResourceClass` keys at runtime) |
| `n11-custom-abstract-inputdef.ts` | reject | refused (`search`) | Non-`InputDefinition` `AbstractInputDefinition` maps to `AbstractEagerCollection` (not `never`) in `InputCollections` |
| `n12-brand-fake.ts` | reject | refused (`search`) | Structural look-alike objects assigned to the nominal `AbstractInputDefinition` / `AbstractEagerCollection` / `AbstractLazyCollection` |
| `n12b-brand-subclass.ts` | reject | refused (`source`) | External subclasses of `AbstractEagerCollection` / `AbstractLazyCollection` / `AbstractInputDefinition` rejected via sealed protected constructors |
| `n13-array-inputs.ts` | reject | refused (`source`) | Array-typed `InputDefs` (`inputs: [...]`) or `ResourceInputs` rejected via `keyof T & string` |
| `n14-optional-collection.ts` | reject | refused (`source`) | Optional `?` properties in `InputDefs` or `ResourceInputs` rejected via `keyof T & string` |
| `n15-bad-external-service.ts` | reject | refused (`search`) | Non-`ExternalService` value (`42`) in `SkipService.externalServices` |
| `n16-async-function-non-depsafe-param.ts` | reject | refused (`search`) | Non-`DepSafe` plain object passed as constructor param to `Context.asyncCall` |
| `n17-async-function-key-mismatch.ts` | reject | refused (`search`) | Key type mismatch (`string` into `AsyncFunction<number, number>`) in `Context.asyncCall` |

## Verified Repository Modules

In addition to the probes above, `scripts/check-tscert.ts` runs TScert directly on real repository service and core modules (every file must return `verified` at `check`):

- `skipruntime-ts/examples/sum-service.ts` (imported by `examples/sum.ts`)
- `skipruntime-ts/examples/groups-service.ts` (imported by `examples/groups.ts`)
- `skipruntime-ts/examples/database-service.ts` (imported by `examples/database.ts`)
- `skipruntime-ts/core/src/brands.ts`
