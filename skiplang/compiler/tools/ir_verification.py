#!/usr/bin/env python3
"""Differential IR verification harness for the libLLVM migration (#91).

Normalizing oracle + T1/T2 comparators used to mechanically compare LLVM
modules emitted by two backends (today: the textual backend against itself,
proving determinism; tomorrow: text vs libLLVM).

Implementation choice (disclosed in the PR): no libLLVM Skip bindings exist
(issue #93 is out of scope), so the oracle's parse->print step shells out to
the *same pinned LLVM tools* on both sides (`llvm-as` | `llvm-dis`, fed via
stdin so `; ModuleID` / `source_filename` stay path-independent), followed by
sequential metadata renumbering. `llvm-as` verifies on parse, and the T1
verifier comparator additionally runs `opt -passes=verify` on each raw side.

The oracle is idempotent: normalize(normalize(x)) == normalize(x), verified
on real skc output (see test_ir_verification.py).

Bounded and deterministic: reports cap diff sizes; nothing here makes
artifact-cache decisions (unlike llvm_artifact_diff.py, which is byte-exact
and deliberately un-normalized).
"""

import argparse
import difflib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

# LLVM LangRef linkage keywords; absent means `external`.
LINKAGE_KEYWORDS = frozenset(
    [
        "private",
        "internal",
        "linkonce",
        "linkonce_odr",
        "weak",
        "weak_odr",
        "common",
        "appending",
        "extern_weak",
        "available_externally",
        "external",
    ]
)
# Other declaration-specifier keywords that may precede the return type.
SPECIFIER_KEYWORDS = LINKAGE_KEYWORDS | frozenset(
    ["default", "hidden", "protected", "dllimport", "dllexport", "unnamed_addr"]
)

# LLVM instruction opcodes (LangRef), used for per-function histograms.
OPCODES = frozenset(
    [
        "ret",
        "br",
        "switch",
        "indirectbr",
        "invoke",
        "callbr",
        "resume",
        "catchswitch",
        "catchret",
        "cleanupret",
        "unreachable",
        "add",
        "fadd",
        "sub",
        "fsub",
        "mul",
        "fmul",
        "udiv",
        "sdiv",
        "fdiv",
        "urem",
        "srem",
        "frem",
        "shl",
        "lshr",
        "ashr",
        "and",
        "or",
        "xor",
        "extractelement",
        "insertelement",
        "shufflevector",
        "extractvalue",
        "insertvalue",
        "alloca",
        "load",
        "store",
        "fence",
        "cmpxchg",
        "atomicrmw",
        "getelementptr",
        "trunc",
        "zext",
        "sext",
        "fptrunc",
        "fpext",
        "fptoui",
        "fptosi",
        "uitofp",
        "sitofp",
        "ptrtoint",
        "inttoptr",
        "bitcast",
        "addrspacecast",
        "icmp",
        "fcmp",
        "phi",
        "select",
        "freeze",
        "fneg",
        "call",
        "va_arg",
        "landingpad",
        "catchpad",
        "cleanuppad",
    ]
)

METADATA_REF = re.compile(r"!(\d+)")
SYMBOL = re.compile(r'@("(?:[^"\\]|\\.)*"|[-a-zA-Z$._0-9]+)')

MAX_DIFF_LINES = 40
MAX_DIFF_FUNCTIONS = 10


class IrError(Exception):
    """A tool invocation failed or the IR could not be processed."""


def llvm_bin():
    """Locate the pinned LLVM tools, mirroring tests/reactive/codegen/run.sh.

    Order: $LLVM_BIN, then llvm-as on PATH, then /usr/lib/llvm-20/bin.
    """
    candidates = []
    if os.environ.get("LLVM_BIN"):
        candidates.append(Path(os.environ["LLVM_BIN"]))
    found = shutil.which("llvm-as")
    if found:
        candidates.append(Path(found).resolve().parent)
    candidates.append(Path("/usr/lib/llvm-20/bin"))
    for candidate in candidates:
        if all(
            (candidate / tool).exists()
            for tool in ("llvm-as", "llvm-dis", "opt")
        ):
            return candidate
    raise IrError(
        "no LLVM bin dir with llvm-as/llvm-dis/opt found "
        "(set LLVM_BIN; looked at: "
        + ", ".join(str(c) for c in candidates)
        + ")"
    )


