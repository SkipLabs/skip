#!/usr/bin/env python3
"""Build npm workspaces concurrently in topological dependency order.

Replaces serial `npm run build -w ... --if-present` loops in `skipruntime-ts`
with a dependency-aware parallel scheduler that runs each workspace's `build`
script as soon as all of its in-set workspace dependencies finish.

Usage:
  bin/build_ts_workspaces.py [--jobs N] <workspace_dir>...
  bin/build_ts_workspaces.py --selftest
"""

from __future__ import annotations

import argparse
from concurrent.futures import FIRST_COMPLETED, Future, ThreadPoolExecutor, wait
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

DEP_FIELDS = (
    "dependencies",
    "devDependencies",
    "peerDependencies",
    "optionalDependencies",
)


def build_dag(
    repo_root: Path, workspaces: list[str]
) -> tuple[list[str], dict[str, set[str]], dict[str, set[str]], dict[str, str]]:
    """Return (buildable_workspaces, deps_map, rdeps_map) from package.json."""
    by_name: dict[str, str] = {}
    manifests: dict[str, dict] = {}
    ordered: list[str] = []
    seen: set[str] = set()
    for ws in workspaces:
        if ws in seen:
            continue
        seen.add(ws)
        pkg_json = repo_root / ws / "package.json"
        if not pkg_json.is_file():
            raise FileNotFoundError(f"Missing workspace manifest: {pkg_json}")
        data = json.loads(pkg_json.read_text(encoding="utf-8"))
        manifests[ws] = data
        name = data.get("name")
        if isinstance(name, str) and name:
            by_name[name] = ws
        ordered.append(ws)

    # Filter to workspaces that actually define a `build` script (matching
    # `npm run build --if-present`), preserving transitive deps through any
    # script-less workspace.
    raw_deps: dict[str, set[str]] = {}
    for ws in ordered:
        dset: set[str] = set()
        data = manifests[ws]
        for field in DEP_FIELDS:
            section = data.get(field)
            if not isinstance(section, dict):
                continue
            for dep_name in section:
                dep_ws = by_name.get(dep_name)
                if dep_ws and dep_ws != ws:
                    dset.add(dep_ws)
        raw_deps[ws] = dset

    buildable = [
        ws
        for ws in ordered
        if isinstance(manifests[ws].get("scripts", {}).get("build"), str)
        and manifests[ws]["scripts"]["build"].strip()
    ]
    buildable_set = set(buildable)

    def resolve_buildable_deps(ws: str) -> set[str]:
        visited: set[str] = set()
        stack = list(raw_deps[ws])
        result: set[str] = set()
        while stack:
            cur = stack.pop()
            if cur in visited or cur == ws:
                continue
            visited.add(cur)
            if cur in buildable_set:
                result.add(cur)
            else:
                stack.extend(raw_deps.get(cur, ()))
        return result

    deps: dict[str, set[str]] = {
        ws: resolve_buildable_deps(ws) for ws in buildable
    }
    rdeps: dict[str, set[str]] = {ws: set() for ws in buildable}
    for ws, dset in deps.items():
        for d in dset:
            rdeps[d].add(ws)

    # Validate DAG is acyclic (Kahn's check).
    indeg = {ws: len(dset) for ws, dset in deps.items()}
    queue = [ws for ws in buildable if indeg[ws] == 0]
    visited_count = 0
    while queue:
        cur = queue.pop()
        visited_count += 1
        for nxt in rdeps[cur]:
            indeg[nxt] -= 1
            if indeg[nxt] == 0:
                queue.append(nxt)
    if visited_count != len(buildable):
        cycle_nodes = sorted(ws for ws, deg in indeg.items() if deg > 0)
        raise ValueError(
            f"Cyclic workspace build dependency detected: {cycle_nodes}"
        )

    scripts = {
        ws: manifests[ws]["scripts"]["build"].strip() for ws in buildable
    }
    return buildable, deps, rdeps, scripts


