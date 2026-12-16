#!/usr/bin/env python3
"""Merge reactive .objs/*.ll shards into balanced, opt-O1-optimized bootstrap CGUs."""

from __future__ import annotations

import argparse
import concurrent.futures
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
from typing import Sequence


def discover_ll_files(
    objs_dir: str | os.PathLike[str],
) -> list[tuple[str, int]]:
    """Return sorted (path, byte_size) pairs for all .ll files in objs_dir."""
    entries: list[tuple[str, int]] = []
    with os.scandir(objs_dir) as it:
        for entry in it:
            if entry.name.endswith(".ll") and entry.is_file():
                entries.append((entry.path, entry.stat().st_size))
    entries.sort(key=lambda item: item[0])
    return entries


def plan_buckets(
    file_sizes: Sequence[tuple[str, int]], num_cgus: int
) -> list[list[str]]:
    """Greedy LPT bin-packing by byte size with deterministic tie-breaking.

    Tie-breaks equal bucket sizes by bucket cardinality then index so zero-byte
    files are spread across buckets rather than leaving empty buckets.
    """
    if num_cgus < 1:
        raise ValueError(f"num_cgus must be >= 1, got {num_cgus}")
    if not file_sizes:
        raise ValueError("file_sizes must not be empty")

    ncgus = min(num_cgus, len(file_sizes))
    buckets: list[list[str]] = [[] for _ in range(ncgus)]
    sizes = [0] * ncgus

    for path, size in sorted(file_sizes, key=lambda item: (-item[1], item[0])):
        idx = min(range(ncgus), key=lambda i: (sizes[i], len(buckets[i]), i))
        buckets[idx].append(path)
        sizes[idx] += size

    for bucket in buckets:
        bucket.sort()
    return buckets


def cgu_filename(name: str, idx: int, gzip_output: bool) -> str:
    stem = f"{name}_out64.ll" if idx == 0 else f"{name}_cgu_{idx}.ll"
    return f"{stem}.gz" if gzip_output else stem


def _is_managed_artifact(
    filename: str, name: str, *, gzip_output: bool
) -> bool:
    ext = ".ll.gz" if gzip_output else ".ll"
    if filename in (f"{name}_out64{ext}", f"{name}_vtables64{ext}"):
        return True
    prefix = f"{name}_cgu_"
    return filename.startswith(prefix) and filename.endswith(ext)