def parse_print(text, tools):
    """Parse->print round-trip through the same LLVM on both sides.

    Fed via stdin pipes so `; ModuleID = '<stdin>'` and
    `source_filename = "<stdin>"` are constant regardless of the input path.
    `llvm-as` runs the module verifier unless -disable-verify is passed, so a
    successful round-trip already proves the input verifies.
    """
    bitcode = subprocess.run(
        [str(tools / "llvm-as"), "-o", "-"],
        input=text.encode(),
        capture_output=True,
    )
    if bitcode.returncode != 0:
        raise IrError(
            "llvm-as failed on input:\n" + bitcode.stderr.decode()[:2000]
        )
    printed = subprocess.run(
        [str(tools / "llvm-dis"), "-o", "-"],
        input=bitcode.stdout,
        capture_output=True,
    )
    if printed.returncode != 0:
        raise IrError(
            "llvm-dis failed on input:\n" + printed.stderr.decode()[:2000]
        )
    return printed.stdout.decode()


def _map_outside_quotes(line, fn):
    """Apply `fn` to the parts of `line` outside double quotes.

    LLVM strings hex-escape embedded quotes, so a raw `"` always toggles
    quote state. Quoted regions (identifiers like %"f!1.1" and string
    constants) must never be rewritten.
    """
    parts = line.split('"')
    for index in range(0, len(parts), 2):
        parts[index] = fn(parts[index])
    return '"'.join(parts)


def renumber_metadata(text):
    """Renumber !N metadata references sequentially by first appearance.

    Quote-aware: !N inside quoted identifiers or string constants is left
    untouched. After llvm-dis output this is usually close to identity (LLVM
    numbers metadata in walk order, not text order), but it canonicalizes
    numbering across producers. Idempotent: renumber(renumber(x)) ==
    renumber(x).
    """
    order = {}

    def replace(match):
        old = match.group(1)
        if old not in order:
            order[old] = str(len(order))
        return "!" + order[old]

    def map_segment(segment):
        return METADATA_REF.sub(replace, segment)

    return "".join(
        _map_outside_quotes(line, map_segment)
        for line in text.splitlines(keepends=True)
    )


def normalize(text, tools):
    """The normalizing oracle: parse->print plus metadata renumbering."""
    return renumber_metadata(parse_print(text, tools))


def verify_module(text, tools):
    """T1: run the LLVM verifier on a raw module; return (ok, diagnostics)."""
    proc = subprocess.run(
        [str(tools / "opt"), "-passes=verify", "-disable-output"],
        input=text.encode(),
        capture_output=True,
    )
    diagnostics = proc.stderr.decode()
    return proc.returncode == 0 and not diagnostics.strip(), diagnostics


def _tokens(segment):
    """Split a header segment into whitespace tokens, quotes respected."""
    tokens = []
    current = []
    in_quotes = False
    for char in segment:
        if char == '"':
            in_quotes = not in_quotes
            current.append(char)
        elif char.isspace() and not in_quotes:
            if current:
                tokens.append("".join(current))
                current = []
        else:
            current.append(char)
    if current:
        tokens.append("".join(current))
    return tokens


def _split_top_level(segment, separator=","):
    """Split on `separator` at paren/brace/bracket depth 0, quotes respected."""
    parts = []
    current = []
    depth = 0
    in_quotes = False
    for char in segment:
        if char == '"':
            in_quotes = not in_quotes
        elif not in_quotes:
            if char in "({[":
                depth += 1
            elif char in ")}]":
                depth -= 1
            elif char == separator and depth == 0:
                parts.append("".join(current))
                current = []
                continue
        current.append(char)
    parts.append("".join(current))
    return parts


