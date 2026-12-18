#!/usr/bin/env python3
"""Check (and optionally fix) package-lock.json hygiene.

Rules:
  - top-level "name" must equal --expect-name (default: the sibling
    package.json "name"; pass --expect-name skip for the repo root lockfile,
    whose package.json has no name field). npm leaks the worktree dir name
    into "name" when a lock is regenerated in a worktree.
  - no "packages.brightwind.net" URLs: the local registry mirror leaks them
    into "resolved"; they must be https://registry.npmjs.org/... or CI
    `npm ci` fails. Integrity hashes are unchanged by the host swap.

Usage:
  check_lockfile.py [--fix] [--expect-name NAME] LOCKFILE...

Exit 0 = clean (or fixed with --fix); exit 1 = violations remain.
"""

import json
import os
import re
import sys

MIRROR = "https://packages.brightwind.net/npm/"
CANON = "https://registry.npmjs.org/"


def expect_name_for(lock_path, cli_name):
    if cli_name:
        return cli_name
    pkg = os.path.join(os.path.dirname(lock_path), "package.json")
    if os.path.exists(pkg):
        name = json.load(open(pkg)).get("name")
        if name:
            return name
    return None  # cannot determine; skip the name check with a note


def main():
    args = sys.argv[1:]
    fix = "--fix" in args
    args = [a for a in args if a != "--fix"]
    expect = None
    if "--expect-name" in args:
        i = args.index("--expect-name")
        expect = args[i + 1]
        del args[i : i + 2]
    locks = args
    if not locks:
        raise SystemExit(__doc__)

    rc = 0
    for lock in locks:
        raw = open(lock).read()
        data = json.loads(raw)
        problems, fixed = [], []

        want = expect_name_for(lock, expect)
        if want and data.get("name") != want:
            problems.append(f'name is {data.get("name")!r}, expected {want!r}')
            if fix:
                raw = re.sub(
                    r'("name":\s*")[^"]*(")', rf"\g<1>{want}\g<2>", raw, count=1
                )
                fixed.append(f"name -> {want!r}")

        n_mirror = raw.count(MIRROR)
        if n_mirror:
            problems.append(f"{n_mirror} mirror URL(s) {MIRROR}*")
            if fix:
                raw = raw.replace(MIRROR, CANON)
                fixed.append(f"{n_mirror} URL(s) -> {CANON}*")

        if fix and fixed:
            json.loads(raw)  # validate before writing
            open(lock, "w").write(raw)

        status = "FIXED" if fixed else ("OK" if not problems else "VIOLATIONS")
        print(f"{status} {lock}")
        for p in problems:
            print(f"  - {p}")
        for f in fixed:
            print(f"  - fixed: {f}")
        if problems and not fixed:
            rc = 1
    sys.exit(rc)


if __name__ == "__main__":
    main()
