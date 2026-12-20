#!/usr/bin/env python3
"""Generate the on-demand Buildkite benchmarks pipeline (`_PIPELINE_RUNTYPE=benchmarks`).

Uploaded from `.buildkite/pipeline.yml` when `_PIPELINE_RUNTYPE=benchmarks`.
Runs PR/branch interleaved A/B or single-commit benchmarks via
`bin/ci_benchmarks.py run` on a pinned dedicated CPU class
(`ci-swedencentral-canary`, `cpu-16x48gi`).

Environment variables (all optional; legacy `INPUT_*` names also accepted):
  BENCH_SUITE       Optional benchmark suite (e.g. runtime-gc, prelude, skstore,
                    compiler, skdb, skipruntime, packages, docker)
  BENCH_BENCHMARKS  Optional space-separated benchmark IDs or globs (overrides suite)
  BENCH_BASE_REF    Base git ref for A/B comparison (default: origin/main;
                    set to empty string "" for a single-commit run)
  BENCH_QUICK       Fast smoke mode (--quick): "true" (default) or "false"
  BENCH_RUNS        Timed runs per benchmark when BENCH_QUICK=false (default: 3)
  BENCH_DOCKERD     Attach dockerd sidecar ("true"/"1"; auto-enabled for docker suite)
"""

from __future__ import annotations

import os
from pathlib import Path
import shlex
import sys
from typing import Any, Mapping

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_pipeline as gp  # noqa: E402

BENCH_TIMEOUT_MINUTES = 120
BENCH_RESOURCE_TIER = "xlarge"
BENCH_ARTIFACTS = ["bench-out/**/*"]
BENCH_RUNNER_LABEL = (
    f"Buildkite (`{gp.QUEUE}`, "
    f"`{gp.RESOURCE_CLASSES[BENCH_RESOURCE_TIER]}`, `mistralaishared.azurecr.io/skip/ci`)"
)


def _env_opt(
    environ: Mapping[str, str],
    primary: str,
    fallback: str,
    default: str,
    *,
    allow_empty: bool = False,
) -> str:
    if primary in environ:
        val = environ[primary].strip()
        if allow_empty or val:
            return val
    if fallback in environ:
        val = environ[fallback].strip()
        if allow_empty or val:
            return val
    return default


def _needs_dockerd(
    suite: str, benchmarks: str, environ: Mapping[str, str]
) -> bool:
    flag = environ.get("BENCH_DOCKERD", "").strip().lower()
    if flag in ("1", "true", "yes"):
        return True
    if suite == "docker":
        return True
    return any(
        tok == "docker" or tok.startswith("docker/")
        for tok in shlex.split(benchmarks)
    )


def _benchmark_checkout_lines(base_ref: str) -> list[str]:
    """Full (non-shallow, non-blobless) Warden checkout for A/B worktrees.

    `benchmarks/run.py ab --base <ref>` runs `git diff <base>...HEAD` and
    `git worktree add --detach`, which require merge-base history and local
    blobs after Warden credentials are unset.
    """
    repo_name = gp.WARDEN_REPO.split("/", 1)[-1]
    url = f"https://github.com/{gp.WARDEN_REPO}.git"
    lines = [
        "_wtok=$(mktemp /tmp/warden-tok.XXXXXX)",
        "/opt/ci-tools/bin/warden-cli github \\",
        f'  --private-access-token "${gp.WARDEN_SECRET}" \\',
        f"  --url {gp.WARDEN_URL} \\",
        f"  --repository {shlex.quote(repo_name)} --perm contents:read \\",
        '  --retries 6 --retry-delay-ms 3000 -o "$_wtok"',
        '[ -s "$_wtok" ] || { echo "Empty Warden token" >&2; exit 1; }',
        '_whdr="Authorization: Basic $(printf \'x-access-token:%s\' "$(cat "$_wtok")" | base64 -w0)"',
        'rm -f "$_wtok"',
        '_sha=$(buildkite-agent meta-data get buildkite:git:commit --default "$BUILDKITE_COMMIT")',
        f"git init -q && git remote add origin {shlex.quote(url)}",
        f'if ! git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags origin "$_sha"; then',
        f'  git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags origin "refs/pull/$BUILDKITE_PULL_REQUEST/head"',
        "fi",
        "git checkout -qf FETCH_HEAD",
        f'git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags origin "+refs/heads/main:refs/remotes/origin/main"',
    ]
    if base_ref and base_ref not in ("origin/main", "main"):
        fetch_target = (
            base_ref[len("origin/") :]
            if base_ref.startswith("origin/")
            else base_ref
        )
        refspec = (
            f"+refs/heads/{fetch_target}:refs/remotes/origin/{fetch_target}"
            if base_ref.startswith("origin/")
            else fetch_target
        )
        lines.append(
            f'git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags origin {shlex.quote(refspec)}'
        )
    lines.append("unset _wtok _whdr _sha")
    return lines


