#!/usr/bin/env python3
"""Driver for CI benchmarks (Buildkite `_PIPELINE_RUNTYPE=benchmarks`).

Subcommands:
  run                Execute benchmarks for schedule, pull_request, or workflow_dispatch.
  comment            Post or update the sticky Markdown benchmark comment on a PR.
  report-regression  Open or update the deduplicated weekly perf-regression issue.
  selftest           Run unit tests for baseline discovery, regression gating, and formatting.
"""

from __future__ import annotations

import argparse
import datetime
import io
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

COMMENT_MARKER = "<!-- skip-benchmarks-comment -->"
ISSUE_MARKER = "<!-- skip-weekly-benchmark-regression -->"
MAX_GITHUB_BODY_BYTES = 60000
TRUNCATE_PREFIX_BYTES = 59500

DETERMINISTIC_UNITS = {"slots", "fns", "count", "pages"}
DETERMINISTIC_NAMES = {
    "ir_mb",
    "vtables_kb",
    "defined_fns",
    "vtable_slots",
    "iterator_vtable_slots",
    "iterator_map_fns",
    "throw_oob_calls",
    "page_count",
    "footprint_mb",
    "live_after_mb",
    "mapped_after_mb",
    "punched_mb",
    "binary_kb",
    "binary_mb",
    "dev_wasm_kb",
    "rel_wasm_kb",
    "state_db_mb",
    "db_before_kb",
    "db_after_kb",
    "linear_mem_mb",
    "major_gcs",
    "minor_gcs",
}


class _StripAuthRedirect(urllib.request.HTTPRedirectHandler):
    """Drop Authorization header on cross-host redirects (Azure blob SAS)."""

    def redirect_request(
        self, req: Any, fp: Any, code: int, msg: str, headers: Any, newurl: str
    ) -> Any:
        new_req = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new_req is not None:
            new_req.remove_header("Authorization")
        return new_req


