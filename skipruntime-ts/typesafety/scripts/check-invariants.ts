import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { stripCommentsAndStrings } from "./check-runtime-semantics.ts";

const scriptsDir = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(scriptsDir, "../../..");

export interface RequiredInvariantsEntry {
  readonly relPath: string;
  readonly declarations: readonly string[];
}

/**
 * Soundness-critical declarations that must carry an inline `INVARIANT:`
 * comment immediately preceding the declaration so future edits and automated
 * review passes preserve their rationale.
 *
 * Entries are either top-level declaration names (`"AllInputDefs"`) or
 * `"InterfaceName.memberName"` for interface members (`"Mapper.mapEntry"`).
 */
export const REQUIRED_INVARIANTS: readonly RequiredInvariantsEntry[] = [
  {
    relPath: "skipruntime-ts/core/src/brands.ts",
    declarations: [
      "eagerCollectionBrand",
      "lazyCollectionBrand",
      "inputDefinitionBrand",
    ],
  },
  {
    relPath: "skipruntime-ts/core/src/api.ts",
    declarations: [
      "AbstractEagerCollection",
      "AbstractLazyCollection",
      "Mapper.mapEntry",
      "Reducer.add",
      "Reducer.remove",
      "LazyCompute.compute",
      "AsyncFunction.compute",
      "NamedEagerCollections",
      "InputCollections",
      "AllInputDefs",
      "AllSharedCollections",
      "Resource.instantiate",
      "ResourceClass",
      "AbstractInputDefinition",
    ],
  },
  {
    relPath: "skipruntime-ts/helpers/src/remote.ts",
    declarations: [
      "EagerKeys",
      "LazyKeys",
      "_missingEagerCollectionsBrand",
      "FollowerCoverage",
      "asFollower",
    ],
  },
];

function findMatchingBrace(text: string, openIdx: number): number {
  let depth = 0;
  for (let i = openIdx; i < text.length; i++) {
    if (text[i] === "{") depth++;
    else if (text[i] === "}") {
      depth--;
      if (depth === 0) return i;
    }
  }
  return -1;
}

function lineNumberAt(text: string, index: number): number {
  let line = 1;
  for (let i = 0; i < index && i < text.length; i++) {
    if (text[i] === "\n") line++;
  }
  return line;
}

interface LeadingComments {
  readonly internal: string;
  readonly jsdoc: string;
}

/**
 * Extract the contiguous comment blocks immediately preceding `declIndex` in
 * `sourceText`, separating internal comments (`// ...` and non-JSDoc
 * `/* ... *\/`) from user-visible JSDoc (`/** ... *\/`) docstrings.
 * @returns Separate internal-comment and JSDoc strings.
 */
function leadingComments(
  sourceText: string,
  declIndex: number,
): LeadingComments {
  // Move to the start of the declaration's line.
  const lineStart = sourceText.lastIndexOf("\n", declIndex - 1) + 1;
  let pos = lineStart;
  const internalChunks: string[] = [];
  const jsdocChunks: string[] = [];

  while (pos > 0) {
    // Skip trailing whitespace/newlines before `pos`.
    let end = pos;
    while (end > 0 && /\s/.test(sourceText[end - 1]!)) {
      end--;
    }
    if (end === 0) break;

    // Case 1: ends with `*/` (block comment).
    if (
      end >= 2 &&
      sourceText[end - 2] === "*" &&
      sourceText[end - 1] === "/"
    ) {
      const start = sourceText.lastIndexOf("/*", end - 2);
      if (start === -1) break;
      const block = sourceText.slice(start, end);
      if (block.startsWith("/**") && !block.startsWith("/***")) {
        jsdocChunks.unshift(block);
      } else {
        internalChunks.unshift(block);
      }
      pos = start;
      continue;
    }

    // Case 2: line comment `// ...` occupying the whole line (after leading spaces).
    const prevLineStart = sourceText.lastIndexOf("\n", end - 1) + 1;
    const lineText = sourceText.slice(prevLineStart, end);
    if (/^\s*\/\//.test(lineText)) {
      internalChunks.unshift(lineText);
      pos = prevLineStart;
      continue;
    }

    // Reached non-comment code.
    break;
  }

  return {
    internal: internalChunks.join("\n"),
    jsdoc: jsdocChunks.join("\n"),
  };
}

function findTopLevelDeclarationOffset(stripped: string, name: string): number {
  const escaped = name.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const re = new RegExp(
    `\\b(?:export\\s+)?(?:declare\\s+)?(?:abstract\\s+class|class|interface|type|const|function)\\s+${escaped}\\b`,
    "g",
  );
  let match: RegExpExecArray | null;
  while ((match = re.exec(stripped)) !== null) {
    // Must be at brace depth 0 (top-level).
    let depth = 0;
    for (let i = 0; i < match.index; i++) {
      if (stripped[i] === "{") depth++;
      else if (stripped[i] === "}") depth--;
    }
    if (depth === 0) return match.index;
  }
  return -1;
}

