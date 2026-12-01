import { execFileSync } from "node:child_process";
import { readdirSync, readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { verifyReadmeTscClaims } from "./check-readme.ts";

const scriptsDir = path.dirname(fileURLToPath(import.meta.url));
const probesDir = path.resolve(scriptsDir, "..");

const files = readdirSync(probesDir)
  .filter((f) => f.endsWith(".ts"))
  .sort();

const positives = files.filter((f) => f.startsWith("p"));
const negatives = files.filter((f) => f.startsWith("n"));

// Negative probes that pass under plain `tsc` due to TypeScript's bivariant
// interface method checking (Mapper/Reducer/LazyCompute/Resource are kept as
// methods for `this`-receiver soundness) or implicit index signatures on
// object type aliases; all of them are refused by TScert.
const tscAllowedNegatives = new Set([
  "n02-extra-resource-field.ts",
  "n03-narrow-mapper-on-json.ts",
  "n04-narrow-reducer-on-json.ts",
  "n09-default-inputdef-to-narrow.ts",
  "n09b-explicit-json-inputdef-to-narrow.ts",
  "n10-open-resources-param.ts",
]);

interface ExecError {
  status?: number | null;
  stdout?: string | Buffer | null;
  stderr?: string | Buffer | null;
}

function asText(value: string | Buffer | null | undefined): string {
  if (typeof value === "string") return value;
  if (Buffer.isBuffer(value)) return value.toString("utf8");
  return "";
}

function detectTsMajor(cwd: string): number {
  const versionOutput = execFileSync("npx", ["tsc", "--version"], {
    cwd,
    encoding: "utf8",
  }).trim();
  const m = /Version\s+(\d+)\./.exec(versionOutput);
  if (!m?.[1]) {
    throw new Error(`Could not parse tsc version: ${versionOutput}`);
  }
  return Number(m[1]);
}

const tsMajor = detectTsMajor(probesDir);

let stdout: string;
try {
  stdout = execFileSync(
    "npx",
    [
      "tsc",
      "-p",
      "tsconfig.json",
      "--incremental",
      "false",
      "--pretty",
      "false",
    ],
    {
      cwd: probesDir,
      encoding: "utf8",
    },
  );
} catch (err: unknown) {
  const execErr = err as ExecError;
  stdout = asText(execErr.stdout) + asText(execErr.stderr);
  // tsc exits 1 (diagnostics with outputs skipped) or 2 (diagnostics with no outputs)
  if (execErr.status !== 1 && execErr.status !== 2) {
    console.error(stdout);
    process.exit(execErr.status ?? 1);
  }
}

const errorFiles = new Set<string>();
for (const line of stdout.split(/\r?\n/)) {
  const m = /^([^(\s]+\.ts)\(\d+,\d+\): error TS\d+:/.exec(line);
  if (m?.[1]) {
    errorFiles.add(path.basename(m[1]));
  }
}

let failed = false;

for (const p of positives) {
  if (errorFiles.has(p)) {
    console.error(`FAIL positive probe had type errors: ${p}`);
    failed = true;
  }
}

for (const n of negatives) {
  if (tscAllowedNegatives.has(n)) continue;
  if (!errorFiles.has(n)) {
    console.error(`FAIL negative probe was unexpectedly accepted by tsc: ${n}`);
    failed = true;
  }
}

const readmeText = readFileSync(path.join(probesDir, "README.md"), "utf8");
const readmeErrors = verifyReadmeTscClaims(
  readmeText,
  positives,
  negatives,
  errorFiles,
  tsMajor,
);
for (const err of readmeErrors) {
  console.error(`FAIL ${err}`);
  failed = true;
}

if (failed) {
  console.error("\n--- tsc output ---\n" + stdout);
  process.exit(1);
}

console.log(
  `typesafety probes OK (${positives.length} positives passed, ${negatives.length - tscAllowedNegatives.size} required tsc negatives rejected; ${tscAllowedNegatives.size} TScert-enforced negatives; README verified for TS ${tsMajor}.x)`,
);
