import assert from "node:assert/strict";
import { describe, it } from "node:test";
import {
  verifyReadmeTscClaims,
  verifyReadmeTscertClaims,
} from "./check-readme.ts";

const SAMPLE_README = `# Probes

## Positive Probes

| Probe | \`tsc --strict\` | TScert | Coverage |
| --- | --- | --- | --- |
| \`p01.ts\` | pass | verified | basic |

## Negative Probes

| Probe | \`tsc --strict\` | TScert | Fault |
| --- | --- | --- | --- |
| \`n01.ts\` | reject | refused (\`search\`) | bad input |
| \`n02.ts\` | pass (method bivariance) | refused (\`search\`) | bivariance |
| \`n06.ts\` | reject | refused (\`source\`) | source gate |
| \`n10.ts\` | pass (implicit index signature) | refused (\`search\`) | open record |
`;

void describe("verifyReadmeTscClaims", () => {
  void it("passes when every probe and verdict matches across TS versions", () => {
    const positives = ["p01.ts"];
    const negatives = ["n01.ts", "n02.ts", "n06.ts", "n10.ts"];

    assert.deepEqual(
      verifyReadmeTscClaims(
        SAMPLE_README,
        positives,
        negatives,
        new Set(["n01.ts", "n06.ts"]),
        5,
      ),
      [],
    );

    assert.deepEqual(
      verifyReadmeTscClaims(
        SAMPLE_README,
        positives,
        negatives,
        new Set(["n01.ts", "n06.ts"]),
        7,
      ),
      [],
    );
  });

  void it("fails on missing probes, stale rows, and mismatched tsc verdicts", () => {
    const errors = verifyReadmeTscClaims(
      SAMPLE_README,
      ["p01.ts", "p02.ts"],
      ["n01.ts", "n02.ts", "n10.ts"],
      new Set(["n02.ts", "n10.ts"]),
      6,
    );
    assert.ok(errors.some((e) => e.includes("`p02.ts` is missing")));
    assert.ok(
      errors.some((e) =>
        e.includes("stale negative table row for non-existent probe `n06.ts`"),
      ),
    );
    assert.ok(errors.some((e) => e.includes("`n01.ts` claims `reject`")));
    assert.ok(
      errors.some((e) =>
        e.includes("`n02.ts` claims `pass (method bivariance)`"),
      ),
    );
    assert.ok(
      errors.some((e) =>
        e.includes("`n10.ts` claims `pass (implicit index signature)`"),
      ),
    );
  });
});

void describe("verifyReadmeTscertClaims", () => {
  void it("passes when all TScert verdicts and refusal phases match", () => {
    const records = new Map([
      ["p01.ts", { status: "verified", phase: "check" }],
      ["n01.ts", { status: "unverified", phase: "search" }],
      ["n02.ts", { status: "unverified", phase: "search" }],
      ["n06.ts", { status: "unsupported", phase: "source" }],
      ["n10.ts", { status: "unverified", phase: "search" }],
    ]);
    assert.deepEqual(
      verifyReadmeTscertClaims(
        SAMPLE_README,
        ["p01.ts"],
        ["n01.ts", "n02.ts", "n06.ts", "n10.ts"],
        records,
      ),
      [],
    );
  });

  void it("fails when a claimed TScert refusal phase or verification verdict drifts", () => {
    const records = new Map([
      ["p01.ts", { status: "unverified", phase: "search" }],
      ["n01.ts", { status: "unsupported", phase: "source" }],
      ["n02.ts", { status: "unverified", phase: "search" }],
      ["n06.ts", { status: "unverified", phase: "search" }],
      ["n10.ts", { status: "unverified", phase: "search" }],
    ]);
    const errors = verifyReadmeTscertClaims(
      SAMPLE_README,
      ["p01.ts"],
      ["n01.ts", "n02.ts", "n06.ts", "n10.ts"],
      records,
    );
    assert.equal(errors.length, 3);
    assert.ok(errors[0]!.includes("`p01.ts` claims `verified`"));
    assert.ok(
      errors[1]!.includes("`n01.ts` claims TScert=`refused (`search`)`"),
    );
    assert.ok(
      errors[2]!.includes("`n06.ts` claims TScert=`refused (`source`)`"),
    );
  });
});