function findInterfaceMemberOffset(
  stripped: string,
  ifaceName: string,
  memberName: string,
): number {
  const escapedIface = ifaceName.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const ifaceRe = new RegExp(
    `\\b(?:export\\s+)?(?:declare\\s+)?interface\\s+${escapedIface}\\b`,
    "g",
  );
  let match: RegExpExecArray | null;
  while ((match = ifaceRe.exec(stripped)) !== null) {
    let depth = 0;
    for (let i = 0; i < match.index; i++) {
      if (stripped[i] === "{") depth++;
      else if (stripped[i] === "}") depth--;
    }
    if (depth !== 0) continue;

    let idx = ifaceRe.lastIndex;
    let angle = 0;
    let openBrace = -1;
    while (idx < stripped.length) {
      const c = stripped[idx];
      if (c === "<") angle++;
      else if (c === ">" && stripped[idx - 1] !== "=") {
        if (angle > 0) angle--;
      } else if (c === "{" && angle === 0) {
        openBrace = idx;
        break;
      }
      idx++;
    }
    if (openBrace === -1) continue;
    const closeBrace = findMatchingBrace(stripped, openBrace);
    if (closeBrace === -1) continue;

    const body = stripped.slice(openBrace + 1, closeBrace);
    const escapedMember = memberName.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
    const memberRe = new RegExp(
      `(?:^|[;\\n])\\s*(?:readonly\\s+)?${escapedMember}\\s*(?:[<(]|\\??\\s*:)`,
      "g",
    );
    let m: RegExpExecArray | null;
    while ((m = memberRe.exec(body)) !== null) {
      // Ensure member is at depth 0 inside the interface body.
      let b = 0;
      let p = 0;
      for (let i = 0; i < m.index; i++) {
        if (body[i] === "{") b++;
        else if (body[i] === "}") b--;
        else if (body[i] === "(") p++;
        else if (body[i] === ")") p--;
      }
      if (b === 0 && p === 0) {
        // Point to the start of the member name (or leading `readonly`).
        const innerOffset = m[0].search(/[^\s;\n]/);
        return openBrace + 1 + m.index + (innerOffset === -1 ? 0 : innerOffset);
      }
    }
  }
  return -1;
}

/**
 * Audit `sourceText` to verify that every declaration listed in `declarations`
 * exists, carries an internal `// INVARIANT:` comment immediately preceding
 * it, and does not place `INVARIANT:` inside a user-visible `/** ... *\/`
 * JSDoc docstring (which would leak into emitted `.d.ts` and TypeDoc API docs).
 * @returns Error messages (empty when all invariants are documented properly).
 */
export function auditInvariants(
  filePath: string,
  sourceText: string,
  declarations: readonly string[],
): string[] {
  const errors: string[] = [];
  const stripped = stripCommentsAndStrings(sourceText);

  // Reject any `INVARIANT:` leaking into user-visible `/** ... */` JSDoc blocks.
  const jsdocRe = /\/\*\*(?!\*)[\s\S]*?\*\//g;
  let jsdocMatch: RegExpExecArray | null;
  while ((jsdocMatch = jsdocRe.exec(sourceText)) !== null) {
    if (/\bINVARIANT:/.test(jsdocMatch[0])) {
      const line = lineNumberAt(sourceText, jsdocMatch.index);
      errors.push(
        `${filePath}:${line}: \`INVARIANT:\` must be an internal \`//\` comment, not inside a user-visible \`/** ... */\` JSDoc docstring`,
      );
    }
  }

  for (const decl of declarations) {
    let offset: number;
    const dotIdx = decl.indexOf(".");
    if (dotIdx !== -1) {
      offset = findInterfaceMemberOffset(
        stripped,
        decl.slice(0, dotIdx),
        decl.slice(dotIdx + 1),
      );
    } else {
      offset = findTopLevelDeclarationOffset(stripped, decl);
    }

    if (offset === -1) {
      errors.push(
        `${filePath}: soundness-critical declaration \`${decl}\` was not found (update REQUIRED_INVARIANTS if intentionally renamed)`,
      );
      continue;
    }

    const { internal } = leadingComments(sourceText, offset);
    if (!/\bINVARIANT:/.test(internal)) {
      const line = lineNumberAt(sourceText, offset);
      errors.push(
        `${filePath}:${line}: soundness-critical declaration \`${decl}\` is missing an internal \`// INVARIANT:\` comment`,
      );
    }
  }

  return errors;
}

if (
  process.argv[1] &&
  path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)
) {
  const allErrors: string[] = [];
  let totalDeclarations = 0;

  for (const entry of REQUIRED_INVARIANTS) {
    const absPath = path.join(repoRoot, entry.relPath);
    const sourceText = readFileSync(absPath, "utf8");
    totalDeclarations += entry.declarations.length;
    allErrors.push(
      ...auditInvariants(entry.relPath, sourceText, entry.declarations),
    );
  }

  if (allErrors.length > 0) {
    console.error("FAIL soundness INVARIANT comment check:");
    for (const err of allErrors) {
      console.error(`  - ${err}`);
    }
    process.exit(1);
  }

  console.log(
    `soundness invariants OK (${REQUIRED_INVARIANTS.length} files, ${totalDeclarations} documented declarations)`,
  );
}
