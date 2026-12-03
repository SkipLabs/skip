#!/usr/bin/env python3
"""Compare instances found by the existing specializer and by the new backend.

Usage: compare_instances.py OLD_FUNCTION_IR_LINES NEW_DUMP

OLD: `FUNCTION_IR:` lines from `skc --debug-skstore` (id suffix removed).
NEW: the file written by `skc --incremental-backend=fully` with SKC_NEW_BACKEND_DUMP set.

Both are normalized to `callable<targs>` with the existing compiler's type
printing, which differs slightly (it prints `Void`, the new one `void`).
"""

import collections, re, sys

pat = re.compile(
    r"^FUNCTION_IR: \((.*?), FunSuperpositionID\(ClassSuperpositionID\(Array\[(.*?)\]\), "
    r"MethodSuperpositionID\(Array\[(.*?)\]\)\)\)$"
)


def norm(s):
    s = s.replace("Void", "void")
    return re.sub(r"\s+", " ", s).strip()


old = set()
for line in open(sys.argv[1]):
    m = pat.match(line.rstrip("\n"))
    if not m:
        continue
    name, ct, mt = m.groups()
    targs = ", ".join(x for x in (ct, mt) if x)
    old.add(norm(name + (f"<{targs}>" if targs else "")))

new = set()
for line in open(sys.argv[2]):
    if line.startswith("instance "):
        new.add(norm(line[len("instance ") :].rstrip("\n")))

only_old = sorted(old - new)
only_new = sorted(new - old)
print(f"old: {len(old)}  new: {len(new)}  common: {len(old & new)}")
print(f"only in old: {len(only_old)}  only in new: {len(only_new)}")


def family(s):
    return s.split("<", 1)[0].split("::")[0]


for title, items in (("only in old", only_old), ("only in new", only_new)):
    print(f"\n== {title}, by class/function prefix")
    for k, c in collections.Counter(family(x) for x in items).most_common(15):
        print(f"  {c:4d}  {k}")
    print(f"== {title}, first 25")
    for x in items[:25]:
        print("  " + x)
