"""LLVM IR monomorphization/noreturn and static `never` adoption analyzers."""

from __future__ import annotations

import re
import subprocess
from pathlib import Path
from typing import Any, Dict, Iterable, List, Sequence

DEFAULT_SYMBOL_FAMILIES: Sequence[str] = (
    "invariant_violation",
    "skipExit",
    "internalExit",
    "throwKeyNotFound",
    "throwOutOfBounds",
    "SkipError.error",
    "SKDB.error",
    "SKDB.errorNbr",
    "SKJSON.Parser.error",
    "SQLParser.Parser.error",
    "SKTest.fail",
    "SkipRuntime.throwExternalException",
)

ATTR_GROUP_RE = re.compile(r"^attributes\s+#(\d+)\s*=\s*\{([^}]*)\}", re.M)
DEFINE_HEADER_RE = re.compile(
    r'^define\b[^\n]*?@(?:"([^"]+)"|([^\s(]+))\s*\([^\n]*\{',
    re.M,
)
ATTR_REF_RE = re.compile(r"#(\d+)\b")

FUN_HEADER_RE = re.compile(
    r"(?:^|\n)([ \t]*(?:(?:private|protected|static|mutable|readonly|"
    r"untracked|deferred|overridable|native|async|memoized|frozen|macro)\s+)*"
    r"fun\s+([A-Za-z0-9_]+)(\s*<[^>]+>)?\s*)\(",
    re.M,
)
NEVER_STMT_RE = re.compile(r"^\s*never\s*;?\s*$", re.M)
NO_RETURN_ANN_RE = re.compile(r"@no_return\b")
DIVERGING_TOKEN_RE = re.compile(
    r"\b(throw|invariant_violation|SkipError\.error|skipExit|internalExit|"
    r"exit|internalExecvp|execvp|die|fail|abort)\b"
)


def _extract_symbol_base(symbol: str) -> str:
    """Strip Skip's `sk.` prefix, `<...>` generics, and LLVM `.N` suffixes."""
    name = symbol
    if name.startswith("sk."):
        name = name[3:]
    lt = name.find("<")
    if lt != -1:
        name = name[:lt]
    # Legacy/one-shot LLVM backend disambiguates specializations with `.1`, `.2`.
    name = re.sub(r"\.\d+$", "", name)
    return name


def _matches_symbol_family(symbol: str, family: str) -> bool:
    base = _extract_symbol_base(symbol)
    if base == family:
        return True
    if base.endswith("." + family) or base.endswith("::" + family):
        return True
    if "::" in base and base.replace("::", ".") == family:
        return True
    return False


def analyze_llvm_ir_text(
    text: str,
    symbol_families: Sequence[str] = DEFAULT_SYMBOL_FAMILIES,
) -> Dict[str, Any]:
    """Extract deterministic monomorphization and `noreturn` metrics from LLVM IR."""
    noreturn_groups = set()
    for match in ATTR_GROUP_RE.finditer(text):
        if re.search(r"\bnoreturn\b", match.group(2)):
            noreturn_groups.add(match.group(1))

    define_count = 0
    generic_define_count = 0
    noreturn_define_count = 0
    closure_define_count = 0
    symbol_counts: Dict[str, Dict[str, int]] = {
        fam: {"total": 0, "generic": 0} for fam in symbol_families
    }

    for match in DEFINE_HEADER_RE.finditer(text):
        define_count += 1
        sym = match.group(1) or match.group(2)
        header = match.group(0)
        is_generic = "<" in sym and ">" in sym
        if is_generic:
            generic_define_count += 1
        if "::Closure" in sym:
            closure_define_count += 1

        is_noreturn = bool(re.search(r"\bnoreturn\b", header))
        if not is_noreturn:
            for ref in ATTR_REF_RE.findall(header):
                if ref in noreturn_groups:
                    is_noreturn = True
                    break
        if is_noreturn:
            noreturn_define_count += 1

        for fam in symbol_families:
            if _matches_symbol_family(sym, fam):
                symbol_counts[fam]["total"] += 1
                if is_generic:
                    symbol_counts[fam]["generic"] += 1

    return {
        "define_count": define_count,
        "generic_define_count": generic_define_count,
        "noreturn_define_count": noreturn_define_count,
        "closure_define_count": closure_define_count,
        "ir_lines": text.count("\n"),
        "ir_bytes": len(text.encode("utf-8")),
        "symbol_counts": symbol_counts,
    }


def analyze_llvm_ir_files(
    paths: Iterable[Path],
    symbol_families: Sequence[str] = DEFAULT_SYMBOL_FAMILIES,
) -> Dict[str, Any]:
    """Aggregate `analyze_llvm_ir_text` across a collection of `.ll` files."""
    totals: Dict[str, Any] = {
        "ll_file_count": 0,
        "define_count": 0,
        "generic_define_count": 0,
        "noreturn_define_count": 0,
        "closure_define_count": 0,
        "ir_lines": 0,
        "ir_bytes": 0,
        "symbol_counts": {
            fam: {"total": 0, "generic": 0} for fam in symbol_families
        },
    }
    for path in sorted(Path(p) for p in paths):
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        part = analyze_llvm_ir_text(text, symbol_families=symbol_families)
        totals["ll_file_count"] += 1
        totals["define_count"] += part["define_count"]
        totals["generic_define_count"] += part["generic_define_count"]
        totals["noreturn_define_count"] += part["noreturn_define_count"]
        totals["closure_define_count"] += part["closure_define_count"]
        totals["ir_lines"] += part["ir_lines"]
        totals["ir_bytes"] += part["ir_bytes"]
        for fam, counts in part["symbol_counts"].items():
            totals["symbol_counts"][fam]["total"] += counts["total"]
            totals["symbol_counts"][fam]["generic"] += counts["generic"]
    return totals


