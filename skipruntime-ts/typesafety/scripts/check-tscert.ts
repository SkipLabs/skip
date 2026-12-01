import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { verifyReadmeTscertClaims } from "./check-readme.ts";

const scriptsDir = path.dirname(fileURLToPath(import.meta.url));
const probesDir = path.resolve(scriptsDir, "..");
const repoRoot = path.resolve(scriptsDir, "../../..");

export interface TscertBatchRecord {
  readonly source: string;
  readonly status: string;
  readonly phase: string;
  readonly detail?: string;
}

export interface BatchEvaluation {
  readonly failures: string[];
  readonly phaseCounts: Map<string, number>;
  readonly recordsByName: Map<string, TscertBatchRecord>;
}

export interface SourceBatchSpec {
  readonly label: string;
  readonly cwdRel: string;
  readonly project: string;
  readonly files: readonly string[];
}

/**
 * Real repository source modules verified directly by TScert alongside the
 * `skipruntime-ts/typesafety/` probe suite. Every file listed here must return
 * `status === "verified"` at `phase === "check"`.
 */
export const VERIFIED_SOURCE_BATCHES: readonly SourceBatchSpec[] = [
  {
    label: "skipruntime-ts/examples",
    cwdRel: "skipruntime-ts/examples",
    project: "tsconfig.json",
    files: ["sum-service.ts", "groups-service.ts", "database-service.ts"],
  },
  {
    label: "skipruntime-ts/core",
    cwdRel: "skipruntime-ts/core",
    project: "tsconfig.json",
    files: ["src/brands.ts"],
  },
];

interface ExecError {
  readonly code?: string;
  readonly status?: number | null;
  readonly signal?: NodeJS.Signals | null;
  readonly stdout?: string | Buffer | null;
  readonly stderr?: string | Buffer | null;
}

function asText(value: string | Buffer | null | undefined): string {
  if (typeof value === "string") return value;
  if (Buffer.isBuffer(value)) return value.toString("utf8");
  return "";
}

function isBatchRecord(value: unknown): value is TscertBatchRecord {
  if (typeof value !== "object" || value === null) return false;
  const obj = value as Record<string, unknown>;
  return (
    typeof obj["source"] === "string" &&
    typeof obj["status"] === "string" &&
    typeof obj["phase"] === "string" &&
    (obj["detail"] === undefined || typeof obj["detail"] === "string")
  );
}

/**
 * Evaluate parsed JSONL records returned by `tscert --batch` against the
 * expected positive (`p*.ts`) and negative (`n*.ts`) probe lists.
 *
 * - Every positive probe must verify (`status === "verified"`, `phase === "check"`).
 * - Every negative probe must be refused (`status === "unverified"` or
 *   `status === "unsupported"`); tool errors (`"error"`) and timeouts
 *   (`"exhausted"`) are failures, not valid refusals.
 * - Every probe file must have a corresponding record.
 * @returns Failure messages and negative-probe refusal phase counts.
 */
export function evaluateBatchResults(
  positives: readonly string[],
  negatives: readonly string[],
  records: readonly unknown[],
): BatchEvaluation {
  const byName = new Map<string, TscertBatchRecord>();
  const failures: string[] = [];

  for (const record of records) {
    if (!isBatchRecord(record)) {
      failures.push(
        `Malformed TScert record (missing source/status/phase): ${JSON.stringify(record)}`,
      );
      continue;
    }
    const name = path.basename(record.source);
    if (byName.has(name)) {
      failures.push(`Duplicate TScert record for probe: ${name}`);
      continue;
    }
    byName.set(name, record);
  }

  for (const p of positives) {
    const key = path.basename(p);
    const rec = byName.get(key);
    if (!rec) {
      failures.push(`FAIL positive probe missing from TScert output: ${p}`);
      continue;
    }
    if (rec.status !== "verified" || rec.phase !== "check") {
      const detail = firstLines(rec.detail);
      failures.push(
        `FAIL positive probe ${p}: status=${rec.status} phase=${rec.phase}${detail ? ` (${detail})` : ""}`,
      );
    }
  }

  const phaseCounts = new Map<string, number>();
  for (const n of negatives) {
    const key = path.basename(n);
    const rec = byName.get(key);
    if (!rec) {
      failures.push(`FAIL negative probe missing from TScert output: ${n}`);
      continue;
    }
    if (rec.status !== "unverified" && rec.status !== "unsupported") {
      const detail = firstLines(rec.detail);
      failures.push(
        `FAIL negative probe ${n}: expected refusal (unverified/unsupported), got status=${rec.status} phase=${rec.phase}${detail ? ` (${detail})` : ""}`,
      );
      continue;
    }
    phaseCounts.set(rec.phase, (phaseCounts.get(rec.phase) ?? 0) + 1);
  }

  return { failures, phaseCounts, recordsByName: byName };
}

