"""Suite: docker — CI Docker image context, size, and rebuild benchmarks."""

from __future__ import annotations

import json
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from typing import Dict

from .bench_harness import (
    BENCH_ROOT,
    REPO_ROOT,
    MetricResult,
    RunConfig,
    SkipBenchmark,
    Toolchain,
    materialize_worktree_submodule,
)
from .catalog import BenchmarkDef, register

_DOCKER_SOURCE_PATHS = [
    "Dockerfile",
    "skiplang/Dockerfile",
    "sql/Dockerfile",
    "sql/server/*/Dockerfile",
    "docker-bake.hcl",
    ".dockerignore",
    "bin/apt-install.sh",
    "bin/ci_docker_publish.sh",
    "bin/llvm-snapshot.gpg.key",
    "requirements-dev.txt",
    ".buildkite/docker-publish.yml",
    ".buildkite/generate_docker_publish.py",
]

_BENCH_SCRIPT = BENCH_ROOT / "docker" / "bench_docker_ci.sh"


def _ensure_docker_buildx() -> None:
    if not shutil.which("docker"):
        raise SkipBenchmark("docker not found in PATH")
    if not shutil.which("jq"):
        raise SkipBenchmark("jq not found in PATH")
    info = subprocess.run(
        ["docker", "info"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if info.returncode != 0:
        raise SkipBenchmark("docker daemon is not reachable")
    bx = subprocess.run(
        ["docker", "buildx", "version"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if bx.returncode != 0:
        raise SkipBenchmark("docker buildx plugin is not available")


_REQUIRED_SUBMODULES = (
    ("skiplang/compiler/bootstrap", "skc_out64.ll.gz"),
    ("skiplang/prelude/libbacktrace", "backtrace.h"),
)


def _ensure_submodules(repo_root: Path) -> None:
    """Ensure required submodules are real checkouts (not symlinks or empty)."""
    for rel, sentinel in _REQUIRED_SUBMODULES:
        sub_dir = repo_root / rel
        if not sub_dir.is_symlink() and (sub_dir / sentinel).is_file():
            continue
        try:
            materialize_worktree_submodule(
                repo_root, rel, reference_repo=REPO_ROOT
            )
        except RuntimeError as exc:
            raise SkipBenchmark(
                f"failed to initialize submodule {rel}: {exc}"
            ) from exc


def _parse_human_size_mb(size_str: str) -> float:
    m = re.match(r"^\s*([0-9]+(?:\.[0-9]+)?)\s*([KMG]?B)\s*$", size_str)
    if not m:
        return 0.0
    val = float(m.group(1))
    unit = m.group(2)
    if unit == "GB":
        return val * 1000.0
    if unit == "MB":
        return val
    if unit == "KB":
        return val / 1000.0
    return val / 1_000_000.0


def _run_bench_script(repo_root: Path, extra_args: list[str]) -> dict:
    with tempfile.NamedTemporaryFile(
        prefix="docker-ci-bench-", suffix=".json", delete=False
    ) as fh:
        json_path = Path(fh.name)
    try:
        cmd = [
            str(_BENCH_SCRIPT),
            "--repo-dir",
            str(repo_root),
            *extra_args,
            "--json",
            str(json_path),
        ]
        res = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"{_BENCH_SCRIPT} failed ({res.returncode}):\n{res.stderr}"
            )
        return json.loads(json_path.read_text())
    finally:
        json_path.unlink(missing_ok=True)


# ---------------------------------------------------------------------------
# 1. docker/ci-context-size (PR #2094, #2121) — fast, non-heavy
# ---------------------------------------------------------------------------


def _prep_docker_context(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    _ensure_docker_buildx()
    _ensure_submodules(cfg.repo_root)
    return cfg.repo_root


def _run_docker_context(
    repo_root: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    data = _run_bench_script(repo_root, ["--context-only"])
    ctx_mib = float(data["context_bytes"]) / (1024.0 * 1024.0)
    return {
        "context_mib": MetricResult.single(ctx_mib, "MiB", "lower", 5.0),
    }


register(
    BenchmarkDef(
        id="docker/ci-context-size",
        suite="docker",
        description="Effective BuildKit build context size respecting .dockerignore",
        source_paths=[".dockerignore", "docker-bake.hcl"],
        prs=[2094, 2121],
        metrics_desc=["context_mib"],
        prepare_fn=_prep_docker_context,
        run_once_fn=_run_docker_context,
        tags=["docker", "size"],
        heavy=False,
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 2. docker/ci-image-sizes (PR #2094, #2121) — heavy
# ---------------------------------------------------------------------------


def _prep_docker_bake(cfg: RunConfig, tc: Toolchain, tag: str) -> Path:
    _ensure_docker_buildx()
    _ensure_submodules(cfg.repo_root)
    return cfg.repo_root


def _run_docker_image_sizes(
    repo_root: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    data = _run_bench_script(repo_root, ["--scenarios", "warm"])
    out: Dict[str, MetricResult] = {
        "context_mib": MetricResult.single(
            float(data["context_bytes"]) / (1024.0 * 1024.0),
            "MiB",
            "lower",
            5.0,
        ),
        "total_content_mb": MetricResult.single(
            float(data["total_image_bytes"]) / 1_000_000.0,
            "MB",
            "lower",
            3.0,
        ),
        "warm_wall_s": MetricResult.single(
            float(data["scenarios_sec"]["warm"]), "s", "lower", 15.0
        ),
    }
    unpacked_map = data.get("image_unpacked", {})
    if unpacked_map:
        total_unpacked = sum(
            _parse_human_size_mb(v) for v in unpacked_map.values()
        )
        if total_unpacked > 0:
            out["total_unpacked_mb"] = MetricResult.single(
                total_unpacked, "MB", "lower", 3.0
            )
    for tag_name, size_bytes in data.get("image_bytes", {}).items():
        short = tag_name.split("/")[-1].split(":")[0].replace("-", "_") + "_mb"
        out[short] = MetricResult.single(
            float(size_bytes) / 1_000_000.0, "MB", "lower", 3.0
        )
    return out


register(
    BenchmarkDef(
        id="docker/ci-image-sizes",
        suite="docker",
        description="Published CI Docker image content & unpacked sizes + warm bake latency (5 images)",
        source_paths=_DOCKER_SOURCE_PATHS,
        prs=[2094, 2121],
        metrics_desc=[
            "context_mib",
            "total_content_mb",
            "total_unpacked_mb",
            "warm_wall_s",
        ],
        prepare_fn=_prep_docker_bake,
        run_once_fn=_run_docker_image_sizes,
        tags=["docker", "size"],
        heavy=True,
        default_runs=1,
        default_warmup=0,
    )
)


# ---------------------------------------------------------------------------
# 3. docker/ci-rebuild-scenarios (PR #2094, #2121) — heavy
# ---------------------------------------------------------------------------


def _run_docker_rebuild_scenarios(
    repo_root: Path, cfg: RunConfig, tc: Toolchain
) -> Dict[str, MetricResult]:
    scenarios = (
        "init-sql,server-dev"
        if cfg.quick
        else "prelude,sql,init-sql,server-dev"
    )
    data = _run_bench_script(repo_root, ["--scenarios", scenarios])
    out: Dict[str, MetricResult] = {}
    for name, sec in data.get("scenarios_sec", {}).items():
        metric_name = name.replace("-", "_") + "_wall_s"
        out[metric_name] = MetricResult.single(float(sec), "s", "lower", 10.0)
    return out


register(
    BenchmarkDef(
        id="docker/ci-rebuild-scenarios",
        suite="docker",
        description="Warm incremental `docker buildx bake ci` rebuild times across prelude/sql/init-sql/server-dev edits",
        source_paths=_DOCKER_SOURCE_PATHS,
        prs=[2094, 2121],
        metrics_desc=[
            "prelude_wall_s",
            "sql_wall_s",
            "init_sql_wall_s",
            "server_dev_wall_s",
        ],
        prepare_fn=_prep_docker_bake,
        run_once_fn=_run_docker_rebuild_scenarios,
        tags=["docker", "build"],
        heavy=True,
        default_runs=1,
        default_warmup=0,
    )
)
