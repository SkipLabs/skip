#!/usr/bin/env python3
"""Measure 3 (lower bound): identical function bodies left in a .ll file.

skc already merges isomorphic defs (mergeIdenticalAsmDefs), so this counts
what remains identical once names are normalized, and compares define counts
between configurations given on the command line.
"""

import collections, re, sys


def bodies(path):
    out, cur, name = [], None, None
    for line in open(path, errors="replace"):
        if line.startswith("define "):
            name = re.search(r"@([^\s(]+)\(", line).group(1)
            hdr = re.sub(r"!dbg !\d+", "", line.split("(", 1)[1].split("{")[0])
            cur = [re.sub(r"@[\w.$\"-]+", "@G", hdr)]
        elif cur is not None:
            if line.startswith("}"):
                out.append((name, "\n".join(cur)))
                cur = None
            else:
                # drop debug locations and normalize global references
                l = re.sub(r",? !dbg !\d+", "", line.rstrip())
                l = re.sub(r"@[\w.$\"-]+", "@G", l)
                cur.append(l)
    return out


for path in sys.argv[1:]:
    b = bodies(path)
    groups = collections.Counter(text for _, text in b)
    dup = sum(c - 1 for c in groups.values() if c > 1)
    print(
        f"{path}: {len(b)} defines, {len(groups)} distinct after "
        f"normalizing callees/globals, {dup} would merge further "
        f"({dup / len(b):.0%})"
    )