def _git_output(args: Sequence[str], check: bool = True) -> str:
    res = subprocess.run(
        ["git", *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=check,
    )
    return res.stdout.strip()


def _resolve_commit(ref: str) -> Optional[str]:
    if not ref:
        return None
    res = subprocess.run(
        ["git", "rev-parse", "--verify", f"{ref}^{{commit}}"],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
    )
    return res.stdout.strip() if res.returncode == 0 else None


def _ensure_ref(ref: str) -> str:
    sha = _resolve_commit(ref)
    if sha is None:
        subprocess.run(
            ["git", "fetch", "--no-tags", "origin", ref],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
        sha = _resolve_commit(ref)
    if sha is None:
        raise SystemExit(
            f"ERROR: base_ref '{ref}' could not be resolved to a commit"
        )
    return sha


def _run_tee(
    cmd: Sequence[str],
    out_file: Path,
    *,
    append: bool = False,
    check: bool = True,
) -> int:
    """Run cmd, streaming stdout live while also writing it to out_file."""
    mode = "a" if append else "w"
    with out_file.open(mode, encoding="utf-8") as fh:
        proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=None,
            text=True,
        )
        assert proc.stdout is not None
        for line in proc.stdout:
            sys.stdout.write(line)
            sys.stdout.flush()
            fh.write(line)
        rc = proc.wait()
    if check and rc != 0:
        raise subprocess.CalledProcessError(rc, list(cmd))
    return rc


def _ab_supports_for_diff() -> bool:
    res = subprocess.run(
        [sys.executable, "./benchmarks/run.py", "ab", "--help"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    return "--for-diff" in res.stdout


def _collect_diff_path_args(base_ref: str) -> List[str]:
    out = _git_output(["diff", "--name-only", f"{base_ref}...HEAD"])
    args: List[str] = []
    for line in out.splitlines():
        path = line.strip()
        if path:
            args.extend(["--path", path])
    return args


def _has_matching_benchmarks(path_args: Sequence[str]) -> bool:
    if not path_args:
        return False
    res = subprocess.run(
        [sys.executable, "./benchmarks/run.py", "list", *path_args],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    return res.returncode == 0


def select_baselines_from_artifacts(
    artifacts: Sequence[Dict[str, Any]],
    sha_resolver: Any,
    *,
    now: Optional[datetime.datetime] = None,
    anchor_window_days: int = 35,
) -> Dict[str, Optional[Dict[str, str]]]:
    """Pick prev (latest) and anchor (oldest within window) baseline entries."""
    now = now or datetime.datetime.now(datetime.timezone.utc)
    anchor_cutoff = now - datetime.timedelta(days=anchor_window_days)

    eligible = [
        a
        for a in artifacts
        if not a.get("expired")
        and str(a.get("name", "")).startswith("benchmarks-baseline-")
    ]
    eligible.sort(key=lambda a: str(a.get("created_at", "")), reverse=True)

    prev_info: Optional[Dict[str, str]] = None
    anchor_info: Optional[Dict[str, str]] = None

    for art in eligible:
        sha = sha_resolver(art)
        if not sha:
            continue
        entry = {
            "sha": sha,
            "short": sha[:9],
            "artifact": str(art.get("name", "")),
            "created_at": str(art.get("created_at", "")),
        }
        if prev_info is None:
            prev_info = entry
            continue
        try:
            created = datetime.datetime.fromisoformat(
                entry["created_at"].replace("Z", "+00:00")
            )
        except ValueError:
            continue
        if created >= anchor_cutoff and sha != prev_info["sha"]:
            anchor_info = entry

    return {"prev": prev_info, "anchor": anchor_info}


def discover_schedule_baselines(
    repo: str, token: str
) -> Dict[str, Optional[Dict[str, str]]]:
    """Query GitHub Actions Artifacts API for previous and ~4-week anchor baselines."""
    if not repo or not token:
        return {"prev": None, "anchor": None}

    opener = urllib.request.build_opener(_StripAuthRedirect)

    def api_get_json(url: str) -> Dict[str, Any]:
        req = urllib.request.Request(
            url,
            headers={
                "Authorization": f"Bearer {token}",
                "Accept": "application/vnd.github+json",
                "X-GitHub-Api-Version": "2022-11-28",
            },
        )
        with opener.open(req, timeout=30) as resp:
            return json.loads(resp.read().decode("utf-8"))

    def extract_sha(art: Dict[str, Any]) -> Optional[str]:
        url = art.get("archive_download_url")
        if not url:
            return None
        try:
            req = urllib.request.Request(
                url,
                headers={
                    "Authorization": f"Bearer {token}",
                    "Accept": "application/vnd.github+json",
                },
            )
            with opener.open(req, timeout=60) as resp:
                data = resp.read()
            with zipfile.ZipFile(io.BytesIO(data)) as zf:
                names = [
                    n
                    for n in zf.namelist()
                    if n.endswith(".json")
                    and "baseline-" in os.path.basename(n)
                ]
                if not names:
                    names = [n for n in zf.namelist() if n.endswith(".json")]
                for name in sorted(names):
                    try:
                        payload = json.loads(zf.read(name).decode("utf-8"))
                    except Exception:
                        continue
                    sha = payload.get("metadata", {}).get("git_sha")
                    if sha:
                        return _resolve_commit(str(sha).strip())
        except Exception as exc:
            print(
                f"warning: skipping artifact {art.get('name')}: {exc}",
                file=sys.stderr,
            )
        return None

    artifacts: List[Dict[str, Any]] = []
    for page in range(1, 6):
        try:
            data = api_get_json(
                f"https://api.github.com/repos/{repo}/actions/artifacts"
                f"?per_page=100&page={page}"
            )
        except Exception as exc:
            print(
                f"warning: failed to list artifacts page {page}: {exc}",
                file=sys.stderr,
            )
            break
        batch = data.get("artifacts", [])
        if not batch:
            break
        artifacts.extend(batch)
        if len(batch) < 100:
            break

    return select_baselines_from_artifacts(artifacts, extract_sha)


def evaluate_ab_regressions(
    label: str,
    base_sha: str,
    before: Dict[str, Any],
    after: Dict[str, Any],
) -> List[Dict[str, Any]]:
    """Noise- and drift-aware regression gate over paired interleaved A/B JSON.

    - Deterministic structural/size metrics: flag if past metric's regression_pct.
    - Timing / RSS metrics: require all three:
        1. Practical effect size > max(metric threshold, 8% timing / 5% RSS)
        2. Paired interleaved round consistency
        3. Spread separation: |median_delta| > 2 * max(iqr_before, iqr_after)
    """
    regressions: List[Dict[str, Any]] = []
    b_benches = before.get("benchmarks", {})
    a_benches = after.get("benchmarks", {})

    for bid in sorted(set(b_benches) & set(a_benches)):
        if (
            b_benches[bid].get("status") != "ok"
            or a_benches[bid].get("status") != "ok"
        ):
            continue
        bm_map = b_benches[bid].get("metrics", {})
        am_map = a_benches[bid].get("metrics", {})
        for mname in sorted(set(bm_map) & set(am_map)):
            bm = bm_map[mname]
            am = am_map[mname]
            better = str(am.get("better", bm.get("better", "lower")))
            if better == "info":
                continue
            unit = str(am.get("unit", bm.get("unit", "")))
            bv = float(bm["value"])
            av = float(am["value"])
            if bv == 0.0:
                continue
            pct = ((av - bv) / abs(bv)) * 100.0
            signed_degradation = pct if better == "lower" else -pct

            is_deterministic = (
                mname in DETERMINISTIC_NAMES or unit in DETERMINISTIC_UNITS
            )
            base_thresh = float(am.get("regression_pct", 5.0))

            if is_deterministic:
                if signed_degradation > base_thresh:
                    regressions.append(
                        {
                            "baseline": label,
                            "base_sha": base_sha,
                            "benchmark": bid,
                            "metric": mname,
                            "kind": "structural",
                            "unit": unit,
                            "before": bv,
                            "after": av,
                            "pct": pct,
                            "threshold_pct": base_thresh,
                            "detail": f"deterministic > {base_thresh:.1f}%",
                        }
                    )
                continue

            is_rss = "rss" in mname.lower()
            min_pct = max(base_thresh, 5.0 if is_rss else 8.0)
            if signed_degradation <= min_pct:
                continue

            b_samples = [float(x) for x in bm.get("samples", [bv])]
            a_samples = [float(x) for x in am.get("samples", [av])]
            n = min(len(b_samples), len(a_samples))
            if better == "lower":
                worse_pairs = sum(
                    1 for i in range(n) if a_samples[i] > b_samples[i]
                )
            else:
                worse_pairs = sum(
                    1 for i in range(n) if a_samples[i] < b_samples[i]
                )

            iqr_b = float(bm.get("iqr") or 0.0)
            iqr_a = float(am.get("iqr") or 0.0)
            pooled_iqr = max(iqr_b, iqr_a)
            delta_abs = abs(av - bv)

            # Gate 3: spread separation (> 2x pooled IQR).
            if pooled_iqr > 0.0 and delta_abs <= 2.0 * pooled_iqr:
                continue

            # Gate 2: paired interleaved consistency.
            if n >= 5:
                if worse_pairs == n:
                    pass
                elif worse_pairs == n - 1 and (
                    pooled_iqr == 0.0 or delta_abs > 3.0 * pooled_iqr
                ):
                    pass
                else:
                    continue
            elif worse_pairs < n:
                continue

            iqr_ratio = (
                f"{delta_abs / pooled_iqr:.1f}x IQR"
                if pooled_iqr > 0.0
                else "0 IQR"
            )
            regressions.append(
                {
                    "baseline": label,
                    "base_sha": base_sha,
                    "benchmark": bid,
                    "metric": mname,
                    "kind": "rss" if is_rss else "timing",
                    "unit": unit,
                    "before": bv,
                    "after": av,
                    "pct": pct,
                    "threshold_pct": min_pct,
                    "detail": f"{worse_pairs}/{n} paired rounds worse, {iqr_ratio}",
                }
            )

    return regressions


def render_issue_markdown(
    regs: Sequence[Dict[str, Any]],
    *,
    head_sha: str,
    date_utc: str,
    run_url: str,
    repo: str,
) -> str:
    lines = [
        ISSUE_MARKER,
        f"## Confirmed Weekly Benchmark Regression ({date_utc})",
        "",
        f"- **Head commit**: `{head_sha[:9]}` (`main`)",
        "- **Runner**: `mistralaishared.azurecr.io/skip/ci:latest`, same-VM counterbalanced interleaved A/B (`--runs 5`)",
        f"- **Workflow run**: [View logs & JSON artifacts]({run_url})",
        "",
        "### Confirmed regressions",
        "",
        "| Baseline | Commit range | Benchmark | Metric | Before | After | Delta | Evidence |",
        "| --- | --- | --- | --- | ---: | ---: | ---: | --- |",
    ]
    benches_by_base: Dict[str, set[str]] = {}
    for r in regs:
        bsha = str(r["base_sha"])
        benches_by_base.setdefault(bsha, set()).add(str(r["benchmark"]))
        cmp_url = (
            f"https://github.com/{repo}/compare/{bsha[:9]}...{head_sha[:9]}"
        )
        unit = str(r["unit"])
        bv = f"{float(r['before']):.4g} {unit}".strip()
        av = f"{float(r['after']):.4g} {unit}".strip()
        pct = f"{float(r['pct']):+.1f}%"
        lines.append(
            f"| {r['baseline']} | [`{bsha[:9]}...{head_sha[:9]}`]({cmp_url}) "
            f"| `{r['benchmark']}` | `{r['metric']}` | {bv} | {av} | **{pct}** | {r['detail']} |"
        )
    lines.extend(["", "### Reproduce locally", "", "```bash"])
    for bsha, bids in benches_by_base.items():
        lines.append(
            f"./benchmarks/run.py ab --base {bsha[:9]} --runs 5 --markdown {' '.join(sorted(bids))}"
        )
    lines.extend(
        [
            "```",
            "",
            (
                "_Gate: deterministic structural/size metrics must exceed their metric threshold; "
                "timing/RSS metrics must exceed `max(metric_threshold, 8% timing / 5% RSS)`, "
                "degrade consistently across paired interleaved rounds, and separate by `> 2x` pooled IQR._"
            ),
            "",
        ]
    )
    return "\n".join(lines)


def truncate_markdown(text: str, run_url: str) -> str:
    encoded = text.encode("utf-8")
    if len(encoded) <= MAX_GITHUB_BODY_BYTES:
        return text
    prefix = encoded[:TRUNCATE_PREFIX_BYTES].decode("utf-8", errors="ignore")
    return (
        f"{prefix}\n\n"
        f"...(truncated; see full results in [workflow artifacts]({run_url}))\n"
    )


def _load_json(path: Path) -> Dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8"))


def _save_json(path: Path, data: Any) -> None:
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def _run_schedule(
    out_dir: Path,
    table_file: Path,
    *,
    head_sha: str,
    head_short: str,
    date_utc: str,
    repo: str,
    token: str,
    run_url: str,
) -> Tuple[str, str, bool]:
    mode_desc = f"Weekly baseline & regression check on `main` (`{head_short}`, {date_utc})"
    out_json = out_dir / f"baseline-{date_utc}.json"
    baselines = discover_schedule_baselines(repo, token)
    prev = baselines.get("prev")
    anchor = baselines.get("anchor")
    prev_sha = prev["sha"] if prev else ""
    prev_art = prev["artifact"] if prev else ""
    anchor_sha = anchor["sha"] if anchor else ""
    anchor_art = anchor["artifact"] if anchor else ""

    all_regs: List[Dict[str, Any]] = []
    table_file.write_text("", encoding="utf-8")

    if not prev_sha:
        repro_cmd = "./benchmarks/run.py run --runs 5 --warmup 1 --markdown"
        with table_file.open("a", encoding="utf-8") as fh:
            fh.write(
                "### Initial weekly baseline — all non-heavy benchmarks "
                "(no prior archived baseline found)\n\n"
            )
        _run_tee(
            [
                sys.executable,
                "./benchmarks/run.py",
                "run",
                "--runs",
                "5",
                "--warmup",
                "1",
                "--markdown",
                "--save",
                str(out_json),
            ],
            table_file,
            append=True,
        )
    elif prev_sha == head_sha:
        repro_cmd = "./benchmarks/run.py run --runs 5 --warmup 1 --markdown"
        with table_file.open("a", encoding="utf-8") as fh:
            fh.write(
                f"### No new commits on `main` since previous baseline "
                f"(`{prev_sha[:9]}`, {prev_art})\n\n"
                "Skipping A/B comparison and recording fresh weekly baseline "
                "snapshot across all non-heavy benchmarks.\n\n"
            )
        _run_tee(
            [
                sys.executable,
                "./benchmarks/run.py",
                "run",
                "--runs",
                "5",
                "--warmup",
                "1",
                "--markdown",
                "--save",
                str(out_json),
            ],
            table_file,
            append=True,
        )
    else:
        prev_short = prev_sha[:9]
        repro_cmd = f"./benchmarks/run.py ab --base {prev_short} --runs 5 --warmup 1 --markdown"
        with table_file.open("a", encoding="utf-8") as fh:
            fh.write(
                f"### Same-VM A/B vs previous weekly baseline — all non-heavy benchmarks "
                f"(`{prev_short}` -> `{head_short}`, {prev_art})\n\n"
            )
        prev_before = out_dir / "prev-before.json"
        _run_tee(
            [
                sys.executable,
                "./benchmarks/run.py",
                "ab",
                "--base",
                prev_sha,
                "--runs",
                "5",
                "--warmup",
                "1",
                "--markdown",
                "--save-before",
                str(prev_before),
                "--save-after",
                str(out_json),
            ],
            table_file,
            append=True,
        )
        prev_regs = evaluate_ab_regressions(
            f"previous weekly ({prev_art})",
            prev_sha,
            _load_json(prev_before),
            _load_json(out_json),
        )
        _save_json(out_dir / "regressions-prev.json", prev_regs)
        all_regs.extend(prev_regs)

        if anchor_sha and anchor_sha not in (head_sha, prev_sha):
            anchor_short = anchor_sha[:9]
            with table_file.open("a", encoding="utf-8") as fh:
                fh.write(
                    f"\n### Drift check: same-VM A/B vs ~4-week anchor — all non-heavy benchmarks "
                    f"(`{anchor_short}` -> `{head_short}`, {anchor_art})\n\n"
                )
            anchor_before = out_dir / "anchor-before.json"
            anchor_after = out_dir / "anchor-after.json"
            rc = _run_tee(
                [
                    sys.executable,
                    "./benchmarks/run.py",
                    "ab",
                    "--base",
                    anchor_sha,
                    "--runs",
                    "5",
                    "--warmup",
                    "1",
                    "--markdown",
                    "--save-before",
                    str(anchor_before),
                    "--save-after",
                    str(anchor_after),
                ],
                table_file,
                append=True,
                check=False,
            )
            if rc == 0:
                anchor_regs = evaluate_ab_regressions(
                    f"4-week anchor ({anchor_art})",
                    anchor_sha,
                    _load_json(anchor_before),
                    _load_json(anchor_after),
                )
                _save_json(out_dir / "regressions-anchor.json", anchor_regs)
                all_regs.extend(anchor_regs)
            else:
                with table_file.open("a", encoding="utf-8") as fh:
                    fh.write(
                        f"\n_Note: anchor commit `{anchor_short}` could not run against the "
                        "current benchmark harness; skipped drift comparison._\n"
                    )

    has_regression = len(all_regs) > 0
    if has_regression:
        (out_dir / "issue.md").write_text(
            render_issue_markdown(
                all_regs,
                head_sha=head_sha,
                date_utc=date_utc,
                run_url=run_url,
                repo=repo,
            ),
            encoding="utf-8",
        )
    return mode_desc, repro_cmd, has_regression


def _run_pull_request(
    out_dir: Path,
    table_file: Path,
    *,
    head_short: str,
    pr_base_sha: str,
    pr_head_sha: str,
) -> Tuple[str, str]:
    _ensure_ref(pr_base_sha)
    base_short = _git_output(["rev-parse", "--short", pr_base_sha])
    pr_head_short = pr_head_sha[:9] if pr_head_sha else head_short
    mode_desc = f"PR diff A/B (`{base_short}` -> `{pr_head_short}`)"

    diff_path_args = _collect_diff_path_args(pr_base_sha)
    if not _has_matching_benchmarks(diff_path_args):
        repro_cmd = f"./benchmarks/run.py for-diff {base_short}"
        table_file.write_text(
            "No registered benchmarks cover the files changed in this PR.\n\n"
            "To run a specific suite or benchmark set manually, trigger the "
            "**benchmarks** workflow via **Actions -> benchmarks -> Run workflow** "
            "(optionally passing this PR number in `pr_number`).\n",
            encoding="utf-8",
        )
        return mode_desc, repro_cmd

    before_json = out_dir / "before.json"
    after_json = out_dir / "after.json"
    if _ab_supports_for_diff():
        repro_cmd = f"./benchmarks/run.py ab --base {base_short} --for-diff --runs 3 --markdown"
        cmd = [
            sys.executable,
            "./benchmarks/run.py",
            "ab",
            "--base",
            pr_base_sha,
            "--for-diff",
            "--runs",
            "3",
            "--markdown",
            "--save-before",
            str(before_json),
            "--save-after",
            str(after_json),
        ]
    else:
        repro_cmd = f"./benchmarks/run.py ab --base {base_short} --runs 3 --markdown <diff-paths>"
        cmd = [
            sys.executable,
            "./benchmarks/run.py",
            "ab",
            "--base",
            pr_base_sha,
            "--runs",
            "3",
            "--markdown",
            "--save-before",
            str(before_json),
            "--save-after",
            str(after_json),
            *diff_path_args,
        ]
    _run_tee(cmd, table_file)
    return mode_desc, repro_cmd


def _run_dispatch(
    out_dir: Path,
    table_file: Path,
    *,
    head_short: str,
    suite: str,
    benchmarks_input: str,
    base_ref: str,
    quick: bool,
    runs_str: str,
) -> Tuple[str, str]:
    if not re.fullmatch(r"[1-9][0-9]*", runs_str):
        raise SystemExit(
            f"ERROR: runs input must be a positive integer, got '{runs_str}'"
        )

    exec_args = ["--markdown"]
    if quick:
        exec_args.append("--quick")
    else:
        exec_args.extend(["--runs", runs_str])

    select_args: List[str] = []
    use_diff_selection = False
    if benchmarks_input:
        select_args = shlex.split(benchmarks_input)
    elif suite:
        select_args = ["--suite", suite]
    elif base_ref:
        use_diff_selection = True

    if base_ref:
        _ensure_ref(base_ref)
        base_short = _git_output(["rev-parse", "--short", base_ref])
        mode_desc = (
            f"Manual A/B (`{base_ref}` @ `{base_short}` -> `{head_short}`)"
        )
        before_json = out_dir / "before.json"
        after_json = out_dir / "after.json"

        if use_diff_selection:
            diff_path_args = _collect_diff_path_args(base_ref)
            if not _has_matching_benchmarks(diff_path_args):
                repro_cmd = f"./benchmarks/run.py for-diff {base_ref}"
                table_file.write_text(
                    f"No registered benchmarks cover the files changed relative to `{base_ref}`.\n",
                    encoding="utf-8",
                )
                return mode_desc, repro_cmd
            if _ab_supports_for_diff():
                repro_cmd = f"./benchmarks/run.py ab --base {base_ref} --for-diff {' '.join(exec_args)}"
                cmd = [
                    sys.executable,
                    "./benchmarks/run.py",
                    "ab",
                    "--base",
                    base_ref,
                    "--for-diff",
                    *exec_args,
                    "--save-before",
                    str(before_json),
                    "--save-after",
                    str(after_json),
                ]
            else:
                repro_cmd = f"./benchmarks/run.py ab --base {base_ref} {' '.join(exec_args)} <diff-paths>"
                cmd = [
                    sys.executable,
                    "./benchmarks/run.py",
                    "ab",
                    "--base",
                    base_ref,
                    *exec_args,
                    "--save-before",
                    str(before_json),
                    "--save-after",
                    str(after_json),
                    *diff_path_args,
                ]
        else:
            repro_cmd = f"./benchmarks/run.py ab --base {base_ref} {' '.join(exec_args)} {' '.join(select_args)}".strip()
            cmd = [
                sys.executable,
                "./benchmarks/run.py",
                "ab",
                "--base",
                base_ref,
                *exec_args,
                "--save-before",
                str(before_json),
                "--save-after",
                str(after_json),
                *select_args,
            ]
        _run_tee(cmd, table_file)
        return mode_desc, repro_cmd

    mode_desc = f"Manual run (`{head_short}`)"
    repro_cmd = f"./benchmarks/run.py run {' '.join(exec_args)} {' '.join(select_args)}".strip()
    _run_tee(
        [
            sys.executable,
            "./benchmarks/run.py",
            "run",
            *exec_args,
            "--save",
            str(out_dir / "results.json"),
            *select_args,
        ],
        table_file,
    )
    return mode_desc, repro_cmd


def cmd_run(_args: argparse.Namespace) -> int:
    # Container runs as root while the workspace is owned by the runner user.
    subprocess.run(
        ["git", "config", "--global", "--add", "safe.directory", "*"],
        check=True,
    )

    event_name = os.environ.get("EVENT_NAME", "workflow_dispatch")
    repo = os.environ.get("GITHUB_REPOSITORY", "")
    token = os.environ.get("GH_TOKEN", "")
    run_url = os.environ.get("RUN_URL") or os.environ.get(
        "BUILDKITE_BUILD_URL", ""
    )
    runner_label = (
        os.environ.get("BENCH_RUNNER_LABEL", "").strip()
        or "`mistralaishared.azurecr.io/skip/ci:latest`"
    )
    date_utc = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")

    out_dir = Path("bench-out")
    out_dir.mkdir(parents=True, exist_ok=True)
    table_file = out_dir / "table.md"
    summary_file = out_dir / "summary.md"

    head_sha = _git_output(["rev-parse", "HEAD"])
    head_short = _git_output(["rev-parse", "--short", "HEAD"])
    has_regression = False

    if event_name == "schedule":
        mode_desc, repro_cmd, has_regression = _run_schedule(
            out_dir,
            table_file,
            head_sha=head_sha,
            head_short=head_short,
            date_utc=date_utc,
            repo=repo,
            token=token,
            run_url=run_url,
        )
    elif event_name == "pull_request":
        mode_desc, repro_cmd = _run_pull_request(
            out_dir,
            table_file,
            head_short=head_short,
            pr_base_sha=os.environ.get("PR_BASE_SHA", ""),
            pr_head_sha=os.environ.get("PR_HEAD_SHA", ""),
        )
    else:
        mode_desc, repro_cmd = _run_dispatch(
            out_dir,
            table_file,
            head_short=head_short,
            suite=os.environ.get("INPUT_SUITE", "").strip(),
            benchmarks_input=os.environ.get("INPUT_BENCHMARKS", "").strip(),
            base_ref=os.environ.get("INPUT_BASE_REF", "").strip(),
            quick=os.environ.get("INPUT_QUICK", "false").lower() == "true",
            runs_str=os.environ.get("INPUT_RUNS", "3").strip() or "3",
        )

    summary = (
        f"{COMMENT_MARKER}\n"
        "## Skip Benchmarks\n\n"
        f"- **Mode**: {mode_desc}\n"
        f"- **Runner**: {runner_label}\n"
        f"- **Command**: `{repro_cmd}`\n"
        f"- **Workflow run**: [View logs & JSON artifacts]({run_url})\n\n"
        + table_file.read_text(encoding="utf-8")
    )
    summary_file.write_text(summary, encoding="utf-8")

    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with open(step_summary, "a", encoding="utf-8") as fh:
            fh.write(summary)

    gh_output = os.environ.get("GITHUB_OUTPUT")
    if gh_output:
        with open(gh_output, "a", encoding="utf-8") as fh:
            fh.write(f"date={date_utc}\n")
            fh.write(
                f"has_regression={'true' if has_regression else 'false'}\n"
            )
    return 0


def _gh_api_json(args: Sequence[str]) -> Any:
    out = subprocess.check_output(["gh", "api", *args], text=True)
    return json.loads(out)


def cmd_comment(_args: argparse.Namespace) -> int:
    event_name = os.environ.get("EVENT_NAME", "")
    repo = os.environ["GITHUB_REPOSITORY"]
    run_url = os.environ.get("RUN_URL", "")
    pr_number = (
        os.environ.get("PR_NUMBER_EVENT", "")
        if event_name == "pull_request"
        else os.environ.get("PR_NUMBER_INPUT", "")
    ).strip()

    if not re.fullmatch(r"[1-9][0-9]*", pr_number):
        raise SystemExit(f"ERROR: invalid PR number '{pr_number}'")

    summary_file = Path("bench-out/summary.md")
    body_file = Path("bench-out/comment.md")
    body_file.write_text(
        truncate_markdown(summary_file.read_text(encoding="utf-8"), run_url),
        encoding="utf-8",
    )

    pages = _gh_api_json(
        [
            "--paginate",
            "--slurp",
            f"/repos/{repo}/issues/{pr_number}/comments?per_page=100",
        ]
    )
    existing_id: Optional[int] = None
    for page in pages:
        for comment in page:
            if COMMENT_MARKER in str(comment.get("body") or ""):
                existing_id = int(comment["id"])
                break
        if existing_id is not None:
            break

    if existing_id is not None:
        subprocess.run(
            [
                "gh",
                "api",
                "--method",
                "PATCH",
                f"/repos/{repo}/issues/comments/{existing_id}",
                "-F",
                f"body=@{body_file}",
            ],
            stdout=subprocess.DEVNULL,
            check=True,
        )
        print(
            f"Updated sticky benchmark comment #{existing_id} on PR #{pr_number}."
        )
    else:
        subprocess.run(
            [
                "gh",
                "api",
                "--method",
                "POST",
                f"/repos/{repo}/issues/{pr_number}/comments",
                "-F",
                f"body=@{body_file}",
            ],
            stdout=subprocess.DEVNULL,
            check=True,
        )
        print(f"Posted sticky benchmark comment on PR #{pr_number}.")
    return 0


def cmd_report_regression(_args: argparse.Namespace) -> int:
    repo = os.environ["GITHUB_REPOSITORY"]
    date_utc = os.environ.get("DATE_UTC", "")
    run_url = os.environ.get("RUN_URL", "")

    issue_file = Path("bench-out/issue.md")
    if not issue_file.is_file() or issue_file.stat().st_size == 0:
        raise SystemExit(f"ERROR: expected non-empty {issue_file}")

    body_file = Path("bench-out/issue-body.md")
    body_file.write_text(
        truncate_markdown(issue_file.read_text(encoding="utf-8"), run_url),
        encoding="utf-8",
    )

    label_args: List[str] = []
    res = subprocess.run(
        [
            "gh",
            "label",
            "create",
            "perf-regression",
            "--repo",
            repo,
            "--color",
            "d73a4a",
            "--description",
            "Confirmed weekly benchmark regression",
            "--force",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    if res.returncode == 0:
        label_args = ["--label", "perf-regression"]

    pages = _gh_api_json(
        [
            "--paginate",
            "--slurp",
            f"/repos/{repo}/issues?state=open&per_page=100",
        ]
    )
    existing_issue: Optional[int] = None
    for page in pages:
        for issue in page:
            if issue.get("pull_request") is not None:
                continue
            if ISSUE_MARKER in str(issue.get("body") or ""):
                existing_issue = int(issue["number"])
                break
        if existing_issue is not None:
            break

    if existing_issue is not None:
        subprocess.run(
            [
                "gh",
                "api",
                "--method",
                "POST",
                f"/repos/{repo}/issues/{existing_issue}/comments",
                "-F",
                f"body=@{body_file}",
            ],
            stdout=subprocess.DEVNULL,
            check=True,
        )
        print(
            f"Appended weekly regression report to existing open issue #{existing_issue}."
        )
    else:
        subprocess.run(
            [
                "gh",
                "issue",
                "create",
                "--repo",
                repo,
                "--title",
                f"perf: weekly benchmark regression detected ({date_utc})",
                *label_args,
                "--body-file",
                str(body_file),
            ],
            check=True,
        )
    return 0


def cmd_selftest(_args: argparse.Namespace) -> int:
    # 1. Regression gate scenarios.
    before = {
        "benchmarks": {
            "runtime-gc/minor-evac-dag": {
                "status": "ok",
                "metrics": {
                    "noisy_ms": {
                        "value": 100.0,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 5.0,
                        "samples": [96, 100, 105, 98, 101],
                    },
                    "spike_ms": {
                        "value": 100.0,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 1.0,
                        "samples": [99, 100, 100, 101, 100],
                    },
                    "real_ms": {
                        "value": 100.0,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 1.5,
                        "samples": [99, 100, 101, 100, 99.5],
                    },
                    "one_noisy_base_ms": {
                        "value": 100.0,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 1.0,
                        "samples": [120, 100, 100, 99.5, 100.5],
                    },
                    "mobjs_s": {
                        "value": 100.0,
                        "unit": "M/s",
                        "better": "higher",
                        "regression_pct": 5.0,
                        "iqr": 1.0,
                        "samples": [101, 100, 99, 100, 100.5],
                    },
                },
            },
            "compiler/skc-vtable-and-ir-metrics": {
                "status": "ok",
                "metrics": {
                    "ir_mb": {
                        "value": 10.0,
                        "unit": "MB",
                        "better": "lower",
                        "regression_pct": 1.0,
                        "iqr": 0.0,
                        "samples": [10.0],
                    },
                    "vtable_slots": {
                        "value": 1000.0,
                        "unit": "slots",
                        "better": "lower",
                        "regression_pct": 0.5,
                        "iqr": 0.0,
                        "samples": [1000.0],
                    },
                },
            },
        }
    }
    after = {
        "benchmarks": {
            "runtime-gc/minor-evac-dag": {
                "status": "ok",
                "metrics": {
                    "noisy_ms": {
                        "value": 106.0,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 5.0,
                        "samples": [102, 106, 110, 103, 108],
                    },
                    "spike_ms": {
                        "value": 100.5,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 1.0,
                        "samples": [100, 100.5, 145.0, 101, 99.5],
                    },
                    "real_ms": {
                        "value": 112.0,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 1.5,
                        "samples": [111, 112, 113, 112, 111.5],
                    },
                    "one_noisy_base_ms": {
                        "value": 112.0,
                        "unit": "ms",
                        "better": "lower",
                        "regression_pct": 5.0,
                        "iqr": 1.0,
                        "samples": [111, 112, 112.5, 111.5, 112.0],
                    },
                    "mobjs_s": {
                        "value": 85.0,
                        "unit": "M/s",
                        "better": "higher",
                        "regression_pct": 5.0,
                        "iqr": 1.0,
                        "samples": [86, 85, 84, 85, 85.5],
                    },
                },
            },
            "compiler/skc-vtable-and-ir-metrics": {
                "status": "ok",
                "metrics": {
                    "ir_mb": {
                        "value": 10.2,
                        "unit": "MB",
                        "better": "lower",
                        "regression_pct": 1.0,
                        "iqr": 0.0,
                        "samples": [10.2],
                    },
                    "vtable_slots": {
                        "value": 1002.0,
                        "unit": "slots",
                        "better": "lower",
                        "regression_pct": 0.5,
                        "iqr": 0.0,
                        "samples": [1002.0],
                    },
                },
            },
        }
    }
    regs = evaluate_ab_regressions(
        "previous weekly", "abcdef123456", before, after
    )
    flagged = sorted(r["metric"] for r in regs)
    expected = ["ir_mb", "mobjs_s", "one_noisy_base_ms", "real_ms"]
    assert flagged == expected, f"Expected {expected}, got {flagged}"

    # 2. Baseline selection from artifacts.
    now = datetime.datetime(2026, 12, 11, 4, 0, tzinfo=datetime.timezone.utc)
    fake_artifacts = [
        {
            "name": "benchmarks-results",
            "expired": False,
            "created_at": "2026-12-10T04:00:00Z",
            "sha": "ignored",
        },
        {
            "name": "benchmarks-baseline-2026-12-06",
            "expired": False,
            "created_at": "2026-12-06T04:00:00Z",
            "sha": "aaaa11111111",
        },
        {
            "name": "benchmarks-baseline-2026-11-29",
            "expired": False,
            "created_at": "2026-11-29T04:00:00Z",
            "sha": "bbbb22222222",
        },
        {
            "name": "benchmarks-baseline-2026-11-15",
            "expired": False,
            "created_at": "2026-11-15T04:00:00Z",
            "sha": "cccc33333333",
        },
        {
            "name": "benchmarks-baseline-2026-10-01",
            "expired": False,
            "created_at": "2026-10-01T04:00:00Z",
            "sha": "dddd44444444",
        },
        {
            "name": "benchmarks-baseline-2026-12-09",
            "expired": True,
            "created_at": "2026-12-09T04:00:00Z",
            "sha": "eeee55555555",
        },
    ]
    picked = select_baselines_from_artifacts(
        fake_artifacts, lambda a: a["sha"], now=now
    )
    assert picked["prev"] is not None
    assert picked["prev"]["sha"] == "aaaa11111111"
    assert picked["anchor"] is not None
    assert picked["anchor"]["sha"] == "cccc33333333"

    # 3. Issue rendering & markdown truncation.
    issue_md = render_issue_markdown(
        regs,
        head_sha="999988887777",
        date_utc="2026-12-11",
        run_url="https://example.invalid/run/1",
        repo="mistralai/skip",
    )
    assert ISSUE_MARKER in issue_md
    assert "abcdef123...999988887" in issue_md
    long_text = "x" * 70000
    truncated = truncate_markdown(long_text, "https://example.invalid/run/1")
    assert len(truncated.encode("utf-8")) <= MAX_GITHUB_BODY_BYTES
    assert "truncated" in truncated

    with tempfile.TemporaryDirectory() as td:
        out_path = Path(td) / "tee.txt"
        _run_tee([sys.executable, "-c", "print('ok')"], out_path)
        assert out_path.read_text(encoding="utf-8").strip() == "ok"

    print("bin/ci_benchmarks.py selftest: ALL PASSED")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="bin/ci_benchmarks.py",
        description="CI driver for on-demand and scheduled Skip benchmarks.",
    )
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("run").set_defaults(func=cmd_run)
    sub.add_parser("comment").set_defaults(func=cmd_comment)
    sub.add_parser("report-regression").set_defaults(func=cmd_report_regression)
    sub.add_parser("selftest").set_defaults(func=cmd_selftest)
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
