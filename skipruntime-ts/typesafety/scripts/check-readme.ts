export interface ReadmeProbeRow {
  readonly probe: string;
  readonly tscClaim: string;
  readonly tscertClaim: string;
  readonly line: number;
}

export interface ParsedReadmeTables {
  readonly positives: Map<string, ReadmeProbeRow>;
  readonly negatives: Map<string, ReadmeProbeRow>;
  readonly errors: string[];
}

export interface TscertVerdict {
  readonly status: string;
  readonly phase: string;
}

/**
 * Parse the `## Positive Probes` and `## Negative Probes` markdown tables from
 * `skipruntime-ts/typesafety/README.md`.
 * @returns Parsed row maps for both tables and any structural parse errors.
 */
export function parseReadmeTables(markdown: string): ParsedReadmeTables {
  const positives = new Map<string, ReadmeProbeRow>();
  const negatives = new Map<string, ReadmeProbeRow>();
  const errors: string[] = [];

  let section: "positive" | "negative" | null = null;
  const lines = markdown.split(/\r?\n/);

  for (let i = 0; i < lines.length; i++) {
    const line = lines[i]!;
    const lineNo = i + 1;

    if (/^##\s+Positive Probes\s*$/.test(line)) {
      section = "positive";
      continue;
    }
    if (/^##\s+Negative Probes\s*$/.test(line)) {
      section = "negative";
      continue;
    }
    if (/^##\s+/.test(line)) {
      section = null;
      continue;
    }

    if (section === null || !line.startsWith("|")) continue;

    const cells = line
      .split("|")
      .slice(1, -1)
      .map((c) => c.trim());
    if (cells.length < 3) continue;

    const first = cells[0]!;
    // Skip table header and separator rows.
    if (first === "Probe" || /^-+$/.test(first)) continue;

    const probeMatch = /^`([^`]+\.ts)`$/.exec(first);
    if (!probeMatch?.[1]) {
      errors.push(
        `README.md:${lineNo}: expected probe filename in backticks, got \`${first}\``,
      );
      continue;
    }

    const probe = probeMatch[1];
    const row: ReadmeProbeRow = {
      probe,
      tscClaim: cells[1]!,
      tscertClaim: cells[2]!,
      line: lineNo,
    };

    const target = section === "positive" ? positives : negatives;
    if (target.has(probe)) {
      errors.push(`README.md:${lineNo}: duplicate row for probe \`${probe}\``);
      continue;
    }
    target.set(probe, row);
  }

  return { positives, negatives, errors };
}

function checkTableInventory(
  label: string,
  expectedProbes: readonly string[],
  table: ReadonlyMap<string, ReadmeProbeRow>,
): string[] {
  const errors: string[] = [];
  const expectedSet = new Set(expectedProbes);

  for (const probe of expectedProbes) {
    if (!table.has(probe)) {
      errors.push(
        `README.md: ${label} probe \`${probe}\` is missing from the ${label} Probes table`,
      );
    }
  }
  for (const [probe, row] of table.entries()) {
    if (!expectedSet.has(probe)) {
      errors.push(
        `README.md:${row.line}: stale ${label} table row for non-existent probe \`${probe}\``,
      );
    }
  }
  return errors;
}

/**
 * Verify that `skipruntime-ts/typesafety/README.md` lists every positive and
 * negative probe and that every `tsc --strict` verdict matches the live `tsc`
 * run for TypeScript major version `tsMajor`.
 * @returns Error messages (empty when README matches the live `tsc` run).
 */
