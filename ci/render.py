#!/usr/bin/env python3
"""Render CircleCI and Buildkite configs from the single abstract ci/spec.py.

Uses Python 3 standard library only (no PyYAML required), so it runs cleanly on
CircleCI's `continuation/default` (`cimg/base`) executor as well as Buildkite
and local developer machines.

Usage:
  ci/render.py --target circleci [--base <ref>]
  ci/render.py --target buildkite [--base <ref>]
  ci/render.py --list-images
  ci/render.py --diff-jobs <base-ref>
"""

from __future__ import annotations

import argparse
import ast
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
CI_DIR = REPO_ROOT / "ci"

# ---------------------------------------------------------------------------
# Safe literal loader for ci/spec.py (zero code execution on git-show blobs)
# ---------------------------------------------------------------------------


def load_spec_source(source: str, origin: str = "ci/spec.py") -> dict[str, Any]:
    """Parse a spec.py module containing only literal assignments."""
    tree = ast.parse(source, filename=origin)
    data: dict[str, Any] = {}
    for node in tree.body:
        if isinstance(node, ast.Expr) and isinstance(node.value, ast.Constant):
            # Module docstring
            continue
        if isinstance(node, ast.Assign) and len(node.targets) == 1:
            target = node.targets[0]
            if isinstance(target, ast.Name):
                data[target.id] = ast.literal_eval(node.value)
                continue
        raise ValueError(
            f"{origin}:{getattr(node, 'lineno', '?')}: "
            "only simple literal top-level assignments are allowed in ci/spec.py"
        )
    return data


def load_spec() -> dict[str, Any]:
    return load_spec_source((CI_DIR / "spec.py").read_text(), "ci/spec.py")


# ---------------------------------------------------------------------------
# Minimal, standards-compliant YAML serializer (Python stdlib only)
# ---------------------------------------------------------------------------

_YAML_BOOL_OR_NULL = frozenset(
    {
        "true",
        "false",
        "yes",
        "no",
        "on",
        "off",
        "y",
        "n",
        "null",
        "~",
        "",
    }
)
_YAML_NUMBER_RE = re.compile(
    r"^[+-]?(?:0x[0-9a-fA-F]+|0o[0-7]+|[0-9]+(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?)$"
)
_YAML_UNSAFE_START = frozenset("-?:,[]{}#&*!|>'\"%@` ")


def _needs_quoting(s: str) -> bool:
    if s.lower() in _YAML_BOOL_OR_NULL or _YAML_NUMBER_RE.match(s):
        return True
    if s[0] in _YAML_UNSAFE_START or s[-1] == " " or s[-1] == ":":
        return True
    if any(
        tok in s for tok in (": ", " #", "\t", "\r", "<<", ">>", "{{", "}}")
    ):
        return True
    if any(ord(ch) < 0x20 for ch in s):
        return True
    return False


def _yaml_scalar(val: Any) -> str:
    if val is None:
        return "null"
    if isinstance(val, bool):
        return "true" if val else "false"
    if isinstance(val, int):
        return str(val)
    if isinstance(val, str):
        if _needs_quoting(val):
            escaped = (
                val.replace("\\", "\\\\")
                .replace('"', '\\"')
                .replace("\t", "\\t")
                .replace("\r", "\\r")
            )
            return f'"{escaped}"'
        return val
    raise TypeError(f"Unsupported YAML scalar type: {type(val).__name__}")


def _emit_block_scalar(
    header_prefix: str, text: str, content_indent: int
) -> list[str]:
    trailing = len(text) - len(text.rstrip("\n"))
    if trailing == 0:
        chomp = "-"
        raw_lines = text.split("\n")
    elif trailing == 1:
        chomp = ""
        raw_lines = text[:-1].split("\n")
    else:
        chomp = "+"
        raw_lines = text[:-1].split("\n")
    first_non_empty = next((ln for ln in raw_lines if ln != ""), "")
    ind = "2" if first_non_empty.startswith(" ") else ""
    out = [f"{header_prefix}|{ind}{chomp}"]
    cpad = " " * content_indent
    for ln in raw_lines:
        out.append(f"{cpad}{ln}" if ln else "")
    return out


