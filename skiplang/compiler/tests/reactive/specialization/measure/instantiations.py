#!/usr/bin/env python3
"""Measure 1: instantiations per generic function, from FUNCTION_IR traces."""

import collections, re, sys

lines = open(sys.argv[1]).read().splitlines()
pat = re.compile(
    r"^FUNCTION_IR: \((.*?), FunSuperpositionID\(ClassSuperpositionID\(Array\[(.*?)\]\), MethodSuperpositionID\(Array\[(.*?)\]\)\)\)$"
)
per_fun = collections.Counter()
nontrivial = 0
bad = 0
for l in lines:
    m = pat.match(l)
    if not m:
        bad += 1
        continue
    name, ct, mt = m.groups()
    per_fun[name] += 1
    if ct or mt:
        nontrivial += 1

n_inst = sum(per_fun.values())
n_fun = len(per_fun)
generic = {f: c for f, c in per_fun.items() if c > 1}
counts = sorted(per_fun.values(), reverse=True)
print(f"unparsed lines: {bad}")
print(f"instantiations: {n_inst}")
print(f"distinct generic callables instantiated: {n_fun}")
print(f"instantiations with type arguments: {nontrivial}")
print(f"ratio instantiations / callables: {n_inst / n_fun:.2f}")
print(
    f"callables with >1 instantiation: {len(generic)} "
    f"covering {sum(generic.values())} instantiations"
)
print(
    f"re-reads saved by a template (inst - callables): {n_inst - n_fun} "
    f"({(n_inst - n_fun) / n_inst:.0%} of body scans)"
)
hist = collections.Counter()
for c in counts:
    b = (
        1
        if c == 1
        else (
            2
            if c == 2
            else 5 if c <= 5 else 10 if c <= 10 else 50 if c <= 50 else 999
        )
    )
    hist[b] += 1
print("histogram (instantiations per callable -> callables):")
for b in sorted(hist):
    label = {1: "1", 2: "2", 5: "3-5", 10: "6-10", 50: "11-50", 999: ">50"}[b]
    print(f"  {label:>6}: {hist[b]}")
print("top 12:")
for f, c in per_fun.most_common(12):
    print(f"  {c:5d}  {f}")
