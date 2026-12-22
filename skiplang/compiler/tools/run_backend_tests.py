#!/usr/bin/env python3
"""Run the backend regressions with an explicit compiler and matching libraries.

Each fixture deletes its cache on completion. Run this command inside
incremental_profile.py to bound aggregate memory, disk use and elapsed time.

Individual test methods (or whole classes when a class defines setUpClass /
tearDownClass) run concurrently (--jobs), each in its own unittest process with
its own TMPDIR. A module's output is printed as one block once all of its units
finish, followed by the slowest tests overall.

--shard INDEX/TOTAL runs one of TOTAL disjoint subsets of the modules, balanced
by EXPECTED_SECONDS, so CI can split the suite across containers.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import importlib
import os
from pathlib import Path
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import unittest

COMPILER_SELECTORS = (
    "SKC_ARCHIVE_TEST_COMPILER",
    "SKC_CAPTURE_TEST_COMPILER",
    "SKC_FUNCTION_TEST_COMPILER",
)

# Default per-skc clang++/lld worker cap when running multiple test units
# concurrently (--jobs > 1), avoiding jobs * 8 thread oversubscription.
DEFAULT_CONCURRENT_COMPILE_WORKERS = "2"

# A line of unittest's --durations report: "0.022s     test_a (module.Class.test_a)".
DURATION = re.compile(r"^(?P<seconds>\d+(?:\.\d+)?)s\s+(?P<test>\S.*)$")


# Summed test seconds per module in Buildkite's backend-regressions job, plus
# this runner's own pure-Python tests. Used by --shard to balance shards and by
# the local pool to start heavy units first (LPT by expected_seconds / units).
# Refresh from the "Modules by elapsed time" block of each shard's log when a
# module's time changes a lot or a module is added.
EXPECTED_SECONDS = {
    "test_reactive_backend": 635.8,
    "test_ir_verification": 598.8,
    "test_context_graph_pipeline": 353.8,
    "test_archive_metadata_cache": 347.0,
    "test_reactive_backend_opt": 328.2,
    "test_hot_reload": 279.9,
    "test_reactive_incremental": 223.3,
    "test_release_pipeline": 203.3,
    "test_archive_index": 183.9,
    "test_final_base_devirt": 105.5,
    "test_ffi_value_class_returns": 78.5,
    "test_copydown_omission_this": 62.7,
    "test_reactive_sklib_incremental": 58.7,
    "test_reactive_mode_parity": 48.3,
    "test_subprocess_capture_pipes": 34.3,
    "test_skc_service": 5.0,
    "test_bootstrap_modules": 1.5,
    "test_run_backend_tests": 0.6,
    "test_branch_replay": 0.4,
    "test_persistent_census": 0.3,
    "test_incremental_profile": 0.3,
    "test_promote_cgus": 0.3,
    "test_prebatch_invalid_tests": 0.1,
    "test_parallel_clang_accounting": 0.1,
    "test_llvm_artifact_diff": 0.1,
}

# Modules below this threshold run in a single unittest subprocess rather than
# paying per-method Python startup overhead.
MIN_SPLIT_SECONDS = 5.0

# Modules missing from the table (e.g. a new test file) still run, in exactly
# one shard, weighted as a typical module.
DEFAULT_SECONDS = statistics.median(EXPECTED_SECONDS.values())


def default_jobs():
    # Each module runs one skc (plus its clang children) at a time; leave
    # headroom for those children rather than matching the core count.
    return max(1, min(8, (os.cpu_count() or 2) // 2))


def expected_seconds(module, expected=None):
    expected = EXPECTED_SECONDS if expected is None else expected
    return expected.get(module, DEFAULT_SECONDS)


def shard_modules(modules, index, total, expected=None):
    """Return the modules of shard `index` (0-based) out of `total`.

    Modules go, longest expected time first, to the shard with the least
    expected time so far; ties break by name and shard index, so every
    invocation computes the same disjoint partition of `modules`.
    """
    if not 0 <= index < total:
        raise ValueError(f"shard index {index} not in 0..{total - 1}")
    loads = [0.0] * total
    shards = [[] for _ in range(total)]
    for module in sorted(
        set(modules), key=lambda m: (-expected_seconds(m, expected), m)
    ):
        target = min(range(total), key=lambda i: (loads[i], i))
        loads[target] += expected_seconds(module, expected)
        shards[target].append(module)
    return sorted(shards[index])


def parse_shard(value):
    try:
        index, total = (int(part) for part in value.split("/"))
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"expected INDEX/TOTAL, e.g. 0/2, got {value!r}"
        )
    if total < 1 or not 0 <= index < total:
        raise argparse.ArgumentTypeError(
            f"need 0 <= INDEX < TOTAL, got {value!r}"
        )
    return index, total


def _iter_test_cases(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from _iter_test_cases(item)
        else:
            yield item


def discover_module_units(module, tools, split_methods=True):
    """Return `(module, unittest_target)` work units for `module`.

    When `split_methods` is true, each test method in a `TestCase` that does
    not override `setUpClass` / `tearDownClass` becomes its own unit so slow
    modules (e.g. `test_archive_metadata_cache`, 8 serial tests) fan out across
    workers instead of setting a single-module wall-clock floor. Classes with
    `setUpClass` / `tearDownClass` stay intact, as do modules with
    `setUpModule` / `tearDownModule`. Any import or discovery failure falls
    back to running the whole module so unittest reports the real error.
    """
    if not split_methods:
        return [(module, module)]
    tools_str = str(Path(tools).resolve())
    added = False
    if tools_str not in sys.path:
        sys.path.insert(0, tools_str)
        added = True
    try:
        mod = importlib.import_module(module)
        if hasattr(mod, "setUpModule") or hasattr(mod, "tearDownModule"):
            return [(module, module)]
        suite = unittest.TestLoader().loadTestsFromModule(mod)
        cases = list(_iter_test_cases(suite))
        if not cases:
            return [(module, module)]
        by_class = {}
        for case in cases:
            by_class.setdefault(type(case), []).append(case)
        units = []
        for cls, class_cases in by_class.items():
            if not issubclass(cls, unittest.TestCase) or (
                cls.__module__ != mod.__name__
                and cls.__module__.startswith("unittest.")
            ):
                return [(module, module)]
            has_class_fixture = (
                cls.setUpClass.__func__
                is not unittest.TestCase.setUpClass.__func__
                or cls.tearDownClass.__func__
                is not unittest.TestCase.tearDownClass.__func__
            )
            if has_class_fixture:
                units.append((module, f"{module}.{cls.__name__}"))
            else:
                for case in class_cases:
                    units.append((module, case.id()))
        return units or [(module, module)]
    except Exception:
        return [(module, module)]
    finally:
        if added and tools_str in sys.path:
            sys.path.remove(tools_str)


def order_units_lpt(module_units, expected=None):
    """Order discovered `(module, target)` units longest-unit-first (LPT).

    Estimates each unit's wall time as `expected_seconds(module) / len(units)`
    so heavy units (e.g. `test_hot_reload` scenarios) launch at t=0 rather than
    trailing behind multi-unit modules whose individual methods are shorter.
    """
    ordered_groups = sorted(
        module_units.items(),
        key=lambda item: (
            -expected_seconds(item[0], expected) / max(1, len(item[1])),
            -expected_seconds(item[0], expected),
            item[0],
        ),
    )
    units = []
    for _, mod_units in ordered_groups:
        units.extend(mod_units)
    return units


def dedupe_modules(modules):
    """Deduplicate module names while preserving order."""
    return list(dict.fromkeys(modules))


def build_unit_env(
    base_env,
    *,
    jobs,
    compiler,
    compiler_bin,
    sysroot,
    legacy_compiler=None,
):
    """Build the environment passed to each unittest subprocess."""
    env = dict(base_env, PYTHONDONTWRITEBYTECODE="1")
    env.update({name: compiler for name in COMPILER_SELECTORS})
    env["SKC_COMPILER_BIN"] = str(compiler_bin)
    env["SKC_SYSROOT_DIR"] = str(sysroot)
    if legacy_compiler:
        env["SKC_ARCHIVE_LEGACY_COMPILER"] = legacy_compiler
    if jobs > 1:
        env.setdefault(
            "SKC_COMPILE_WORKERS", DEFAULT_CONCURRENT_COMPILE_WORKERS
        )
    return env


def run_unit(index, module, target, tools, env, root):
    unit_tmp = root / f"{index:04d}-{target}"
    unit_tmp.mkdir()
    started = time.monotonic()
    try:
        result = subprocess.run(
            [
                sys.executable,
                "-m",
                "unittest",
                "--durations",
                "0",
                "-v",
                target,
            ],
            cwd=tools,
            env=dict(env, TMPDIR=str(unit_tmp)),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        return (
            module,
            target,
            result.returncode,
            result.stdout,
            time.monotonic() - started,
        )
    finally:
        shutil.rmtree(unit_tmp, ignore_errors=True)


def module_returncode(returncodes):
    """Return 0 only if every unit exited 0; preserve negative signal codes."""
    for rc in returncodes:
        if rc != 0:
            return rc
    return 0


def parse_durations(output):
    durations = []
    in_report = False
    for line in output.splitlines():
        if line.startswith("Slowest test durations"):
            in_report = True
            continue
        if in_report:
            if line.startswith("Ran "):
                break
            match = DURATION.match(line.strip())
            if match:
                durations.append((float(match["seconds"]), match["test"]))
    return durations


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument(
        "--sysroot",
        type=Path,
        required=True,
        help="Directory containing the matching .sklib archives",
    )
    parser.add_argument(
        "--legacy-compiler",
        type=Path,
        help="Also check archive compatibility with this compiler",
    )
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument(
        "--jobs",
        type=int,
        default=default_jobs(),
        help="Test modules to run concurrently (default: %(default)s)",
    )
    parser.add_argument(
        "--slowest",
        type=int,
        default=20,
        help="Report this many slowest tests (default: %(default)s)",
    )
    parser.add_argument(
        "--shard",
        type=parse_shard,
        metavar="INDEX/TOTAL",
        help="Run only shard INDEX (0-based) of TOTAL balanced shards",
    )
    parser.add_argument(
        "modules",
        nargs="*",
        help="Test modules to run, e.g. test_reactive_incremental (default: all)",
    )
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be at least 1")
    args.scratch.mkdir(parents=True, exist_ok=True)
    libraries = args.sysroot.resolve(strict=True)
    if not list(libraries.glob("*.sklib")):
        parser.error("--sysroot must contain .sklib archives")
    tools = Path(__file__).resolve().parent
    modules = (
        dedupe_modules(args.modules)
        if args.modules
        else sorted(p.stem for p in tools.glob("test_*.py"))
    )
    if args.shard:
        index, total = args.shard
        modules = shard_modules(modules, index, total)
        expected = sum(expected_seconds(m) for m in modules)
        print(
            f"Shard {index}/{total}: {len(modules)} modules, "
            f"{expected:.0f}s expected in total: {' '.join(modules)}",
            flush=True,
        )
        unknown = [m for m in modules if m not in EXPECTED_SECONDS]
        if unknown:
            print(
                f"No expected time for {' '.join(unknown)}; assumed "
                f"{DEFAULT_SECONDS:.0f}s each. Add them to EXPECTED_SECONDS.",
                flush=True,
            )
    with tempfile.TemporaryDirectory(
        prefix="backend-tests-", dir=args.scratch
    ) as temporary:
        root = Path(temporary).resolve()

        def wrapper(name, compiler):
            path = root / name
            command = [
                str(compiler.resolve(strict=True)),
                "--sysroot",
                str(libraries),
                "-L",
                str(libraries),
            ]
            path.write_text(
                "#!/bin/sh\nexec " + shlex.join(command) + ' "$@"\n'
            )
            path.chmod(0o755)
            return str(path)

        compiler = wrapper("skc", args.compiler)
        legacy_compiler = (
            wrapper("legacy-skc", args.legacy_compiler)
            if args.legacy_compiler
            else None
        )
        env = build_unit_env(
            os.environ,
            jobs=args.jobs,
            compiler=compiler,
            compiler_bin=args.compiler.resolve(strict=True),
            sysroot=libraries,
            legacy_compiler=legacy_compiler,
        )
        started = time.monotonic()
        failed, durations, summary = [], [], []
        module_units = {}
        module_expected_counts = {}
        for module in sorted(modules):
            mod_units = discover_module_units(
                module,
                tools,
                split_methods=expected_seconds(module) >= MIN_SPLIT_SECONDS,
            )
            module_units[module] = mod_units
            module_expected_counts[module] = len(mod_units)
        units = order_units_lpt(module_units)
        print(
            f"Running {len(units)} test units across {len(modules)} modules, "
            f"{args.jobs} at a time",
            flush=True,
        )
        results_by_module = {module: [] for module in modules}
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futures = [
                pool.submit(run_unit, index, module, target, tools, env, root)
                for index, (module, target) in enumerate(units)
            ]
            for future in as_completed(futures):
                module, target, returncode, output, elapsed = future.result()
                bucket = results_by_module[module]
                bucket.append((target, returncode, output, elapsed))
                if len(bucket) == module_expected_counts[module]:
                    bucket.sort(key=lambda item: item[0])
                    mod_rc = module_returncode(item[1] for item in bucket)
                    mod_elapsed = sum(item[3] for item in bucket)
                    status = "ok" if mod_rc == 0 else "FAILED"
                    print(
                        f"===== {module}: {status} in {mod_elapsed:.0f}s "
                        f"({len(bucket)} unit{'s' if len(bucket) != 1 else ''}) ====="
                    )
                    for unit_target, unit_rc, unit_output, _ in bucket:
                        print(unit_output, end="", flush=True)
                        if unit_rc < 0:
                            print(
                                f"Unit {unit_target} terminated by signal "
                                f"{-unit_rc}",
                                flush=True,
                            )
                        durations.extend(parse_durations(unit_output))
                    summary.append((mod_elapsed, module, status))
                    if mod_rc:
                        failed.append(module)
        total = time.monotonic() - started
        print(f"\nModules by elapsed time ({total:.0f}s total):")
        for elapsed, module, status in sorted(summary, reverse=True):
            print(f"  {elapsed:7.1f}s  {module}  {status}")
        if args.slowest and durations:
            slowest = sorted(durations, reverse=True)[: args.slowest]
            print(f"\nSlowest {len(slowest)} tests:")
            for seconds, test in slowest:
                print(f"  {seconds:7.1f}s  {test}")
        if failed:
            print(f"\nFAILED modules: {' '.join(sorted(failed))}")
            return 1
        print(f"\nAll {len(modules)} test modules passed.")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