def _declarations(text):
    """Yield (name, linkage, type) for each define/declare header line."""
    for line in text.splitlines():
        if not (line.startswith("define ") or line.startswith("declare ")):
            continue
        match = SYMBOL.search(line)
        if match is None:
            raise IrError(f"declaration without symbol: {line[:120]}")
        name = match.group(1)
        prefix = line[: match.start()]
        tokens = _tokens(prefix)[1:]  # drop `define` / `declare`
        linkage = next(
            (token for token in tokens if token in LINKAGE_KEYWORDS),
            "external",
        )
        # Return type: prefix tokens after the leading specifier keywords.
        index = 0
        while index < len(tokens) and tokens[index] in SPECIFIER_KEYWORDS:
            index += 1
        return_type = " ".join(tokens[index:])
        # Parameter types: between the parens following the symbol, with any
        # trailing %name dropped. Parameter attributes are kept: on
        # llvm-dis-canonical output they are part of the printed signature.
        open_paren = line.index("(", match.end())
        depth = 0
        in_quotes = False
        close_paren = open_paren
        for position in range(open_paren, len(line)):
            char = line[position]
            if char == '"':
                in_quotes = not in_quotes
            elif not in_quotes:
                if char == "(":
                    depth += 1
                elif char == ")":
                    depth -= 1
                    if depth == 0:
                        close_paren = position
                        break
        params = line[open_paren + 1 : close_paren]
        param_types = []
        for param in _split_top_level(params):
            param_tokens = _tokens(param.strip())
            if param_tokens and param_tokens[-1].startswith("%"):
                param_tokens = param_tokens[:-1]
            param_types.append(" ".join(param_tokens))
        signature = return_type + "(" + ", ".join(param_types) + ")"
        yield name, linkage, signature


def symbol_set(text):
    """T1: the set of (name, linkage, type) declared/defined in a module."""
    return set(_declarations(text))


def _function_bodies(text):
    """Yield (name, body_lines) for each `define` function in a module."""
    lines = text.splitlines()
    index = 0
    while index < len(lines):
        line = lines[index]
        if line.startswith("define "):
            match = SYMBOL.search(line)
            if match is None:
                raise IrError(f"definition without symbol: {line[:120]}")
            name = match.group(1)
            body = []
            index += 1
            while index < len(lines) and lines[index].rstrip() != "}":
                body.append(lines[index])
                index += 1
            yield name, body
        index += 1


def _opcode_of(line):
    """The instruction opcode of a body line, or None if not an instruction."""
    stripped = line.strip()
    if not stripped or stripped.startswith(";"):
        return None
    # Drop a leading label (possibly quoted) ending in ':'.
    tokens = _tokens(stripped)
    if tokens and tokens[0].endswith(":"):
        tokens = tokens[1:]
    # Drop a leading %result = assignment (quotes respected by _tokens).
    if len(tokens) >= 2 and tokens[0].startswith("%") and tokens[1] == "=":
        tokens = tokens[2:]
    # `tail`/`musttail`/`notail` prefix a call.
    if (
        len(tokens) >= 2
        and tokens[0] in ("tail", "musttail", "notail")
        and tokens[1] == "call"
    ):
        tokens = tokens[1:]
    if tokens and tokens[0] in OPCODES:
        return tokens[0]
    return None


def opcode_histograms(text):
    """T1: per-function {opcode: count} histograms."""
    histograms = {}
    for name, body in _function_bodies(text):
        histogram = {}
        for line in body:
            opcode = _opcode_of(line)
            if opcode is not None:
                histogram[opcode] = histogram.get(opcode, 0) + 1
        histograms[name] = histogram
    return histograms


def split_module(text):
    """Split a module into (outside_functions_text, {name: chunk_lines})."""
    outside = []
    functions = {}
    lines = text.splitlines()
    index = 0
    while index < len(lines):
        line = lines[index]
        if line.startswith("define "):
            match = SYMBOL.search(line)
            if match is None:
                raise IrError(f"definition without symbol: {line[:120]}")
            name = match.group(1)
            chunk = [line]
            index += 1
            while index < len(lines):
                chunk.append(lines[index])
                if lines[index].rstrip() == "}":
                    index += 1
                    break
                index += 1
            functions[name] = chunk
        else:
            outside.append(line)
            index += 1
    return "\n".join(outside), functions


def _bounded_diff(a_lines, b_lines, context=2):
    diff = list(difflib.unified_diff(a_lines, b_lines, lineterm="", n=context))
    truncated = len(diff) > MAX_DIFF_LINES
    return diff[:MAX_DIFF_LINES], truncated


