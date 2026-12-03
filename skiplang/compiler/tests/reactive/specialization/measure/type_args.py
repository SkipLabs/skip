#!/usr/bin/env python3
"""Proxy for measure 2: how type arguments of instantiations vary.

For each generic callable with several instantiations, split its type
arguments into scalar/value-like ones (change the body's shape after
scalarization) and reference ones (same machine shape, only class identity
differs: vtable requests, devirtualization, type switches).
"""

import collections, re, sys

SCALARS = {
    "Int",
    "Float",
    "Bool",
    "Char",
    "void",
    "Int8",
    "Int16",
    "Int32",
    "Int64",
    "UInt8",
    "UInt16",
    "UInt32",
    "Byte",
}


def split_args(s):
    out, depth, cur = [], 0, ""
    for ch in s:
        if ch in "<([":
            depth += 1
        elif ch in ">)]":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def kind(arg):
    a = re.sub(r"^(mutable|readonly|frozen|deep frozen)\s+", "", arg)
    if a in SCALARS:
        return "scalar"
    if (
        a.startswith("(")
        or a.startswith("?")
        or a.startswith("Option<")
        or a.startswith("Some<")
        or a.startswith("None")
    ):
        return "value"
    return "ref"


pat = re.compile(
    r"^FUNCTION_IR: \((.*?), FunSuperpositionID\(ClassSuperpositionID\(Array\[(.*?)\]\), MethodSuperpositionID\(Array\[(.*?)\]\)\)\)$"
)
per = collections.defaultdict(list)
for l in open(sys.argv[1]):
    m = pat.match(l.rstrip("\n"))
    name, ct, mt = m.groups()
    per[name].append(tuple(kind(a) for a in split_args(ct) + split_args(mt)))

multi = {n: v for n, v in per.items() if len(v) > 1}
inst = sum(len(v) for v in multi.values())
all_ref = sum(
    1 for v in multi.values() for k in v if all(x == "ref" for x in k)
)
any_scalar = sum(
    1 for v in multi.values() for k in v if any(x != "ref" for x in k)
)
# instantiations sharing the same "shape signature" (ref args collapsed)
shape_groups = 0
for n, v in multi.items():
    shape_groups += len(set(v))
print(
    f"generic callables with >1 instantiation: {len(multi)}, instantiations: {inst}"
)
print(f"  only reference type args: {all_ref} ({all_ref / inst:.0%})")
print(
    f"  at least one scalar/value-like arg: {any_scalar} ({any_scalar / inst:.0%})"
)
print(
    f"  distinct shape signatures (ref args collapsed): {shape_groups} "
    f"-> at most {inst - shape_groups} instantiations ({(inst - shape_groups) / inst:.0%}) "
    f"share a shape with another one"
)