function firstLines(detail: string | undefined, maxLines = 3): string {
  if (typeof detail !== "string" || !detail.trim()) return "";
  return detail.trim().split(/\r?\n/).slice(0, maxLines).join(" | ");
}

function runTscertBatch(
  tscertBin: string,
  runRoot: string,
  cwd: string,
  files: readonly string[],
  project: string,
  allowExitOne: boolean,
): unknown[] {
  let stdout: string;
  try {
    stdout = execFileSync(
      tscertBin,
      ["--batch", ...files, "--project", project],
      {
        cwd,
        encoding: "utf8",
        maxBuffer: 64 * 1024 * 1024,
        env: {
          ...process.env,
          TSCERT_RUN_ROOT: runRoot,
        },
      },
    );
  } catch (err: unknown) {
    const execErr = err as ExecError;
    // `tscert --batch` exits 1 whenever any file in the batch is not
    // verified, which is expected when negative probes are included (and
    // still produces JSONL records on stdout so failures report clearly).
    if (execErr.status !== 1 || !allowExitOne) {
      if (execErr.status === 1 && asText(execErr.stdout).trim().length > 0) {
        stdout = asText(execErr.stdout);
      } else if (execErr.code === "ENOENT") {
        console.error(
          `FAIL TScert binary not found (${tscertBin}). Run via \`make check-tscert\` or \`bin/check-tscert.sh\`, or set TSCERT_BIN.`,
        );
        process.exit(1);
      } else {
        console.error(
          `FAIL TScert exited unexpectedly (status=${execErr.status}, signal=${execErr.signal}):\n${asText(execErr.stderr)}${asText(execErr.stdout)}`,
        );
        process.exit(execErr.status ?? 1);
      }
    } else {
      stdout = asText(execErr.stdout);
    }
  }

  const lines = stdout
    .split(/\r?\n/)
    .map((l) => l.trim())
    .filter((l) => l.length > 0);
  return lines.map((line, idx) => {
    try {
      return JSON.parse(line) as unknown;
    } catch (err: unknown) {
      const msg = err instanceof Error ? err.message : String(err);
      console.error(
        `FAIL invalid JSON on TScert output line ${idx + 1}: ${msg}\n${line}`,
      );
      process.exit(1);
    }
  });
}

if (
  process.argv[1] &&
  path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)
) {
  const files = readdirSync(probesDir)
    .filter((f) => f.endsWith(".ts"))
    .sort();
  const positives = files.filter((f) => f.startsWith("p"));
  const negatives = files.filter((f) => f.startsWith("n"));
  const probes = [...positives, ...negatives];

  if (probes.length === 0) {
    console.error("FAIL no type-safety probes found in " + probesDir);
    process.exit(1);
  }

  const tscertBin = process.env["TSCERT_BIN"] ?? "tscert";
  const runRoot = mkdtempSync(path.join(tmpdir(), "skip-tscert-runs-"));

  try {
    const records = runTscertBatch(
      tscertBin,
      runRoot,
      probesDir,
      probes,
      "tsconfig.json",
      true,
    );

    const { failures, phaseCounts, recordsByName } = evaluateBatchResults(
      positives,
      negatives,
      records,
    );

    const readmeText = readFileSync(path.join(probesDir, "README.md"), "utf8");
    const readmeErrors = verifyReadmeTscertClaims(
      readmeText,
      positives,
      negatives,
      recordsByName,
    );

    const sourceFailures: string[] = [];
    let verifiedModules = 0;
    for (const batch of VERIFIED_SOURCE_BATCHES) {
      const batchCwd = path.join(repoRoot, batch.cwdRel);
      const batchRecords = runTscertBatch(
        tscertBin,
        runRoot,
        batchCwd,
        batch.files,
        batch.project,
        false,
      );
      const batchResult = evaluateBatchResults(batch.files, [], batchRecords);
      for (const f of batchResult.failures) {
        sourceFailures.push(`[${batch.label}] ${f}`);
      }
      verifiedModules += batch.files.length;
    }

    const allFailures = [
      ...failures,
      ...readmeErrors.map((err) => `FAIL ${err}`),
      ...sourceFailures,
    ];

    if (allFailures.length > 0) {
      for (const failure of allFailures) {
        console.error(failure);
      }
      process.exit(1);
    }

    const breakdown = [...phaseCounts.entries()]
      .sort(([a], [b]) => a.localeCompare(b))
      .map(([phase, count]) => `${count} ${phase}`)
      .join(", ");
    console.log(
      `typesafety TScert OK (${positives.length}/${positives.length} positives verified, ${negatives.length}/${negatives.length} negatives refused: ${breakdown}; ${verifiedModules}/${verifiedModules} repository modules verified; README verified)`,
    );
  } finally {
    rmSync(runRoot, { recursive: true, force: true });
  }
}