def _emit_yaml(obj: Any, indent: int = 0) -> list[str]:
    pad = " " * indent
    lines: list[str] = []
    if isinstance(obj, dict):
        for k, v in obj.items():
            key_str = _yaml_scalar(str(k))
            if isinstance(v, str) and "\n" in v:
                lines.extend(
                    _emit_block_scalar(f"{pad}{key_str}: ", v, indent + 2)
                )
            elif isinstance(v, (dict, list)):
                if not v:
                    empty = "{}" if isinstance(v, dict) else "[]"
                    lines.append(f"{pad}{key_str}: {empty}")
                else:
                    lines.append(f"{pad}{key_str}:")
                    lines.extend(_emit_yaml(v, indent + 2))
            else:
                lines.append(f"{pad}{key_str}: {_yaml_scalar(v)}")
    elif isinstance(obj, list):
        for item in obj:
            if isinstance(item, dict) and item:
                first = True
                for k, v in item.items():
                    prefix = f"{pad}- " if first else f"{pad}  "
                    first = False
                    key_str = _yaml_scalar(str(k))
                    if isinstance(v, str) and "\n" in v:
                        lines.extend(
                            _emit_block_scalar(
                                f"{prefix}{key_str}: ", v, indent + 4
                            )
                        )
                    elif isinstance(v, (dict, list)):
                        if not v:
                            empty = "{}" if isinstance(v, dict) else "[]"
                            lines.append(f"{prefix}{key_str}: {empty}")
                        else:
                            lines.append(f"{prefix}{key_str}:")
                            lines.extend(_emit_yaml(v, indent + 4))
                    else:
                        lines.append(f"{prefix}{key_str}: {_yaml_scalar(v)}")
            elif isinstance(item, str) and "\n" in item:
                lines.extend(_emit_block_scalar(f"{pad}- ", item, indent + 2))
            elif isinstance(item, (dict, list)):
                empty = "{}" if isinstance(item, dict) else "[]"
                lines.append(f"{pad}- {empty}")
            else:
                lines.append(f"{pad}- {_yaml_scalar(item)}")
    else:
        lines.append(f"{pad}{_yaml_scalar(obj)}")
    return lines


def dump_yaml(obj: Any) -> str:
    return "\n".join(_emit_yaml(obj)) + "\n"


# ---------------------------------------------------------------------------
# Selection runner (shared bin/ci_select_jobs.sh)
# ---------------------------------------------------------------------------


def run_selector(provider: str, base: str | None = None) -> dict[str, Any]:
    cmd = [str(REPO_ROOT / "bin/ci_select_jobs.sh"), "--ci", provider]
    if base:
        cmd.extend(["--base", base])
    proc = subprocess.run(
        cmd, cwd=REPO_ROOT, check=True, text=True, capture_output=True
    )
    return parse_selection(proc.stdout)


def parse_selection(text: str) -> dict[str, Any]:
    candidate = False
    jobs: list[str] = []
    pkgs: list[tuple[str, str, str]] = []
    extra_jobs: list[str] = []
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        parts = line.split()
        kind = parts[0]
        if kind == "CANDIDATE=true":
            candidate = True
        elif kind == "CANDIDATE=false":
            candidate = False
        elif kind == "JOB":
            jobs.append(parts[1])
        elif kind == "PKG":
            pkgs.append((parts[1], parts[2], parts[3]))
        elif kind == "EXTRA_JOB":
            extra_jobs.append(parts[1])
        else:
            raise ValueError(f"Unknown selector line: {raw!r}")
    return {
        "candidate": candidate,
        "jobs": jobs,
        "pkgs": pkgs,
        "extra_jobs": extra_jobs,
    }


# ---------------------------------------------------------------------------
# CircleCI renderer
# ---------------------------------------------------------------------------


def _circleci_cache_restore_steps(cache: str) -> list[Any]:
    if cache == "npm":
        return ["npm-cache-restore"]
    if cache == "skdb-bin":
        return ["skdb-bin-cache-restore"]
    if cache == "playwright":
        return ["playwright-cache-restore"]
    if cache in ("native", "docker-so"):
        return [{"native-cache-restore": {"kind": cache}}]
    if cache == "stage0":
        return [
            {
                "run": {
                    "name": "Compute the stage0 cache key",
                    "command": "bin/ci_stage0_cache.sh key > /tmp/stage0-cache-key",
                }
            },
            {
                "restore_cache": {
                    "keys": ['stage0-v2-{{ checksum "/tmp/stage0-cache-key" }}']
                }
            },
            {
                "run": {
                    "name": "Refresh restored stage0 mtimes",
                    "command": "bin/ci_stage0_cache.sh refresh",
                }
            },
        ]
    raise ValueError(f"Unknown cache kind: {cache}")


def _circleci_cache_save_steps(cache: str) -> list[Any]:
    if cache == "npm":
        return ["npm-cache-save"]
    if cache == "skdb-bin":
        return ["skdb-bin-cache-save"]
    if cache == "playwright":
        return ["playwright-cache-save"]
    if cache in ("native", "docker-so"):
        return [{"native-cache-save": {"kind": cache}}]
    if cache == "stage0":
        return [
            {
                "save_cache": {
                    "key": 'stage0-v2-{{ checksum "/tmp/stage0-cache-key" }}',
                    "paths": [
                        "skiplang/compiler/build",
                        "skiplang/compiler/stage0",
                        "/tmp/stage0-runtime",
                    ],
                }
            }
        ]
    raise ValueError(f"Unknown cache kind: {cache}")


