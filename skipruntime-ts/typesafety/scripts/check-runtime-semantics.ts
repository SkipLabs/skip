import { readFileSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const scriptsDir = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(scriptsDir, "../../..");

/**
 * Interfaces whose reactive callbacks must stay method signatures (not
 * function-typed properties) because implementing classes define prototype
 * methods that read `this`.
 */
export const REQUIRED_METHODS: Readonly<Record<string, readonly string[]>> = {
  Mapper: ["mapEntry"],
  Reducer: ["add", "remove"],
  LazyCompute: ["compute"],
  AsyncFunction: ["compute"],
  Resource: ["instantiate"],
};

/**
 * Nominal type-erased abstract base classes that must carry a real initialized
 * runtime symbol brand property (never a phantom `declare ...: never`) and a
 * sealed (`protected`/`private`) constructor requiring a non-optional token.
 */
export const SEALED_ABSTRACT_BASES: readonly string[] = [
  "AbstractEagerCollection",
  "AbstractLazyCollection",
  "AbstractInputDefinition",
];

export interface AuditRuntimeOptions {
  readonly requireInterfaces?: Readonly<Record<string, readonly string[]>>;
  readonly requireSealedBases?: readonly string[];
}

interface DeclarationBlock {
  readonly kind: string;
  readonly name: string;
  readonly line: number;
  readonly bodyStart: number;
  readonly body: string;
}

interface MemberSlice {
  readonly text: string;
  readonly offset: number;
}

/**
 * Strip comments and string/template literal contents while preserving line
 * breaks so line numbers stay accurate and regex/token scans never match text
 * inside comments or strings.
 * @returns Source text with comments and string contents replaced by spaces.
 */
export function stripCommentsAndStrings(src: string): string {
  let out = "";
  let i = 0;
  const n = src.length;
  while (i < n) {
    const ch = src[i]!;
    const next = src[i + 1];

    // Single-line comment
    if (ch === "/" && next === "/") {
      out += "  ";
      i += 2;
      while (i < n && src[i] !== "\n") {
        out += " ";
        i++;
      }
      continue;
    }

    // Block comment
    if (ch === "/" && next === "*") {
      out += "  ";
      i += 2;
      while (i < n && !(src[i] === "*" && src[i + 1] === "/")) {
        out += src[i] === "\n" ? "\n" : " ";
        i++;
      }
      if (i < n) {
        out += "  ";
        i += 2;
      }
      continue;
    }

    // Single- or double-quoted string literal
    if (ch === "'" || ch === '"') {
      const quote = ch;
      out += quote;
      i++;
      while (i < n && src[i] !== quote) {
        if (src[i] === "\\" && i + 1 < n) {
          out += src[i + 1] === "\n" ? " \n" : "  ";
          i += 2;
        } else {
          out += src[i] === "\n" ? "\n" : " ";
          i++;
        }
      }
      if (i < n) {
        out += quote;
        i++;
      }
      continue;
    }

    // Template literal (preserve newlines; mask literal text, skip ${...} cleanly)
    if (ch === "`") {
      out += "`";
      i++;
      while (i < n && src[i] !== "`") {
        if (src[i] === "\\" && i + 1 < n) {
          out += src[i + 1] === "\n" ? " \n" : "  ";
          i += 2;
        } else if (src[i] === "$" && src[i + 1] === "{") {
          out += "  ";
          i += 2;
          let depth = 1;
          while (i < n && depth > 0) {
            if (src[i] === "{") depth++;
            else if (src[i] === "}") depth--;
            out += src[i] === "\n" ? "\n" : " ";
            i++;
          }
        } else {
          out += src[i] === "\n" ? "\n" : " ";
          i++;
        }
      }
      if (i < n) {
        out += "`";
        i++;
      }
      continue;
    }

    out += ch;
    i++;
  }
  return out;
}

function lineNumberAt(text: string, index: number): number {
  let line = 1;
  for (let i = 0; i < index && i < text.length; i++) {
    if (text[i] === "\n") line++;
  }
  return line;
}

/**
 * Find the matching closing brace index for the `{` at `openIdx`, or -1.
 * @returns Closing brace index, or -1 if unmatched.
 */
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

/**
 * Extract top-level `interface`, `abstract class`, and `class` declarations
 * (with their bodies) from comment/string-stripped TypeScript source.
 * @returns Top-level declaration blocks in source order.
 */
function extractBlocks(stripped: string): DeclarationBlock[] {
  const blocks: DeclarationBlock[] = [];
  const headerRe =
    /\b(?:export\s+)?(?:declare\s+)?(abstract\s+class|class|interface)\s+([A-Za-z_$][\w$]*)\b/g;
  let match: RegExpExecArray | null;
  while ((match = headerRe.exec(stripped)) !== null) {
    const rawKind = match[1];
    const name = match[2];
    if (!rawKind || !name) continue;

    // Only consider top-level declarations (brace depth 0 before match).
    let depth = 0;
    for (let i = 0; i < match.index; i++) {
      if (stripped[i] === "{") depth++;
      else if (stripped[i] === "}") depth--;
    }
    if (depth !== 0) continue;

    // Scan forward from header end to the opening `{` of the declaration body,
    // tracking `< >` depth so `{ ... }` inside generic constraints is skipped.
    let idx = headerRe.lastIndex;
    let angleDepth = 0;
    let openBrace = -1;
    while (idx < stripped.length) {
      const c = stripped[idx];
      if (c === "<") angleDepth++;
      else if (c === ">" && stripped[idx - 1] !== "=") {
        if (angleDepth > 0) angleDepth--;
      } else if (c === "{" && angleDepth === 0) {
        openBrace = idx;
        break;
      } else if (c === ";" && angleDepth === 0) {
        break;
      }
      idx++;
    }
    if (openBrace === -1) continue;
    const closeBrace = findMatchingBrace(stripped, openBrace);
    if (closeBrace === -1) continue;

    blocks.push({
      kind: rawKind.replace(/\s+/g, " "),
      name,
      line: lineNumberAt(stripped, match.index),
      bodyStart: openBrace + 1,
      body: stripped.slice(openBrace + 1, closeBrace),
    });
  }
  return blocks;
}

/**
 * Split a class or interface body into top-level member statements (depth 0
 * for `{}`, `()`, `[]`, `<>`), returning `{ text, offset }` slices relative to
 * the body start.
 * @returns Member slices in source order.
 */
function splitMembers(body: string): MemberSlice[] {
  const members: MemberSlice[] = [];
  let brace = 0;
  let paren = 0;
  let bracket = 0;
  let angle = 0;
  let start = 0;

  for (let i = 0; i < body.length; i++) {
    const c = body[i];
    if (c === "{") {
      brace++;
    } else if (c === "}") {
      brace--;
      if (brace === 0 && paren === 0 && bracket === 0 && angle === 0) {
        const text = body.slice(start, i + 1).trim();
        if (text) members.push({ text, offset: start });
        start = i + 1;
      }
    } else if (c === "(") {
      paren++;
    } else if (c === ")") {
      if (paren > 0) paren--;
    } else if (c === "[") {
      bracket++;
    } else if (c === "]") {
      if (bracket > 0) bracket--;
    } else if (c === "<" && brace === 0) {
      angle++;
    } else if (c === ">" && brace === 0 && body[i - 1] !== "=") {
      if (angle > 0) angle--;
    } else if (
      c === ";" &&
      brace === 0 &&
      paren === 0 &&
      bracket === 0 &&
      angle === 0
    ) {
      const text = body.slice(start, i + 1).trim();
      if (text) members.push({ text, offset: start });
      start = i + 1;
    }
  }
  const tail = body.slice(start).trim();
  if (tail) members.push({ text: tail, offset: start });
  return members;
}

/**
 * Split a parameter list string at top-level commas.
 * @returns Trimmed parameter strings.
 */
function splitParams(paramList: string): string[] {
  const params: string[] = [];
  let brace = 0;
  let paren = 0;
  let bracket = 0;
  let angle = 0;
  let start = 0;
  for (let i = 0; i < paramList.length; i++) {
    const c = paramList[i];
    if (c === "{") brace++;
    else if (c === "}") brace--;
    else if (c === "(") paren++;
    else if (c === ")") paren--;
    else if (c === "[") bracket++;
    else if (c === "]") bracket--;
    else if (c === "<") angle++;
    else if (c === ">" && paramList[i - 1] !== "=") angle--;
    else if (
      c === "," &&
      brace === 0 &&
      paren === 0 &&
      bracket === 0 &&
      angle === 0
    ) {
      const p = paramList.slice(start, i).trim();
      if (p) params.push(p);
      start = i + 1;
    }
  }
  const tail = paramList.slice(start).trim();
  if (tail) params.push(tail);
  return params;
}

/**
 * Audit a TypeScript source file for JS runtime-semantics violations in
 * type-level encodings.
 * @returns Error messages (empty when clean).
 */
export function auditRuntimeSemantics(
  filePath: string,
  sourceText: string,
  options: AuditRuntimeOptions = {},
): string[] {
  const { requireInterfaces = {}, requireSealedBases = [] } = options;
  const errors: string[] = [];
  const stripped = stripCommentsAndStrings(sourceText);
  const blocks = extractBlocks(stripped);

  // 1. No optional-`never` symbol exclusions on open records (e.g.
  //    `readonly [Symbol.iterator]?: never`).
  const optNeverSymbolRe =
    /\[\s*Symbol\s*\.\s*([A-Za-z_$][\w$]*)\s*\]\s*\?\s*:\s*never\b/g;
  let symMatch: RegExpExecArray | null;
  while ((symMatch = optNeverSymbolRe.exec(stripped)) !== null) {
    const line = lineNumberAt(stripped, symMatch.index);
    errors.push(
      `${filePath}:${line}: optional-never symbol exclusion \`[Symbol.${symMatch[1]}]?: never\` is unsound on open JS records; use \`keyof T & string\` mapped bounds instead`,
    );
  }

  const seenInterfaces = new Set<string>();
  const seenSealedBases = new Set<string>();

  for (const block of blocks) {
    const members = splitMembers(block.body);

    // 2. No phantom `never`-typed properties on classes or interfaces (e.g.
    //    `declare readonly [brand]: never`).
    for (const member of members) {
      // Skip constructors (only check property declarations).
      if (
        /^(?:public|protected|private|static|abstract|readonly|declare|override|\s)*constructor\b/.test(
          member.text,
        )
      ) {
        continue;
      }
      // Property pattern: modifiers, then name or [computed], optional ?/!, then `: never`
      // (before `;` or `=`). Methods have `(` or `<` right after the name.
      const propNeverRe =
        /^(?:(?:public|protected|private|static|abstract|readonly|declare|override)\s+)*(?:[A-Za-z_$][\w$]*|\[[^\]]+\])\s*[?!]?\s*:\s*never\s*(?:[;=]|$)/;
      if (propNeverRe.test(member.text)) {
        const line = lineNumberAt(stripped, block.bodyStart + member.offset);
        errors.push(
          `${filePath}:${line}: uninhabited \`never\` property on ${block.kind} \`${block.name}\` (\`${member.text.replace(/\s+/g, " ")}\`) does not match JS runtime values; use a real runtime Symbol brand instead`,
        );
      }
    }

    // 3. Required method syntax (`this`-receiver soundness) on reactive interfaces.
    const requiredMethods = REQUIRED_METHODS[block.name];
    if (block.kind === "interface" && requiredMethods !== undefined) {
      seenInterfaces.add(block.name);
      for (const methodName of requiredMethods) {
        const methodRe = new RegExp(`^${methodName}\\s*[<(]`);
        const propRe = new RegExp(
          `^(?:readonly\\s+)?${methodName}\\s*\\??\\s*:`,
        );
        const foundMethod = members.some((m) => methodRe.test(m.text));
        const foundProp = members.find((m) => propRe.test(m.text));
        if (foundProp) {
          const line = lineNumberAt(
            stripped,
            block.bodyStart + foundProp.offset,
          );
          errors.push(
            `${filePath}:${line}: \`${block.name}.${methodName}\` must be declared as a method (not a function-typed property) for \`this\`-receiver soundness`,
          );
        } else if (!foundMethod) {
          errors.push(
            `${filePath}:${block.line}: \`${block.name}\` is missing required method signature \`${methodName}(...)\``,
          );
        }
      }
    }

    // 4. Sealed nominal abstract bases: real initialized symbol brand +
    //    protected/private constructor with a required seal parameter.
    if (SEALED_ABSTRACT_BASES.includes(block.name)) {
      seenSealedBases.add(block.name);
      if (block.kind !== "abstract class") {
        errors.push(
          `${filePath}:${block.line}: \`${block.name}\` must be an \`abstract class\``,
        );
      }

      const brandProp = members.find((m) =>
        /^readonly\s+\[\s*[A-Za-z_$][\w$]*\s*\]\s*:\s*typeof\s+[A-Za-z_$][\w$]*\s*=\s*[A-Za-z_$][\w$]*\s*;?$/.test(
          m.text.replace(/\s+/g, " "),
        ),
      );
      if (!brandProp) {
        errors.push(
          `${filePath}:${block.line}: \`${block.name}\` must initialize a real runtime symbol brand (\`readonly [brand]: typeof brand = brand;\`) rather than a phantom/ambient declaration`,
        );
      }

      const ctorMember = members.find((m) =>
        /^(?:(?:public|protected|private)\s+)?constructor\s*\(/.test(m.text),
      );
      if (!ctorMember) {
        errors.push(
          `${filePath}:${block.line}: \`${block.name}\` must declare an explicit sealed \`protected\`/\`private\` constructor (no default public constructor)`,
        );
      } else {
        const ctorLine = lineNumberAt(
          stripped,
          block.bodyStart + ctorMember.offset,
        );
        if (
          !/^(?:protected|private)\s+constructor\s*\(/.test(ctorMember.text)
        ) {
          errors.push(
            `${filePath}:${ctorLine}: \`${block.name}\` constructor must be \`protected\` or \`private\` to prevent external subclass instantiation`,
          );
        } else {
          const openParen = ctorMember.text.indexOf("(");
          let depth = 0;
          let closeParen = -1;
          for (let i = openParen; i < ctorMember.text.length; i++) {
            if (ctorMember.text[i] === "(") depth++;
            else if (ctorMember.text[i] === ")") {
              depth--;
              if (depth === 0) {
                closeParen = i;
                break;
              }
            }
          }
          const paramList =
            closeParen === -1
              ? ""
              : ctorMember.text.slice(openParen + 1, closeParen).trim();
          const params = splitParams(paramList);
          const hasRequiredParam = params.some((p) => {
            // Strip leading visibility/readonly modifiers and check no `?`, `=`, or `...`
            const cleaned = p.replace(
              /^(?:(?:public|protected|private|readonly)\s+)+/,
              "",
            );
            if (cleaned.startsWith("...")) return false;
            const colonIdx = cleaned.indexOf(":");
            const namePart =
              colonIdx === -1 ? cleaned : cleaned.slice(0, colonIdx);
            if (namePart.trim().endsWith("?")) return false;
            // Reject default initializer (`= ...`) at top level of param
            if (cleaned.includes("=")) return false;
            return namePart.trim().length > 0;
          });
          if (!hasRequiredParam) {
            errors.push(
              `${filePath}:${ctorLine}: \`${block.name}\` constructor must require a non-optional seal parameter so external subclasses cannot call \`super()\``,
            );
          }
        }
      }
    }
  }

  for (const iface of Object.keys(requireInterfaces)) {
    if (!seenInterfaces.has(iface)) {
      errors.push(`${filePath}: expected interface \`${iface}\` was not found`);
    }
  }
  for (const base of requireSealedBases) {
    if (!seenSealedBases.has(base)) {
      errors.push(
        `${filePath}: expected sealed abstract base \`${base}\` was not found`,
      );
    }
  }

  return errors;
}

interface AuditedFileEntry extends AuditRuntimeOptions {
  readonly relPath: string;
}

const AUDITED_FILES: readonly AuditedFileEntry[] = [
  {
    relPath: "skipruntime-ts/core/src/api.ts",
    requireInterfaces: REQUIRED_METHODS,
    requireSealedBases: SEALED_ABSTRACT_BASES,
  },
  {
    relPath: "skipruntime-ts/core/src/brands.ts",
  },
  {
    relPath: "skipruntime-ts/core/src/index.ts",
  },
  {
    relPath: "skipruntime-ts/helpers/src/remote.ts",
  },
];

if (
  process.argv[1] &&
  path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)
) {
  const allErrors: string[] = [];
  for (const entry of AUDITED_FILES) {
    const absPath = path.join(repoRoot, entry.relPath);
    const sourceText = readFileSync(absPath, "utf8");
    allErrors.push(...auditRuntimeSemantics(entry.relPath, sourceText, entry));
  }

  if (allErrors.length > 0) {
    console.error("FAIL JS runtime semantics audit on type-level encodings:");
    for (const err of allErrors) {
      console.error(`  - ${err}`);
    }
    process.exit(1);
  }

  console.log(
    `runtime semantics audit OK (${AUDITED_FILES.length} files, ${Object.keys(REQUIRED_METHODS).length} method-receiver interfaces, ${SEALED_ABSTRACT_BASES.length} sealed nominal bases)`,
  );
}
