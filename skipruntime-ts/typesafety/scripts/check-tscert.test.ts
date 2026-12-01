import assert from "node:assert/strict";
import { describe, it } from "node:test";
import { evaluateBatchResults } from "./check-tscert.ts";

void describe("evaluateBatchResults", () => {
  void it("passes when all positives verify and all negatives are refused at search or source", () => {
    const { failures, phaseCounts } = evaluateBatchResults(
      ["p01.ts", "p02.ts"],
      ["n01.ts", "n02.ts"],
      [
        {
          source: "skipruntime-ts/typesafety/p01.ts",
          status: "verified",
          phase: "check",
        },
        {
          source: "skipruntime-ts/typesafety/p02.ts",
          status: "verified",
          phase: "check",
        },
        {
          source: "skipruntime-ts/typesafety/n01.ts",
          status: "unverified",
          phase: "search",
        },
        {
          source: "skipruntime-ts/typesafety/n02.ts",
          status: "unsupported",
          phase: "source",
        },
      ],
    );
    assert.deepEqual(failures, []);
    assert.equal(phaseCounts.get("search"), 1);
    assert.equal(phaseCounts.get("source"), 1);
  });

  void it("fails when a positive probe is unverified or errors", () => {
    const { failures } = evaluateBatchResults(
      ["p01.ts"],
      [],
      [
        {
          source: "p01.ts",
          status: "unverified",
          phase: "search",
          detail: "evidence search failed",
        },
      ],
    );
    assert.equal(failures.length, 1);
    assert.match(
      failures[0]!,
      /FAIL positive probe p01\.ts: status=unverified/,
    );
  });

  void it("fails when a negative probe verifies, errors, or is exhausted", () => {
    const { failures } = evaluateBatchResults(
      [],
      ["n01.ts", "n02.ts", "n03.ts"],
      [
        { source: "n01.ts", status: "verified", phase: "check" },
        {
          source: "n02.ts",
          status: "error",
          phase: "check",
          detail: "tool failure",
        },
        {
          source: "n03.ts",
          status: "exhausted",
          phase: "search",
          detail: "timeout",
        },
      ],
    );
    assert.equal(failures.length, 3);
    assert.match(failures[0]!, /n01\.ts.*status=verified/);
    assert.match(failures[1]!, /n02\.ts.*status=error/);
    assert.match(failures[2]!, /n03\.ts.*status=exhausted/);
  });

  void it("fails when a probe is missing from batch output", () => {
    const { failures } = evaluateBatchResults(
      ["p01.ts"],
      ["n01.ts"],
      [{ source: "p01.ts", status: "verified", phase: "check" }],
    );
    assert.equal(failures.length, 1);
    assert.match(failures[0]!, /negative probe missing.*n01\.ts/);
  });

  void it("fails on malformed records missing required fields", () => {
    const { failures } = evaluateBatchResults(["p01.ts"], [], [{ foo: 1 }]);
    assert.equal(failures.length, 2);
    assert.match(failures[0]!, /Malformed TScert record/);
    assert.match(failures[1]!, /positive probe missing.*p01\.ts/);
  });
});