def _circleci_job_def(
    name: str, job: dict[str, Any], spec: dict[str, Any]
) -> dict[str, Any]:
    sizes = spec["SIZES"]
    services = spec["SERVICES"]

    if name == "skip-package-build":
        return {
            "docker": [{"image": job["image"]}],
            "resource_class": sizes[job["size"]]["circleci"],
            "parameters": {
                "candidate_toolchain": {"type": "boolean", "default": False},
                "dir": {"type": "string"},
            },
            "steps": [
                {"custom-checkout": {"submodules": True}},
                {
                    "use-candidate-toolchain": {
                        "enabled": "<< parameters.candidate_toolchain >>"
                    }
                },
                {
                    "run": {
                        "name": "Build << parameters.dir >>",
                        "command": "bin/ci_package.sh build << parameters.dir >>",
                    }
                },
            ],
        }

    if name == "skip-package-tests":
        return {
            "docker": [{"image": job["image"]}],
            "resource_class": "<< parameters.resource_class >>",
            "parameters": {
                "candidate_toolchain": {"type": "boolean", "default": False},
                "dir": {"type": "string"},
                "candidate_compiler": {"type": "boolean", "default": False},
                "resource_class": {
                    "type": "string",
                    "default": sizes[job["size"]]["circleci"],
                },
                "test_jobs": {
                    "description": (
                        "Test suites to run concurrently (sktest --jobs)."
                    ),
                    "type": "integer",
                    "default": job["default_test_jobs"],
                },
            },
            "steps": [
                {"custom-checkout": {"submodules": True}},
                {
                    "use-candidate-toolchain": {
                        "enabled": "<< parameters.candidate_toolchain >>"
                    }
                },
                {
                    "when": {
                        "condition": "<< parameters.candidate_compiler >>",
                        "steps": [{"attach_workspace": {"at": "."}}],
                    }
                },
                {
                    "run": {
                        "name": "Run << parameters.dir >> tests",
                        "command": (
                            "args=(--jobs << parameters.test_jobs >>)\n"
                            "if << parameters.candidate_compiler >>; then\n"
                            "  args+=(--candidate-compiler)\n"
                            "fi\n"
                            'bin/ci_package.sh test << parameters.dir >> "${args[@]}"\n'
                        ),
                    }
                },
                {"store_test_results": {"path": "~/test-results"}},
            ],
        }

    out: dict[str, Any] = {}
    if "shards" in job:
        out.setdefault("parameters", {})["shards"] = {
            "description": (
                "Containers to split the test modules across, balanced by "
                "EXPECTED_SECONDS in skiplang/compiler/tools/run_backend_tests.py."
            ),
            "type": "integer",
            "default": job["shards"],
        }
        out["parallelism"] = "<< parameters.shards >>"

    docker_list: list[dict[str, Any]] = [{"image": job["image"]}]
    for svc_name in job.get("services", []):
        svc = services[svc_name]
        entry: dict[str, Any] = {"image": svc["image"]}
        if "command" in svc:
            entry["command"] = svc["command"]
        if svc.get("env"):
            entry["environment"] = dict(svc["env"])
        docker_list.append(entry)
    out["docker"] = docker_list
    out["resource_class"] = sizes[job["size"]]["circleci"]

    if job.get("env"):
        out["environment"] = dict(job["env"])

    if job.get("candidate_toolchain"):
        out.setdefault("parameters", {})["candidate_toolchain"] = {
            "type": "boolean",
            "default": False,
        }

    steps: list[Any] = []
    if job.get("submodules"):
        steps.append({"custom-checkout": {"submodules": True}})
    else:
        steps.append("custom-checkout")

    if job.get("remote_docker"):
        steps.append("setup_remote_docker")

    if job.get("candidate_toolchain"):
        steps.append(
            {
                "use-candidate-toolchain": {
                    "enabled": "<< parameters.candidate_toolchain >>"
                }
            }
        )

    if job.get("consumes_workspace"):
        steps.append({"attach_workspace": {"at": "."}})

    for cache in job.get("caches", []):
        steps.extend(_circleci_cache_restore_steps(cache))

    for step in job.get("steps", []):
        run_obj: dict[str, Any] = {"name": step["name"]}
        if "no_output_timeout" in step:
            run_obj["no_output_timeout"] = step["no_output_timeout"]
        run_obj["command"] = step["command"]
        steps.append({"run": run_obj})

    for cache in job.get("caches", []):
        steps.extend(_circleci_cache_save_steps(cache))

    for art in job.get("artifacts", []):
        steps.append(
            {
                "store_artifacts": {
                    "path": art["path"],
                    "destination": art["dest"],
                }
            }
        )

    if job.get("test_results"):
        steps.append({"store_test_results": {"path": "~/test-results"}})

    if job.get("produces_workspace"):
        steps.append(
            {
                "persist_to_workspace": {
                    "root": ".",
                    "paths": list(spec["COMPILER_WORKSPACE_PATHS"]),
                }
            }
        )

    out["steps"] = steps
    return out