class _ProcessRegistry:
    """Tracks active child processes so sibling workers stop promptly on cancel."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._procs: set[subprocess.Popen[bytes]] = set()
        self.cancel = threading.Event()

    def popen(self, cmd: Sequence[str], **kwargs) -> subprocess.Popen[bytes]:
        with self._lock:
            if self.cancel.is_set():
                raise RuntimeError("cancelled")
            proc = subprocess.Popen(cmd, **kwargs)
            self._procs.add(proc)
            return proc

    def discard(self, proc: subprocess.Popen[bytes]) -> None:
        with self._lock:
            self._procs.discard(proc)

    def abort_all(self) -> None:
        self.cancel.set()
        with self._lock:
            procs = list(self._procs)
        for proc in procs:
            if proc.poll() is None:
                try:
                    proc.terminate()
                except OSError:
                    pass
        for proc in procs:
            if proc.poll() is None:
                try:
                    proc.kill()
                except OSError:
                    pass
            try:
                proc.wait(timeout=5)
            except (OSError, subprocess.TimeoutExpired):
                pass


def _run_link_and_opt(
    bucket: Sequence[str],
    out_ll: Path,
    llvm_link: str,
    opt: str,
    name: str,
    idx: int,
    registry: _ProcessRegistry,
) -> None:
    p1 = registry.popen([llvm_link, *bucket], stdout=subprocess.PIPE)
    p2: subprocess.Popen[bytes] | None = None
    try:
        assert p1.stdout is not None
        try:
            p2 = registry.popen(
                [opt, "-O1", "-S", "-o", str(out_ll)], stdin=p1.stdout
            )
        finally:
            p1.stdout.close()
        rc2 = p2.wait()
        if rc2 != 0:
            if p1.poll() is None:
                try:
                    p1.terminate()
                except OSError:
                    pass
                try:
                    p1.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    p1.kill()
                    p1.wait()
            rc1 = p1.wait()
            raise RuntimeError(
                f"{llvm_link}/{opt} failed for {name} cgu {idx}: "
                f"{llvm_link}={rc1}, {opt}={rc2}"
            )
        rc1 = p1.wait()
    except BaseException:
        if p2 is not None:
            if p2.poll() is None:
                p2.kill()
                p2.wait()
            registry.discard(p2)
        if p1.poll() is None:
            p1.kill()
            p1.wait()
        registry.discard(p1)
        raise
    registry.discard(p2)
    registry.discard(p1)
    if rc1 != 0:
        raise RuntimeError(
            f"{llvm_link}/{opt} failed for {name} cgu {idx}: "
            f"{llvm_link}={rc1}, {opt}={rc2}"
        )


def _run_gzip(
    gzip_bin: str, staged_ll: Path, registry: _ProcessRegistry
) -> None:
    cmd = [gzip_bin, "--best", "--force", "--no-name", str(staged_ll)]
    proc = registry.popen(cmd)
    try:
        rc = proc.wait()
    except BaseException:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        registry.discard(proc)
        raise
    registry.discard(proc)
    if rc != 0:
        raise subprocess.CalledProcessError(rc, cmd)


def _purge_stale_staging_dirs(out_path: Path, name: str) -> None:
    prefix = f".promote-{name}-"
    with os.scandir(out_path) as it:
        for entry in it:
            if entry.is_dir(follow_symlinks=False) and entry.name.startswith(
                prefix
            ):
                shutil.rmtree(entry.path, ignore_errors=True)


def promote_cgus(
    objs_dir: str | os.PathLike[str],
    name: str,
    num_cgus: int,
    out_dir: str | os.PathLike[str],
    *,
    gzip_output: bool = True,
    workers: int | None = None,
    parallel_bins: int = 1,
) -> list[Path]:
    if num_cgus < 1:
        raise ValueError(f"num_cgus must be >= 1, got {num_cgus}")
    file_sizes = discover_ll_files(objs_dir)
    if not file_sizes:
        raise ValueError(f"no .ll files found in {objs_dir}")

    buckets = plan_buckets(file_sizes, num_cgus)
    ncgus = len(buckets)

    out_path = Path(out_dir)
    out_path.mkdir(parents=True, exist_ok=True)
    _purge_stale_staging_dirs(out_path, name)

    llvm_link = os.environ.get("SKIP_LLVM_LINK", "llvm-link")
    opt = os.environ.get("SKIP_OPT", "opt")
    gzip_bin = os.environ.get("SKIP_GZIP", "gzip")

    if workers is not None:
        max_workers = max(1, min(ncgus, workers))
    else:
        cpu = os.cpu_count() or 1
        budget = max(1, cpu // max(1, parallel_bins))
        max_workers = min(ncgus, budget)

    registry = _ProcessRegistry()
    in_main_thread = threading.current_thread() is threading.main_thread()
    installed_handlers: list[tuple[int, object]] = []
    staging_dir: Path | None = None
    try:
        if in_main_thread:

            def _handle_signal(signum, _frame) -> None:
                raise KeyboardInterrupt(f"terminated by signal {signum}")

            for sig in (signal.SIGTERM, signal.SIGINT):
                prev = signal.signal(sig, _handle_signal)
                installed_handlers.append((sig, prev))

        staging_dir = Path(
            tempfile.mkdtemp(prefix=f".promote-{name}-", dir=str(out_path))
        )

        def build_cgu(i: int) -> str:
            if registry.cancel.is_set():
                return ""
            assert staging_dir is not None
            ll_name = cgu_filename(name, i, gzip_output=False)
            staged_ll = staging_dir / ll_name
            _run_link_and_opt(
                buckets[i], staged_ll, llvm_link, opt, name, i, registry
            )
            if gzip_output:
                if registry.cancel.is_set():
                    return ""
                _run_gzip(gzip_bin, staged_ll, registry)
                return f"{ll_name}.gz"
            return ll_name

        pool = concurrent.futures.ThreadPoolExecutor(max_workers=max_workers)
        futures: dict[concurrent.futures.Future[str], int] = {}
        results: list[str] = [""] * ncgus
        try:
            for i in range(ncgus):
                futures[pool.submit(build_cgu, i)] = i
            for fut in concurrent.futures.as_completed(futures):
                idx = futures[fut]
                results[idx] = fut.result()
        except BaseException:
            registry.abort_all()
            pool.shutdown(wait=True, cancel_futures=True)
            raise
        else:
            pool.shutdown(wait=True)

        produced_set = set(results)
        # Remove obsolete managed shards/vtables matching the output extension
        # before per-file os.replace() publication so a crash mid-loop cannot
        # mix extra old shards with a smaller new generation.
        with os.scandir(out_path) as it:
            for entry in it:
                if (
                    entry.is_file()
                    and _is_managed_artifact(
                        entry.name, name, gzip_output=gzip_output
                    )
                    and entry.name not in produced_set
                ):
                    os.unlink(entry.path)

        final_paths: list[Path] = []
        for fname in results:
            target = out_path / fname
            os.replace(staging_dir / fname, target)
            final_paths.append(target)

        return final_paths
    finally:
        for sig, prev in installed_handlers:
            signal.signal(sig, prev)
        if staging_dir is not None:
            shutil.rmtree(staging_dir, ignore_errors=True)


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    default_out = Path(__file__).resolve().parent.parent / "bootstrap"
    parser = argparse.ArgumentParser(
        description=(
            "Merge reactive .objs/*.ll shards into balanced, "
            "opt-O1-optimized bootstrap CGUs."
        )
    )
    parser.add_argument(
        "objs_dir", help="Directory containing reactive .ll files"
    )
    parser.add_argument(
        "name", help="Target binary name (e.g. skc, skargo, skfmt)"
    )
    parser.add_argument(
        "num_cgus", type=int, help="Maximum number of CGU shards"
    )
    parser.add_argument(
        "--out-dir",
        default=None,
        help=f"Output directory (default: {default_out}; required with --no-gzip)",
    )
    parser.add_argument(
        "--no-gzip",
        action="store_true",
        help="Emit uncompressed .ll files instead of .ll.gz (requires --out-dir)",
    )
    parser.add_argument(
        "--workers",
        type=int,
        default=None,
        help="Explicit worker thread cap for llvm-link/opt",
    )
    parser.add_argument(
        "--parallel-bins",
        type=int,
        default=1,
        help="Number of binaries promoted concurrently (divides CPU budget)",
    )
    args = parser.parse_args(argv)
    if args.no_gzip and args.out_dir is None:
        parser.error("--no-gzip requires an explicit --out-dir")
    if args.out_dir is None:
        args.out_dir = str(default_out)
    return args


def main(argv: Sequence[str] | None = None) -> None:
    args = parse_args(argv)
    try:
        promote_cgus(
            args.objs_dir,
            args.name,
            args.num_cgus,
            args.out_dir,
            gzip_output=not args.no_gzip,
            workers=args.workers,
            parallel_bins=args.parallel_bins,
        )
    except KeyboardInterrupt:
        sys.exit(130)
    except (
        ValueError,
        RuntimeError,
        subprocess.CalledProcessError,
        OSError,
    ) as exc:
        sys.exit(f"ERROR: {exc}")


if __name__ == "__main__":
    main()