def diff_modules(a_text, b_text):
    """T2: normalized per-function textual diff between two module texts.

    Both inputs are expected to already be normalized (see normalize()).
    Returns a bounded report: per-function diffs for functions present on
    both sides, added/removed function names, and a bounded diff of the
    text outside functions.
    """
    outside_a, functions_a = split_module(a_text)
    outside_b, functions_b = split_module(b_text)
    report = {
        "functions_changed": {},
        "added": [],
        "removed": [],
        "outside": {},
    }
    for name in sorted(set(functions_a) & set(functions_b)):
        if functions_a[name] != functions_b[name]:
            diff, truncated = _bounded_diff(
                functions_a[name], functions_b[name]
            )
            report["functions_changed"][name] = {
                "diff": diff,
                "truncated": truncated,
            }
    report["added"] = sorted(set(functions_b) - set(functions_a))
    report["removed"] = sorted(set(functions_a) - set(functions_b))
    if outside_a != outside_b:
        diff, truncated = _bounded_diff(
            outside_a.splitlines(), outside_b.splitlines()
        )
        report["outside"] = {"diff": diff, "truncated": truncated}
    changed = len(report["functions_changed"])
    report["truncated"] = changed > MAX_DIFF_FUNCTIONS
    report["functions_changed"] = dict(
        list(report["functions_changed"].items())[:MAX_DIFF_FUNCTIONS]
    )
    report["identical"] = (
        not report["functions_changed"]
        and not report["added"]
        and not report["removed"]
        and not report["outside"]
    )
    return report


def compare(a_text, b_text, tools):
    """Full T1+T2 comparison of two raw module texts.

    Verifies both raw sides, normalizes both with the same oracle, then
    compares symbol sets, opcode histograms, and per-function text.
    """
    ok_a, diagnostics_a = verify_module(a_text, tools)
    ok_b, diagnostics_b = verify_module(b_text, tools)
    norm_a = normalize(a_text, tools)
    norm_b = normalize(b_text, tools)
    symbols_a = symbol_set(norm_a)
    symbols_b = symbol_set(norm_b)
    histograms_a = opcode_histograms(norm_a)
    histograms_b = opcode_histograms(norm_b)
    histogram_diff = {
        name: {"a": histograms_a[name], "b": histograms_b.get(name)}
        for name in sorted(set(histograms_a) | set(histograms_b))
        if histograms_a.get(name) != histograms_b.get(name)
    }
    return {
        "verifier": {
            "a_clean": ok_a,
            "b_clean": ok_b,
            "a_diagnostics": diagnostics_a[:2000],
            "b_diagnostics": diagnostics_b[:2000],
        },
        "normalized_identical": norm_a == norm_b,
        "symbols": {
            "identical": symbols_a == symbols_b,
            "only_a": sorted(symbols_a - symbols_b)[:MAX_DIFF_FUNCTIONS],
            "only_b": sorted(symbols_b - symbols_a)[:MAX_DIFF_FUNCTIONS],
        },
        "histograms": {
            "identical": not histogram_diff,
            "changed": dict(list(histogram_diff.items())[:MAX_DIFF_FUNCTIONS]),
        },
        "diff": diff_modules(norm_a, norm_b),
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--llvm-bin",
        type=Path,
        default=None,
        help="Directory holding llvm-as/llvm-dis/opt (default: $LLVM_BIN, "
        "PATH, or /usr/lib/llvm-20/bin)",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)
    for name in ("normalize", "verify", "symbols", "histograms"):
        sub = subparsers.add_parser(name)
        sub.add_argument("file", type=Path)
    compare_parser = subparsers.add_parser("compare")
    compare_parser.add_argument("a", type=Path)
    compare_parser.add_argument("b", type=Path)
    args = parser.parse_args(argv)
    tools = args.llvm_bin or llvm_bin()
    try:
        if args.command == "compare":
            report = compare(args.a.read_text(), args.b.read_text(), tools)
            print(json.dumps(report, indent=2, default=str))
            identical = (
                report["verifier"]["a_clean"]
                and report["verifier"]["b_clean"]
                and report["normalized_identical"]
                and report["symbols"]["identical"]
                and report["histograms"]["identical"]
                and report["diff"]["identical"]
            )
            return 0 if identical else 1
        text = args.file.read_text()
        if args.command == "normalize":
            sys.stdout.write(normalize(text, tools))
        elif args.command == "verify":
            ok, diagnostics = verify_module(text, tools)
            sys.stdout.write(diagnostics)
            return 0 if ok else 1
        elif args.command == "symbols":
            for row in sorted(symbol_set(text)):
                print("\t".join(row))
        elif args.command == "histograms":
            print(json.dumps(opcode_histograms(text), indent=2, sort_keys=True))
    except IrError as err:
        print(f"error: {err}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
