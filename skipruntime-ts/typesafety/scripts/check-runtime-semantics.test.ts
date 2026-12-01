import assert from "node:assert/strict";
import { describe, it } from "node:test";
import { auditRuntimeSemantics } from "./check-runtime-semantics.ts";

void describe("auditRuntimeSemantics", () => {
  void it("accepts method syntax, real symbol brands, and sealed constructors", () => {
    const src = `
      export abstract class AbstractEagerCollection {
        readonly [eagerCollectionBrand]: typeof eagerCollectionBrand = eagerCollectionBrand;
        protected constructor(_seal: typeof eagerCollectionBrand) {}
      }
      export interface Mapper<K1, V1, K2, V2> {
        mapEntry(key: K1, values: Values<V1>, context: Context): Iterable<[K2, V2]>;
      }
      export interface Reducer<V, A> {
        initial: A | null;
        add(accum: A | null, value: V): A;
        remove(accum: A, value: V): A | null;
      }
      export interface LazyCompute<K, V> {
        compute(self: LazyCollection<K, V>, key: K, context: Context): Iterable<V>;
      }
      export interface Resource<C> {
        instantiate(collections: C, context: Context): AbstractEagerCollection;
      }
      // Comments mentioning [Symbol.iterator]?: never or declare readonly [brand]: never are ignored.
      export type AllInputDefs<T> = {
        readonly [K in keyof T & string]: AbstractInputDefinition;
      };
      export type EmptyLazies = { readonly lazies?: { readonly [K in never]: never } };
    `;
    const errors = auditRuntimeSemantics("test.ts", src);
    assert.deepEqual(errors, []);
  });

  void it("rejects function-typed property rewrites on reactive callback interfaces", () => {
    const src = `
      export interface Mapper<K1, V1, K2, V2> {
        readonly mapEntry: (key: K1, values: Values<V1>, context: Context) => Iterable<[K2, V2]>;
      }
      export interface Reducer<V, A> {
        initial: A | null;
        readonly add: (accum: A | null, value: V) => A;
        remove(accum: A, value: V): A | null;
      }
      export interface Resource<C> {
        readonly instantiate: (collections: C, context: Context) => AbstractEagerCollection;
      }
    `;
    const errors = auditRuntimeSemantics("api.ts", src);
    assert.equal(errors.length, 3);
    assert.match(errors[0]!, /Mapper\.mapEntry.*method/);
    assert.match(errors[1]!, /Reducer\.add.*method/);
    assert.match(errors[2]!, /Resource\.instantiate.*method/);
  });

  void it("rejects optional-never symbol exclusions on open records", () => {
    const src = `
      export type AllInputDefs<T> = {
        readonly [K in keyof T]: AbstractInputDefinition;
      } & { readonly [Symbol.iterator]?: never };
    `;
    const errors = auditRuntimeSemantics("api.ts", src);
    assert.equal(errors.length, 1);
    assert.match(errors[0]!, /Symbol\.iterator/);
  });

  void it("rejects phantom never properties on classes and interfaces", () => {
    const src = `
      export abstract class AbstractEagerCollection {
        declare readonly [eagerCollectionBrand]: never;
        protected constructor(_seal: typeof eagerCollectionBrand) {}
      }
    `;
    const errors = auditRuntimeSemantics("api.ts", src);
    assert.ok(errors.some((e) => e.includes("uninhabited `never` property")));
    assert.ok(errors.some((e) => e.includes("real runtime symbol brand")));
  });

  void it("rejects unsealed or zero-arg constructors on nominal abstract bases", () => {
    const missingCtor = `
      export abstract class AbstractEagerCollection {
        readonly [eagerCollectionBrand]: typeof eagerCollectionBrand = eagerCollectionBrand;
      }
    `;
    assert.ok(
      auditRuntimeSemantics("api.ts", missingCtor).some((e) =>
        e.includes("explicit sealed"),
      ),
    );

    const publicCtor = `
      export abstract class AbstractLazyCollection {
        readonly [lazyCollectionBrand]: typeof lazyCollectionBrand = lazyCollectionBrand;
        constructor(_seal: typeof lazyCollectionBrand) {}
      }
    `;
    assert.ok(
      auditRuntimeSemantics("api.ts", publicCtor).some((e) =>
        e.includes("must be `protected` or `private`"),
      ),
    );

    const zeroArgProtectedCtor = `
      export abstract class AbstractInputDefinition {
        readonly [inputDefinitionBrand]: typeof inputDefinitionBrand = inputDefinitionBrand;
        protected constructor() {}
      }
    `;
    assert.ok(
      auditRuntimeSemantics("api.ts", zeroArgProtectedCtor).some((e) =>
        e.includes("non-optional seal parameter"),
      ),
    );

    const optionalSealCtor = `
      export abstract class AbstractInputDefinition {
        readonly [inputDefinitionBrand]: typeof inputDefinitionBrand = inputDefinitionBrand;
        protected constructor(_seal?: typeof inputDefinitionBrand) {}
      }
    `;
    assert.ok(
      auditRuntimeSemantics("api.ts", optionalSealCtor).some((e) =>
        e.includes("non-optional seal parameter"),
      ),
    );
  });

  void it("ignores forbidden patterns inside strings and comments", () => {
    const src = `
      /*
       * [Symbol.iterator]?: never
       * declare readonly [brand]: never;
       */
      const doc = "[Symbol.iterator]?: never";
      const tpl = \`readonly [Symbol.asyncIterator]?: never\`;
    `;
    assert.deepEqual(auditRuntimeSemantics("doc.ts", src), []);
  });
});