def render_circleci(spec: dict[str, Any], selection: dict[str, Any]) -> str:
    preamble = (CI_DIR / "circleci_preamble.yml").read_text()
    sizes = spec["SIZES"]
    jobs_spec = spec["JOBS"]

    jobs_section: dict[str, Any] = {}
    for name, job in jobs_spec.items():
        jobs_section[name] = _circleci_job_def(name, job, spec)
    jobs_section["all-checks"] = {"type": "no-op"}

    candidate = selection["candidate"]
    wf_jobs: list[Any] = []
    scheduled_names: list[str] = []

    for job_name in selection["jobs"]:
        if job_name not in jobs_spec or jobs_spec[job_name].get("template"):
            raise ValueError(f"Unknown job from ci_select_jobs.sh: {job_name}")
        job = jobs_spec[job_name]
        reqs = list(job.get("requires", []))
        params: dict[str, Any] = {}
        if job.get("candidate_toolchain") and candidate:
            params["candidate_toolchain"] = True
            if "compiler" not in reqs:
                reqs.append("compiler")
        if reqs:
            params["requires"] = reqs
        if params:
            wf_jobs.append({job_name: params})
        else:
            wf_jobs.append(job_name)
        scheduled_names.append(job_name)

    pkg_test_overrides = jobs_spec["skip-package-tests"].get("overrides", {})
    for pkg_dir, pkg_name, mode in selection["pkgs"]:
        override = pkg_test_overrides.get(pkg_dir)
        if override and mode == "tests":
            entry: dict[str, Any] = {"dir": pkg_dir, "name": pkg_name}
            if override.get("candidate_compiler"):
                entry["candidate_compiler"] = True
            elif candidate:
                entry["candidate_toolchain"] = True
            if "size" in override:
                entry["resource_class"] = sizes[override["size"]]["circleci"]
            if "test_jobs" in override:
                entry["test_jobs"] = override["test_jobs"]
            if override.get("candidate_compiler") or candidate:
                entry["requires"] = ["compiler"]
            wf_jobs.append({"skip-package-tests": entry})
        else:
            tpl = (
                "skip-package-tests"
                if mode == "tests"
                else "skip-package-build"
            )
            entry = {"dir": pkg_dir, "name": pkg_name}
            if candidate:
                entry["candidate_toolchain"] = True
                entry["requires"] = ["compiler"]
            wf_jobs.append({tpl: entry})
        scheduled_names.append(pkg_name)

    if scheduled_names:
        wf_jobs.append({"all-checks": {"requires": scheduled_names}})
    else:
        wf_jobs.append("all-checks")

    body = dump_yaml(
        {
            "jobs": jobs_section,
            "workflows": {"ci": {"jobs": wf_jobs}},
        }
    )
    return preamble.rstrip("\n") + "\n\n" + body


# ---------------------------------------------------------------------------
# Buildkite renderer
# ---------------------------------------------------------------------------


def _bk_image(image: str, prefix: str) -> str:
    if prefix:
        return f"{prefix.rstrip('/')}/{image}"
    return image


def _bk_retry() -> dict[str, Any]:
    return {
        "automatic": [
            {"exit_status": -1, "limit": 2},
            {"exit_status": 255, "limit": 1},
        ]
    }


def _bk_k8s_agents(rc_env: str | None) -> dict[str, str]:
    agents = {"queue": os.environ.get("BUILDKITE_QUEUE_K8S") or "default"}
    if rc_env:
        rc = os.environ.get(rc_env, "")
        if rc:
            agents["resource_class"] = rc
    return agents


def _bk_docker_queue(tier: str) -> str:
    large = os.environ.get("BUILDKITE_QUEUE_DOCKER_LARGE") or "docker"
    if tier == "small":
        return os.environ.get("BUILDKITE_QUEUE_DOCKER_SMALL") or "docker"
    if tier == "arm64":
        return os.environ.get("BUILDKITE_QUEUE_DOCKER_ARM64") or large
    return large


def _bk_sidecars(
    service_names: list[str], spec: dict[str, Any], image_prefix: str
) -> tuple[list[dict[str, Any]], dict[str, str]]:
    containers: list[dict[str, Any]] = []
    forwarded_env: dict[str, str] = {}
    for svc_name in service_names:
        svc = spec["SERVICES"][svc_name]
        env_map = dict(svc.get("env", {}))
        if svc.get("forward_env_to_main"):
            forwarded_env.update(env_map)
        env_map.update(svc.get("buildkite_extra_env", {}))
        container: dict[str, Any] = {
            "name": svc_name,
            "image": _bk_image(svc["image"], image_prefix),
        }
        if "buildkite_command" in svc:
            container["command"] = list(svc["buildkite_command"])
        if env_map:
            container["env"] = [
                {"name": k, "value": str(v)} for k, v in env_map.items()
            ]
        containers.append(container)
    plugins = [{"kubernetes": {"podSpecPatch": {"containers": containers}}}]
    return plugins, forwarded_env


