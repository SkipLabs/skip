import assert from "node:assert/strict";
import { describe, it } from "node:test";
import { auditInvariants } from "./check-invariants.ts";

void describe("auditInvariants", () => {
  void it("accepts internal // INVARIANT: comments on top-level and interface declarations", () => {
    const src = `
      /**
       * Nominal base (user-facing JSDoc).
       */
      // INVARIANT: Real Symbol brand + sealed constructor.
      export abstract class AbstractEagerCollection {}

      export interface Mapper<K1, V1, K2, V2> {
        /** Docs for mapEntry. */
        // INVARIANT: Keep as a method for \`this\`-receiver soundness.
        mapEntry(key: K1, values: V1): Iterable<[K2, V2]>;
      }

      // INVARIANT: Keep const type parameter for literal tuples.
      export function asFollower<const E extends readonly string[]>(): E {
        return [] as unknown as E;
      }
    `;
    assert.deepEqual(
      auditInvariants("api.ts", src, [
        "AbstractEagerCollection",
        "Mapper.mapEntry",
        "asFollower",
      ]),
      [],
    );
  });

  void it("rejects INVARIANT placed inside user-visible JSDoc docstrings", () => {
    const src = `
      /**
       * Nominal base.
       * INVARIANT: Should not leak into TypeDoc or emitted .d.ts.
       */
      export abstract class AbstractEagerCollection {}
    `;
    const errors = auditInvariants("api.ts", src, ["AbstractEagerCollection"]);
    assert.equal(errors.length, 2);
    assert.match(errors[0]!, /must be an internal `\/\/` comment/);
    assert.match(
      errors[1]!,
      /AbstractEagerCollection.*missing an internal `\/\/ INVARIANT:`/,
    );
  });

  void it("rejects declarations whose INVARIANT comment was removed", () => {
    const src = `
      /** Nominal base without invariant tag. */
      export abstract class AbstractEagerCollection {}

      export interface Mapper<K1, V1, K2, V2> {
        mapEntry(key: K1, values: V1): Iterable<[K2, V2]>;
      }
    `;
    const errors = auditInvariants("api.ts", src, [
      "AbstractEagerCollection",
      "Mapper.mapEntry",
    ]);
    assert.equal(errors.length, 2);
    assert.match(
      errors[0]!,
      /AbstractEagerCollection.*missing an internal `\/\/ INVARIANT:`/,
    );
    assert.match(
      errors[1]!,
      /Mapper\.mapEntry.*missing an internal `\/\/ INVARIANT:`/,
    );
  });

  void it("does not accept an INVARIANT comment separated by unrelated code", () => {
    const src = `
      // INVARIANT: Only applies to foo.
      export type Foo = string;

      export type Bar = number;
    `;
    const errors = auditInvariants("api.ts", src, ["Foo", "Bar"]);
    assert.equal(errors.length, 1);
    assert.match(errors[0]!, /Bar.*missing an internal `\/\/ INVARIANT:`/);
  });

  void it("reports missing declarations explicitly", () => {
    const src = `export type SomethingElse = string;`;
    const errors = auditInvariants("api.ts", src, [
      "AllInputDefs",
      "Mapper.mapEntry",
    ]);
    assert.equal(errors.length, 2);
    assert.match(errors[0]!, /AllInputDefs.*not found/);
    assert.match(errors[1]!, /Mapper\.mapEntry.*not found/);
  });
});
