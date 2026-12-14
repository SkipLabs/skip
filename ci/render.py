#!/usr/bin/env python3
"""Generic, repository-agnostic CircleCI and Buildkite pipeline renderer.

Reads a pure-literal CI specification (default: ``ci/spec.py``) and renders
provider-specific YAML for CircleCI or Buildkite using Python 3 standard
library only (no PyYAML required).

Usage:
  ci/render.py --target circleci [--spec <path>] [--base <ref>]
  ci/render.py --target buildkite [--spec <path>] [--base <ref>]
  ci/render.py --list-images [--spec <path>] [--prefix <org/>]
  ci/render.py --diff-jobs <base-ref> [--spec <path>]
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

DEFAULT_SPEC_REL = "ci/spec.py"

# ---------------------------------------------------------------------------
# Safe literal loader for spec files (zero code execution on git-show blobs)
# ---------------------------------------------------------------------------


def load_spec_source(source: str, origin: str = "spec.py") -> dict[str, Any]:
    """Parse a Python spec file containing only literal top-level assignments."""
    tree = ast.parse(source, filename=origin)
    data: dict[str, Any] = {}
    for node in tree.body:
        if isinstance(node, ast.Expr) and isinstance(node.value, ast.Constant):
            continue
        if isinstance(node, ast.Assign) and len(node.targets) == 1:
            target = node.targets[0]
            if isinstance(target, ast.Name):
                data[target.id] = ast.literal_eval(node.value)
                continue
        raise ValueError(
            f"{origin}:{getattr(node, 'lineno', '?')}: "
            "only simple literal top-level assignments are allowed in spec"
        )
    return data


def load_spec(spec_path: Path) -> dict[str, Any]:
    return load_spec_source(
        spec_path.read_text(encoding="utf-8"), str(spec_path)
    )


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
        "=",
    }
)
_YAML_NUMBER_RE = re.compile(
    r"^[+-]?(?:"
    r"0x[0-9a-fA-F_]+|"
    r"0o[0-7_]+|"
    r"0b[01_]+|"
    r"0[0-7_]+|"
    r"[0-9][0-9_]*(?:\.[0-9_]*)?(?:[eE][+-]?[0-9_]+)?|"
    r"\.[0-9_]+(?:[eE][+-]?[0-9_]+)?|"
    r"\.(?:inf|nan)|"
    r"[0-9]+(?::[0-9]+)+(?:\.[0-9]+)?|"
    r"[0-9]{4}-[0-9]{2}-[0-9]{2}(?:[Tt ].*)?"
    r")$",
    re.IGNORECASE,
)
_YAML_UNSAFE_START = frozenset("-?:,[]{}#&*!|>'\"%@` ")
_SAFE_PKG_DIR_RE = re.compile(r"^[A-Za-z0-9._][A-Za-z0-9._/-]*$")


def _has_control_or_line_sep(s: str) -> bool:
    return any(
        ord(ch) < 0x20 or ord(ch) == 0x7F or ch in ("\u2028", "\u2029")
        for ch in s
    )


def _needs_quoting(s: str) -> bool:
    if s.lower() in _YAML_BOOL_OR_NULL or _YAML_NUMBER_RE.match(s):
        return True
    if s[0] in _YAML_UNSAFE_START or s[-1] == " " or s[-1] == ":":
        return True
    if any(
        tok in s
        for tok in (": ", " #", "\t", "\r", "\n", "<<", ">>", "{{", "}}")
    ):
        return True
    if _has_control_or_line_sep(s):
        return True
    return False


def _escape_yaml_str(val: str) -> str:
    out: list[str] = []
    for ch in val:
        code = ord(ch)
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif ch == "\b":
            out.append("\\b")
        elif ch == "\f":
            out.append("\\f")
        elif code < 0x20 or code == 0x7F:
            out.append(f"\\x{code:02x}")
        elif ch == "\u2028":
            out.append("\\u2028")
        elif ch == "\u2029":
            out.append("\\u2029")
        else:
            out.append(ch)
    return "".join(out)


def _yaml_scalar(val: Any) -> str:
    if val is None:
        return "null"
    if isinstance(val, bool):
        return "true" if val else "false"
    if isinstance(val, (int, float)):
        return str(val)
    if isinstance(val, str):
        if _needs_quoting(val):
            return f'"{_escape_yaml_str(val)}"'
        return val
    raise TypeError(f"Unsupported YAML scalar type: {type(val).__name__}")


def _use_block_scalar(val: Any) -> bool:
    if not isinstance(val, str) or "\n" not in val:
        return False
    if "\r" in val or not val.strip("\n"):
        return False
    return not any(
        (ord(ch) < 0x20 and ch not in ("\n", "\t"))
        or ord(ch) == 0x7F
        or ch in ("\u2028", "\u2029")
        for ch in val
    )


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
            if _use_block_scalar(v):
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
                    if _use_block_scalar(v):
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
            elif isinstance(item, list) and item:
                lines.append(f"{pad}-")
                lines.extend(_emit_yaml(item, indent + 2))
            elif _use_block_scalar(item):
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
# Selection protocol (invokes spec["PIPELINE"]["selector"])
# ---------------------------------------------------------------------------


def run_selector(
    spec: dict[str, Any],
    repo_root: Path,
    provider: str,
    base: str | None = None,
) -> dict[str, Any]:
    selector = repo_root / spec["PIPELINE"]["selector"]
    cmd = [str(selector), "--ci", provider]
    if base:
        cmd.extend(["--base", base])
    try:
        proc = subprocess.run(
            cmd,
            cwd=repo_root,
            check=True,
            text=True,
            encoding="utf-8",
            capture_output=True,
        )
    except subprocess.CalledProcessError as exc:
        if exc.stderr:
            sys.stderr.write(exc.stderr)
        raise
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
        if kind == "CANDIDATE=true" and len(parts) == 1:
            candidate = True
        elif kind == "CANDIDATE=false" and len(parts) == 1:
            candidate = False
        elif kind == "JOB" and len(parts) == 2:
            jobs.append(parts[1])
        elif kind == "PKG" and len(parts) == 4:
            pkg_dir, pkg_name, mode = parts[1], parts[2], parts[3]
            if (
                not _SAFE_PKG_DIR_RE.match(pkg_dir)
                or ".." in Path(pkg_dir).parts
            ):
                raise ValueError(f"Unsafe package directory: {pkg_dir!r}")
            pkgs.append((pkg_dir, pkg_name, mode))
        elif kind == "EXTRA_JOB" and len(parts) == 2:
            extra_jobs.append(parts[1])
        else:
            raise ValueError(f"Malformed or unknown selector line: {raw!r}")
    return {
        "candidate": candidate,
        "jobs": jobs,
        "pkgs": pkgs,
        "extra_jobs": extra_jobs,
    }


# ---------------------------------------------------------------------------
# CircleCI renderer
# ---------------------------------------------------------------------------


def _circleci_cache_steps(
    spec: dict[str, Any], cache: str, phase: str
) -> list[Any]:
    caches = spec.get("CACHES", {})
    if cache not in caches:
        raise ValueError(f"Unknown cache kind: {cache}")
    return list(caches[cache].get(phase, []))


def _pkg_env_param_name(env_key: str) -> str:
    return "env_" + re.sub(r"[^a-z0-9_]", "_", env_key.lower())


def _circleci_package_template_def(
    tpl: dict[str, Any], spec: dict[str, Any]
) -> dict[str, Any]:
    sizes = spec["SIZES"]
    pipeline = spec.get("PIPELINE", {})
    test_results_dir = pipeline.get(
        "test_results_circleci_dir", "~/test-results"
    )
    has_cc = bool(tpl.get("supports_candidate_compiler"))
    has_jobs = bool(tpl.get("supports_test_jobs"))
    has_shards = bool(tpl.get("supports_shards")) or any(
        "shards" in ovr for ovr in tpl.get("overrides", {}).values()
    )

    params: dict[str, Any] = {}
    if tpl.get("candidate_toolchain"):
        params["candidate_toolchain"] = {"type": "boolean", "default": False}
    params["dir"] = {"type": "string"}
    if has_cc:
        params["candidate_compiler"] = {"type": "boolean", "default": False}
    if has_cc or has_jobs or has_shards or tpl.get("overrides"):
        params["resource_class"] = {
            "type": "string",
            "default": sizes[tpl["size"]]["circleci"],
        }
        resource_class = "<< parameters.resource_class >>"
    else:
        resource_class = sizes[tpl["size"]]["circleci"]
    if has_jobs:
        job_param: dict[str, Any] = {}
        if "test_jobs_description" in tpl:
            job_param["description"] = tpl["test_jobs_description"]
        job_param["type"] = "integer"
        job_param["default"] = tpl.get("default_test_jobs", 2)
        params["test_jobs"] = job_param
    if has_shards:
        shard_param: dict[str, Any] = {}
        if "shards_description" in tpl:
            shard_param["description"] = tpl["shards_description"]
        shard_param["type"] = "integer"
        shard_param["default"] = tpl.get("default_shards", 1)
        params["shards"] = shard_param

    base_env: dict[str, str] = {
        k: str(v) for k, v in tpl.get("env", {}).items()
    }
    overridden_env_keys = sorted(
        {
            k
            for ovr in tpl.get("overrides", {}).values()
            for k in ovr.get("env", {})
        }
    )
    env_out: dict[str, str] = dict(base_env)
    for k in overridden_env_keys:
        pname = _pkg_env_param_name(k)
        if pname in params:
            raise ValueError(
                f"Package template env parameter collision: {pname!r} for {k!r}"
            )
        params[pname] = {
            "type": "string",
            "default": base_env.get(k, ""),
        }
        env_out[k] = f"<< parameters.{pname} >>"

    steps: list[Any] = []
    if tpl.get("submodules"):
        steps.append({"custom-checkout": {"submodules": True}})
    else:
        steps.append("custom-checkout")
    if tpl.get("candidate_toolchain"):
        steps.append(
            {
                "use-candidate-toolchain": {
                    "enabled": "<< parameters.candidate_toolchain >>"
                }
            }
        )
    if has_cc:
        steps.append(
            {
                "when": {
                    "condition": "<< parameters.candidate_compiler >>",
                    "steps": [{"attach_workspace": {"at": "."}}],
                }
            }
        )
    steps.append(
        {
            "run": {
                "name": tpl["circleci_step_name"],
                "command": tpl["circleci_command"],
            }
        }
    )
    if tpl.get("test_results"):
        steps.append({"store_test_results": {"path": test_results_dir}})

    out: dict[str, Any] = {
        "docker": [{"image": tpl["image"]}],
        "resource_class": resource_class,
    }
    if env_out:
        out["environment"] = env_out
    out["parameters"] = params
    out["steps"] = steps
    if has_shards:
        out["parallelism"] = "<< parameters.shards >>"
    return out


def _circleci_job_def(
    job: dict[str, Any], spec: dict[str, Any]
) -> dict[str, Any]:
    sizes = spec["SIZES"]
    services = spec.get("SERVICES", {})
    workspace = spec.get("WORKSPACE", {})
    pipeline = spec.get("PIPELINE", {})
    test_results_dir = pipeline.get(
        "test_results_circleci_dir", "~/test-results"
    )

    out: dict[str, Any] = {}
    if "shards" in job:
        shard_param: dict[str, Any] = {}
        if "shards_description" in job:
            shard_param["description"] = job["shards_description"]
        shard_param["type"] = "integer"
        shard_param["default"] = job["shards"]
        out.setdefault("parameters", {})["shards"] = shard_param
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
        steps.extend(_circleci_cache_steps(spec, cache, "restore"))

    for step in job.get("steps", []):
        run_obj: dict[str, Any] = {"name": step["name"]}
        if "no_output_timeout" in step:
            run_obj["no_output_timeout"] = step["no_output_timeout"]
        run_obj["command"] = step["command"]
        steps.append({"run": run_obj})

    for cache in job.get("caches", []):
        steps.extend(_circleci_cache_steps(spec, cache, "save"))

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
        steps.append({"store_test_results": {"path": test_results_dir}})

    if job.get("produces_workspace"):
        steps.append(
            {
                "persist_to_workspace": {
                    "root": ".",
                    "paths": list(workspace.get("paths", [])),
                }
            }
        )

    out["steps"] = steps
    return out


def render_circleci(
    spec: dict[str, Any], selection: dict[str, Any], repo_root: Path
) -> str:
    pipeline = spec.get("PIPELINE", {})
    sizes = spec["SIZES"]
    jobs_spec = spec["JOBS"]
    pkg_modes = spec.get("PACKAGE_MODES", {})
    producer = spec.get("WORKSPACE", {}).get("producer")
    all_checks_key = pipeline.get("all_checks", {}).get("key", "all-checks")

    preamble = ""
    preamble_rel = pipeline.get("circleci_preamble")
    if preamble_rel:
        preamble = (repo_root / preamble_rel).read_text(encoding="utf-8")

    jobs_section: dict[str, Any] = {}
    for name, job in jobs_spec.items():
        jobs_section[name] = _circleci_job_def(job, spec)
    for tpl in pkg_modes.values():
        jobs_section[tpl["job"]] = _circleci_package_template_def(tpl, spec)
    jobs_section[all_checks_key] = {"type": "no-op"}

    candidate = selection["candidate"]
    wf_jobs: list[Any] = []
    scheduled_names: list[str] = []

    for job_name in selection["jobs"]:
        if job_name not in jobs_spec:
            raise ValueError(f"Unknown job from selector: {job_name}")
        job = jobs_spec[job_name]
        reqs = list(job.get("requires", []))
        params: dict[str, Any] = {}
        if job.get("candidate_toolchain") and candidate:
            params["candidate_toolchain"] = True
            if producer and producer not in reqs:
                reqs.append(producer)
        if reqs:
            params["requires"] = reqs
        if params:
            wf_jobs.append({job_name: params})
        else:
            wf_jobs.append(job_name)
        scheduled_names.append(job_name)

    for pkg_dir, pkg_name, mode in selection["pkgs"]:
        if mode not in pkg_modes:
            raise ValueError(f"Unknown package mode from selector: {mode}")
        tpl = pkg_modes[mode]
        override = tpl.get("overrides", {}).get(pkg_dir, {})
        entry: dict[str, Any] = {"dir": pkg_dir, "name": pkg_name}
        use_cc = bool(override.get("candidate_compiler"))
        use_cand = (
            (not use_cc) and candidate and bool(tpl.get("candidate_toolchain"))
        )
        if use_cc:
            entry["candidate_compiler"] = True
        elif use_cand:
            entry["candidate_toolchain"] = True
        if "size" in override:
            entry["resource_class"] = sizes[override["size"]]["circleci"]
        if "test_jobs" in override:
            entry["test_jobs"] = override["test_jobs"]
        if "shards" in override:
            entry["shards"] = override["shards"]
        for k, v in sorted(override.get("env", {}).items()):
            entry[_pkg_env_param_name(k)] = str(v)
        if (use_cc or use_cand) and producer:
            entry["requires"] = [producer]
        wf_jobs.append({tpl["job"]: entry})
        scheduled_names.append(pkg_name)

    if scheduled_names:
        wf_jobs.append({all_checks_key: {"requires": scheduled_names}})
    else:
        wf_jobs.append(all_checks_key)

    doc: dict[str, Any] = {
        "jobs": jobs_section,
        "workflows": {"ci": {"jobs": wf_jobs}},
    }
    if not preamble:
        doc = {"version": 2.1, **doc}
    body = dump_yaml(doc)
    if preamble:
        return preamble.rstrip("\n") + "\n\n" + body
    return body


# ---------------------------------------------------------------------------
# Buildkite renderer
# ---------------------------------------------------------------------------


def _bk_image(
    image: str, prefix: str, spec: dict[str, Any] | None = None
) -> str:
    img_tag = os.environ.get("CI_IMAGE_TAG", "").strip()
    org_prefix = (
        spec.get("PIPELINE", {}).get("image_org_prefix", "") if spec else ""
    )
    if (
        img_tag
        and org_prefix
        and image.startswith(org_prefix)
        and image.endswith(":latest")
    ):
        image = f"{image[:-len(':latest')]}:{img_tag}"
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


def _bk_k8s_agents(
    rc_env: str | None, queue_env: str | None = None
) -> dict[str, str]:
    q_env = queue_env or "BUILDKITE_QUEUE_K8S"
    queue = (
        os.environ.get(q_env)
        or os.environ.get("BUILDKITE_QUEUE_K8S")
        or "default"
    )
    agents = {"queue": queue}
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


def _bk_build_sidecar_container(
    sc_name: str,
    sc: dict[str, Any],
    spec: dict[str, Any],
    image_prefix: str,
) -> dict[str, Any]:
    img_env = sc.get("image_env")
    img = (os.environ.get(img_env, "") if img_env else "") or _bk_image(
        sc["image"], image_prefix, spec
    )
    container: dict[str, Any] = {
        "name": sc.get("name", sc_name),
        "image": img,
    }
    args = list(sc.get("args", []))
    env_items: list[dict[str, Any]] = [
        dict(e) for e in sc.get("container_env", [])
    ]
    mounts: list[dict[str, Any]] = [dict(m) for m in sc.get("volumeMounts", [])]

    ws_env = sc.get("workspace_volume_env")
    ws_vol = os.environ.get(ws_env, "") if ws_env else ""
    if ws_vol:
        for wm in sc.get("workspace_mounts", []):
            mount = {"name": ws_vol, **wm}
            mounts.append(mount)
        env_items.extend(dict(e) for e in sc.get("workspace_env", []))

    cfg_env = sc.get("config_volume_env")
    cfg_vol = os.environ.get(cfg_env, "") if cfg_env else ""
    if cfg_vol:
        mounts.append(
            {
                "name": cfg_vol,
                "mountPath": sc["config_mount_path"],
                "readOnly": True,
            }
        )
        args.extend(sc.get("config_args", []))

    if args:
        container["args"] = args
    if env_items:
        container["env"] = env_items
    for field in ("securityContext", "resources", "startupProbe"):
        if field in sc:
            container[field] = sc[field]
    if mounts:
        container["volumeMounts"] = mounts
    return container


def _bk_sidecars(
    service_names: list[str],
    bk_sidecar_names: list[str],
    spec: dict[str, Any],
    image_prefix: str,
) -> tuple[list[dict[str, Any]], dict[str, str]]:
    containers: list[dict[str, Any]] = []
    forwarded_env: dict[str, str] = {}
    for svc_name in service_names:
        svc = spec["SERVICES"][svc_name]
        env_map = dict(svc.get("env", {}))
        if svc.get("forward_env_to_main"):
            forwarded_env.update(env_map)
        env_map.update(svc.get("buildkite_extra_env", {}))
        img_env = svc.get("image_env")
        svc_img = (os.environ.get(img_env, "") if img_env else "") or _bk_image(
            svc["image"], image_prefix, spec
        )
        container: dict[str, Any] = {
            "name": svc_name,
            "image": svc_img,
        }
        if "buildkite_command" in svc:
            container["command"] = list(svc["buildkite_command"])
        if env_map:
            container["env"] = [
                {"name": k, "value": str(v)} for k, v in env_map.items()
            ]
        containers.append(container)
    bk_sidecars = spec.get("BUILDKITE_SIDECARS", {})
    for sc_name in bk_sidecar_names:
        sc = bk_sidecars[sc_name]
        containers.append(
            _bk_build_sidecar_container(sc_name, sc, spec, image_prefix)
        )
        for k, v in sc.get("env", {}).items():
            forwarded_env[k] = str(v)
    plugins = [{"kubernetes": {"sidecars": containers}}] if containers else []
    return plugins, forwarded_env


def _bk_submodule_lines(submodules: Any) -> list[str]:
    if not submodules:
        return []
    lines: list[str] = []
    pre_cmd = os.environ.get("BUILDKITE_PRE_SUBMODULE_CMD", "").strip()
    if pre_cmd:
        lines.append(pre_cmd)
    if isinstance(submodules, list):
        paths = " ".join(shlex.quote(p) for p in submodules)
        lines.append(f"git submodule update --init --depth=1 {paths}")
    else:
        lines.append("git submodule update --init --recursive --depth=1")
    return lines


def _bk_named_pipeline_steps(
    pipeline_name: str, spec: dict[str, Any], image_prefix: str
) -> list[dict[str, Any]]:
    named = spec.get("NAMED_PIPELINES", {})
    if pipeline_name not in named:
        raise ValueError(f"Unknown named pipeline: {pipeline_name}")
    cfg = named[pipeline_name]
    steps: list[dict[str, Any]] = []

    for extra_name in cfg.get("extra_jobs", []):
        extra = spec["EXTRA_JOBS"][extra_name]
        steps.append(_bk_job_step(extra_name, extra, spec, False, image_prefix))

    for raw in cfg.get("steps", []):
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
        env_map: dict[str, str] = {
            k: str(v) for k, v in raw.get("env", {}).items()
        }
        plugins: list[dict[str, Any]] = []
        if raw.get("services") or raw.get("buildkite_sidecars"):
            plugins, forwarded = _bk_sidecars(
                raw.get("services", []),
                raw.get("buildkite_sidecars", []),
                spec,
                image_prefix,
            )
            for k, v in forwarded.items():
                env_map.setdefault(k, v)
        if env_map:
            step["env"] = env_map
        if raw.get("docker_queue"):
            step["agents"] = {"queue": _bk_docker_queue(raw["docker_queue"])}
        else:
            size_cfg = spec["SIZES"][raw["size"]]
            step["agents"] = _bk_k8s_agents(
                size_cfg.get("buildkite_rc_env"),
                size_cfg.get("buildkite_queue_env"),
            )
            step["image"] = _bk_image(raw["image"], image_prefix, spec)
        if raw.get("secrets"):
            step["secrets"] = list(raw["secrets"])
        if plugins:
            step["plugins"] = plugins
        if raw.get("retry"):
            step["retry"] = _bk_retry()
        if raw.get("artifact_paths"):
            step["artifact_paths"] = list(raw["artifact_paths"])
        cmd_lines = ["set -euo pipefail"]
        cmd_lines.extend(_bk_submodule_lines(raw.get("submodules")))
        cmd_lines.append(raw["command"])
        step["command"] = "\n".join(cmd_lines) + "\n"
        steps.append(step)

    return steps


def _bk_all_checks_step(
    depends_on: list[str],
    message: str,
    spec: dict[str, Any],
    image_prefix: str,
) -> dict[str, Any]:
    pipeline = spec.get("PIPELINE", {})
    ac = pipeline.get("all_checks", {})
    size_key = ac.get("size", "tiny")
    rc_env = spec.get("SIZES", {}).get(size_key, {}).get("buildkite_rc_env")
    default_img = ac.get("image") or pipeline["default_image"]

    step: dict[str, Any] = {
        "label": ac.get("label", ":white_check_mark: all-checks"),
        "key": ac.get("key", "all-checks"),
    }
    if depends_on:
        step["depends_on"] = list(depends_on)
    step["agents"] = _bk_k8s_agents(rc_env)
    step["image"] = _bk_image(default_img, image_prefix, spec)
    step["command"] = f"echo {shlex.quote(message)}"
    return step


def _bk_job_step(
    key: str,
    job: dict[str, Any],
    spec: dict[str, Any],
    candidate: bool,
    image_prefix: str,
) -> dict[str, Any]:
    sizes = spec["SIZES"]
    workspace = spec.get("WORKSPACE", {})
    producer = workspace.get("producer")
    ws_archive = workspace.get(
        "archive", ".buildkite-artifacts/workspace.tar.gz"
    )
    pipeline = spec.get("PIPELINE", {})
    junit_dir = pipeline.get("test_results_buildkite_dir", "test-results")

    step: dict[str, Any] = {
        "label": job["label"],
        "key": key,
    }

    deps = list(job.get("requires", []))
    use_candidate = bool(job.get("candidate_toolchain")) and candidate
    if use_candidate and producer and producer not in deps:
        deps.append(producer)
    if deps:
        step["depends_on"] = deps

    if "shards" in job:
        step["parallelism"] = job["shards"]

    step["timeout_in_minutes"] = job["timeout_minutes"]

    if "concurrency" in job:
        step["concurrency"] = job["concurrency"]
        step["concurrency_group"] = job["concurrency_group"]

    env_map: dict[str, str] = {k: str(v) for k, v in job.get("env", {}).items()}
    for env_key, img_ref in job.get("buildkite_image_env", {}).items():
        env_map[env_key] = _bk_image(img_ref, image_prefix, spec)

    plugins: list[dict[str, Any]] | None = None
    if job.get("services") or job.get("buildkite_sidecars"):
        plugins, forwarded = _bk_sidecars(
            job.get("services", []),
            job.get("buildkite_sidecars", []),
            spec,
            image_prefix,
        )
        for k, v in forwarded.items():
            env_map.setdefault(k, v)

    if env_map:
        step["env"] = env_map

    docker_queue = job.get("docker_queue")
    if docker_queue:
        step["agents"] = {"queue": _bk_docker_queue(docker_queue)}
    else:
        size_cfg = sizes[job["size"]]
        step["agents"] = _bk_k8s_agents(
            size_cfg.get("buildkite_rc_env"),
            size_cfg.get("buildkite_queue_env"),
        )
        step["image"] = _bk_image(job["image"], image_prefix, spec)

    if job.get("secrets"):
        step["secrets"] = list(job["secrets"])

    if plugins:
        step["plugins"] = plugins

    step["retry"] = _bk_retry()

    artifact_paths: list[str] = []
    abs_artifact_copies: list[tuple[str, str]] = []
    if job.get("produces_workspace"):
        artifact_paths.append(ws_archive)
    for art in job.get("artifacts", []):
        path = art["path"]
        if path.startswith("/"):
            rel_dest = f".buildkite-artifacts/{art['dest']}"
            abs_artifact_copies.append((path, rel_dest))
            artifact_paths.append(f"{rel_dest}/**/*")
        else:
            artifact_paths.append(f"{path}/**/*")
    if job.get("test_results"):
        artifact_paths.append(f"{junit_dir}/*.xml")
    if artifact_paths:
        step["artifact_paths"] = artifact_paths

    cmd_lines: list[str] = ["set -euo pipefail"]
    cmd_lines.extend(_bk_submodule_lines(job.get("submodules")))

    if job.get("consumes_workspace") or use_candidate:
        cmd_lines.append(f'buildkite-agent artifact download "{ws_archive}" .')
        cmd_lines.append(f"tar -xzf {shlex.quote(ws_archive)}")
    if use_candidate and workspace.get("candidate_install_command"):
        cmd_lines.append(workspace["candidate_install_command"])

    if job.get("buildkite_junit_env"):
        cmd_lines.append(f"mkdir -p {shlex.quote(junit_dir)}")
        for var, filename in job["buildkite_junit_env"].items():
            cmd_lines.append(f'export {var}="$PWD/{junit_dir}/{filename}"')

    if abs_artifact_copies:
        trap_cmds = [
            f'if [ -d "{src}" ]; then mkdir -p "{dst}"; cp -a "{src}/." "{dst}/"; fi'
            for src, dst in abs_artifact_copies
        ]
        cmd_lines.append(f"trap '{'; '.join(trap_cmds)}' EXIT")

    inner_cmds = [
        s.get("buildkite_command", s["command"]).rstrip("\n")
        for s in job.get("steps", [])
    ]

    if job.get("docker_run_in_image"):
        run_img = _bk_image(job["image"], image_prefix, spec)
        env_flags = " ".join(
            f"-e {shlex.quote(f'{k}={v}')}" for k, v in env_map.items()
        )
        inner_body = "\n".join(inner_cmds)
        cleanup_paths = job.get("docker_cleanup_paths", [])
        trap_line = ""
        if cleanup_paths:
            rm_targets = " ".join(f'"$_ci_root/{p}"' for p in cleanup_paths)
            trap_line = '_ci_root="$PWD"\n' f"trap 'rm -rf {rm_targets}' EXIT\n"
        wrapped = f"set -euo pipefail\n{trap_line}{inner_body}"
        cmd_lines.append(
            f"docker run --rm -v /var/run/docker.sock:/var/run/docker.sock "
            f'-v "$PWD:$PWD" -w "$PWD" {env_flags} {shlex.quote(run_img)} '
            f"bash -c {shlex.quote(wrapped)}"
        )
    else:
        cmd_lines.extend(inner_cmds)

    if job.get("produces_workspace"):
        archive_parent = str(Path(ws_archive).parent)
        cmd_lines.append(f"mkdir -p {shlex.quote(archive_parent)}")
        cmd_lines.append("shopt -s nullglob")
        tar_paths = " \\\n  ".join(workspace.get("paths", []))
        cmd_lines.append(
            f"tar -czf {shlex.quote(ws_archive)} \\\n  {tar_paths}"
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
    workspace = spec.get("WORKSPACE", {})
    producer = workspace.get("producer")
    ws_archive = workspace.get(
        "archive", ".buildkite-artifacts/workspace.tar.gz"
    )
    pipeline = spec.get("PIPELINE", {})
    junit_dir = pipeline.get("test_results_buildkite_dir", "test-results")

    tpl = spec["PACKAGE_MODES"][mode]
    override = tpl.get("overrides", {}).get(pkg_dir, {})

    candidate_compiler = bool(override.get("candidate_compiler"))
    use_candidate = (
        (not candidate_compiler)
        and candidate
        and bool(tpl.get("candidate_toolchain"))
    )
    size = override.get("size", tpl["size"])
    timeout = override.get("timeout_minutes", tpl["timeout_minutes"])
    test_jobs = override.get("test_jobs", tpl.get("default_test_jobs", 2))
    shards = override.get("shards", tpl.get("default_shards", 1))

    label = tpl.get("label_template", "{name}").format(
        name=pkg_name, dir=pkg_dir, mode=mode
    )
    if shards > 1:
        label = f"{label} (%n/%t)"
    step: dict[str, Any] = {"label": label, "key": pkg_name}

    if (candidate_compiler or use_candidate) and producer:
        step["depends_on"] = [producer]

    if shards > 1:
        step["parallelism"] = shards

    step["timeout_in_minutes"] = timeout
    env_map: dict[str, str] = {k: str(v) for k, v in tpl.get("env", {}).items()}
    for k, v in override.get("env", {}).items():
        env_map[k] = str(v)
    if env_map:
        step["env"] = env_map
    step["agents"] = _bk_k8s_agents(sizes[size].get("buildkite_rc_env"))
    step["image"] = _bk_image(tpl["image"], image_prefix, spec)
    step["retry"] = _bk_retry()

    if tpl.get("test_results"):
        step["artifact_paths"] = [f"{junit_dir}/*.xml"]

    cmd_lines = ["set -euo pipefail"]
    cmd_lines.extend(_bk_submodule_lines(tpl.get("submodules")))
    if candidate_compiler or use_candidate:
        cmd_lines.append(f'buildkite-agent artifact download "{ws_archive}" .')
        cmd_lines.append(f"tar -xzf {shlex.quote(ws_archive)}")
    if use_candidate and workspace.get("candidate_install_command"):
        cmd_lines.append(workspace["candidate_install_command"])

    cc_flag = (
        tpl.get("candidate_compiler_flag", "") if candidate_compiler else ""
    )
    cmd_lines.append(
        tpl["buildkite_command"].format(
            dir=pkg_dir,
            dir_q=shlex.quote(pkg_dir),
            name=pkg_name,
            test_jobs=test_jobs,
            candidate_compiler_flag=cc_flag,
            junit_dir=shlex.quote(junit_dir),
        )
    )

    step["command"] = "\n".join(cmd_lines) + "\n"
    return step


def _resolve_main_diff_base(
    repo_root: Path, main_cfg: dict[str, Any]
) -> str | None:
    """Resolve the base commit to diff against on a main-branch push.

    Prefers an explicit pre-push SHA (from ``CI_BEFORE_COMMIT`` or
    ``BUILDKITE_BUILD_BEFORE_COMMIT``) so multi-commit pushes inspect every
    commit in the push, falling back to ``HEAD~1`` (deepening a shallow clone
    if necessary). Raises ``RuntimeError`` if a shallow checkout cannot fetch
    its parent commit so image publishes are never silently skipped.
    """
    env_names = list(
        main_cfg.get(
            "before_commit_envs",
            ["CI_BEFORE_COMMIT", "BUILDKITE_BUILD_BEFORE_COMMIT"],
        )
    )
    for env_name in env_names:
        before = os.environ.get(env_name, "").strip()
        if not before or set(before) == {"0"}:
            continue
        verify = subprocess.run(
            ["git", "cat-file", "-e", f"{before}^{{commit}}"],
            cwd=repo_root,
            capture_output=True,
        )
        if verify.returncode != 0:
            subprocess.run(
                ["git", "fetch", "--no-tags", "origin", before],
                cwd=repo_root,
                capture_output=True,
            )
            verify = subprocess.run(
                ["git", "cat-file", "-e", f"{before}^{{commit}}"],
                cwd=repo_root,
                capture_output=True,
            )
        if verify.returncode == 0:
            return before
        raise RuntimeError(
            f"Cannot resolve pre-push base commit {before!r} from {env_name}"
        )

    has_parent = (
        subprocess.run(
            ["git", "rev-parse", "--verify", "HEAD~1"],
            cwd=repo_root,
            capture_output=True,
        ).returncode
        == 0
    )
    if has_parent:
        return "HEAD~1"
    shallow = subprocess.run(
        ["git", "rev-parse", "--is-shallow-repository"],
        cwd=repo_root,
        text=True,
        capture_output=True,
    )
    if shallow.returncode == 0 and shallow.stdout.strip() == "true":
        head_sha = subprocess.run(
            ["git", "rev-parse", "HEAD"],
            cwd=repo_root,
            text=True,
            capture_output=True,
        )
        target_ref = (
            head_sha.stdout.strip()
            if head_sha.returncode == 0 and head_sha.stdout.strip()
            else "HEAD"
        )
        fetch = subprocess.run(
            ["git", "fetch", "--no-tags", "--depth=2", "origin", target_ref],
            cwd=repo_root,
            text=True,
            capture_output=True,
        )
        if (
            subprocess.run(
                ["git", "rev-parse", "--verify", "HEAD~1"],
                cwd=repo_root,
                capture_output=True,
            ).returncode
            == 0
        ):
            return "HEAD~1"
        raise RuntimeError(
            "Shallow main checkout lacks HEAD~1 and fetch failed: "
            f"{fetch.stderr.strip()}"
        )
    return None


def _bk_warden_checkout_lines(repo_slug: str) -> list[str]:
    repo_name = repo_slug.split("/", 1)[-1]
    url = f"https://github.com/{repo_slug}"
    return [
        "_wtok=$(mktemp /tmp/warden-tok.XXXXXX)",
        "/opt/ci-tools/bin/warden-cli github \\",
        '  --private-access-token "$X_PRIVATE_ACCESS_STAGING" \\',
        "  --url https://warden.globalaegis.net \\",
        f"  --repository {shlex.quote(repo_name)} --perm contents:read \\",
        '  --retries 6 --retry-delay-ms 3000 -o "$_wtok"',
        '[ -s "$_wtok" ] || { echo "Empty Warden token" >&2; exit 1; }',
        '_whdr="Authorization: Basic $(printf \'x-access-token:%s\' "$(cat "$_wtok")" | base64 -w0)"',
        'rm -f "$_wtok"',
        '_sha=$(buildkite-agent meta-data get buildkite:git:commit --default "$BUILDKITE_COMMIT")',
        f"git init -q && git remote add origin {shlex.quote(url + '.git')}",
        f'if ! git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags --depth=1 origin "$_sha"; then',
        f'  git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags --depth=1 origin "refs/pull/$BUILDKITE_PULL_REQUEST/head"',
        "fi",
        "git checkout -qf FETCH_HEAD",
        "unset _wtok _whdr _sha",
    ]


def _bk_apply_warden_checkout(
    steps: list[dict[str, Any]], all_checks_key: str
) -> list[dict[str, Any]]:
    repo_slug = os.environ.get("BUILDKITE_WARDEN_REPO", "").strip()
    if not repo_slug:
        return steps
    checkout_block = "\n".join(_bk_warden_checkout_lines(repo_slug))
    secret_name = "X_PRIVATE_ACCESS_STAGING"
    for step in steps:
        if not isinstance(step, dict) or "command" not in step:
            continue
        step.setdefault("env", {})["BUILDKITE_SKIP_CHECKOUT"] = "true"
        if step.get("key") == all_checks_key:
            continue
        secrets = step.get("secrets")
        if isinstance(secrets, list):
            if secret_name not in secrets:
                secrets.append(secret_name)
        elif isinstance(secrets, dict):
            secrets.setdefault(secret_name, secret_name)
        else:
            step["secrets"] = {secret_name: secret_name}
        cmd = step["command"]
        if cmd.startswith("set -euo pipefail\n"):
            rest = cmd[len("set -euo pipefail\n") :]
            step["command"] = f"set -euo pipefail\n{checkout_block}\n{rest}"
        else:
            step["command"] = f"set -euo pipefail\n{checkout_block}\n{cmd}"
    return steps


def render_buildkite(
    spec: dict[str, Any], repo_root: Path, base_override: str | None = None
) -> str:
    pipeline = spec.get("PIPELINE", {})
    ac = pipeline.get("all_checks", {})
    all_checks_key = ac.get("key", "all-checks")
    image_prefix = os.environ.get("CI_IMAGE_PREFIX", "")
    runtype = os.environ.get("_PIPELINE_RUNTYPE", "")
    source = os.environ.get("BUILDKITE_SOURCE", "")
    is_pr = os.environ.get("BUILDKITE_PULL_REQUEST", "") not in ("", "false")
    branch = os.environ.get("BUILDKITE_BRANCH", "")
    if not branch:
        proc = subprocess.run(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"],
            cwd=repo_root,
            text=True,
            capture_output=True,
        )
        branch = proc.stdout.strip() if proc.returncode == 0 else ""

    if runtype:
        steps = _bk_named_pipeline_steps(runtype, spec, image_prefix)
        return dump_yaml(
            {"steps": _bk_apply_warden_checkout(steps, all_checks_key)}
        )

    select_base = base_override or os.environ.get("CI_SELECT_BASE") or None

    main_cfg = pipeline.get("main_push")
    if (
        main_cfg
        and branch == main_cfg.get("branch", "main")
        and not is_pr
        and not select_base
    ):
        steps: list[dict[str, Any]] = []
        main_keys: list[str] = []
        extra_gate_keys: list[str] = []
        skip_sources = set(main_cfg.get("skip_post_merge_sources", []))
        if source not in skip_sources:
            if main_cfg.get("extra_pipelines"):
                diff_base = _resolve_main_diff_base(repo_root, main_cfg)
                if diff_base is not None:
                    main_sel = run_selector(
                        spec, repo_root, "buildkite", base=diff_base
                    )
                    for ep in main_cfg["extra_pipelines"]:
                        if ep["trigger_extra_job"] in main_sel["extra_jobs"]:
                            steps.extend(
                                _bk_named_pipeline_steps(
                                    ep["pipeline"], spec, image_prefix
                                )
                            )
                            if ep.get("gate_key"):
                                main_keys.append(ep["gate_key"])
                                extra_gate_keys.append(ep["gate_key"])
            for extra_name in main_cfg.get("post_merge_extra_jobs", []):
                extra = spec["EXTRA_JOBS"][extra_name]
                step = _bk_job_step(
                    extra_name, extra, spec, False, image_prefix
                )
                if extra_gate_keys:
                    deps = list(step.get("depends_on", []))
                    for gk in extra_gate_keys:
                        if gk not in deps:
                            deps.append(gk)
                    step["depends_on"] = deps
                steps.append(step)
                main_keys.append(extra_name)
        steps.append(
            _bk_all_checks_step(
                main_keys,
                ac.get("main_message", "All main checks completed"),
                spec,
                image_prefix,
            )
        )
        return dump_yaml(
            {"steps": _bk_apply_warden_checkout(steps, all_checks_key)}
        )

    selection = run_selector(spec, repo_root, "buildkite", base=select_base)
    candidate = selection["candidate"]
    steps = []
    keys: list[str] = []

    for job_name in selection["jobs"]:
        job = spec["JOBS"].get(job_name)
        if not job:
            raise ValueError(f"Unknown job from selector: {job_name}")
        steps.append(_bk_job_step(job_name, job, spec, candidate, image_prefix))
        keys.append(job_name)

    for pkg_dir, pkg_name, mode in selection["pkgs"]:
        steps.append(
            _bk_pkg_step(pkg_dir, pkg_name, mode, spec, candidate, image_prefix)
        )
        keys.append(pkg_name)

    main_only_triggers = {
        ep["trigger_extra_job"]
        for ep in (main_cfg or {}).get("extra_pipelines", [])
    }
    for np_cfg in spec.get("NAMED_PIPELINES", {}).values():
        main_only_triggers.update(np_cfg.get("diff_extra_jobs", []))
    main_only_triggers -= set(spec.get("EXTRA_JOBS", {}).keys())
    for extra_name in selection["extra_jobs"]:
        if extra_name in main_only_triggers:
            continue
        extra = spec.get("EXTRA_JOBS", {}).get(extra_name)
        if not extra:
            raise ValueError(f"Unknown extra job: {extra_name}")
        steps.append(_bk_job_step(extra_name, extra, spec, False, image_prefix))
        keys.append(extra_name)

    steps.append(
        _bk_all_checks_step(
            keys,
            ac.get("pr_message", "All CI checks passed"),
            spec,
            image_prefix,
        )
    )
    return dump_yaml(
        {"steps": _bk_apply_warden_checkout(steps, all_checks_key)}
    )


# ---------------------------------------------------------------------------
# Introspection helpers (--list-images, --diff-jobs)
# ---------------------------------------------------------------------------


def _strip_yaml_comment(line: str) -> str:
    in_single = False
    in_double = False
    escaped = False
    for idx, ch in enumerate(line):
        if escaped:
            escaped = False
            continue
        if in_double and ch == "\\":
            escaped = True
            continue
        if ch == "'" and not in_double:
            in_single = not in_single
        elif ch == '"' and not in_single:
            in_double = not in_double
        elif (
            ch == "#"
            and not in_single
            and not in_double
            and (idx == 0 or line[idx - 1].isspace())
        ):
            return line[:idx]
    return line


def _strict_eq(a: Any, b: Any) -> bool:
    if type(a) is not type(b):
        return False
    if isinstance(a, dict):
        if a.keys() != b.keys():
            return False
        return all(_strict_eq(a[k], b[k]) for k in a)
    if isinstance(a, (list, tuple)):
        if len(a) != len(b):
            return False
        return all(_strict_eq(x, y) for x, y in zip(a, b))
    return a == b


def list_images(
    spec: dict[str, Any], repo_root: Path, org_prefix: str | None = None
) -> list[str]:
    pipeline = spec.get("PIPELINE", {})
    prefix = (
        org_prefix
        if org_prefix is not None
        else pipeline.get("image_org_prefix", "")
    )
    images: set[str] = set()

    def record(img: str) -> None:
        if not img:
            return
        if prefix:
            if img.startswith(prefix):
                images.add(img[len(prefix) :].split(":", 1)[0].split("@", 1)[0])
        else:
            images.add(img.split(":", 1)[0].split("@", 1)[0])

    record(pipeline.get("default_image", ""))
    record(pipeline.get("all_checks", {}).get("image", ""))
    for section in ("JOBS", "PACKAGE_MODES", "EXTRA_JOBS", "SERVICES"):
        for entry in spec.get(section, {}).values():
            record(entry.get("image", ""))
            for env_img in entry.get("buildkite_image_env", {}).values():
                record(env_img)
    for pipe in spec.get("NAMED_PIPELINES", {}).values():
        for step in pipe.get("steps", []):
            record(step.get("image", ""))
    for sc in spec.get("BUILDKITE_SIDECARS", {}).values():
        record(sc.get("image", ""))

    if prefix:
        pat = re.compile(
            re.escape(prefix) + r"([a-z0-9._-]+)(?:[:@][^ \t\"'#,}\]]*)?"
        )
        for rel_key in ("buildkite_bootstrap", "circleci_preamble"):
            rel_path = pipeline.get(rel_key)
            if not rel_path:
                continue
            target = repo_root / rel_path
            if target.is_file():
                for line in target.read_text(encoding="utf-8").splitlines():
                    cleaned = _strip_yaml_comment(line)
                    for match in pat.finditer(cleaned):
                        images.add(match.group(1))
    return sorted(images)


def diff_spec_jobs(
    base_ref: str, spec_path: Path, repo_root: Path
) -> list[str]:
    try:
        spec_rel = (
            spec_path.resolve().relative_to(repo_root.resolve()).as_posix()
        )
    except ValueError as exc:
        raise ValueError(
            f"Spec path {spec_path} is outside repo root {repo_root}; "
            "pass --repo-root explicitly"
        ) from exc

    try:
        proc = subprocess.run(
            ["git", "show", f"{base_ref}:{spec_rel}"],
            cwd=repo_root,
            text=True,
            encoding="utf-8",
            capture_output=True,
        )
        if proc.returncode != 0:
            return ["*"]

        head_proc = subprocess.run(
            ["git", "show", f"HEAD:{spec_rel}"],
            cwd=repo_root,
            text=True,
            encoding="utf-8",
            capture_output=True,
        )
        old = load_spec_source(proc.stdout, f"{base_ref}:{spec_rel}")
        if head_proc.returncode == 0:
            new = load_spec_source(head_proc.stdout, f"HEAD:{spec_rel}")
        else:
            new = load_spec(spec_path)
    except Exception:
        return ["*"]

    known_granular = {
        "JOBS",
        "PACKAGE_MODES",
        "EXTRA_JOBS",
        "SERVICES",
        "BUILDKITE_SIDECARS",
        "CACHES",
        "WORKSPACE",
        "NAMED_PIPELINES",
    }
    changed: set[str] = set()
    for k in (set(old.keys()) | set(new.keys())) - known_granular:
        if not _strict_eq(old.get(k), new.get(k)):
            changed.add("*")

    # Workspace changes affect its producer, explicit consumers, and any
    # package-mode override that consumes the workspace (candidate_compiler).
    old_ws = old.get("WORKSPACE", {})
    new_ws = new.get("WORKSPACE", {})
    if not _strict_eq(old_ws, new_ws):
        if new_ws.get("producer"):
            changed.add(new_ws["producer"])
        for job_name, job in new.get("JOBS", {}).items():
            if job.get("produces_workspace") or job.get("consumes_workspace"):
                changed.add(job_name)
        for tpl in new.get("PACKAGE_MODES", {}).values():
            for pkg_dir, ovr in tpl.get("overrides", {}).items():
                if ovr.get("candidate_compiler"):
                    changed.add(Path(pkg_dir).name)
        if not _strict_eq(
            old_ws.get("candidate_install_command"),
            new_ws.get("candidate_install_command"),
        ):
            changed.add("workspace:install")

    # Service changes affect only jobs declaring that service.
    old_svcs = old.get("SERVICES", {})
    new_svcs = new.get("SERVICES", {})
    changed_svcs = {
        s
        for s in set(old_svcs) | set(new_svcs)
        if not _strict_eq(old_svcs.get(s), new_svcs.get(s))
    }
    if changed_svcs:
        for job_name, job in new.get("JOBS", {}).items():
            if changed_svcs & set(job.get("services", [])):
                changed.add(job_name)

    # Buildkite sidecar changes affect only jobs/extra/named pipelines declaring them.
    old_bk_sc = old.get("BUILDKITE_SIDECARS", {})
    new_bk_sc = new.get("BUILDKITE_SIDECARS", {})
    changed_bk_sc = {
        s
        for s in set(old_bk_sc) | set(new_bk_sc)
        if not _strict_eq(old_bk_sc.get(s), new_bk_sc.get(s))
    }
    if changed_bk_sc:
        for job_name, job in new.get("JOBS", {}).items():
            if changed_bk_sc & set(job.get("buildkite_sidecars", [])):
                changed.add(job_name)
        for extra_name, extra in new.get("EXTRA_JOBS", {}).items():
            if changed_bk_sc & set(extra.get("buildkite_sidecars", [])):
                changed.add(f"extra:{extra_name}")
        for pipe_name, pipe in new.get("NAMED_PIPELINES", {}).items():
            if any(
                changed_bk_sc & set(st.get("buildkite_sidecars", []))
                for st in pipe.get("steps", [])
            ):
                for trigger in pipe.get("diff_extra_jobs", [pipe_name]):
                    changed.add(f"extra:{trigger}")

    # Cache changes affect only jobs declaring that cache.
    old_caches = old.get("CACHES", {})
    new_caches = new.get("CACHES", {})
    changed_caches = {
        c
        for c in set(old_caches) | set(new_caches)
        if not _strict_eq(old_caches.get(c), new_caches.get(c))
    }
    if changed_caches:
        for job_name, job in new.get("JOBS", {}).items():
            if changed_caches & set(job.get("caches", [])):
                changed.add(job_name)

    # Core job changes.
    old_jobs = old.get("JOBS", {})
    new_jobs = new.get("JOBS", {})
    for job_name in set(old_jobs) | set(new_jobs):
        if not _strict_eq(old_jobs.get(job_name), new_jobs.get(job_name)):
            changed.add(job_name)

    # Package mode template changes emit their logical template job name.
    old_modes = old.get("PACKAGE_MODES", {})
    new_modes = new.get("PACKAGE_MODES", {})
    for mode in set(old_modes) | set(new_modes):
        if not _strict_eq(old_modes.get(mode), new_modes.get(mode)):
            tpl = new_modes.get(mode) or old_modes.get(mode) or {}
            changed.add(tpl.get("job", mode))

    # Extra job changes.
    old_extra = old.get("EXTRA_JOBS", {})
    new_extra = new.get("EXTRA_JOBS", {})
    for extra_name in set(old_extra) | set(new_extra):
        if not _strict_eq(old_extra.get(extra_name), new_extra.get(extra_name)):
            changed.add(f"extra:{extra_name}")

    # Named pipeline changes emit their declared diff_extra_jobs (if any).
    old_named = old.get("NAMED_PIPELINES", {})
    new_named = new.get("NAMED_PIPELINES", {})
    for pname in set(old_named) | set(new_named):
        if not _strict_eq(old_named.get(pname), new_named.get(pname)):
            pipe = new_named.get(pname) or old_named.get(pname) or {}
            for ej in pipe.get("diff_extra_jobs", []):
                changed.add(f"extra:{ej}")

    return sorted(changed)


def _detect_repo_root(
    spec_path: Path | None, repo_root_arg: str | None
) -> Path:
    if repo_root_arg:
        return Path(repo_root_arg).resolve()
    if spec_path is not None:
        proc = subprocess.run(
            [
                "git",
                "-C",
                str(spec_path.parent),
                "rev-parse",
                "--show-toplevel",
            ],
            text=True,
            capture_output=True,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            return Path(proc.stdout.strip()).resolve()
        return spec_path.parent.parent.resolve()
    return Path(__file__).resolve().parent.parent


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--target", choices=["circleci", "buildkite"])
    group.add_argument("--list-images", action="store_true")
    group.add_argument("--diff-jobs", metavar="BASE")
    parser.add_argument(
        "--spec",
        default=None,
        help=f"Path to CI spec file (default: <repo>/{DEFAULT_SPEC_REL})",
    )
    parser.add_argument(
        "--repo-root",
        default=None,
        help="Repository root directory (auto-detected from --spec when omitted)",
    )
    parser.add_argument(
        "--prefix",
        default=None,
        help="Optional image org prefix filter for --list-images",
    )
    parser.add_argument(
        "--base", help="Explicit git base ref for job selection"
    )
    args = parser.parse_args()

    explicit_spec = Path(args.spec).resolve() if args.spec else None
    repo_root = _detect_repo_root(explicit_spec, args.repo_root)
    spec_path = explicit_spec or (repo_root / DEFAULT_SPEC_REL)

    if args.diff_jobs:
        for item in diff_spec_jobs(args.diff_jobs, spec_path, repo_root):
            print(item)
        return 0

    spec = load_spec(spec_path)
    if args.list_images:
        for img in list_images(spec, repo_root, org_prefix=args.prefix):
            print(img)
        return 0

    if args.target == "circleci":
        sel = run_selector(spec, repo_root, "circleci", base=args.base)
        sys.stdout.write(render_circleci(spec, sel, repo_root))
        return 0

    sys.stdout.write(render_buildkite(spec, repo_root, base_override=args.base))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