def _bk_docker_publish_steps(spec: dict[str, Any]) -> list[dict[str, Any]]:
    steps: list[dict[str, Any]] = []
    for raw in spec["DOCKER_PUBLISH_STEPS"]:
        step: dict[str, Any] = {
            "label": raw["label"],
            "key": raw["key"],
        }
        if raw.get("depends_on"):
            step["depends_on"] = list(raw["depends_on"])
        step["timeout_in_minutes"] = raw["timeout_minutes"]
        if "concurrency" in raw:
            step["concurrency"] = raw["concurrency"]
            step["concurrency_group"] = raw["concurrency_group"]
        step["agents"] = {"queue": _bk_docker_queue(raw["docker_queue"])}
        if raw.get("secrets"):
            step["secrets"] = list(raw["secrets"])
        if raw.get("retry"):
            step["retry"] = _bk_retry()
        if raw.get("artifact_paths"):
            step["artifact_paths"] = list(raw["artifact_paths"])
        step["command"] = "set -euo pipefail\n" + raw["command"] + "\n"
        steps.append(step)
    return steps


def _bk_sync_step(mode: str, image_prefix: str) -> dict[str, Any]:
    if mode == "from-upstream":
        step: dict[str, Any] = {
            "label": ":arrows_counterclockwise: Sync upstream -> mirror (skip)",
            "key": "sync-from-upstream",
            "timeout_in_minutes": 15,
            "concurrency": 1,
            "concurrency_group": "skip/repo-sync",
            "agents": _bk_k8s_agents("BUILDKITE_RC_SETUP"),
            "image": _bk_image("skiplabs/skip:latest", image_prefix),
            "retry": _bk_retry(),
            "command": (
                "set -euo pipefail\n"
                "bin/ci_sync_repos.sh --mode from-upstream --repo skip\n"
            ),
        }
        return step
    return {
        "label": ":arrows_counterclockwise: Sync mirror -> upstream (skip)",
        "key": "sync-to-upstream",
        "timeout_in_minutes": 15,
        "concurrency": 1,
        "concurrency_group": "skip/repo-sync",
        "agents": _bk_k8s_agents("BUILDKITE_RC_SETUP"),
        "image": _bk_image("skiplabs/skip:latest", image_prefix),
        "secrets": ["UPSTREAM_SYNC_TOKEN"],
        "retry": _bk_retry(),
        "command": (
            "set -euo pipefail\n"
            "bin/ci_sync_repos.sh --mode to-upstream --repo skip\n"
        ),
    }


def _bk_all_checks_step(
    depends_on: list[str], message: str, image_prefix: str
) -> dict[str, Any]:
    step: dict[str, Any] = {
        "label": ":white_check_mark: all-checks",
        "key": "all-checks",
    }
    if depends_on:
        step["depends_on"] = list(depends_on)
    step["agents"] = _bk_k8s_agents("BUILDKITE_RC_TINY")
    step["image"] = _bk_image("skiplabs/skip:latest", image_prefix)
    step["command"] = f"echo '{message}'"
    return step