export function verifyReadmeTscClaims(
  readmeText: string,
  positives: readonly string[],
  negatives: readonly string[],
  errorFiles: ReadonlySet<string>,
  tsMajor: number,
): string[] {
  const parsed = parseReadmeTables(readmeText);
  const errors: string[] = [
    ...parsed.errors,
    ...checkTableInventory("positive", positives, parsed.positives),
    ...checkTableInventory("negative", negatives, parsed.negatives),
  ];

  for (const p of positives) {
    const row = parsed.positives.get(p);
    if (!row) continue;
    if (row.tscClaim !== "pass") {
      errors.push(
        `README.md:${row.line}: positive probe \`${p}\` claims tsc=\`${row.tscClaim}\`, expected \`pass\``,
      );
    } else if (errorFiles.has(p)) {
      errors.push(
        `README.md:${row.line}: positive probe \`${p}\` claims \`pass\` but had tsc errors`,
      );
    }
  }

  for (const n of negatives) {
    const row = parsed.negatives.get(n);
    if (!row) continue;
    const hadError = errorFiles.has(n);

    if (row.tscClaim === "reject") {
      if (!hadError) {
        errors.push(
          `README.md:${row.line}: negative probe \`${n}\` claims \`reject\` under tsc but passed on TS ${tsMajor}.x`,
        );
      }
    } else if (row.tscClaim === "pass (method bivariance)") {
      if (hadError) {
        errors.push(
          `README.md:${row.line}: negative probe \`${n}\` claims \`pass (method bivariance)\` but failed tsc on TS ${tsMajor}.x`,
        );
      }
    } else if (row.tscClaim === "pass (TS 5.7/5.8; reject 6.0+)") {
      const expectReject = tsMajor >= 6;
      if (expectReject && !hadError) {
        errors.push(
          `README.md:${row.line}: negative probe \`${n}\` claims \`reject 6.0+\` but passed tsc on TS ${tsMajor}.x`,
        );
      } else if (!expectReject && hadError) {
        errors.push(
          `README.md:${row.line}: negative probe \`${n}\` claims \`pass (TS 5.7/5.8)\` but failed tsc on TS ${tsMajor}.x`,
        );
      }
    } else {
      errors.push(
        `README.md:${row.line}: unrecognized tsc verdict \`${row.tscClaim}\` for \`${n}\``,
      );
    }
  }

  return errors;
}

/**
 * Verify that `skipruntime-ts/typesafety/README.md` lists every positive and
 * negative probe and that every TScert verdict (`verified`, ``refused (`search`)``,
 * ``refused (`source`)``) matches the live TScert batch run.
 * @returns Error messages (empty when README matches the live TScert run).
 */
export function verifyReadmeTscertClaims(
  readmeText: string,
  positives: readonly string[],
  negatives: readonly string[],
  recordsByName: ReadonlyMap<string, TscertVerdict>,
): string[] {
  const parsed = parseReadmeTables(readmeText);
  const errors: string[] = [
    ...parsed.errors,
    ...checkTableInventory("positive", positives, parsed.positives),
    ...checkTableInventory("negative", negatives, parsed.negatives),
  ];

  for (const p of positives) {
    const row = parsed.positives.get(p);
    const rec = recordsByName.get(p);
    if (!row || !rec) continue;
    const expected = "verified";
    if (row.tscertClaim !== expected) {
      errors.push(
        `README.md:${row.line}: positive probe \`${p}\` claims TScert=\`${row.tscertClaim}\`, expected \`${expected}\``,
      );
    } else if (rec.status !== "verified" || rec.phase !== "check") {
      errors.push(
        `README.md:${row.line}: positive probe \`${p}\` claims \`verified\` but TScert reported status=${rec.status} phase=${rec.phase}`,
      );
    }
  }

  for (const n of negatives) {
    const row = parsed.negatives.get(n);
    const rec = recordsByName.get(n);
    if (!row || !rec) continue;
    const expected = `refused (\`${rec.phase}\`)`;
    if (row.tscertClaim !== expected) {
      errors.push(
        `README.md:${row.line}: negative probe \`${n}\` claims TScert=\`${row.tscertClaim}\`, but live TScert reported \`${expected}\``,
      );
    }
  }

  return errors;
}
