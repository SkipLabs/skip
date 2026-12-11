#!/usr/bin/env python3
"""Reproducible fine-grained benchmark runner for the Skip monorepo.

Examples:
  ./benchmarks/run.py list
  ./benchmarks/run.py list --pr 2081
  ./benchmarks/run.py list --path skiplang/prelude/runtime/gc_heap.c
  ./benchmarks/run.py for-diff origin/main
  ./benchmarks/run.py run --for-diff --save before.json
  ./benchmarks/run.py run runtime-gc/minor-evac-dag --runs 7 --markdown
  ./benchmarks/run.py compare before.json after.json --min-effect 2.0 --markdown
  ./benchmarks/run.py ab --base origin/main --for-diff --markdown
  ./benchmarks/run.py bisect --good <sha> --bad <sha> runtime-gc/minor-evac-dag --metric us_per_gc
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence

BENCH_ROOT = Path(__file__).resolve().parent
if str(BENCH_ROOT) not in sys.path:
    sys.path.insert(0, str(BENCH_ROOT))

from lib.bench_harness import (  # noqa: E402
    DEFAULT_BUILD_DIR,
    REPO_ROOT,
    MetricResult,
    RunConfig,
    SkipBenchmark,
    bisect_commits,
    check_metadata_compatibility,
    collect_metadata,
    compare_results,
    create_temp_worktree,
    diff_children_rusage,
    discover_toolchain,
    ensure_stage1_toolchain_for_worktree,
    format_value,
    load_json,
    remove_temp_worktree,
    render_compare_table,
    render_run_table,
    resolve_git_sha,
    save_json,
    snapshot_children_rusage,
)
from lib.catalog import (  # noqa: E402
    BenchmarkDef,
    filter_benchmarks,
    get_benchmark,
    load_all_suites,
    suites,
)


def git_changed_files(repo_root: Path, base_ref: Optional[str]) -> List[str]:
    files: set[str] = set()
    ref = base_ref or "origin/main"
    # Committed changes vs base
    try:
        out = subprocess.check_output(
            [
                "git",
                "-C",
                str(repo_root),
                "diff",
                "--name-only",
                f"{ref}...HEAD",
            ],
            stderr=subprocess.DEVNULL,
            text=True,
        )
        files.update(line.strip() for line in out.splitlines() if line.strip())
    except subprocess.CalledProcessError:
        pass
    # Uncommitted changes in working tree / index
    try:
        out = subprocess.check_output(
            ["git", "-C", str(repo_root), "diff", "--name-only", "HEAD"],
            stderr=subprocess.DEVNULL,
            text=True,
        )
        files.update(line.strip() for line in out.splitlines() if line.strip())
    except subprocess.CalledProcessError:
        pass
    return sorted(files)


def _merge_round_metrics(
    rounds: Sequence[Dict[str, MetricResult]],
) -> Dict[str, MetricResult]:
    merged_samples: Dict[str, List[float]] = {}
    meta: Dict[str, MetricResult] = {}
    for rd in rounds:
        for mname, mres in rd.items():
            meta[mname] = mres
            if mres.samples:
                merged_samples.setdefault(mname, []).extend(mres.samples)
            else:
                merged_samples.setdefault(mname, []).append(mres.value)
    out: Dict[str, MetricResult] = {}
    for mname, vals in merged_samples.items():
        m = meta[mname]
        out[mname] = MetricResult.from_samples(
            vals,
            unit=m.unit,
            better=m.better,
            regression_pct=m.regression_pct,
        )
    return out


def _run_one_round(
    b: BenchmarkDef, prepared: Any, cfg: RunConfig, tc: Any
) -> Dict[str, MetricResult]:
    if not cfg.collect_rusage:
        return b.run_once_fn(prepared, cfg, tc)
    ru_before = snapshot_children_rusage()
    res = b.run_once_fn(prepared, cfg, tc)
    ru_after = snapshot_children_rusage()
    for k, v in diff_children_rusage(ru_before, ru_after).items():
        res.setdefault(k, v)
    return res


def _print_metadata_warnings(
    before: Dict[str, Any], after: Dict[str, Any]
) -> None:
    for w in check_metadata_compatibility(before, after):
        print(f"WARNING: {w}", file=sys.stderr)


def execute_benchmark(
    b: BenchmarkDef, cfg: RunConfig, tc: Any, tag: str = "host"
) -> Dict[str, Any]:
    try:
        prepared = b.prepare_fn(cfg, tc, tag)
    except SkipBenchmark as exc:
        return {"status": "skipped", "reason": str(exc), "metrics": {}}

    n_warmup = (
        0
        if cfg.quick
        else (b.default_warmup if b.default_warmup is not None else cfg.warmup)
    )
    n_runs = (
        1
        if cfg.quick
        else (b.default_runs if b.default_runs is not None else cfg.runs)
    )
    if cfg.runs != 5:  # Explicit --runs override always wins.
        n_runs = cfg.runs
    if cfg.warmup != 1:
        n_warmup = cfg.warmup

    for _ in range(n_warmup):
        b.run_once_fn(prepared, cfg, tc)

    rounds: List[Dict[str, MetricResult]] = []
    for _ in range(n_runs):
        rounds.append(_run_one_round(b, prepared, cfg, tc))

    merged = _merge_round_metrics(rounds)
    return {
        "status": "ok",
        "suite": b.suite,
        "prs": b.prs,
        "metrics": {k: v.to_dict() for k, v in merged.items()},
    }


def cmd_list(args: argparse.Namespace) -> int:
    paths = args.path or []
    items = filter_benchmarks(
        ids_or_globs=args.patterns,
        suite=args.suite,
        tags=args.tag or (),
        pr=args.pr,
        paths=paths,
        search=args.search,
        include_heavy=True,
    )
    if not items:
        print("No matching benchmarks.", file=sys.stderr)
        return 1

    print(f"{'BENCHMARK ID':<40} {'PRS':<18} {'TAGS':<16} {'DESCRIPTION'}")
    print("-" * 115)
    for b in items:
        prs = ",".join(f"#{p}" for p in b.prs[:4])
        if len(b.prs) > 4:
            prs += ",..."
        tags = ",".join(b.tags + (["heavy"] if b.heavy else []))
        print(f"{b.id:<40} {prs:<18} {tags:<16} {b.description}")
        if args.verbose:
            print(f"    metrics: {', '.join(b.metrics_desc)}")
            print(f"    paths:   {', '.join(b.source_paths)}")
    print(
        f"\nTotal: {len(items)} benchmark(s) across {len({b.suite for b in items})} suite(s)."
    )
    return 0


def cmd_for_diff(args: argparse.Namespace) -> int:
    changed = git_changed_files(REPO_ROOT, args.base)
    if not changed:
        print(f"No changed files relative to {args.base or 'origin/main'}.")
        return 0
    items = filter_benchmarks(paths=changed, include_heavy=args.include_heavy)
    print(f"Changed files ({len(changed)}):")
    for f in changed[:20]:
        print(f"  {f}")
    if len(changed) > 20:
        print(f"  ... (+{len(changed) - 20} more)")
    print()
    if not items:
        print("No registered benchmarks directly cover the changed paths.")
        return 0
    print(f"Recommended benchmarks ({len(items)}):")
    for b in items:
        prs = ",".join(f"#{p}" for p in b.prs[:3])
        print(f"  {b.id:<40} {prs:<16} {b.description}")
    print("\nRun them with:")
    ids = " ".join(b.id for b in items)
    print(f"  ./benchmarks/run.py run {ids}")
    print(f"  ./benchmarks/run.py ab --base {args.base or 'origin/main'} {ids}")
    return 0


def _make_run_config(
    args: argparse.Namespace,
    *,
    repo_root: Path,
    build_dir: Path,
    toolchain_dir: Optional[Path],
) -> RunConfig:
    return RunConfig(
        repo_root=repo_root,
        build_dir=build_dir,
        runs=args.runs,
        warmup=args.warmup,
        quick=args.quick,
        opt_level=args.opt_level,
        toolchain_dir=toolchain_dir,
        skip_mode=args.skip_mode,
        extra_skc_opts=list(args.skcopt or []),
        collect_rusage=bool(getattr(args, "rusage", False)),
        collect_perf_stat=bool(getattr(args, "perf_stat", False)),
        build_skdb_wasm=bool(getattr(args, "build_skdb_wasm", False)),
        build_skipruntime=bool(getattr(args, "build_skipruntime", False)),
        verbose=args.verbose,
    )


def cmd_run(args: argparse.Namespace) -> int:
    paths = list(args.path or [])
    if args.for_diff is not None:
        base_ref = args.for_diff if args.for_diff != "" else "origin/main"
        paths.extend(git_changed_files(REPO_ROOT, base_ref))
        if not paths:
            print(f"No changed files relative to {base_ref}.", file=sys.stderr)
            return 0

    items = filter_benchmarks(
        ids_or_globs=args.patterns,
        suite=args.suite,
        tags=args.tag or (),
        pr=args.pr,
        paths=paths,
        search=args.search,
        include_heavy=args.include_heavy,
    )
    if not items:
        print("No matching benchmarks to run.", file=sys.stderr)
        return 1

    cfg = _make_run_config(
        args,
        repo_root=REPO_ROOT,
        build_dir=Path(args.build_dir).resolve(),
        toolchain_dir=(
            Path(args.toolchain).resolve() if args.toolchain else None
        ),
    )
    tc = discover_toolchain(cfg.repo_root, cfg.toolchain_dir)
    meta = collect_metadata(cfg, tc)

    out: Dict[str, Any] = {"metadata": meta, "benchmarks": {}}
    for idx, b in enumerate(items, 1):
        print(
            f"[{idx}/{len(items)}] Running {b.id}...",
            file=sys.stderr,
            flush=True,
        )
        out["benchmarks"][b.id] = execute_benchmark(b, cfg, tc)

    if args.save:
        save_path = Path(args.save)
        save_json(save_path, out)
        print(f"Saved results to {save_path}", file=sys.stderr)

    print()
    print(render_run_table(out, markdown=args.markdown))

    if args.compare:
        before = load_json(Path(args.compare))
        if not getattr(args, "ignore_metadata_warnings", False):
            _print_metadata_warnings(before, out)
        rows = compare_results(
            before,
            out,
            threshold_override=args.threshold,
            min_effect=args.min_effect,
            alpha=args.alpha,
        )
        print()
        print(
            render_compare_table(
                rows,
                before_label=before.get("metadata", {}).get(
                    "git_sha", "Before"
                ),
                after_label=meta.get("git_sha", "After"),
                markdown=args.markdown,
            )
        )
        if args.fail_on_regression and any(
            r["status"] == "REGRESSION" for r in rows
        ):
            return 2
    return 0


def cmd_compare(args: argparse.Namespace) -> int:
    before = load_json(Path(args.before))
    after = load_json(Path(args.after))
    if not args.ignore_metadata_warnings:
        _print_metadata_warnings(before, after)
    rows = compare_results(
        before,
        after,
        threshold_override=args.threshold,
        min_effect=args.min_effect,
        alpha=args.alpha,
    )
    if not rows:
        print("No overlapping benchmark metrics found.", file=sys.stderr)
        return 1
    b_label = args.before_label or before.get("metadata", {}).get(
        "git_sha", Path(args.before).stem
    )
    a_label = args.after_label or after.get("metadata", {}).get(
        "git_sha", Path(args.after).stem
    )
    print(
        render_compare_table(
            rows,
            before_label=b_label,
            after_label=a_label,
            markdown=args.markdown,
        )
    )
    regs = [r for r in rows if r["status"] == "REGRESSION"]
    imps = [r for r in rows if r["status"] == "IMPROVED"]
    noisy = [r for r in rows if r["status"] == "noisy"]
    print(
        f"\nSummary: {len(imps)} improved, {len(regs)} regression(s), "
        f"{len(noisy)} noisy, "
        f"{len(rows) - len(imps) - len(regs) - len(noisy)} unchanged/info.",
        file=sys.stderr,
    )
    if args.fail_on_regression and regs:
        return 2
    return 0


def cmd_ab(args: argparse.Namespace) -> int:
    base_ref = args.base
    paths = list(args.path or [])
    if args.for_diff is not None:
        diff_base = args.for_diff if args.for_diff != "" else base_ref
        paths.extend(git_changed_files(REPO_ROOT, diff_base))
        if not paths:
            print(f"No changed files relative to {diff_base}.", file=sys.stderr)
            return 0

    items = filter_benchmarks(
        ids_or_globs=args.patterns,
        suite=args.suite,
        tags=args.tag or (),
        pr=args.pr,
        paths=paths,
        search=args.search,
        include_heavy=args.include_heavy,
    )
    if not items:
        print("No matching benchmarks for A/B run.", file=sys.stderr)
        return 1

    build_root = Path(args.build_dir).resolve()
    cur_tc_dir = Path(args.toolchain).resolve() if args.toolchain else None
    if args.ab_build_stage1 and cur_tc_dir is None:
        cur_tc_dir = ensure_stage1_toolchain_for_worktree(
            REPO_ROOT,
            build_root,
            repo_root=REPO_ROOT,
            verbose=args.verbose,
        )
    cur_cfg = _make_run_config(
        args,
        repo_root=REPO_ROOT,
        build_dir=build_root,
        toolchain_dir=cur_tc_dir,
    )
    cur_tc = discover_toolchain(cur_cfg.repo_root, cur_cfg.toolchain_dir)

    print(
        f"Creating temporary worktree for base ref `{base_ref}`...",
        file=sys.stderr,
        flush=True,
    )
    base_wt = create_temp_worktree(REPO_ROOT, base_ref)
    try:
        if args.base_toolchain:
            base_tc_dir: Optional[Path] = Path(args.base_toolchain).resolve()
        elif args.ab_build_stage1:
            base_tc_dir = ensure_stage1_toolchain_for_worktree(
                base_wt,
                build_root,
                repo_root=REPO_ROOT,
                verbose=args.verbose,
            )
        else:
            base_tc_dir = cur_tc.skc.parent if cur_tc.skc else None

        base_cfg = _make_run_config(
            args,
            repo_root=base_wt,
            build_dir=build_root / "ab-base",
            toolchain_dir=base_tc_dir,
        )
        base_tc = discover_toolchain(base_cfg.repo_root, base_cfg.toolchain_dir)

        base_out: Dict[str, Any] = {
            "metadata": collect_metadata(base_cfg, base_tc),
            "benchmarks": {},
        }
        cur_out: Dict[str, Any] = {
            "metadata": collect_metadata(cur_cfg, cur_tc),
            "benchmarks": {},
        }

        for idx, b in enumerate(items, 1):
            print(
                f"[{idx}/{len(items)}] Interleaved A/B: {b.id}...",
                file=sys.stderr,
                flush=True,
            )
            try:
                prep_a = b.prepare_fn(base_cfg, base_tc, "ab-base")
                prep_b = b.prepare_fn(cur_cfg, cur_tc, "ab-head")
            except SkipBenchmark as exc:
                base_out["benchmarks"][b.id] = {
                    "status": "skipped",
                    "reason": str(exc),
                    "metrics": {},
                }
                cur_out["benchmarks"][b.id] = {
                    "status": "skipped",
                    "reason": str(exc),
                    "metrics": {},
                }
                continue

            n_warmup = (
                0
                if cur_cfg.quick
                else (
                    b.default_warmup
                    if b.default_warmup is not None
                    else cur_cfg.warmup
                )
            )
            n_runs = (
                1
                if cur_cfg.quick
                else (
                    b.default_runs
                    if b.default_runs is not None
                    else cur_cfg.runs
                )
            )
            if args.runs != 5:
                n_runs = args.runs
            if args.warmup != 1:
                n_warmup = args.warmup

            for _ in range(n_warmup):
                b.run_once_fn(prep_a, base_cfg, base_tc)
                b.run_once_fn(prep_b, cur_cfg, cur_tc)

            rounds_a: List[Dict[str, MetricResult]] = []
            rounds_b: List[Dict[str, MetricResult]] = []
            for r in range(n_runs):
                # Counterbalanced A/B ordering defeats thermal/frequency drift.
                if r % 2 == 0:
                    rounds_a.append(
                        _run_one_round(b, prep_a, base_cfg, base_tc)
                    )
                    rounds_b.append(_run_one_round(b, prep_b, cur_cfg, cur_tc))
                else:
                    rounds_b.append(_run_one_round(b, prep_b, cur_cfg, cur_tc))
                    rounds_a.append(
                        _run_one_round(b, prep_a, base_cfg, base_tc)
                    )

            merged_a = _merge_round_metrics(rounds_a)
            merged_b = _merge_round_metrics(rounds_b)
            base_out["benchmarks"][b.id] = {
                "status": "ok",
                "suite": b.suite,
                "prs": b.prs,
                "metrics": {k: v.to_dict() for k, v in merged_a.items()},
            }
            cur_out["benchmarks"][b.id] = {
                "status": "ok",
                "suite": b.suite,
                "prs": b.prs,
                "metrics": {k: v.to_dict() for k, v in merged_b.items()},
            }

        if args.save_before:
            save_json(Path(args.save_before), base_out)
        if args.save_after:
            save_json(Path(args.save_after), cur_out)

        rows = compare_results(
            base_out,
            cur_out,
            threshold_override=args.threshold,
            min_effect=args.min_effect,
            alpha=args.alpha,
        )
        print()
        print(
            render_compare_table(
                rows,
                before_label=f"Base ({base_ref})",
                after_label="Current",
                markdown=args.markdown,
            )
        )
        if args.fail_on_regression and any(
            r["status"] == "REGRESSION" for r in rows
        ):
            return 2
        return 0
    finally:
        remove_temp_worktree(REPO_ROOT, base_wt)


def cmd_bisect(args: argparse.Namespace) -> int:
    bench = get_benchmark(args.benchmark)
    if bench is None:
        print(f"Unknown benchmark ID: {args.benchmark}", file=sys.stderr)
        return 1

    good_sha = resolve_git_sha(REPO_ROOT, args.good)
    bad_sha = resolve_git_sha(REPO_ROOT, args.bad)
    rev_cmd = ["git", "-C", str(REPO_ROOT), "rev-list", "--reverse"]
    if args.first_parent:
        rev_cmd.append("--first-parent")
    rev_cmd.append(f"{good_sha}..{bad_sha}")
    rev_out = subprocess.check_output(rev_cmd, text=True)
    tail_commits = [
        line.strip() for line in rev_out.splitlines() if line.strip()
    ]
    if not tail_commits:
        print(
            f"No commits found between {good_sha} and {bad_sha}.",
            file=sys.stderr,
        )
        return 1
    commits = [good_sha] + [c[:12] for c in tail_commits]
    print(
        f"Bisecting {bench.id} metric `{args.metric}` across {len(commits)} "
        f"commits ({commits[0]}..{commits[-1]})...",
        file=sys.stderr,
        flush=True,
    )

    build_root = Path(args.build_dir).resolve()
    host_tc = discover_toolchain(
        REPO_ROOT,
        Path(args.toolchain).resolve() if args.toolchain else None,
    )
    wt = create_temp_worktree(REPO_ROOT, good_sha)
    detected_unit = ""
    detected_better = "lower"

    def measure_commit(sha: str) -> float:
        nonlocal detected_unit, detected_better
        print(
            f"  [bisect] Measuring {sha}...",
            file=sys.stderr,
            flush=True,
        )
        subprocess.run(
            ["git", "-C", str(wt), "checkout", "--detach", "--force", sha],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        if args.ab_build_stage1:
            tc_dir: Optional[Path] = ensure_stage1_toolchain_for_worktree(
                wt,
                build_root,
                repo_root=REPO_ROOT,
                verbose=args.verbose,
            )
        else:
            tc_dir = (
                Path(args.toolchain).resolve()
                if args.toolchain
                else (host_tc.skc.parent if host_tc.skc else None)
            )
        cfg = _make_run_config(
            args,
            repo_root=wt,
            build_dir=build_root / "bisect" / sha,
            toolchain_dir=tc_dir,
        )
        tc = discover_toolchain(cfg.repo_root, cfg.toolchain_dir)
        res = execute_benchmark(bench, cfg, tc, tag=f"bisect-{sha}")
        if res.get("status") != "ok":
            raise RuntimeError(
                f"Benchmark skipped at {sha}: {res.get('reason', '')}"
            )
        metrics = res.get("metrics", {})
        if args.metric not in metrics:
            avail = ", ".join(sorted(metrics.keys()))
            raise RuntimeError(
                f"Metric `{args.metric}` not emitted by {bench.id} "
                f"(available: {avail})"
            )
        m = metrics[args.metric]
        detected_unit = str(m.get("unit", ""))
        detected_better = str(m.get("better", "lower"))
        val = float(m["value"])
        print(
            f"    -> {sha}: {format_value(val, detected_unit)} {detected_unit}",
            file=sys.stderr,
            flush=True,
        )
        return val

    try:
        good_val = measure_commit(commits[0])
        bad_val = measure_commit(commits[-1])
        better = detected_better if args.direction == "auto" else args.direction
        thresh = args.threshold if args.threshold is not None else 5.0
        result = bisect_commits(
            commits,
            measure_commit,
            good_val,
            bad_val,
            threshold_pct=thresh,
            better=better,
        )
    finally:
        remove_temp_worktree(REPO_ROOT, wt)

    print()
    if not result["found"]:
        print(f"Bisect inconclusive: {result['reason']}")
        return 1

    culprit = result["culprit"]
    last_good = result["last_good"]
    subject = subprocess.check_output(
        ["git", "-C", str(REPO_ROOT), "log", "-1", "--oneline", culprit],
        text=True,
    ).strip()
    if args.markdown:
        print(f"### Bisect result for `{bench.id}` (`{args.metric}`)")
        print()
        print(f"- **First bad commit:** `{subject}`")
        print(f"- **Last good commit:** `{last_good}`")
        print(f"- **Threshold:** `{thresh:.1f}%` (`{better}` is better)")
        print()
        print("| Step | Commit | Value | Regressed |")
        print("| ---: | --- | ---: | --- |")
        for step, p in enumerate(result["probes"], 1):
            v = f"{format_value(p['value'], detected_unit)} {detected_unit}".strip()
            flag = "**YES**" if p["regressed"] else "no"
            print(f"| {step} | `{p['commit']}` | {v} | {flag} |")
    else:
        print(f"First bad commit: {subject}")
        print(f"Last good commit: {last_good}")
        print(f"Threshold: {thresh:.1f}% ({better} is better)")
        print()
        for step, p in enumerate(result["probes"], 1):
            v = f"{format_value(p['value'], detected_unit)} {detected_unit}".strip()
            status = "BAD" if p["regressed"] else "good"
            print(f"  {step:>2}. {p['commit']}  {v:>14}  [{status}]")
    return 0


def _add_filter_args(p: argparse.ArgumentParser) -> None:
    p.add_argument(
        "patterns",
        nargs="*",
        help="Benchmark IDs, suite names, or globs (e.g. runtime-gc/minor-*)",
    )
    p.add_argument("--suite", help="Filter by suite name")
    p.add_argument("--tag", action="append", help="Filter by tag (repeatable)")
    p.add_argument("--pr", type=int, help="Filter by PR number")
    p.add_argument(
        "--path",
        action="append",
        help="Filter to benchmarks covering a repo file path (repeatable)",
    )
    p.add_argument(
        "--search", help="Substring search in id/description/metrics"
    )
    p.add_argument(
        "--include-heavy",
        action="store_true",
        help="Include slow/heavy full-repo benchmarks when filtering broadly",
    )


def _add_exec_args(p: argparse.ArgumentParser) -> None:
    p.add_argument(
        "--runs",
        type=int,
        default=5,
        help="Timed runs per benchmark (default 5)",
    )
    p.add_argument(
        "--warmup",
        type=int,
        default=1,
        help="Warmup runs per benchmark (default 1)",
    )
    p.add_argument(
        "--quick",
        action="store_true",
        help="Fast smoke mode (1 timed run, 0 warmups, smaller iterations)",
    )
    p.add_argument(
        "--opt-level",
        default="O2",
        choices=["O0", "O2", "O3"],
        help="Clang optimization level for C/Wasm runtime benchmarks (default O2)",
    )
    p.add_argument(
        "--toolchain",
        help="Directory containing skc/skargo/skfmt (default: stage1, stage0, PATH)",
    )
    p.add_argument(
        "--skip-mode",
        default="default",
        choices=["default", "one-shot", "no-gc"],
        help="Compilation mode for .sk benchmarks (default: reactive --gc)",
    )
    p.add_argument(
        "--skcopt",
        action="append",
        help="Extra flag forwarded to skc via --skcopt (repeatable)",
    )
    p.add_argument(
        "--build-dir",
        default=str(DEFAULT_BUILD_DIR),
        help="Build cache directory (default: benchmarks/.build)",
    )
    p.add_argument(
        "--rusage",
        action="store_true",
        help="Capture per-round child rusage metrics (user/sys ms, page faults, ctx switches)",
    )
    p.add_argument(
        "--perf-stat",
        action="store_true",
        help="Capture Linux `perf stat` hardware counters when `perf` is available",
    )
    p.add_argument(
        "--build-skdb-wasm",
        action="store_true",
        help="Auto-build sql/ts before running skdb/wasm-* benchmarks if missing",
    )
    p.add_argument(
        "--build-skipruntime",
        action="store_true",
        help="Auto-build skipruntime-ts before running skipruntime/* benchmarks if missing",
    )
    p.add_argument(
        "--markdown",
        action="store_true",
        help="Format output as PR-ready GitHub-flavored Markdown",
    )
    p.add_argument(
        "--threshold",
        type=float,
        help="Override regression/improvement percent threshold",
    )
    p.add_argument(
        "--min-effect",
        type=float,
        default=0.0,
        help="Minimum percent effect floor below which deltas are treated as noise (default 0.0)",
    )
    p.add_argument(
        "--alpha",
        type=float,
        default=0.05,
        help="Significance level for Mann-Whitney U and bootstrap CI (default 0.05)",
    )
    p.add_argument(
        "--fail-on-regression",
        action="store_true",
        help="Exit with code 2 if any metric regresses past threshold",
    )
    p.add_argument(
        "-v", "--verbose", action="store_true", help="Verbose build output"
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="benchmarks/run.py",
        description="Reproducible fine-grained benchmarks for Skip PRs.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_list = sub.add_parser("list", help="List available benchmarks")
    _add_filter_args(p_list)
    p_list.add_argument("-v", "--verbose", action="store_true")
    p_list.set_defaults(func=cmd_list)

    p_diff = sub.add_parser(
        "for-diff", help="Suggest benchmarks for files changed in git diff"
    )
    p_diff.add_argument(
        "base",
        nargs="?",
        default="origin/main",
        help="Git base ref (default: origin/main)",
    )
    p_diff.add_argument("--include-heavy", action="store_true")
    p_diff.set_defaults(func=cmd_for_diff)

    p_run = sub.add_parser("run", help="Run selected benchmarks")
    _add_filter_args(p_run)
    _add_exec_args(p_run)
    p_run.add_argument(
        "--for-diff",
        nargs="?",
        const="",
        default=None,
        metavar="BASE_REF",
        help="Run benchmarks covering files changed vs BASE_REF (default origin/main)",
    )
    p_run.add_argument("--save", help="Save JSON results to path")
    p_run.add_argument(
        "--compare", help="Compare against a previously saved baseline JSON"
    )
    p_run.add_argument(
        "--ignore-metadata-warnings",
        action="store_true",
        help="Suppress host/flag mismatch warnings when using --compare",
    )
    p_run.set_defaults(func=cmd_run)

    p_cmp = sub.add_parser(
        "compare", help="Compare two saved benchmark JSON files"
    )
    p_cmp.add_argument("before", help="Baseline JSON path")
    p_cmp.add_argument("after", help="Candidate JSON path")
    p_cmp.add_argument("--before-label", help="Column header for baseline")
    p_cmp.add_argument("--after-label", help="Column header for candidate")
    p_cmp.add_argument("--markdown", action="store_true")
    p_cmp.add_argument("--threshold", type=float)
    p_cmp.add_argument("--min-effect", type=float, default=0.0)
    p_cmp.add_argument("--alpha", type=float, default=0.05)
    p_cmp.add_argument("--ignore-metadata-warnings", action="store_true")
    p_cmp.add_argument("--fail-on-regression", action="store_true")
    p_cmp.set_defaults(func=cmd_compare)

    p_ab = sub.add_parser(
        "ab",
        help="Run counterbalanced interleaved A/B benchmarks against a base git ref",
    )
    p_ab.add_argument(
        "--base",
        default="origin/main",
        help="Git ref for baseline A (default: origin/main)",
    )
    p_ab.add_argument(
        "--for-diff",
        nargs="?",
        const="",
        default=None,
        metavar="BASE_REF",
        help="Run benchmarks covering files changed vs BASE_REF (default: --base)",
    )
    p_ab.add_argument(
        "--base-toolchain",
        help="Optional toolchain bin dir for baseline A",
    )
    p_ab.add_argument(
        "--ab-build-stage1",
        action="store_true",
        help="Build (and SHA-cache) stage1 skc/skargo in both base and current worktrees",
    )
    p_ab.add_argument("--save-before", help="Save baseline JSON to path")
    p_ab.add_argument("--save-after", help="Save candidate JSON to path")
    _add_filter_args(p_ab)
    _add_exec_args(p_ab)
    p_ab.set_defaults(func=cmd_ab)

    p_bisect = sub.add_parser(
        "bisect",
        help="Binary-search a commit range to find the commit that introduced a regression",
    )
    p_bisect.add_argument("--good", required=True, help="Known-good git ref")
    p_bisect.add_argument("--bad", default="HEAD", help="Known-bad git ref")
    p_bisect.add_argument(
        "benchmark", help="Exact benchmark ID (e.g. runtime-gc/minor-evac-dag)"
    )
    p_bisect.add_argument(
        "--metric",
        required=True,
        help="Metric name emitted by the benchmark (e.g. us_per_gc)",
    )
    p_bisect.add_argument(
        "--direction",
        default="auto",
        choices=["auto", "lower", "higher"],
        help="Whether lower or higher is better (default: auto from metric)",
    )
    p_bisect.add_argument(
        "--first-parent",
        action="store_true",
        help="Follow only first-parent merge commits in git rev-list",
    )
    p_bisect.add_argument(
        "--ab-build-stage1",
        action="store_true",
        help="Build (and SHA-cache) stage1 skc/skargo for each probed commit",
    )
    _add_exec_args(p_bisect)
    p_bisect.set_defaults(func=cmd_bisect)

    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    load_all_suites()
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
