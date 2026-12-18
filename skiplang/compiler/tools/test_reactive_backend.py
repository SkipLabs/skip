"""Reactive backend codegen suite via tests/reactive/codegen/run.sh."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parent
RUN_SH = TOOLS.parent / "tests" / "reactive" / "codegen" / "run.sh"

# Split *.sk.in fixtures into balanced round-robin batches (~20-34s each with
# 21 fixtures at ~7-11s per skc compilation) so run_backend_tests.py fans them
# out across workers without excessive subprocess startup overhead.
FIXTURE_BATCH_COUNT = 7

# Balanced grouping of run.sh's CLI/special checks (~20-45s per group in o0
# mode). test_run_backend_tests.py asserts this covers every `cli:*` case
# reported by `run.sh --list` with no omissions or duplicates.
CLI_GROUPS = (
    (
        "debug_info",
        (
            "cli:debug-info",
            "cli:debug-special-path",
        ),
    ),
    (
        "no_link",
        ("cli:no-link",),
    ),
    (
        "emit_artifacts",
        (
            "cli:emit-sklib",
            "cli:emit-cdylib",
            "cli:emit-llvm-ir",
        ),
    ),
    (
        "batch_and_errors",
        (
            "cli:frontend-error",
            "cli:batch",
            "cli:asan-rejected",
        ),
    ),
    (
        "incremental_and_disasm",
        (
            "cli:incremental-closure-capture",
            "cli:disasm-function",
            "cli:disasm-all-generic",
            "cli:stop-after-specialization",
        ),
    ),
    (
        "verify_and_gc",
        (
            "cli:verify",
            "cli:gc-region-scope",
        ),
    ),
)


def find_llvm_bin():
    env_bin = os.environ.get("LLVM_BIN")
    if env_bin and (Path(env_bin) / "opt").exists():
        return env_bin
    for candidate in ("/usr/lib/llvm-20/bin",):
        if (Path(candidate) / "opt").exists():
            return candidate
    opt = shutil.which("opt")
    return str(Path(opt).resolve().parent) if opt else "/usr/lib/llvm-20/bin"


def list_reactive_cases(mode="all"):
    env = dict(os.environ, REACTIVE_MODE=mode)
    env.pop("REACTIVE_TESTS", None)
    result = subprocess.run(
        ["bash", str(RUN_SH), "--list"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=True,
    )
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def partition_fixtures(fixtures, batch_count=FIXTURE_BATCH_COUNT):
    """Distribute fixtures round-robin across up to `batch_count` batches."""
    if not fixtures:
        return []
    count = min(batch_count, len(fixtures))
    return [tuple(fixtures[i::count]) for i in range(count)]


def o0_case_groups():
    all_cases = list_reactive_cases("o0")
    fixtures = [case for case in all_cases if case.startswith("fixture:")]
    groups = [
        (f"fixtures_{index}", batch)
        for index, batch in enumerate(partition_fixtures(fixtures))
    ]
    assigned_cli = set()
    for name, cases in CLI_GROUPS:
        groups.append((f"cli_{name}", tuple(cases)))
        assigned_cli.update(cases)
    extra_cli = tuple(
        case
        for case in all_cases
        if case.startswith("cli:") and case not in assigned_cli
    )
    if extra_cli:
        groups.append(("cli_extra", extra_cli))
    return groups


def o2_case_groups():
    fixtures = list_reactive_cases("o2")
    return [
        (f"fixtures_{index}", batch)
        for index, batch in enumerate(partition_fixtures(fixtures))
    ]


def run_reactive_codegen(test_case, mode, cases=None):
    if cases is not None and not cases:
        raise ValueError("cases must be non-empty when provided")
    compiler_bin = Path(os.environ["SKC_COMPILER_BIN"]).resolve()
    sysroot_dir = Path(os.environ["SKC_SYSROOT_DIR"]).resolve()
    with tempfile.TemporaryDirectory(prefix=f"reactive-codegen-{mode}-") as tmp:
        root = Path(tmp)
        skc_dir = root / "skc_dir"
        skc_dir.mkdir()
        (skc_dir / "skc").symlink_to(compiler_bin)
        (skc_dir / "deps").symlink_to(sysroot_dir)
        out_dir = root / "out"
        env = dict(os.environ, LLVM_BIN=find_llvm_bin(), REACTIVE_MODE=mode)
        if cases is not None:
            env["REACTIVE_TESTS"] = " ".join(cases)
        else:
            env.pop("REACTIVE_TESTS", None)
        label = (
            f"REACTIVE_MODE={mode} "
            f"REACTIVE_TESTS={env.get('REACTIVE_TESTS', '<all>')}"
        )
        try:
            result = subprocess.run(
                ["bash", str(RUN_SH), str(skc_dir), str(out_dir)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=1200,
            )
        except subprocess.TimeoutExpired as exc:
            partial = exc.stdout or ""
            if isinstance(partial, bytes):
                partial = partial.decode("utf-8", errors="replace")
            test_case.fail(
                f"{label} timed out after {exc.timeout}s:\n{partial}"
            )
        test_case.assertEqual(result.returncode, 0, f"{label}\n{result.stdout}")


def attach_case_tests(cls, mode, groups):
    """Attach one `test_*` method per `(group_name, cases)` entry onto `cls`."""
    cls._case_groups = {}
    for group_name, cases in groups:
        selected = tuple(cases)
        if not selected:
            raise ValueError(f"Empty case list for group {group_name!r}")
        method_name = f"test_reactive_codegen_{mode}_{group_name}"
        if method_name in cls._case_groups:
            raise ValueError(f"Duplicate test group {group_name!r}")

        def _make_test(selected_cases):
            def _test(self):
                run_reactive_codegen(self, mode, selected_cases)

            return _test

        test_fn = _make_test(selected)
        test_fn.__name__ = method_name
        test_fn.__qualname__ = f"{cls.__name__}.{method_name}"
        setattr(cls, method_name, test_fn)
        cls._case_groups[method_name] = selected


@unittest.skipUnless(
    os.environ.get("SKC_COMPILER_BIN") and os.environ.get("SKC_SYSROOT_DIR"),
    "Set SKC_COMPILER_BIN and SKC_SYSROOT_DIR",
)
class ReactiveBackendTests(unittest.TestCase):
    pass


attach_case_tests(ReactiveBackendTests, "o0", o0_case_groups())


if __name__ == "__main__":
    unittest.main()