def _compute_descendant_counts(
    buildable: list[str], rdeps: dict[str, set[str]]
) -> dict[str, int]:
    memo: dict[str, set[str]] = {}

    def reach(ws: str) -> set[str]:
        if ws not in memo:
            s = set(rdeps[ws])
            for nxt in rdeps[ws]:
                s |= reach(nxt)
            memo[ws] = s
        return memo[ws]

    return {ws: len(reach(ws)) for ws in buildable}


def _run_workspace_build(
    repo_root: Path, ws: str, build_script: str, cmd_builder=None
) -> tuple[str, int, str]:
    ws_dir = repo_root / ws
    env = os.environ.copy()
    bin_dirs = [
        str(ws_dir / "node_modules" / ".bin"),
        str(repo_root / "node_modules" / ".bin"),
    ]
    env["PATH"] = os.pathsep.join([*bin_dirs, env.get("PATH", "")])
    cmd = (
        cmd_builder(repo_root, ws)
        if cmd_builder is not None
        else ["sh", "-c", build_script]
    )
    proc = subprocess.run(
        cmd,
        cwd=ws_dir,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    return ws, proc.returncode, proc.stdout


def run_parallel_builds(
    repo_root: Path,
    workspaces: list[str],
    jobs: int,
    *,
    cmd_builder=None,
) -> int:
    buildable, deps, rdeps, scripts = build_dag(repo_root, workspaces)
    if not buildable:
        return 0

    priority = _compute_descendant_counts(buildable, rdeps)
    order_index = {ws: i for i, ws in enumerate(buildable)}
    remaining_deps = {ws: len(dset) for ws, dset in deps.items()}
    ready = [ws for ws in buildable if remaining_deps[ws] == 0]
    ready.sort(key=lambda w: (-priority[w], order_index[w]))

    in_flight: dict[Future, str] = {}
    failed: list[tuple[str, int, str]] = []
    outputs: dict[str, str] = {}

    with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        while ready or in_flight:
            while ready and len(in_flight) < jobs and not failed:
                ws = ready.pop(0)
                fut = pool.submit(
                    _run_workspace_build,
                    repo_root,
                    ws,
                    scripts[ws],
                    cmd_builder,
                )
                in_flight[fut] = ws

            if not in_flight:
                break

            done, _ = wait(in_flight.keys(), return_when=FIRST_COMPLETED)
            newly_ready: list[str] = []
            for fut in done:
                ws = in_flight.pop(fut)
                _, rc, out = fut.result()
                outputs[ws] = out
                if rc != 0:
                    failed.append((ws, rc, out))
                else:
                    for nxt in rdeps[ws]:
                        remaining_deps[nxt] -= 1
                        if remaining_deps[nxt] == 0:
                            newly_ready.append(nxt)
            if newly_ready and not failed:
                ready.extend(newly_ready)
                ready.sort(key=lambda w: (-priority[w], order_index[w]))

    for ws in buildable:
        out = outputs.get(ws)
        if out is not None and out.strip():
            sys.stdout.write(f"=== build: {ws} ===\n{out}")
            if not out.endswith("\n"):
                sys.stdout.write("\n")

    if failed:
        names = ", ".join(f"{ws} (exit {rc})" for ws, rc, _ in failed)
        sys.stderr.write(f"build_ts_workspaces.py: failed: {names}\n")
        return 1
    return 0


def default_jobs() -> int:
    return max(1, min(os.cpu_count() or 4, 8))


def run_selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        pkgs = {
            "cfg": {"name": "@t/cfg"},
            "a": {"name": "@t/a", "scripts": {"build": "echo a"}},
            "b": {
                "name": "@t/b",
                "dependencies": {"@t/a": "1.0.0", "@t/cfg": "1.0.0"},
                "scripts": {"build": "echo b"},
            },
            "c": {
                "name": "@t/c",
                "dependencies": {"@t/a": "1.0.0"},
                "scripts": {"build": "echo c"},
            },
            "d": {
                "name": "@t/d",
                "dependencies": {"@t/b": "1.0.0", "@t/c": "1.0.0"},
                "scripts": {"build": "echo d"},
            },
        }
        for rel, data in pkgs.items():
            p = root / rel
            p.mkdir(parents=True, exist_ok=True)
            (p / "package.json").write_text(json.dumps(data), encoding="utf-8")

        buildable, deps, _, _ = build_dag(root, list(pkgs.keys()))
        assert buildable == ["a", "b", "c", "d"], buildable
        assert deps == {
            "a": set(),
            "b": {"a"},
            "c": {"a"},
            "d": {"b", "c"},
        }, deps

        # Verify topological execution order via marker files.
        def fake_cmd(repo: Path, ws: str) -> list[str]:
            check = " && ".join(
                f"test -f {repo / dep / 'done'}" for dep in sorted(deps[ws])
            )
            script = (
                f"{check} && touch {repo / ws / 'done'}"
                if check
                else f"touch {repo / ws / 'done'}"
            )
            return ["sh", "-c", script]

        rc = run_parallel_builds(
            root, list(pkgs.keys()), jobs=4, cmd_builder=fake_cmd
        )
        assert rc == 0, f"expected rc=0, got {rc}"
        for ws in buildable:
            assert (root / ws / "done").is_file(), f"missing marker for {ws}"

        # Verify failure propagation stops downstream dependents.
        def failing_cmd(repo: Path, ws: str) -> list[str]:
            if ws == "b":
                return ["sh", "-c", "echo boom && exit 1"]
            return ["sh", "-c", f"touch {repo / ws / 'ran2'}"]

        import contextlib
        import io

        with (
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            rc_fail = run_parallel_builds(
                root, list(pkgs.keys()), jobs=4, cmd_builder=failing_cmd
            )
        assert rc_fail != 0
        assert not (root / "d" / "ran2").exists(), "d ran after dep b failed"

        # Verify cycle detection.
        (root / "a" / "package.json").write_text(
            json.dumps(
                {
                    "name": "@t/a",
                    "dependencies": {"@t/d": "1.0.0"},
                    "scripts": {"build": "echo a"},
                }
            ),
            encoding="utf-8",
        )
        try:
            build_dag(root, list(pkgs.keys()))
        except ValueError as exc:
            assert "Cyclic" in str(exc)
        else:
            raise AssertionError("expected ValueError on cyclic workspaces")

    # Smoke-check the real repository's skipruntime-ts workspaces DAG.
    repo_root = Path(__file__).resolve().parent.parent
    pkg_data = json.loads(
        (repo_root / "package.json").read_text(encoding="utf-8")
    )
    ws_list = [
        w
        for w in pkg_data["workspaces"]
        if not w.startswith("sql") and "examples" not in w
    ]
    buildable, deps, _, _ = build_dag(repo_root, ws_list)
    assert "skipruntime-ts/core" in buildable
    assert "skipruntime-ts/core" in deps["skipruntime-ts/server"]
    assert "skipruntime-ts/server" in deps["skipruntime-ts/tests"]

    print("build_ts_workspaces.py --selftest: all passed")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--jobs",
        type=int,
        default=default_jobs(),
        help="Maximum concurrent workspace builds (default: min(cpus, 8))",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="Run built-in unit tests and exit",
    )
    parser.add_argument(
        "workspaces",
        nargs="*",
        help="Workspace directories relative to repository root",
    )
    args = parser.parse_args()
    if args.selftest:
        return run_selftest()
    if not args.workspaces:
        parser.error("provide one or more workspace directories")
    repo_root = Path(__file__).resolve().parent.parent
    return run_parallel_builds(repo_root, args.workspaces, jobs=args.jobs)


if __name__ == "__main__":
    raise SystemExit(main())
