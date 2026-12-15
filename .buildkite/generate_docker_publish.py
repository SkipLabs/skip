#!/usr/bin/env python3
"""Generate the Buildkite multi-arch CI image publish pipeline for mistralai/skip.

Publishes only the internal `ci-image` bake target to
`mistralaishared.azurecr.io/skip/ci:<YYYYMMDD>-<sha>` and `:latest` when any
Docker image input changed since the previous commit, or when forced via
`SKIP_DOCKER_PUBLISH_FORCE=1` or a manual Buildkite rebuild.

Usage:
  .buildkite/generate_docker_publish.py [--base <ref>] [--force]
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent

QUEUE = "ci-swedencentral-canary"
WARDEN_REPO = "mistralai/skip"
WARDEN_BOOTSTRAP_REPO = "mistralai/skiplang-bootstrap"
WARDEN_URL = "https://warden.globalaegis.net"
WARDEN_SECRET = "X_PRIVATE_ACCESS_STAGING"

ACR_REGISTRY = "mistralaishared.azurecr.io"
CI_IMAGE_REPO = f"{ACR_REGISTRY}/skip/ci"
BAKE_TARGET = "ci-image"

AZURE_TENANT_ID = "4fbc1168-2984-4d17-af19-ac5138c2378e"
# TODO: set after sre-infra skip-docker-publish CI identity apply
AZURE_CLIENT_ID = "TODO-set-after-sre-infra-apply"

# Multi-arch (amd64 + arm64) dockerd sidecar image mirrored in mistralaibase.
DOCKERD_IMAGE = (
    "mistralaibase.azurecr.io/library/docker:29.10.1-dind"
    "@sha256:788c403e819858c41171119a6fa32ac79431d3ea5b50596a9712a5a7db5a1679"
)

META_ARTIFACT_DIR = ".buildkite-artifacts/docker-meta"

ARCH_MATRIX: list[dict[str, str]] = [
    {
        "arch": "amd64",
        "platform": "linux/amd64",
        "resource_class": "cpu-8x32gi",
    },
    {
        "arch": "arm64",
        "platform": "linux/arm64",
        "resource_class": "arm-8x16gi",
    },
]

# Paths whose changes affect the `ci-image` target (matching the legacy
# `.github/workflows/docker-publish.yml` paths filter for `ci-image`, plus
# Buildkite publish plumbing). `skiplang/compiler/bootstrap` is a submodule
# gitlink (mode 160000), so match the path itself.
DOCKER_INPUT_PATHSPECS: list[str] = [
    "skiplang/prelude",
    ":(exclude)skiplang/prelude/tests",
    ":(exclude)skiplang/prelude/runtime/tests",
    ":(exclude)skiplang/prelude/ts",
    ":(glob,exclude)skiplang/prelude/**/*.md",
    ":(glob,exclude)skiplang/prelude/**/.gitignore",
    "skiplang/compiler/bootstrap",
    "skiplang/compiler/Makefile",
    "Dockerfile",
    "skiplang/Dockerfile",
    "docker-bake.hcl",
    ".dockerignore",
    "bin/apt-install.sh",
    "bin/ci_docker_publish.sh",
    "bin/ci_acr_login.sh",
    "bin/llvm-snapshot.gpg.key",
    "requirements-dev.txt",
    "sql/Dockerfile",
    ".buildkite/docker-publish.yml",
    ".buildkite/generate_docker_publish.py",
]

RETRY: dict[str, Any] = {
    "automatic": [
        {"exit_status": -1, "limit": 2},
        {"exit_status": 255, "limit": 1},
    ]
}


def load_ci_image(repo_root: Path = REPO_ROOT) -> str:
    """Read the pinned skiplabs/ci image from .buildkite/pipeline.yml."""
    if env_img := os.environ.get("CI_IMAGE", "").strip():
        return env_img
    pipeline_yml = repo_root / ".buildkite/pipeline.yml"
    for line in pipeline_yml.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^\s*(?:-\s+)?image:\s*(\S+)", line)
        if m:
            return m.group(1).strip("'\"")
    raise RuntimeError(f"No `image:` entry found in {pipeline_yml}")


def dockerd_sidecar() -> list[dict[str, Any]]:
    """Return the privileged multi-arch dockerd sidecar container spec."""
    return [
        {
            "name": "dockerd",
            "image": DOCKERD_IMAGE,
            "args": [
                "dockerd",
                "--host=unix:///var/run/docker.sock",
                "--host=tcp://127.0.0.1:2375",
                "--tls=false",
                "--config-file=/etc/docker/daemon.json",
            ],
            "env": [
                {
                    "name": "POD_NAME",
                    "valueFrom": {"fieldRef": {"fieldPath": "metadata.name"}},
                }
            ],
            "securityContext": {"privileged": True},
            "resources": {
                "requests": {"cpu": "500m", "memory": "1Gi"},
                "limits": {"cpu": "4", "memory": "8Gi"},
            },
            "startupProbe": {
                "exec": {
                    "command": [
                        "docker",
                        "--host",
                        "tcp://127.0.0.1:2375",
                        "info",
                    ]
                },
                "periodSeconds": 2,
                "failureThreshold": 60,
            },
            "volumeMounts": [
                {
                    "name": "workspace",
                    "mountPath": "/tmp",
                    "subPathExpr": "$(POD_NAME)/tmp",
                },
                {
                    "name": "workspace",
                    "mountPath": "/var/lib/docker",
                    "subPathExpr": "$(POD_NAME)/dockerd",
                },
                {
                    "name": "dockerd-config",
                    "mountPath": "/etc/docker",
                    "readOnly": True,
                },
            ],
        }
    ]


def warden_checkout_lines() -> list[str]:
    repo_name = WARDEN_REPO.split("/", 1)[-1]
    url = f"https://github.com/{WARDEN_REPO}.git"
    return [
        "_wtok=$(mktemp /tmp/warden-tok.XXXXXX)",
        "/opt/ci-tools/bin/warden-cli github \\",
        f'  --private-access-token "${WARDEN_SECRET}" \\',
        f"  --url {WARDEN_URL} \\",
        f"  --repository {shlex.quote(repo_name)} --perm contents:read \\",
        '  --retries 6 --retry-delay-ms 3000 -o "$_wtok"',
        '[ -s "$_wtok" ] || { echo "Empty Warden token" >&2; exit 1; }',
        '_whdr="Authorization: Basic $(printf \'x-access-token:%s\' "$(cat "$_wtok")" | base64 -w0)"',
        'rm -f "$_wtok"',
        '_sha=$(buildkite-agent meta-data get buildkite:git:commit --default "$BUILDKITE_COMMIT")',
        f"git init -q && git remote add origin {shlex.quote(url)}",
        f'git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags --depth=1 origin "$_sha"',
        "git checkout -qf FETCH_HEAD",
        "unset _wtok _whdr _sha",
    ]


def warden_submodule_lines() -> list[str]:
    repo_name = WARDEN_BOOTSTRAP_REPO.split("/", 1)[-1]
    url = f"https://github.com/{WARDEN_BOOTSTRAP_REPO}.git"
    url_bare = f"https://github.com/{WARDEN_BOOTSTRAP_REPO}"
    return [
        "_btok=$(mktemp /tmp/warden-tok.XXXXXX)",
        "/opt/ci-tools/bin/warden-cli github \\",
        f'  --private-access-token "${WARDEN_SECRET}" \\',
        f"  --url {WARDEN_URL} \\",
        f"  --repository {shlex.quote(repo_name)} --perm contents:read \\",
        '  --retries 6 --retry-delay-ms 3000 -o "$_btok"',
        '[ -s "$_btok" ] || { echo "Empty Warden token for skiplang-bootstrap" >&2; exit 1; }',
        '_bhdr="Authorization: Basic $(printf \'x-access-token:%s\' "$(cat "$_btok")" | base64 -w0)"',
        'rm -f "$_btok"',
        "GIT_CONFIG_COUNT=2 \\",
        f"  GIT_CONFIG_KEY_0=http.{url}.extraHeader \\",
        '  GIT_CONFIG_VALUE_0="$_bhdr" \\',
        f"  GIT_CONFIG_KEY_1=http.{url_bare}.extraHeader \\",
        '  GIT_CONFIG_VALUE_1="$_bhdr" \\',
        "  git submodule update --init --recursive --depth=1",
        "unset _btok _bhdr",
    ]


def is_forced_build(force_flag: bool = False) -> bool:
    """Return True when the build is explicitly forced or manually triggered."""
    if force_flag:
        return True
    if os.environ.get("SKIP_DOCKER_PUBLISH_FORCE", "").strip() == "1":
        return True
    if os.environ.get("BUILDKITE_REBUILT_FROM_BUILD_ID", "").strip():
        return True
    if os.environ.get("BUILDKITE_SOURCE", "").strip() in ("ui", "api"):
        return True
    return False


def docker_inputs_changed(
    repo_root: Path = REPO_ROOT, base: str | None = None
) -> bool:
    """Return True if any Docker image input changed between `base` and HEAD."""
    compare_base = base or "HEAD~1"
    verify = subprocess.run(
        ["git", "rev-parse", "--verify", f"{compare_base}^{{commit}}"],
        cwd=repo_root,
        capture_output=True,
        text=True,
    )
    if verify.returncode != 0:
        # Root or shallow commit with no parent: fail safe and build.
        return True

    diff = subprocess.run(
        [
            "git",
            "diff",
            "--quiet",
            compare_base,
            "HEAD",
            "--",
            *DOCKER_INPUT_PATHSPECS,
        ],
        cwd=repo_root,
        capture_output=True,
        text=True,
    )
    if diff.returncode == 0:
        return False
    if diff.returncode == 1:
        return True
    raise RuntimeError(
        f"git diff failed ({diff.returncode}): {diff.stderr.strip()}"
    )


def should_publish(
    repo_root: Path = REPO_ROOT,
    base: str | None = None,
    force: bool = False,
) -> bool:
    return is_forced_build(force) or docker_inputs_changed(repo_root, base=base)


def _azure_env() -> dict[str, str]:
    return {
        "AZURE_TENANT_ID": os.environ.get(
            "AZURE_TENANT_ID", AZURE_TENANT_ID
        ).strip()
        or AZURE_TENANT_ID,
        # TODO: set after sre-infra skip-docker-publish CI identity apply
        "AZURE_CLIENT_ID": os.environ.get(
            "AZURE_CLIENT_ID", AZURE_CLIENT_ID
        ).strip()
        or AZURE_CLIENT_ID,
    }


def build_arch_step(spec: dict[str, str], image: str) -> dict[str, Any]:
    arch = spec["arch"]
    platform = spec["platform"]
    meta_out = f"{META_ARTIFACT_DIR}/{arch}.json"

    cmd_lines = [
        "set -euo pipefail",
        "DOCKER_CONFIG=$(mktemp -d)",
        "export DOCKER_CONFIG",
        "trap 'rm -rf \"$DOCKER_CONFIG\"' EXIT",
        *warden_checkout_lines(),
        *warden_submodule_lines(),
        f"bin/ci_acr_login.sh --registry {shlex.quote(ACR_REGISTRY)}",
        (
            "bin/ci_docker_publish.sh build-arch "
            f"--target {shlex.quote(BAKE_TARGET)} "
            f"--image {shlex.quote(CI_IMAGE_REPO)} "
            f"{shlex.quote(arch)} {shlex.quote(platform)} "
            f"{shlex.quote(meta_out)}"
        ),
    ]

    return {
        "label": f":docker: Build & push ci-image ({arch})",
        "key": f"build-{arch}",
        "timeout_in_minutes": 60,
        "env": {
            "BUILDKITE_SKIP_CHECKOUT": "true",
            "DOCKER_HOST": "tcp://127.0.0.1:2375",
            **_azure_env(),
        },
        "agents": {
            "queue": QUEUE,
            "resource_class": spec["resource_class"],
        },
        "image": image,
        "secrets": {WARDEN_SECRET: WARDEN_SECRET},
        "plugins": [{"kubernetes": {"sidecars": dockerd_sidecar()}}],
        "retry": RETRY,
        "artifact_paths": [meta_out],
        "command": "\n".join(cmd_lines) + "\n",
    }


def build_merge_step(image: str) -> dict[str, Any]:
    deps = [f"build-{spec['arch']}" for spec in ARCH_MATRIX]
    cmd_lines = [
        "set -euo pipefail",
        "DOCKER_CONFIG=$(mktemp -d)",
        "export DOCKER_CONFIG",
        "trap 'rm -rf \"$DOCKER_CONFIG\"' EXIT",
        *warden_checkout_lines(),
        f"bin/ci_acr_login.sh --registry {shlex.quote(ACR_REGISTRY)}",
        f'buildkite-agent artifact download "{META_ARTIFACT_DIR}/*.json" .',
        (
            f"bin/ci_docker_publish.sh merge "
            f"--expected-platforms {len(ARCH_MATRIX)} "
            f"{shlex.quote(META_ARTIFACT_DIR)}"
        ),
    ]

    return {
        "label": ":docker: Merge multi-arch ci-image manifest",
        "key": "merge",
        "depends_on": deps,
        "timeout_in_minutes": 15,
        "env": {
            "BUILDKITE_SKIP_CHECKOUT": "true",
            **_azure_env(),
        },
        "agents": {
            "queue": QUEUE,
            "resource_class": "x86-2x4gi",
        },
        "image": image,
        "secrets": {WARDEN_SECRET: WARDEN_SECRET},
        "retry": RETRY,
        "command": "\n".join(cmd_lines) + "\n",
    }


def dump_yaml(doc: dict[str, Any]) -> str:
    import yaml

    class _LiteralDumper(yaml.SafeDumper):
        pass

    def _repr_str(dumper: yaml.SafeDumper, data: str) -> yaml.ScalarNode:
        if "\n" in data:
            return dumper.represent_scalar(
                "tag:yaml.org,2002:str", data, style="|"
            )
        return dumper.represent_scalar("tag:yaml.org,2002:str", data)

    _LiteralDumper.add_representer(str, _repr_str)
    return yaml.dump(
        doc,
        Dumper=_LiteralDumper,
        sort_keys=False,
        width=4096,
        default_flow_style=False,
    )


def generate_pipeline(
    repo_root: Path = REPO_ROOT,
    base: str | None = None,
    force: bool = False,
) -> dict[str, Any]:
    if not should_publish(repo_root, base=base, force=force):
        return {"steps": []}
    image = load_ci_image(repo_root)
    steps = [build_arch_step(spec, image) for spec in ARCH_MATRIX]
    steps.append(build_merge_step(image))
    return {"steps": steps}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--base",
        default=None,
        help="Git ref to diff HEAD against (default: HEAD~1)",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Emit build and merge steps even if no Docker inputs changed",
    )
    args = parser.parse_args()

    doc = generate_pipeline(REPO_ROOT, base=args.base, force=args.force)
    sys.stdout.write(dump_yaml(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
