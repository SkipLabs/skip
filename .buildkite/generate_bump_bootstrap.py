#!/usr/bin/env python3
"""Generate the dynamic Buildkite bump-bootstrap pipeline for mistralai/skip.

DAG:
  preflight (static in .buildkite/bump-bootstrap.yml)
    -> promote-skc || promote-aux
    -> build-stage0
    -> verify-fixpoint || verify-tests || verify-skfmt
    -> publish (omitted when DRY_RUN=true / --dry-run)

Warden policy (vortex#118847) pins write grants on `skip` (`main`) to
`build_branch: "main"` AND `step_key: ["preflight", "publish"]`; every other
step requests only `contents:read`.

Usage:
  .buildkite/generate_bump_bootstrap.py [--stage all|promote|verify] [--dry-run]
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shlex
import sys
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent

QUEUE = "ci-swedencentral-canary"
WARDEN_REPO = "mistralai/skip"
WARDEN_BOOTSTRAP_REPO = "mistralai/skiplang-bootstrap"
WARDEN_URL = "https://warden.globalaegis.net"
WARDEN_SECRET = "X_PRIVATE_ACCESS_STAGING"

RESOURCE_SMALL = "x86-2x4gi"
RESOURCE_XLARGE = "cpu-16x48gi"

IR_ARTIFACT_DIR = ".buildkite-artifacts/bootstrap-ir"
STAGE0_TAR = ".buildkite-artifacts/stage0-toolchain.tar.gz"

# Saturate all 16 vCPUs on `cpu-16x48gi` pods across make, skargo, and skc
# clang++/lld workers (default Makefile JOBS/SKARGO_JOBS/kCompileWorkers are
# conservatively capped for smaller machines).
XLARGE_ENV: dict[str, str] = {
    "SKIP_CAPACITY": "12G",
    "JOBS": "16",
    "SKARGO_JOBS": "16",
    "SKC_COMPILE_WORKERS": "16",
}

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


def is_dry_run(flag: bool = False) -> bool:
    if flag:
        return True
    return os.environ.get("DRY_RUN", "").strip().lower() in (
        "1",
        "true",
        "yes",
    )


def warden_checkout_lines() -> list[str]:
    """Checkout mistralai/skip with full blobless history for stable short SHAs."""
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
        '_whdr="Authorization: Basic $(printf \'x-access-token:%s\' "$(cat "$_wtok")" | base64 | tr -d \'\\n\')"',
        'rm -f "$_wtok"',
        '_sha=$(buildkite-agent meta-data get buildkite:git:commit --default "$BUILDKITE_COMMIT")',
        f"git init -q && git remote add origin {shlex.quote(url)}",
        f'git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags --filter=blob:none origin "$_sha"',
        f'git -c "http.{url}.extraHeader=$_whdr" checkout -qf FETCH_HEAD',
        "unset _wtok _whdr _sha",
    ]


def warden_bootstrap_submodule_lines(include_libbacktrace: bool) -> list[str]:
    """Initialise bootstrap (via Warden) and optionally libbacktrace (public)."""
    repo_name = WARDEN_BOOTSTRAP_REPO.split("/", 1)[-1]
    url = f"https://github.com/{WARDEN_BOOTSTRAP_REPO}.git"
    url_bare = f"https://github.com/{WARDEN_BOOTSTRAP_REPO}"
    paths = ["skiplang/compiler/bootstrap"]
    if include_libbacktrace:
        paths.append("skiplang/prelude/libbacktrace")
    joined = " ".join(paths)
    return [
        "_btok=$(mktemp /tmp/warden-tok.XXXXXX)",
        "/opt/ci-tools/bin/warden-cli github \\",
        f'  --private-access-token "${WARDEN_SECRET}" \\',
        f"  --url {WARDEN_URL} \\",
        f"  --repository {shlex.quote(repo_name)} --perm contents:read \\",
        '  --retries 6 --retry-delay-ms 3000 -o "$_btok"',
        '[ -s "$_btok" ] || { echo "Empty Warden token for skiplang-bootstrap" >&2; exit 1; }',
        '_bhdr="Authorization: Basic $(printf \'x-access-token:%s\' "$(cat "$_btok")" | base64 | tr -d \'\\n\')"',
        'rm -f "$_btok"',
        "GIT_CONFIG_COUNT=2 \\",
        f"  GIT_CONFIG_KEY_0=http.{url}.extraHeader \\",
        '  GIT_CONFIG_VALUE_0="$_bhdr" \\',
        f"  GIT_CONFIG_KEY_1=http.{url_bare}.extraHeader \\",
        '  GIT_CONFIG_VALUE_1="$_bhdr" \\',
        f"  git -c protocol.version=2 submodule update --init --depth 1 --jobs {len(paths)} {joined}",
        "unset _btok _bhdr",
    ]


def libbacktrace_submodule_lines() -> list[str]:
    return [
        "git -c protocol.version=2 submodule update --init --depth 1 "
        "skiplang/prelude/libbacktrace",
    ]


def _step(
    key: str,
    label: str,
    resource_class: str,
    image: str,
    timeout: int,
    commands: list[str],
    *,
    depends_on: list[str] | None = None,
    env: dict[str, str] | None = None,
    artifact_paths: list[str] | None = None,
) -> dict[str, Any]:
    step: dict[str, Any] = {"label": label, "key": key}
    if depends_on:
        step["depends_on"] = list(depends_on)
    step["timeout_in_minutes"] = timeout
    env_map = {k: str(v) for k, v in (env or {}).items()}
    env_map["BUILDKITE_SKIP_CHECKOUT"] = "true"
    step["env"] = env_map
    step["agents"] = {
        "queue": QUEUE,
        "resource_class": resource_class,
    }
    step["image"] = image
    if image.endswith((":latest", ":core")):
        step["plugins"] = [
            {
                "kubernetes": {
                    "podSpecPatch": {
                        "containers": [
                            {"name": "container-0", "imagePullPolicy": "Always"}
                        ]
                    }
                }
            }
        ]
    step["secrets"] = {WARDEN_SECRET: WARDEN_SECRET}
    step["retry"] = RETRY
    if artifact_paths:
        step["artifact_paths"] = artifact_paths
    step["command"] = "\n".join(["set -euo pipefail", *commands]) + "\n"
    return step


def build_promote_steps(image: str) -> list[dict[str, Any]]:
    promote_skc = _step(
        "promote-skc",
        ":hammer: promote-skc",
        RESOURCE_XLARGE,
        image,
        60,
        [
            *warden_checkout_lines(),
            *warden_bootstrap_submodule_lines(include_libbacktrace=True),
            "./bin/bump_bootstrap.sh --phase promote-skc",
            f"mkdir -p {shlex.quote(IR_ARTIFACT_DIR)}",
            "shopt -s nullglob",
            (
                "cp -p skiplang/compiler/bootstrap/skc_*.ll.gz "
                f"{shlex.quote(IR_ARTIFACT_DIR)}/"
            ),
        ],
        env={**XLARGE_ENV, "STAGE0_PREBUILT_PREFIX": "/usr"},
        artifact_paths=[f"{IR_ARTIFACT_DIR}/skc_*.ll.gz"],
    )

    promote_aux = _step(
        "promote-aux",
        ":wrench: promote-aux",
        RESOURCE_XLARGE,
        image,
        60,
        [
            *warden_checkout_lines(),
            *warden_bootstrap_submodule_lines(include_libbacktrace=True),
            "./bin/bump_bootstrap.sh --phase promote-aux",
            f"mkdir -p {shlex.quote(IR_ARTIFACT_DIR)}",
            "shopt -s nullglob",
            (
                "cp -p skiplang/compiler/bootstrap/skargo_*.ll.gz "
                "skiplang/compiler/bootstrap/skfmt_*.ll.gz "
                f"{shlex.quote(IR_ARTIFACT_DIR)}/"
            ),
        ],
        env={**XLARGE_ENV, "STAGE0_PREBUILT_PREFIX": "/usr"},
        artifact_paths=[
            f"{IR_ARTIFACT_DIR}/skargo_*.ll.gz",
            f"{IR_ARTIFACT_DIR}/skfmt_*.ll.gz",
        ],
    )

    build_stage0 = _step(
        "build-stage0",
        ":gear: build-stage0",
        RESOURCE_XLARGE,
        image,
        60,
        [
            *warden_checkout_lines(),
            f'buildkite-agent artifact download "{IR_ARTIFACT_DIR}/*.ll.gz" . &',
            "_dl_ir_pid=$!",
            *warden_bootstrap_submodule_lines(include_libbacktrace=True),
            'wait "$_dl_ir_pid"',
            "unset _dl_ir_pid",
            "bin/ci_bump_bootstrap.sh stage0",
        ],
        depends_on=["promote-skc", "promote-aux"],
        env=XLARGE_ENV,
    )

    return [promote_skc, promote_aux, build_stage0]


def build_verify_and_publish_steps(
    image: str, dry_run: bool = False
) -> list[dict[str, Any]]:
    parallel_setup_with_skc_ir = [
        f'buildkite-agent artifact download "{IR_ARTIFACT_DIR}/skc_*.ll.gz" . &',
        "_dl_ir_pid=$!",
        f'buildkite-agent artifact download "{STAGE0_TAR}" . &',
        "_dl_s0_pid=$!",
        *libbacktrace_submodule_lines(),
        'wait "$_dl_ir_pid" && wait "$_dl_s0_pid"',
        "unset _dl_ir_pid _dl_s0_pid",
        "mkdir -p skiplang/compiler/bootstrap",
        "shopt -s nullglob",
        f"cp -p {shlex.quote(IR_ARTIFACT_DIR)}/skc_*.ll.gz skiplang/compiler/bootstrap/",
        f"tar -xzf {shlex.quote(STAGE0_TAR)}",
        f"rm -f {shlex.quote(STAGE0_TAR)}",
    ]
    parallel_setup_stage0_only = [
        f'buildkite-agent artifact download "{STAGE0_TAR}" . &',
        "_dl_s0_pid=$!",
        *libbacktrace_submodule_lines(),
        'wait "$_dl_s0_pid"',
        "unset _dl_s0_pid",
        f"tar -xzf {shlex.quote(STAGE0_TAR)}",
        f"rm -f {shlex.quote(STAGE0_TAR)}",
    ]

    verify_fixpoint = _step(
        "verify-fixpoint",
        ":repeat: verify-fixpoint",
        RESOURCE_XLARGE,
        image,
        60,
        [
            *warden_checkout_lines(),
            *parallel_setup_with_skc_ir,
            "./bin/bump_bootstrap.sh --phase fixpoint",
        ],
        depends_on=["build-stage0"],
        env=XLARGE_ENV,
    )

    verify_tests = _step(
        "verify-tests",
        ":test_tube: verify-tests",
        RESOURCE_XLARGE,
        image,
        60,
        [
            *warden_checkout_lines(),
            *parallel_setup_stage0_only,
            "./bin/bump_bootstrap.sh --phase test",
        ],
        depends_on=["build-stage0"],
        env={**XLARGE_ENV, "SKARGO_BUILD_JOBS": "16"},
    )

    verify_skfmt = _step(
        "verify-skfmt",
        ":sparkles: verify-skfmt",
        RESOURCE_XLARGE,
        image,
        45,
        [
            *warden_checkout_lines(),
            *parallel_setup_with_skc_ir,
            "./bin/bump_bootstrap.sh --phase skfmt",
        ],
        depends_on=["build-stage0"],
        env=XLARGE_ENV,
    )

    steps = [verify_fixpoint, verify_tests, verify_skfmt]

    if not dry_run:
        # Step key MUST stay literally `publish` to match Warden write policy
        # in vortex#118847 (`step_key: ["preflight", "publish"]`).
        publish = _step(
            "publish",
            ":rocket: publish",
            RESOURCE_SMALL,
            image,
            15,
            [
                *warden_checkout_lines(),
                *warden_bootstrap_submodule_lines(include_libbacktrace=False),
                f'buildkite-agent artifact download "{IR_ARTIFACT_DIR}/*.ll.gz" .',
                "bin/ci_bump_bootstrap.sh publish",
            ],
            depends_on=[
                "build-stage0",
                "verify-fixpoint",
                "verify-tests",
                "verify-skfmt",
            ],
        )
        steps.append(publish)

    return steps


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
    stage: str = "all",
    dry_run: bool = False,
) -> dict[str, Any]:
    image = load_ci_image(repo_root)
    dry = is_dry_run(dry_run)
    if stage == "promote":
        steps = build_promote_steps(image)
    elif stage == "verify":
        steps = build_verify_and_publish_steps(image, dry_run=dry)
    elif stage == "all":
        steps = [
            *build_promote_steps(image),
            *build_verify_and_publish_steps(image, dry_run=dry),
        ]
    else:
        raise ValueError(f"Unknown stage: {stage}")
    return {"steps": steps}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--stage",
        choices=("all", "promote", "verify"),
        default="all",
        help="Pipeline stage to emit (default: all)",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Omit the publish step (build and verify only)",
    )
    args = parser.parse_args()

    doc = generate_pipeline(REPO_ROOT, stage=args.stage, dry_run=args.dry_run)
    sys.stdout.write(dump_yaml(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