def _bk_job_step(
    key: str,
    job: dict[str, Any],
    spec: dict[str, Any],
    candidate: bool,
    image_prefix: str,
) -> dict[str, Any]:
    sizes = spec["SIZES"]
    step: dict[str, Any] = {
        "label": job["label"],
        "key": key,
    }

    deps = list(job.get("requires", []))
    use_candidate = bool(job.get("candidate_toolchain")) and candidate
    if use_candidate and "compiler" not in deps:
        deps.append("compiler")
    if deps:
        step["depends_on"] = deps

    if "shards" in job:
        step["parallelism"] = job["shards"]

    step["timeout_in_minutes"] = job["timeout_minutes"]

    env_map: dict[str, str] = {k: str(v) for k, v in job.get("env", {}).items()}
    if "buildkite_curl_image" in job:
        env_map["CURL_IMAGE"] = _bk_image(
            job["buildkite_curl_image"], image_prefix
        )

    plugins: list[dict[str, Any]] | None = None
    if job.get("services"):
        plugins, forwarded = _bk_sidecars(job["services"], spec, image_prefix)
        for k, v in forwarded.items():
            env_map.setdefault(k, v)

    if env_map:
        step["env"] = env_map

    docker_queue = job.get("docker_queue")
    if docker_queue:
        step["agents"] = {"queue": _bk_docker_queue(docker_queue)}
    else:
        rc_env = sizes[job["size"]]["buildkite_rc_env"]
        step["agents"] = _bk_k8s_agents(rc_env)
        step["image"] = _bk_image(job["image"], image_prefix)

    if plugins:
        step["plugins"] = plugins

    step["retry"] = _bk_retry()

    artifact_paths: list[str] = []
    abs_artifact_copies: list[tuple[str, str]] = []
    if job.get("produces_workspace"):
        artifact_paths.append(".buildkite-artifacts/compiler-workspace.tar.gz")
    for art in job.get("artifacts", []):
        path = art["path"]
        if path.startswith("/"):
            rel_dest = f".buildkite-artifacts/{art['dest']}"
            abs_artifact_copies.append((path, rel_dest))
            artifact_paths.append(f"{rel_dest}/**/*")
        else:
            artifact_paths.append(f"{path}/**/*")
    if job.get("test_results"):
        artifact_paths.append("test-results/*.xml")
    if artifact_paths:
        step["artifact_paths"] = artifact_paths

    cmd_lines: list[str] = ["set -euo pipefail"]
    if job.get("submodules"):
        cmd_lines.append("git submodule update --init --recursive --depth=1")

    if job.get("consumes_workspace") or use_candidate:
        cmd_lines.append(
            'buildkite-agent artifact download ".buildkite-artifacts/compiler-workspace.tar.gz" .'
        )
        cmd_lines.append(
            "tar -xzf .buildkite-artifacts/compiler-workspace.tar.gz"
        )
    if use_candidate:
        cmd_lines.append(
            "bin/ci_install_candidate_toolchain.sh skiplang/compiler/stage0"
        )

    if job.get("buildkite_junit_env"):
        cmd_lines.append("mkdir -p test-results")
        for var, filename in job["buildkite_junit_env"].items():
            cmd_lines.append(f'export {var}="$PWD/test-results/{filename}"')

    if abs_artifact_copies:
        trap_cmds = []
        for src, dst in abs_artifact_copies:
            trap_cmds.append(
                f'if [ -d "{src}" ]; then mkdir -p "{dst}"; cp -a "{src}/." "{dst}/"; fi'
            )
        joined = "; ".join(trap_cmds)
        cmd_lines.append(f"trap '{joined}' EXIT")

    inner_cmds = [
        s.get("buildkite_command", s["command"]).rstrip("\n")
        for s in job.get("steps", [])
    ]

    if job.get("docker_run_in_image"):
        run_img = _bk_image(job["image"], image_prefix)
        env_flags = " ".join(
            f"-e {shlex.quote(f'{k}={v}')}" for k, v in env_map.items()
        )
        inner_body = "\n".join(inner_cmds)
        # Clean up container-created build dirs on exit so root-owned files are
        # never left behind on a reused Docker host agent.
        wrapped = (
            "set -euo pipefail\n"
            'trap \'rm -rf "$PWD/build" "$PWD/node_modules" "$PWD/skipruntime-ts/node_modules" '
            '"$PWD/skipruntime-ts/tests/native_addon_unreleased/build"\' EXIT\n'
            + inner_body
        )
        cmd_lines.append(
            f"docker run --rm -v /var/run/docker.sock:/var/run/docker.sock "
            f'-v "$PWD:$PWD" -w "$PWD" {env_flags} {shlex.quote(run_img)} '
            f"bash -c {shlex.quote(wrapped)}"
        )
    else:
        cmd_lines.extend(inner_cmds)

    if job.get("produces_workspace"):
        cmd_lines.append("mkdir -p .buildkite-artifacts")
        cmd_lines.append("shopt -s nullglob")
        tar_paths = " \\\n  ".join(spec["COMPILER_WORKSPACE_PATHS"])
        cmd_lines.append(
            f"tar -czf .buildkite-artifacts/compiler-workspace.tar.gz \\\n  {tar_paths}"
        )

    step["command"] = "\n".join(cmd_lines) + "\n"
    return step


def _bk_pkg_step(
    pkg_dir: str,
    pkg_name: str,
    mode: str,
    spec: dict[str, Any],
    candidate: bool,
    image_prefix: str,
) -> dict[str, Any]:
    sizes = spec["SIZES"]
    tpl_key = "skip-package-tests" if mode == "tests" else "skip-package-build"
    tpl = spec["JOBS"][tpl_key]
    override = (
        tpl.get("overrides", {}).get(pkg_dir, {}) if mode == "tests" else {}
    )

    candidate_compiler = bool(override.get("candidate_compiler"))
    use_candidate = (not candidate_compiler) and candidate
    size = override.get("size", tpl["size"])
    timeout = override.get("timeout_minutes", tpl["timeout_minutes"])
    test_jobs = override.get("test_jobs", tpl.get("default_test_jobs", 2))

    label = (
        f":package: {pkg_name}"
        if mode == "tests"
        else f":package: {pkg_name} (build)"
    )
    step: dict[str, Any] = {"label": label, "key": pkg_name}

    if candidate_compiler or use_candidate:
        step["depends_on"] = ["compiler"]

    step["timeout_in_minutes"] = timeout
    step["agents"] = _bk_k8s_agents(sizes[size]["buildkite_rc_env"])
    step["image"] = _bk_image(tpl["image"], image_prefix)
    step["retry"] = _bk_retry()

    if mode == "tests":
        step["artifact_paths"] = ["test-results/*.xml"]

    cmd_lines = [
        "set -euo pipefail",
        "git submodule update --init --recursive --depth=1",
    ]
    if candidate_compiler or use_candidate:
        cmd_lines.append(
            'buildkite-agent artifact download ".buildkite-artifacts/compiler-workspace.tar.gz" .'
        )
        cmd_lines.append(
            "tar -xzf .buildkite-artifacts/compiler-workspace.tar.gz"
        )
    if use_candidate:
        cmd_lines.append(
            "bin/ci_install_candidate_toolchain.sh skiplang/compiler/stage0"
        )

    if mode == "tests":
        cc_flag = " --candidate-compiler" if candidate_compiler else ""
        cmd_lines.append(
            f"bin/ci_package.sh test {shlex.quote(pkg_dir)} "
            f"--jobs {test_jobs}{cc_flag} --junit-dir test-results"
        )
    else:
        cmd_lines.append(f"bin/ci_package.sh build {shlex.quote(pkg_dir)}")

    step["command"] = "\n".join(cmd_lines) + "\n"
    return step