def generate_benchmarks_pipeline(
    repo_root: Path = gp.REPO_ROOT,
    environ: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    env_src = os.environ if environ is None else environ
    image = gp.ci_full_image(gp.load_ci_image(repo_root))

    suite = _env_opt(env_src, "BENCH_SUITE", "INPUT_SUITE", "")
    benchmarks = _env_opt(env_src, "BENCH_BENCHMARKS", "INPUT_BENCHMARKS", "")
    base_ref = _env_opt(
        env_src,
        "BENCH_BASE_REF",
        "INPUT_BASE_REF",
        "origin/main",
        allow_empty=True,
    )
    quick = _env_opt(env_src, "BENCH_QUICK", "INPUT_QUICK", "true")
    runs = _env_opt(env_src, "BENCH_RUNS", "INPUT_RUNS", "3")
    use_dockerd = _needs_dockerd(suite, benchmarks, env_src)

    step_env: dict[str, str] = {
        "BUILDKITE_SKIP_CHECKOUT": "true",
        "EVENT_NAME": "workflow_dispatch",
        "INPUT_SUITE": suite,
        "INPUT_BENCHMARKS": benchmarks,
        "INPUT_BASE_REF": base_ref,
        "INPUT_QUICK": quick,
        "INPUT_RUNS": runs,
        "BENCH_BUILD_SKDB_WASM": "1",
        "BENCH_BUILD_SKIPRUNTIME": "1",
        "BENCH_RUNNER_LABEL": BENCH_RUNNER_LABEL,
    }

    containers: list[dict[str, Any]] | None = None
    if use_dockerd:
        containers, forwarded = gp.SIDECAR_SETS["dockerd"]
        for k, v in forwarded.items():
            step_env.setdefault(k, v)
    plugins = gp.kubernetes_plugins(image, containers)

    label = ":stopwatch: benchmarks"
    if suite:
        label = f"{label} ({suite})"
    elif benchmarks:
        label = f"{label} (custom)"

    trap_lines = gp._annotation_trap_lines(
        "benchmarks",
        label,
        command_summary="python3 bin/ci_benchmarks.py run",
        artifact_hints=BENCH_ARTIFACTS,
    )
    cmd_lines = [
        "set -euo pipefail",
        *_benchmark_checkout_lines(base_ref),
        *gp.warden_submodule_lines(),
        *trap_lines,
        'RUN_URL="${BUILDKITE_BUILD_URL:-}" python3 bin/ci_benchmarks.py run',
        "if [ -s bench-out/summary.md ] && command -v buildkite-agent >/dev/null 2>&1; then",
        "  buildkite-agent annotate --style info --context benchmarks < bench-out/summary.md || true",
        "fi",
    ]

    step: dict[str, Any] = {
        "label": label,
        "key": "benchmarks",
        "timeout_in_minutes": BENCH_TIMEOUT_MINUTES,
        "env": step_env,
        "agents": {
            "queue": gp.QUEUE,
            "resource_class": gp.RESOURCE_CLASSES[BENCH_RESOURCE_TIER],
        },
        "image": image,
        "secrets": {gp.WARDEN_SECRET: gp.WARDEN_SECRET},
        "retry": gp.RETRY,
        "artifact_paths": BENCH_ARTIFACTS,
        "command": "\n".join(cmd_lines) + "\n",
    }
    if plugins:
        step["plugins"] = plugins
    return {"steps": [step]}


def build_pr_benchmarks_step(
    image: str, environ: Mapping[str, str] | None = None
) -> dict[str, Any]:
    """Build a non-blocking PR opt-in A/B benchmark step (`run-benchmarks` label)."""
    env_src = os.environ if environ is None else environ
    base_branch = env_src.get("BUILDKITE_PULL_REQUEST_BASE_BRANCH", "").strip()
    base_ref = f"origin/{base_branch}" if base_branch else "origin/main"
    step = generate_benchmarks_pipeline(
        environ={
            "BENCH_BASE_REF": base_ref,
            "BENCH_QUICK": env_src.get("BENCH_QUICK", "false"),
            "BENCH_RUNS": env_src.get("BENCH_RUNS", "3"),
        }
    )["steps"][0]
    step["image"] = image
    step["label"] = ":stopwatch: benchmarks (PR A/B)"
    step["soft_fail"] = True
    return step


def build_weekly_benchmarks_step(image: str) -> dict[str, Any]:
    """Build the weekly post-merge `main` baseline benchmark step (`soft_fail`).

    Records an ISO-week marker (`benchmarks-week-<YYYY>-W<WW>`) in the Azure
    Blob cache so subsequent `main` pushes in the same week skip re-running,
    and archives the weekly JSON/Markdown outputs both as Buildkite artifacts
    and under `benchmarks-snapshot-<YYYY>-W<WW>` in Azure Blob storage.
    """
    label = ":stopwatch: benchmarks (weekly baseline)"
    step_env: dict[str, str] = {
        "BUILDKITE_SKIP_CHECKOUT": "true",
        **gp.CACHE_ENV,
        "EVENT_NAME": "workflow_dispatch",
        "INPUT_SUITE": "",
        "INPUT_BENCHMARKS": "",
        "INPUT_BASE_REF": "",
        "INPUT_QUICK": "false",
        "INPUT_RUNS": "3",
        "BENCH_BUILD_SKDB_WASM": "1",
        "BENCH_BUILD_SKIPRUNTIME": "1",
        "BENCH_RUNNER_LABEL": BENCH_RUNNER_LABEL,
    }
    trap_lines = gp._annotation_trap_lines(
        "benchmarks-weekly",
        label,
        command_summary="python3 bin/ci_benchmarks.py run",
        artifact_hints=BENCH_ARTIFACTS,
    )
    cmd_lines = [
        "set -euo pipefail",
        *_benchmark_checkout_lines(""),
        *gp.warden_submodule_lines(),
        *trap_lines,
        "_bench_week=$(date -u +%G-W%V)",
        "mkdir -p /tmp/bench-stamp",
        'printf \'%s %s\\n\' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$(git rev-parse HEAD)" > /tmp/bench-stamp/last-run.txt',
        'bin/ci_bk_cache.sh save "benchmarks-week-${_bench_week}" -C /tmp/bench-stamp last-run.txt',
        "rm -rf /tmp/bench-stamp",
        'RUN_URL="${BUILDKITE_BUILD_URL:-}" python3 bin/ci_benchmarks.py run',
        "if [ -d bench-out ]; then",
        '  bin/ci_bk_cache.sh save "benchmarks-snapshot-${_bench_week}" bench-out || true',
        "fi",
        "if [ -s bench-out/summary.md ] && command -v buildkite-agent >/dev/null 2>&1; then",
        "  buildkite-agent annotate --style info --context benchmarks-weekly < bench-out/summary.md || true",
        "fi",
    ]
    return {
        "label": label,
        "key": "benchmarks-weekly",
        "soft_fail": True,
        "timeout_in_minutes": BENCH_TIMEOUT_MINUTES,
        "env": step_env,
        "agents": {
            "queue": gp.QUEUE,
            "resource_class": gp.RESOURCE_CLASSES[BENCH_RESOURCE_TIER],
        },
        "image": image,
        "secrets": {gp.WARDEN_SECRET: gp.WARDEN_SECRET},
        "retry": gp.RETRY,
        "artifact_paths": BENCH_ARTIFACTS,
        "command": "\n".join(cmd_lines) + "\n",
    }


def main() -> int:
    doc = generate_benchmarks_pipeline(gp.REPO_ROOT)
    sys.stdout.write(gp.dump_yaml(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
