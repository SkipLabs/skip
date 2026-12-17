import * as assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import * as fs from "node:fs";
import * as path from "node:path";
import { describe, it } from "node:test";
import { fileURLToPath } from "node:url";
import {
  InputDefinition,
  SkipError,
  type EagerCollection,
  type Json,
  type Resource,
  type SkipService,
} from "@skipruntime/core";
import { initService, resolveRuntime } from "../src/node.js";
import { resolveRuntime as resolveBrowserRuntime } from "../src/browser.js";
import type { InitServiceFn, RuntimeBackend } from "../src/types.js";

class EchoResource
  implements Resource<{ items: EagerCollection<string, number> }>
{
  instantiate(collections: {
    items: EagerCollection<string, number>;
  }): EagerCollection<string, number> {
    return collections.items;
  }
}

function makeMinimalService(): SkipService<
  { items: InputDefinition<string, number> },
  { items: EagerCollection<string, number> }
> {
  return {
    inputs: {
      items: new InputDefinition<string, number>([["a", [1]]]),
    },
    resources: {
      echo: EchoResource,
    },
    createGraph: (inputs) => ({
      items: inputs.items,
    }),
  };
}

function makeModuleNotFoundError(msg: string): Error & { code: string } {
  return Object.assign(new Error(msg), { code: "ERR_MODULE_NOT_FOUND" });
}

void describe("@skiplabs/skip unified runtime entry point", () => {
  void it("resolves native under auto and falls back to wasm only when native module is missing", async () => {
    const autoRes = await resolveRuntime("auto");
    assert.ok(["native", "wasm"].includes(autoRes.backend));

    const fakeInit = (() =>
      Promise.reject(new SkipError("stub"))) as unknown as InitServiceFn;
    const preferNative = await resolveRuntime("auto", {
      loadNative: () => Promise.resolve({ initService: fakeInit }),
    });
    assert.equal(preferNative.backend, "native");

    const fallbackRes = await resolveRuntime("auto", {
      loadNative: () =>
        Promise.reject(makeModuleNotFoundError("native addon not installed")),
    });
    assert.equal(fallbackRes.backend, "wasm");

    await assert.rejects(
      resolveRuntime("auto", {
        loadNative: () => Promise.reject(new SkipError("ABI mismatch")),
      }),
      /ABI mismatch/,
    );

    // ENOENT during native init must not be misclassified as missing native addon.
    await assert.rejects(
      resolveRuntime("auto", {
        loadNative: () =>
          Promise.reject(
            Object.assign(new Error("ENOENT: no such file '/etc/skip.conf'"), {
              code: "ENOENT",
            }),
          ),
      }),
      /skip\.conf/,
    );

    // Missing transitive dependency inside @skipruntime/native must propagate, not fall back.
    await assert.rejects(
      resolveRuntime("auto", {
        loadNative: () =>
          Promise.reject(
            makeModuleNotFoundError(
              "Cannot find package '@skipruntime/core' imported from /app/node_modules/@skipruntime/native/dist/index.js",
            ),
          ),
      }),
      /@skipruntime\/core/,
    );

    await assert.rejects(
      resolveRuntime("auto", {
        loadNative: () =>
          Promise.reject(makeModuleNotFoundError("native missing")),
        loadWasm: () => Promise.reject(new SkipError("wasm failed")),
      }),
      AggregateError,
    );

    const wasmRes = await resolveRuntime("wasm");
    assert.equal(wasmRes.backend, "wasm");

    await assert.rejects(
      resolveRuntime("native", {
        loadNative: () => Promise.reject(new SkipError("missing addon")),
      }),
      /missing addon/,
    );

    await assert.rejects(resolveRuntime("bogus" as RuntimeBackend), SkipError);
  });

  void it("browser entry point always selects wasm and rejects native or unknown backend with SkipError", async () => {
    const autoRes = await resolveBrowserRuntime("auto");
    assert.equal(autoRes.backend, "wasm");
    const wasmRes = await resolveBrowserRuntime("wasm");
    assert.equal(wasmRes.backend, "wasm");

    await assert.rejects(resolveBrowserRuntime("native"), SkipError);
    await assert.rejects(
      resolveBrowserRuntime("bogus" as RuntimeBackend),
      SkipError,
    );
  });

  void it("exposes legacy browser entry and restricts publish files to dist/src", () => {
    const pkgDir = path.resolve(
      path.dirname(fileURLToPath(import.meta.url)),
      "../..",
    );
    const pkg = JSON.parse(
      fs.readFileSync(path.join(pkgDir, "package.json"), "utf8"),
    ) as {
      main?: string;
      browser?: string;
      files?: string[];
    };
    assert.equal(pkg.main, "./dist/src/node.js");
    assert.equal(pkg.browser, "./dist/src/browser.js");
    assert.deepEqual(pkg.files, ["dist/src"]);

    const packJson = JSON.parse(
      execFileSync("npm", ["pack", "--dry-run", "--json"], {
        cwd: pkgDir,
        encoding: "utf8",
      }),
    ) as [{ files: { path: string }[] }];
    const paths = packJson[0].files.map((f) => f.path);
    assert.ok(paths.includes("dist/src/browser.js"));
    assert.ok(paths.includes("dist/src/node.js"));
    assert.ok(!paths.some((p) => p.startsWith("dist/test/")));
    assert.ok(!paths.some((p) => p.startsWith("test/")));
    assert.ok(!paths.some((p) => p.startsWith("src/")));
    assert.ok(!paths.includes("tsconfig.json"));
    assert.ok(!paths.includes("eslint.config.js"));
    assert.ok(!paths.includes("tsconfig.tsbuildinfo"));
  });

  void it("runs a reactive service through unified initService on both auto and wasm", async () => {
    for (const backend of ["auto", "wasm"] as const) {
      const instance = await initService(makeMinimalService(), { backend });
      try {
        const all = await instance.getAll("echo", {} as Json);
        assert.deepEqual(all, [["a", [1]]]);
        await instance.update("items", [["b", [2]]]);
        const updated = await instance.getArray("echo", "b", {} as Json);
        assert.deepEqual(updated, [2]);
      } finally {
        await instance.close();
      }
    }
  });
});
