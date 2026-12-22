import { test } from "@playwright/test";
import { setup, apitests } from "./apitests.js";
import { webcrypto as crypto } from "crypto";
import type { SKDB } from "skdb";

function runServer(
  t: {
    name: string;
    fun: (info: { root: SKDB; user: SKDB; user2: SKDB }) => unknown;
    check: (res: unknown) => void;
  },
  asWorker: boolean,
  suffix: string = "",
) {
  // eslint-disable-next-line no-empty-pattern
  test(t.name, async ({}, testInfo) => {
    test.setTimeout(60000);
    const dbSuffix =
      testInfo.retry > 0 ? `${suffix}_retry${testInfo.retry}` : suffix;
    const skdb = await setup(8110, crypto as Crypto, asWorker, dbSuffix);
    const res = await t.fun(skdb);
    t.check(res);
  });
}

apitests(false).forEach((t) => {
  runServer(t, false);
});
apitests(true).forEach((t) => {
  runServer(t, true, "_node_worker");
});
