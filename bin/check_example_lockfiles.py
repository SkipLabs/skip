#!/usr/bin/env python3
"""Verify that every example Dockerfile uses its committed JS lockfile.

When a directory under examples/ contains both a Dockerfile and a committed
package-lock.json or pnpm-lock.yaml, the Dockerfile must copy the lockfile
(and pnpm-workspace.yaml when present) before installing dependencies with
`npm ci` or `pnpm install --frozen-lockfile`.
"""

from __future__ import annotations

import pathlib
import re
import sys
import tempfile


def parse_dockerfile_instructions(text: str) -> list[tuple[str, str]]:
    """Return (INSTRUCTION, args) pairs with backslash continuations joined."""
    instructions: list[tuple[str, str]] = []
    buf = ""
    for raw_line in text.splitlines():
        stripped = raw_line.strip()
        if not buf and (not stripped or stripped.startswith("#")):
            continue
        if stripped.endswith("\\"):
            buf += stripped[:-1].rstrip() + " "
            continue
        buf += stripped
        parts = buf.split(None, 1)
        if parts:
            instructions.append(
                (parts[0].upper(), parts[1] if len(parts) > 1 else "")
            )
        buf = ""
    if buf:
        parts = buf.split(None, 1)
        if parts:
            instructions.append(
                (parts[0].upper(), parts[1] if len(parts) > 1 else "")
            )
    return instructions


def _copy_mentions(instructions: list[tuple[str, str]], filename: str) -> bool:
    pattern = re.compile(rf"(?:^|[\s/\"']){re.escape(filename)}(?:$|[\s\"'])")
    for op, args in instructions:
        if op == "COPY" and pattern.search(args):
            return True
    return False


def _has_run_match(
    instructions: list[tuple[str, str]], pattern: re.Pattern[str]
) -> bool:
    return any(
        op == "RUN" and pattern.search(args) for op, args in instructions
    )


def check_example_dir(pkg_dir: pathlib.Path) -> list[str]:
    """Return a list of consistency errors for a single example package dir."""
    dockerfile = pkg_dir / "Dockerfile"
    if not dockerfile.is_file():
        return []

    has_npm_lock = (pkg_dir / "package-lock.json").is_file()
    has_pnpm_lock = (pkg_dir / "pnpm-lock.yaml").is_file()
    if not has_npm_lock and not has_pnpm_lock:
        return []

    instructions = parse_dockerfile_instructions(
        dockerfile.read_text(encoding="utf-8")
    )
    errors: list[str] = []

    if has_npm_lock:
        if not _copy_mentions(instructions, "package-lock.json"):
            errors.append(
                f"{dockerfile}: directory has package-lock.json but Dockerfile does not COPY it"
            )
        if not _has_run_match(instructions, re.compile(r"\bnpm\s+ci\b")):
            errors.append(
                f"{dockerfile}: directory has package-lock.json but Dockerfile does not run `npm ci`"
            )
        if _has_run_match(
            instructions,
            re.compile(r"\bnpm\s+install\b(?!\s+(?:-g|--global)\b)"),
        ):
            errors.append(
                f"{dockerfile}: uses `npm install` instead of `npm ci` alongside package-lock.json"
            )

    if has_pnpm_lock:
        if not _copy_mentions(instructions, "pnpm-lock.yaml"):
            errors.append(
                f"{dockerfile}: directory has pnpm-lock.yaml but Dockerfile does not COPY it"
            )
        if (pkg_dir / "pnpm-workspace.yaml").is_file() and not _copy_mentions(
            instructions, "pnpm-workspace.yaml"
        ):
            errors.append(
                f"{dockerfile}: directory has pnpm-workspace.yaml but Dockerfile does not COPY it"
            )
        if not _has_run_match(
            instructions,
            re.compile(r"\bpnpm\s+(?:install|i)\b[^\n]*--frozen-lockfile\b"),
        ):
            errors.append(
                f"{dockerfile}: directory has pnpm-lock.yaml but Dockerfile does not run `pnpm install --frozen-lockfile`"
            )
        if _has_run_match(
            instructions,
            re.compile(r"\bnpm\s+install\b(?!\s+(?:-g|--global)\b)"),
        ):
            errors.append(
                f"{dockerfile}: uses `npm install` alongside pnpm-lock.yaml"
            )

    return errors


