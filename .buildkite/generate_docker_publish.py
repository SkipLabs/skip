#!/usr/bin/env python3
"""Generate the Buildkite multi-arch CI image publish pipeline for mistralai/skip.

Publishes the `ci-image` bake target as `:latest` / `:<YYYYMMDD>-<sha>` and the
slim `skip` bake target as `:core` / `:core-<YYYYMMDD>-<sha>` on the same ACR
repository (`mistralaishared.azurecr.io/skip/ci`) when any Docker image input
changed since the previous commit, or when forced via
`SKIP_DOCKER_PUBLISH_FORCE=1` or a manual Buildkite rebuild.

Usage:
  .buildkite/generate_docker_publish.py [--base <ref>] [--force] [--retag-latest <tag-or-digest>] [--retag-target <tag>]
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
# Bake targets published into CI_IMAGE_REPO as `(bake_target, mutable_tag)`
# pairs in a single `docker buildx bake` invocation per architecture. `skip`
# (`skip-base` + `skiplang-toolchain`) is a strict subset of `ci-image`'s
# build graph, so building both together shares the entire base/toolchain build.
PUBLISH_TARGETS: tuple[tuple[str, str], ...] = (
    ("ci-image", "latest"),
    ("skip", "core"),
)

AZURE_TENANT_ID = "4fbc1168-2984-4d17-af19-ac5138c2378e"
AZURE_CLIENT_ID = "be2c25be-5474-40bd-8bd1-38c9388ab8f1"

# Multi-arch (amd64 + arm64) rootless buildkitd sidecar mirrored in mistralaibase.
# `buildx bake --set *.output=type=image,push-by-digest=true` is unsupported by
# the legacy `docker` driver and requires a BuildKit (`remote` or
# `docker-container`) builder.
BUILDKITD_IMAGE = (
    "mistralaibase.azurecr.io/moby/buildkit:v0.33.1-rootless"
    "@sha256:f8a833b2de9d68e27f0815e4a737abdfaf8a2e4c615650557df11025101557b4"
)

META_ARTIFACT_DIR = ".buildkite-artifacts/docker-meta"

ARCH_MATRIX: list[dict[str, str]] = [
    {
        "arch": "amd64",
        "platform": "linux/amd64",
        "resource_class": "cpu-8x32gi",
        "buildkitd_cpu_limit": "7",
        "buildkitd_memory_limit": "24Gi",
    },
    {
        "arch": "arm64",
        "platform": "linux/arm64",
        "resource_class": "arm-8x16gi",
        "buildkitd_cpu_limit": "7",
        "buildkitd_memory_limit": "12Gi",
    },
]

# Paths whose changes affect `ci-image` (and its strict subset `skip`),
# matching the legacy `.github/workflows/docker-publish.yml` paths filter for
# `ci-image` plus Buildkite publish plumbing. `skiplang/compiler/bootstrap` is
# a submodule gitlink (mode 160000), so match the path itself.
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
    """Read the pinned CI image from .buildkite/pipeline.yml."""
    if env_img := os.environ.get("CI_IMAGE", "").strip():
        return env_img
    pipeline_yml = repo_root / ".buildkite/pipeline.yml"
    for line in pipeline_yml.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^\s*(?:-\s+)?image:\s*(\S+)", line)
        if m:
            return m.group(1).strip("'\"")
    raise RuntimeError(f"No `image:` entry found in {pipeline_yml}")


def buildkitd_sidecar(
    cpu_limit: str, memory_limit: str
) -> list[dict[str, Any]]:
    """Return the rootless multi-arch buildkitd sidecar container spec."""
    return [
        {
            "name": "buildkitd",
            "image": BUILDKITD_IMAGE,
            "args": [
                "--addr",
                "tcp://0.0.0.0:1234",
                "--oci-worker-no-process-sandbox",
                "--config",
                "/etc/buildkit/buildkitd.toml",
            ],
            "securityContext": {
                "runAsUser": 1000,
                "runAsGroup": 1000,
                "seccompProfile": {"type": "Unconfined"},
                "appArmorProfile": {"type": "Unconfined"},
            },
            "resources": {
                "requests": {"cpu": "500m", "memory": "1Gi"},
                "limits": {"cpu": cpu_limit, "memory": memory_limit},
            },
            "startupProbe": {
                "exec": {
                    "command": [
                        "buildctl",
                        "--addr",
                        "tcp://localhost:1234",
                        "debug",
                        "workers",
                    ]
                },
                "periodSeconds": 2,
                "failureThreshold": 60,
            },
            "volumeMounts": [
                {
                    "name": "buildkitd-config",
                    "mountPath": "/etc/buildkit",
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
        "  git submodule update --init --depth=1 skiplang/compiler/bootstrap skiplang/prelude/libbacktrace",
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
            "--no-renames",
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
        "AZURE_CLIENT_ID": os.environ.get(
            "AZURE_CLIENT_ID", AZURE_CLIENT_ID
        ).strip()
        or AZURE_CLIENT_ID,
    }


def _kubernetes_plugins(
    image: str,
    sidecars: list[dict[str, Any]] | None = None,
) -> list[dict[str, Any]]:
    k8s: dict[str, Any] = {}
    if image.endswith((":latest", ":core")):
        k8s["podSpecPatch"] = {
            "containers": [{"name": "container-0", "imagePullPolicy": "Always"}]
        }
    if sidecars:
        k8s["sidecars"] = sidecars
    return [{"kubernetes": k8s}] if k8s else []


def build_arch_step(spec: dict[str, str], image: str) -> dict[str, Any]:
    arch = spec["arch"]
    platform = spec["platform"]
    meta_out = f"{META_ARTIFACT_DIR}/{arch}.json"
    target_flags = " ".join(
        f"--target {shlex.quote(f'{target}:{tag}')}"
        for target, tag in PUBLISH_TARGETS
    )

    cmd_lines = [
        "set -euo pipefail",
        "DOCKER_CONFIG=$(mktemp -d)",
        "export DOCKER_CONFIG",
        "trap 'rm -rf \"$DOCKER_CONFIG\"' EXIT",
        *warden_checkout_lines(),
        *warden_submodule_lines(),
        f"bin/ci_acr_login.sh --registry {shlex.quote(ACR_REGISTRY)}",
        'docker buildx create --name ci-buildkit --driver remote "$BUILDKIT_HOST" --use',
        (
            "bin/ci_docker_publish.sh build-arch "
            f"{target_flags} "
            f"--image {shlex.quote(CI_IMAGE_REPO)} "
            f"{shlex.quote(arch)} {shlex.quote(platform)} "
            f"{shlex.quote(meta_out)}"
        ),
    ]

    return {
        "label": f":docker: Build & push ci-image + skip ({arch})",
        "key": f"build-{arch}",
        "timeout_in_minutes": 60,
        "env": {
            "BUILDKITE_SKIP_CHECKOUT": "true",
            "BUILDKIT_HOST": "tcp://localhost:1234",
            **_azure_env(),
        },
        "agents": {
            "queue": QUEUE,
            "resource_class": spec["resource_class"],
        },
        "image": image,
        "secrets": {WARDEN_SECRET: WARDEN_SECRET},
        "plugins": _kubernetes_plugins(
            image,
            buildkitd_sidecar(
                spec["buildkitd_cpu_limit"],
                spec["buildkitd_memory_limit"],
            ),
        ),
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

    step: dict[str, Any] = {
        "label": ":docker: Merge multi-arch ci-image + skip manifests",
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
    plugins = _kubernetes_plugins(image)
    if plugins:
        step["plugins"] = plugins
    return step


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


_RETAG_DIGEST_RE = re.compile(r"^sha256:[0-9a-f]{64}$")
_RETAG_TAG_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$")


def _validate_retag_target(target_tag: str) -> str:
    tag = target_tag.strip()
    if _RETAG_TAG_RE.fullmatch(tag):
        return tag
    raise ValueError(
        f"RETAG_TARGET_TAG must be a valid OCI tag (got {target_tag!r})"
    )


def _validate_retag_source(source: str, target_tag: str = "latest") -> str:
    src = source.strip()
    if _RETAG_DIGEST_RE.fullmatch(src):
        return src
    if src != target_tag and _RETAG_TAG_RE.fullmatch(src):
        return src
    raise ValueError(
        f"RETAG_LATEST_SOURCE must be a non-{target_tag!r} tag or sha256 digest (got {source!r})"
    )


def build_retag_latest_step(
    image: str, source: str, target_tag: str = "latest"
) -> dict[str, Any]:
    validated_target = _validate_retag_target(target_tag)
    validated = _validate_retag_source(source, target_tag=validated_target)
    tag_arg = (
        f"--tag {shlex.quote(validated_target)} "
        if validated_target != "latest"
        else ""
    )
    cmd_lines = [
        "set -euo pipefail",
        "DOCKER_CONFIG=$(mktemp -d)",
        "export DOCKER_CONFIG",
        "trap 'rm -rf \"$DOCKER_CONFIG\"' EXIT",
        *warden_checkout_lines(),
        f"bin/ci_acr_login.sh --registry {shlex.quote(ACR_REGISTRY)}",
        (
            "bin/ci_docker_publish.sh retag-latest "
            f"--expected-platforms {len(ARCH_MATRIX)} "
            f"{tag_arg}"
            f"{shlex.quote(CI_IMAGE_REPO)} "
            f"{shlex.quote(validated)}"
        ),
    ]
    step: dict[str, Any] = {
        "label": f":rewind: Retag ci :{validated_target} -> {validated}",
        "key": "retag-latest",
        "timeout_in_minutes": 10,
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
    plugins = _kubernetes_plugins(image)
    if plugins:
        step["plugins"] = plugins
    return step


def generate_pipeline(
    repo_root: Path = REPO_ROOT,
    base: str | None = None,
    force: bool = False,
    retag_latest: str | None = None,
    retag_target: str | None = None,
) -> dict[str, Any]:
    retag_src = (
        retag_latest
        if retag_latest is not None
        else os.environ.get("RETAG_LATEST_SOURCE", "").strip()
    )
    if retag_src:
        target_tag = (
            retag_target
            if retag_target is not None
            else (os.environ.get("RETAG_TARGET_TAG", "").strip() or "latest")
        )
        image = load_ci_image(repo_root)
        return {
            "steps": [
                build_retag_latest_step(image, retag_src, target_tag=target_tag)
            ]
        }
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
    parser.add_argument(
        "--retag-latest",
        default=None,
        help="Retag a mutable tag (default :latest) to an existing tag or sha256 digest without rebuilding",
    )
    parser.add_argument(
        "--retag-target",
        default=None,
        help="Mutable target tag to retag with --retag-latest (default: RETAG_TARGET_TAG or latest)",
    )
    args = parser.parse_args()

    doc = generate_pipeline(
        REPO_ROOT,
        base=args.base,
        force=args.force,
        retag_latest=args.retag_latest,
        retag_target=args.retag_target,
    )
    sys.stdout.write(dump_yaml(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
