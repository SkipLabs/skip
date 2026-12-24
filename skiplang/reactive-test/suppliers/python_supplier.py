#!/usr/bin/env python3
"""NDJSON TestSupplier for Python 3.12+ unittest suites.

Uses:
- `ast` per-test normalized AST hashing (comments/whitespace changes cut off)
- `sys.monitoring` (PEP 669) per-test executed-file tracking
- `builtins.open` read tracing for fixture dependencies (`F\\t<realpath>`)

Usage:
  python3 python_supplier.py <root_dir> discover
  python3 python_supplier.py <root_dir> run --deps-out <path> --exact <id>...
"""

import ast
import builtins
import contextlib
import glob
import hashlib
import io
import json
import os
import sys
import unittest


def _hash_int63(data: bytes) -> int:
    return int.from_bytes(
        hashlib.blake2b(data, digest_size=8).digest(), "little"
    ) & ((1 << 62) - 1)


def discover(root_dir: str) -> None:
    root_abs = os.path.realpath(root_dir)
    for path in sorted(
        glob.glob(os.path.join(root_abs, "**", "test_*.py"), recursive=True)
    ):
        rel = os.path.relpath(path, root_abs)
        mod = os.path.splitext(rel)[0].replace(os.sep, ".")
        src = open(path, "r", encoding="utf-8").read()
        tree = ast.parse(src, filename=path)
        for node in tree.body:
            if isinstance(node, ast.ClassDef):
                for item in node.body:
                    if isinstance(
                        item, ast.FunctionDef
                    ) and item.name.startswith("test_"):
                        norm = ast.dump(item, include_attributes=False).encode(
                            "utf-8"
                        )
                        h = _hash_int63(norm)
                        print(
                            json.dumps(
                                {
                                    "name": f"{mod}.{node.name}.{item.name}",
                                    "hash": h,
                                    "pure": False,
                                    "deps": [],
                                }
                            )
                        )


def run_tests(root_dir: str, exact: list[str], deps_out: str | None) -> None:
    root_abs = os.path.realpath(root_dir)
    if root_abs not in sys.path:
        sys.path.insert(0, root_abs)

    mon = sys.monitoring
    tool_id = mon.COVERAGE_ID
    dep_lines: list[str] = []

    for test_id in exact:
        touched_files: set[str] = set()
        touched_funcs: set[tuple[str, str]] = set()
        files_with_funcs: set[str] = set()

        def on_py_start(code, _offset):
            fn = code.co_filename
            if fn and not fn.startswith("<"):
                real = os.path.realpath(fn)
                if real.startswith(root_abs + os.sep) or real == root_abs:
                    co_name = code.co_name
                    if co_name and not co_name.startswith("<"):
                        touched_funcs.add((real, co_name))
                        files_with_funcs.add(real)
                    else:
                        touched_files.add(real)
            return mon.DISABLE

        orig_open = builtins.open

        def traced_open(file, mode="r", *args, **kwargs):
            f = orig_open(file, mode, *args, **kwargs)
            try:
                if (
                    isinstance(file, (str, bytes, os.PathLike))
                    and "w" not in str(mode)
                    and "a" not in str(mode)
                ):
                    real = os.path.realpath(os.fspath(file))
                    if os.path.isfile(real) and not real.startswith(
                        ("/proc/", "/sys/", "/dev/")
                    ):
                        touched_files.add(real)
            except Exception:
                pass
            return f

        mon.use_tool_id(tool_id, "rtest_py_supplier")
        mon.register_callback(tool_id, mon.events.PY_START, on_py_start)
        mon.set_events(tool_id, mon.events.PY_START)
        mon.restart_events()
        builtins.open = traced_open
        passed = False
        try:
            suite = unittest.defaultTestLoader.loadTestsFromName(test_id)
            stream = io.StringIO()
            runner = unittest.TextTestRunner(stream=stream, verbosity=0)
            with contextlib.redirect_stdout(io.StringIO()):
                res = runner.run(suite)
            passed = res.wasSuccessful() and res.testsRun > 0
        except Exception:
            passed = False
        finally:
            builtins.open = orig_open
            mon.set_events(tool_id, 0)
            mon.register_callback(tool_id, mon.events.PY_START, None)
            mon.free_tool_id(tool_id)

        print(json.dumps({"name": test_id, "passed": passed}))
        if passed:
            dep_lines.append(f"T\t{test_id}\n")
            for p, fn_name in sorted(touched_funcs):
                if os.path.exists(p):
                    dep_lines.append(f"FN\t{p}\t{fn_name}\n")
            for p in sorted(files_with_funcs):
                if os.path.exists(p):
                    dep_lines.append(f"MOD\t{p}\n")
            for p in sorted(touched_files):
                if os.path.exists(p) and p not in files_with_funcs:
                    dep_lines.append(f"F\t{p}\n")

    if deps_out:
        with open(deps_out, "w", encoding="utf-8") as df:
            df.write("".join(dep_lines))


def main() -> None:
    if len(sys.argv) < 3:
        sys.exit("usage: python_supplier.py <root_dir> <discover|run> ...")
    root_dir = sys.argv[1]
    cmd = sys.argv[2]
    if cmd == "discover":
        discover(root_dir)
    elif cmd == "run":
        deps_out = None
        exact: list[str] = []
        i = 3
        while i < len(sys.argv):
            if sys.argv[i] == "--deps-out" and i + 1 < len(sys.argv):
                deps_out = sys.argv[i + 1]
                i += 2
            elif sys.argv[i] == "--exact" and i + 1 < len(sys.argv):
                exact.append(sys.argv[i + 1])
                i += 2
            else:
                i += 1
        run_tests(root_dir, exact, deps_out)
    else:
        sys.exit(f"unknown subcommand: {cmd}")


if __name__ == "__main__":
    main()