def check_examples_root(examples_root: pathlib.Path) -> list[str]:
    errors: list[str] = []
    for dockerfile in sorted(examples_root.glob("*/*/Dockerfile")):
        errors.extend(check_example_dir(dockerfile.parent))
    return errors


def run_selftest() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)

        # Valid npm lockfile package
        ok_npm = root / "app1" / "svc"
        ok_npm.mkdir(parents=True)
        (ok_npm / "package-lock.json").write_text("{}", encoding="utf-8")
        (ok_npm / "Dockerfile").write_text(
            "FROM node:22\nCOPY package.json package-lock.json ./\nRUN npm ci\n",
            encoding="utf-8",
        )
        assert check_example_dir(ok_npm) == [], check_example_dir(ok_npm)

        # Invalid npm lockfile package (ignores lockfile + runs npm install)
        bad_npm = root / "app2" / "svc"
        bad_npm.mkdir(parents=True)
        (bad_npm / "package-lock.json").write_text("{}", encoding="utf-8")
        (bad_npm / "Dockerfile").write_text(
            "FROM node:22\nCOPY package.json package.json\nRUN npm install\n",
            encoding="utf-8",
        )
        errs = check_example_dir(bad_npm)
        assert len(errs) == 3, errs

        # Valid pnpm lockfile package with pnpm-workspace.yaml and global pnpm install
        ok_pnpm = root / "app3" / "svc"
        ok_pnpm.mkdir(parents=True)
        (ok_pnpm / "pnpm-lock.yaml").write_text(
            "lockfileVersion: '9.0'\n", encoding="utf-8"
        )
        (ok_pnpm / "pnpm-workspace.yaml").write_text(
            "overrides: {}\n", encoding="utf-8"
        )
        (ok_pnpm / "Dockerfile").write_text(
            "FROM node:22\n"
            "RUN npm install -g pnpm@10.26.1\n"
            "COPY package.json pnpm-lock.yaml pnpm-workspace.yaml ./\n"
            "RUN pnpm install --frozen-lockfile\n",
            encoding="utf-8",
        )
        assert check_example_dir(ok_pnpm) == [], check_example_dir(ok_pnpm)

        # Invalid pnpm lockfile package (missing workspace copy + missing --frozen-lockfile)
        bad_pnpm = root / "app4" / "svc"
        bad_pnpm.mkdir(parents=True)
        (bad_pnpm / "pnpm-lock.yaml").write_text(
            "lockfileVersion: '9.0'\n", encoding="utf-8"
        )
        (bad_pnpm / "pnpm-workspace.yaml").write_text(
            "overrides: {}\n", encoding="utf-8"
        )
        (bad_pnpm / "Dockerfile").write_text(
            "FROM node:22\nCOPY package.json pnpm-lock.yaml ./\nRUN pnpm install\n",
            encoding="utf-8",
        )
        errs = check_example_dir(bad_pnpm)
        assert len(errs) == 2, errs

        # Package with no lockfile is ignored
        no_lock = root / "app5" / "svc"
        no_lock.mkdir(parents=True)
        (no_lock / "Dockerfile").write_text(
            "FROM node:22\nCOPY package.json package.json\nRUN npm install\n",
            encoding="utf-8",
        )
        assert check_example_dir(no_lock) == [], check_example_dir(no_lock)

    print("check_example_lockfiles.py: selftest passed")
    return 0


def main(argv: list[str]) -> int:
    if argv == ["--selftest"]:
        return run_selftest()
    if argv:
        print(f"Usage: {sys.argv[0]} [--selftest]", file=sys.stderr)
        return 2

    repo_root = pathlib.Path(__file__).resolve().parent.parent
    errors = check_examples_root(repo_root / "examples")
    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
