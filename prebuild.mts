import * as fs from "node:fs";
import * as path from "node:path";
import { fileURLToPath } from "node:url";

const symlinks: Record<string, string> = {
  "skiplang-std": "./skiplang/prelude/ts/binding/src",
  "skipwasm-std": "./skiplang/prelude/ts/wasm/src",
  "skipwasm-worker": "./skiplang/prelude/ts/worker/src",
  "skipwasm-date": "./skiplang/skdate/ts/src",
  "skiplang-json": "./skiplang/skjson/ts/binding/src",
  "skipwasm-json": "./skiplang/skjson/ts/wasm/src",
};

const filename = fileURLToPath(import.meta.url);
const dirname = path.dirname(filename);

/**
 * Create/replace workspace source symlinks for the requested package names.
 *
 * @param packages - Set of symlink names to materialize in the current working directory.
 */
export function link(packages: ReadonlySet<string>): void {
  for (const [symlink, target] of Object.entries(symlinks)) {
    if (!packages.has(symlink)) continue;
    const rand = new Uint32Array(1);
    crypto.getRandomValues(rand);
    const tmp = `tmp${rand[0]!.toString(16)}`;
    fs.symlinkSync(path.resolve(dirname, target), tmp, "dir");
    fs.renameSync(tmp, symlink);
  }
}

if (process.argv.length <= 2) {
  const thisBin = process.argv[1] ?? "prebuild.mts";
  console.log(`Usage: ${thisBin} <workspace-package>...`);
  process.exit(0);
}

const packages = new Set(process.argv.slice(2));

link(packages);
