import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const dir = path.dirname(fileURLToPath(import.meta.url));

/**
 * Evaluate parsed JSONL records returned by `tscert --batch` against the
 * expected positive (`p*.ts`) and negative (`n*.ts`) probe lists.
 *
 * - Every positive probe must verify (`status === "verified"`, `phase === "check"`).
 * - Every negative probe must be refused (`status === "unverified"` or
 *   `status === "unsupported"`); tool errors (`"error"`) and timeouts
 *   (`"exhausted"`) are failures, not valid refusals.
 * - Every probe file must have a corresponding record.
 */
export function evaluateBatchResults(positives, negatives, records) {
  const byName = new Map();
  const failures = [];

  for (const record of records) {
    if (!record || typeof record.source !== "string") {
      failures.push(
        `Malformed TScert record (missing source): ${JSON.stringify(record)}`,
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
    const rec = byName.get(p);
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

  const phaseCounts = new Map();
  for (const n of negatives) {
    const rec = byName.get(n);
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

  return { failures, phaseCounts };
}

function firstLines(detail, maxLines = 3) {
  if (typeof detail !== "string" || !detail.trim()) return "";
  return detail.trim().split(/\r?\n/).slice(0, maxLines).join(" | ");
}

if (
  process.argv[1] &&
  path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)
) {
  const files = readdirSync(dir)
    .filter((f) => f.endsWith(".ts"))
    .sort();
  const positives = files.filter((f) => f.startsWith("p"));
  const negatives = files.filter((f) => f.startsWith("n"));
  const probes = [...positives, ...negatives];

  if (probes.length === 0) {
    console.error("FAIL no type-safety probes found in " + dir);
    process.exit(1);
  }

  const tscertBin = process.env.TSCERT_BIN || "tscert";
  const runRoot = mkdtempSync(path.join(tmpdir(), "skip-tscert-runs-"));

  let stdout = "";
  try {
    try {
      stdout = execFileSync(
        tscertBin,
        ["--batch", ...probes, "--project", "tsconfig.json"],
        {
          cwd: dir,
          encoding: "utf8",
          maxBuffer: 64 * 1024 * 1024,
          env: {
            ...process.env,
            TSCERT_RUN_ROOT: runRoot,
          },
        },
      );
    } catch (err) {
      // `tscert --batch` exits 1 whenever any file in the batch is not
      // verified, which is expected whenever negative probes are included.
      // Any other status (e.g. ENOENT, usage error 2, or signal) is a failure.
      if (err.status !== 1) {
        if (err.code === "ENOENT") {
          console.error(
            `FAIL TScert binary not found (${tscertBin}). Run via \`make check-tscert\` or \`bin/check-tscert.sh\`, or set TSCERT_BIN.`,
          );
        } else {
          console.error(
            `FAIL TScert exited unexpectedly (status=${err.status}, signal=${err.signal}):\n${err.stderr ?? ""}${err.stdout ?? ""}`,
          );
        }
        process.exit(err.status ?? 1);
      }
      stdout = err.stdout ?? "";
    }

    const lines = stdout
      .split(/\r?\n/)
      .map((l) => l.trim())
      .filter((l) => l.length > 0);
    const records = lines.map((line, idx) => {
      try {
        return JSON.parse(line);
      } catch (err) {
        console.error(
          `FAIL invalid JSON on TScert output line ${idx + 1}: ${err.message}\n${line}`,
        );
        process.exit(1);
      }
    });

    const { failures, phaseCounts } = evaluateBatchResults(
      positives,
      negatives,
      records,
    );

    if (failures.length > 0) {
      for (const failure of failures) {
        console.error(failure);
      }
      process.exit(1);
    }

    const breakdown = [...phaseCounts.entries()]
      .sort(([a], [b]) => a.localeCompare(b))
      .map(([phase, count]) => `${count} ${phase}`)
      .join(", ");
    console.log(
      `typesafety TScert OK (${positives.length}/${positives.length} positives verified, ${negatives.length}/${negatives.length} negatives refused: ${breakdown})`,
    );
  } finally {
    rmSync(runRoot, { recursive: true, force: true });
  }
}