def render_buildkite(
    spec: dict[str, Any], base_override: str | None = None
) -> str:
    image_prefix = os.environ.get("CI_IMAGE_PREFIX", "")
    runtype = os.environ.get("_PIPELINE_RUNTYPE", "")
    source = os.environ.get("BUILDKITE_SOURCE", "")
    branch = os.environ.get("BUILDKITE_BRANCH", "")
    if not branch:
        proc = subprocess.run(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"],
            cwd=REPO_ROOT,
            text=True,
            capture_output=True,
        )
        branch = proc.stdout.strip() if proc.returncode == 0 else ""

    if runtype == "sync":
        return dump_yaml(
            {"steps": [_bk_sync_step("from-upstream", image_prefix)]}
        )
    if runtype == "docker-publish":
        return dump_yaml({"steps": _bk_docker_publish_steps(spec)})
    if runtype:
        raise ValueError(f"Unknown _PIPELINE_RUNTYPE: {runtype}")

    select_base = base_override or os.environ.get("CI_SELECT_BASE") or None

    # On pushes to main, PR CI already validated the merge candidate. Check
    # HEAD~1..HEAD for Docker image publish triggers, and sync main to upstream
    # (unless this build itself came from the scheduled sync).
    if branch == "main" and not select_base:
        steps: list[dict[str, Any]] = []
        main_keys: list[str] = []
        has_parent = (
            subprocess.run(
                ["git", "rev-parse", "--verify", "HEAD~1"],
                cwd=REPO_ROOT,
                capture_output=True,
            ).returncode
            == 0
        )
        if not has_parent:
            shallow = subprocess.run(
                ["git", "rev-parse", "--is-shallow-repository"],
                cwd=REPO_ROOT,
                text=True,
                capture_output=True,
            )
            if shallow.returncode == 0 and shallow.stdout.strip() == "true":
                head_sha = subprocess.run(
                    ["git", "rev-parse", "HEAD"],
                    cwd=REPO_ROOT,
                    text=True,
                    capture_output=True,
                )
                target_ref = (
                    head_sha.stdout.strip()
                    if head_sha.returncode == 0 and head_sha.stdout.strip()
                    else "HEAD"
                )
                subprocess.run(
                    [
                        "git",
                        "fetch",
                        "--no-tags",
                        "--depth=2",
                        "origin",
                        target_ref,
                    ],
                    cwd=REPO_ROOT,
                    capture_output=True,
                )
                has_parent = (
                    subprocess.run(
                        ["git", "rev-parse", "--verify", "HEAD~1"],
                        cwd=REPO_ROOT,
                        capture_output=True,
                    ).returncode
                    == 0
                )
        if has_parent:
            main_sel = run_selector("buildkite", base="HEAD~1")
            if "docker-publish" in main_sel["extra_jobs"]:
                steps.extend(_bk_docker_publish_steps(spec))
                main_keys.append("docker-publish-merge")
        if source != "schedule":
            steps.append(_bk_sync_step("to-upstream", image_prefix))
            main_keys.append("sync-to-upstream")
        steps.append(
            _bk_all_checks_step(
                main_keys, "All main checks completed", image_prefix
            )
        )
        return dump_yaml({"steps": steps})

    selection = run_selector("buildkite", base=select_base)
    candidate = selection["candidate"]
    steps = []
    keys: list[str] = []

    for job_name in selection["jobs"]:
        job = spec["JOBS"].get(job_name)
        if not job or job.get("template"):
            raise ValueError(f"Unknown job from ci_select_jobs.sh: {job_name}")
        steps.append(_bk_job_step(job_name, job, spec, candidate, image_prefix))
        keys.append(job_name)

    for pkg_dir, pkg_name, mode in selection["pkgs"]:
        steps.append(
            _bk_pkg_step(pkg_dir, pkg_name, mode, spec, candidate, image_prefix)
        )
        keys.append(pkg_name)

    for extra_name in selection["extra_jobs"]:
        if extra_name == "docker-publish":
            # Only runs on main or via _PIPELINE_RUNTYPE=docker-publish.
            continue
        extra = spec["EXTRA_JOBS"].get(extra_name)
        if not extra:
            raise ValueError(f"Unknown extra job: {extra_name}")
        steps.append(_bk_job_step(extra_name, extra, spec, False, image_prefix))
        keys.append(extra_name)

    steps.append(
        _bk_all_checks_step(keys, "All CI checks passed", image_prefix)
    )
    return dump_yaml({"steps": steps})


