#!/usr/bin/env python3
"""Pre-compile invalid_tests/*.sk via parallel `skc --batch` shards.

Allows CI (`bin/ci_compiler_tests.sh`) to overlap the ~1,000 invalid-test
frontend compiles on idle cores while `skargo test` compiles the monolithic
`skc [test]` binary, writing results in the exact layout expected by
`SkcTests.runInvalidFromBatch` (`tests/tests.sk`).
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys


def discover_invalid_basenames(root: Path) -> list[str]:
    """Return sorted CWD-relative basenames matching `tests.sk` discovery."""
    invalid_dir = root / "invalid_tests"
    if not invalid_dir.is_dir():
        return []
    basenames: list[str] = []
    for path in sorted(invalid_dir.rglob("*.exp_err")):
        if path.is_file():
            rel = path.relative_to(root).as_posix()
            basenames.append(rel[: -len(".exp_err")])
    return basenames


def batch_output(out_dir: Path, basename: str) -> Path:
    """Match `SkcTests.batchOutput`: `<out_dir>/<basename with / -> _>.bin`."""
    return out_dir / (basename.replace("/", "_") + ".bin")


def build_shards(
    basenames: list[str], out_dir: Path, jobs: int
) -> list[list[str]]:
    """Round-robin manifest lines matching `SkcTests.batchCompileInvalid`."""
    shard_count = max(1, jobs)
    shards: list[list[str]] = [[] for _ in range(shard_count)]
    for i, basename in enumerate(basenames):
        out_path = batch_output(out_dir, basename)
        shards[i % shard_count].append(f"{out_path} main {basename}.sk")
    return shards


def run_prebatch(
    root: Path,
    out_dir: Path,
    jobs: int,
    compiler: str = "skc",
) -> int:
    """Run parallel `skc --batch` shards and atomically write `<out_dir>/.ready`."""
    out_dir.mkdir(parents=True, exist_ok=True)
    ready_path = out_dir / ".ready"
    if ready_path.exists():
        ready_path.unlink()

    basenames = discover_invalid_basenames(root)
    shards = build_shards(basenames, out_dir, jobs)

    env = dict(os.environ, SKARGO_BIN="skc", SKC_COMPILE_WORKERS="1")
    procs: list[tuple[int, subprocess.Popen[bytes], object]] = []

    def _terminate_children(_signum: int, _frame: object) -> None:
        for _, proc, _ in procs:
            if proc.poll() is None:
                try:
                    proc.terminate()
                except OSError:
                    pass
        sys.exit(128 + _signum)

    prev_term = signal.signal(signal.SIGTERM, _terminate_children)
    prev_int = signal.signal(signal.SIGINT, _terminate_children)

    try:
        for si, lines in enumerate(shards):
            if not lines:
                continue
            manifest = out_dir / f"shard_{si}.manifest"
            log_path = out_dir / f"shard_{si}.log"
            manifest.write_text("\n".join(lines) + "\n", encoding="utf-8")
            log_file = log_path.open("wb")
            proc = subprocess.Popen(
                [compiler, "--batch", str(manifest), "-O0", "--no-inline"],
                cwd=root,
                env=env,
                stdout=log_file,
                stderr=subprocess.STDOUT,
            )
            procs.append((si, proc, log_file))

        for si, proc, log_file in procs:
            rc = proc.wait()
            log_file.close()
            (out_dir / f"shard_{si}.rc").write_text(f"{rc}\n", encoding="utf-8")

        missing = 0
        for basename in basenames:
            out_path = batch_output(out_dir, basename)
            err_path = Path(str(out_path) + ".err")
            if not out_path.exists() and not err_path.exists():
                missing += 1

        tmp_ready = out_dir / ".ready.tmp"
        tmp_ready.write_text(
            f"units={len(basenames)} missing={missing}\n", encoding="utf-8"
        )
        os.replace(tmp_ready, ready_path)
        return 0 if missing == 0 else 1
    finally:
        signal.signal(signal.SIGTERM, prev_term)
        signal.signal(signal.SIGINT, prev_int)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Pre-compile compiler invalid_tests via parallel skc --batch."
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=Path.cwd(),
        help="Compiler package root containing invalid_tests/ (default: cwd)",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        required=True,
        help="Output directory for batch artifacts and .ready sentinel",
    )
    parser.add_argument(
        "--jobs",
        type=int,
        default=8,
        help="Number of parallel skc --batch shards (default: 8)",
    )
    parser.add_argument(
        "--compiler",
        default="skc",
        help="Compiler executable name or path (default: skc)",
    )
    args = parser.parse_args(argv)
    return run_prebatch(
        root=args.root.resolve(),
        out_dir=args.out_dir.resolve(),
        jobs=args.jobs,
        compiler=args.compiler,
    )


if __name__ == "__main__":
    raise SystemExit(main())