def collect_target_ll_files(
    target_dir: Path,
    triple: str,
    profile: str,
    artifact_stem: str,
) -> List[Path]:
    """Locate `--save-temps` LLVM IR `.ll` files emitted for a Skargo target."""
    deps_dir = target_dir / triple / profile / "deps"
    if not deps_dir.is_dir():
        return []
    matched: List[Path] = []
    for entry in sorted(deps_dir.iterdir()):
        if not entry.name.startswith(artifact_stem):
            continue
        if entry.is_dir():
            matched.extend(sorted(entry.rglob("*.ll")))
        elif entry.is_file() and entry.suffix == ".ll":
            matched.append(entry)
    if matched:
        return matched
    return sorted(deps_dir.rglob("*.ll"))


def _find_balanced(text: str, start: int, open_ch: str, close_ch: str) -> int:
    depth = 1
    idx = start + 1
    in_str = False
    n = len(text)
    while idx < n and depth > 0:
        ch = text[idx]
        if ch == '"' and (idx == 0 or text[idx - 1] != "\\"):
            in_str = not in_str
        elif not in_str:
            if ch == open_ch:
                depth += 1
            elif ch == close_ch:
                depth -= 1
        idx += 1
    return idx


def _is_unconstrained_tparam(tparams: str, ret: str) -> bool:
    """Return True if `ret` is declared as an unconstrained type param in `tparams`."""
    if not tparams:
        return False
    inner = tparams.strip()
    if inner.startswith("<") and inner.endswith(">"):
        inner = inner[1:-1]
    # Split top-level comma-separated type parameters (ignoring nested <...>).
    parts: List[str] = []
    depth = 0
    start = 0
    for idx, ch in enumerate(inner):
        if ch == "<":
            depth += 1
        elif ch == ">":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append(inner[start:idx].strip())
            start = idx + 1
    parts.append(inner[start:].strip())
    for part in parts:
        # Strip optional variance prefix (+ / -)
        cleaned = part.lstrip("+-").strip()
        # Constrained parameters contain `:` (e.g. `Expected: Base`); skip them.
        if ":" in cleaned:
            continue
        if cleaned == ret:
            return True
    return False


def analyze_static_never_text(text: str) -> Dict[str, int]:
    """Count static `never` adoption indicators in one `.sk` source string."""
    no_return_count = len(NO_RETURN_ANN_RE.findall(text))
    never_stmt_count = len(NEVER_STMT_RE.findall(text))
    never_fun_count = 0
    unbound_generic_diverging = 0

    for match in FUN_HEADER_RE.finditer(text):
        tparams = match.group(3) or ""
        paren_start = match.end() - 1
        paren_end = _find_balanced(text, paren_start, "(", ")")
        rest = text[paren_end : paren_end + 200]
        ret_match = re.match(r"\s*:\s*([^\{;=]+?)\s*(\{|;)", rest)
        if not ret_match:
            continue
        ret = " ".join(ret_match.group(1).split())
        delim = ret_match.group(2)
        if ret == "never":
            never_fun_count += 1
            continue
        if delim == ";":
            continue
        is_wildcard = ret == "_"
        is_unbound_tparam = _is_unconstrained_tparam(tparams, ret)
        if not (is_wildcard or is_unbound_tparam):
            continue
        params = text[paren_start + 1 : paren_end - 1]
        if is_unbound_tparam and re.search(
            r"\b" + re.escape(ret) + r"\b", params
        ):
            continue
        body_start = paren_end + ret_match.end() - 1
        body_end = _find_balanced(text, body_start, "{", "}")
        body = text[body_start + 1 : body_end - 1]
        body = re.sub(r"//[^\n]*", "", body)
        body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
        if "return " not in body and DIVERGING_TOKEN_RE.search(body):
            unbound_generic_diverging += 1

    return {
        "no_return_annotations": no_return_count,
        "unbound_generic_diverging": unbound_generic_diverging,
        "never_return_functions": never_fun_count,
        "never_statements": never_stmt_count,
    }


def analyze_static_never(repo_root: Path) -> Dict[str, int]:
    """Scan tracked non-test `.sk` files under `repo_root`."""
    repo_root = Path(repo_root).resolve()
    files = subprocess.check_output(
        ["git", "-C", str(repo_root), "ls-files", "*.sk"],
        text=True,
    ).splitlines()
    files = [
        f
        for f in files
        if not f.startswith(
            (
                "skiplang/compiler/tests/",
                "skiplang/compiler/invalid_tests/",
                "benchmarks/",
            )
        )
    ]
    totals = {
        "sk_files_scanned": len(files),
        "no_return_annotations": 0,
        "unbound_generic_diverging": 0,
        "never_return_functions": 0,
        "never_statements": 0,
    }
    for rel in files:
        part = analyze_static_never_text(
            (repo_root / rel).read_text(encoding="utf-8", errors="replace")
        )
        for key, value in part.items():
            totals[key] += value
    return totals