# ---------------------------------------------------------------------------
# Introspection helpers (--list-images, --diff-jobs)
# ---------------------------------------------------------------------------


def list_skiplabs_images(spec: dict[str, Any]) -> list[str]:
    images: set[str] = set()
    for section in ("JOBS", "EXTRA_JOBS", "SERVICES"):
        for entry in spec.get(section, {}).values():
            img = entry.get("image", "")
            if img.startswith("skiplabs/"):
                images.add(img.split("/", 1)[1].split(":", 1)[0])
    # Also include the static bootstrap image from .buildkite/pipeline.yml.
    bk_pipe = REPO_ROOT / ".buildkite/pipeline.yml"
    if bk_pipe.is_file():
        for line in bk_pipe.read_text().splitlines():
            if line.lstrip().startswith("#"):
                continue
            for match in re.finditer(r"skiplabs/([a-z0-9-]+):", line):
                images.add(match.group(1))
    return sorted(images)


def diff_spec_jobs(base_ref: str) -> list[str]:
    proc = subprocess.run(
        ["git", "show", f"{base_ref}:ci/spec.py"],
        cwd=REPO_ROOT,
        text=True,
        capture_output=True,
    )
    if proc.returncode != 0:
        return ["*"]

    head_proc = subprocess.run(
        ["git", "show", "HEAD:ci/spec.py"],
        cwd=REPO_ROOT,
        text=True,
        capture_output=True,
    )
    try:
        old = load_spec_source(proc.stdout, f"{base_ref}:ci/spec.py")
        if head_proc.returncode == 0:
            new = load_spec_source(head_proc.stdout, "HEAD:ci/spec.py")
        else:
            new = load_spec()
    except Exception:
        return ["*"]

    # Any change to top-level keys outside JOBS/EXTRA_JOBS/SERVICES/
    # COMPILER_WORKSPACE_PATHS/DOCKER_PUBLISH_STEPS triggers everything.
    known_granular = {
        "JOBS",
        "EXTRA_JOBS",
        "SERVICES",
        "COMPILER_WORKSPACE_PATHS",
        "DOCKER_PUBLISH_STEPS",
    }
    if (set(old.keys()) | set(new.keys())) - known_granular:
        for k in (set(old.keys()) | set(new.keys())) - known_granular:
            if old.get(k) != new.get(k):
                return ["*"]

    changed: set[str] = set()

    if old.get("COMPILER_WORKSPACE_PATHS") != new.get(
        "COMPILER_WORKSPACE_PATHS"
    ):
        changed.update(
            {"compiler", "compiler-tests", "backend-regressions", "skargo"}
        )

    old_svcs = old.get("SERVICES", {})
    new_svcs = new.get("SERVICES", {})
    changed_svcs = {
        s
        for s in set(old_svcs) | set(new_svcs)
        if old_svcs.get(s) != new_svcs.get(s)
    }
    if changed_svcs:
        for job_name, job in new.get("JOBS", {}).items():
            if changed_svcs & set(job.get("services", [])):
                changed.add(job_name)

    old_jobs = old.get("JOBS", {})
    new_jobs = new.get("JOBS", {})
    for job_name in set(old_jobs) | set(new_jobs):
        if old_jobs.get(job_name) != new_jobs.get(job_name):
            changed.add(job_name)

    old_extra = old.get("EXTRA_JOBS", {})
    new_extra = new.get("EXTRA_JOBS", {})
    for extra_name in set(old_extra) | set(new_extra):
        if old_extra.get(extra_name) != new_extra.get(extra_name):
            changed.add(f"extra:{extra_name}")

    if old.get("DOCKER_PUBLISH_STEPS") != new.get("DOCKER_PUBLISH_STEPS"):
        changed.add("extra:check-ci-images")
        changed.add("extra:docker-publish")

    return sorted(changed)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--target", choices=["circleci", "buildkite"])
    group.add_argument("--list-images", action="store_true")
    group.add_argument("--diff-jobs", metavar="BASE")
    parser.add_argument(
        "--base", help="Explicit git base ref for job selection"
    )
    args = parser.parse_args()

    if args.diff_jobs:
        for item in diff_spec_jobs(args.diff_jobs):
            print(item)
        return 0

    spec = load_spec()
    if args.list_images:
        for img in list_skiplabs_images(spec):
            print(img)
        return 0

    if args.target == "circleci":
        sel = run_selector("circleci", base=args.base)
        sys.stdout.write(render_circleci(spec, sel))
        return 0

    sys.stdout.write(render_buildkite(spec, base_override=args.base))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
