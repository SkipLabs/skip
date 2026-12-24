#!/usr/bin/env python3
"""Generate the dynamic Buildkite pipeline for mistralai/skip.

Usage:
  .buildkite/generate_pipeline.py [--base <ref>]
  .buildkite/generate_pipeline.py --list-images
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

# Azure Blob cross-build cache (Entra OIDC, no static keys).
BK_AZURE_TENANT_ID = "4fbc1168-2984-4d17-af19-ac5138c2378e"
BK_AZURE_CLIENT_ID = "ea37606f-6d41-4f6f-8f41-adf4668aaec0"
BK_CACHE_CONTAINER_URL = (
    "https://mistralaibkcacheswe.blob.core.windows.net/skip"
)
CACHE_ENV = {
    "BK_AZURE_TENANT_ID": BK_AZURE_TENANT_ID,
    "BK_AZURE_CLIENT_ID": BK_AZURE_CLIENT_ID,
    "BK_CACHE_CONTAINER_URL": BK_CACHE_CONTAINER_URL,
}

# Logical resource tiers on ci-swedencentral-canary.
RESOURCE_CLASSES = {
    "small": "x86-2x4gi",
    "medium": "x86-4x8gi",
    "large": "cpu-8x32gi",
    "xlarge": "cpu-16x48gi",
}

POSTGRES_IMAGE = "mistralaibase.azurecr.io/postgres:17"
KAFKA_IMAGE = "mistralaibase.azurecr.io/dockerhub/apache/kafka:4.1.1"
DOCKERD_IMAGE = (
    "mistralaibase.azurecr.io/library/docker:29.10.1-dind"
    "@sha256:788c403e819858c41171119a6fa32ac79431d3ea5b50596a9712a5a7db5a1679"
)
RUST_IMAGE = "mistralaibase.azurecr.io/rust:1.99"
CURL_IMAGE = "curlimages/curl:8.11.1"

WORKSPACE_ARCHIVE = ".buildkite-artifacts/compiler-workspace.tar.gz"
COMPILER_AUX_WORKSPACE_ARCHIVE = (
    ".buildkite-artifacts/compiler-aux-workspace.tar.gz"
)
STAGE0_WORKSPACE_ARCHIVE = ".buildkite-artifacts/stage0-workspace.tar.gz"
TREE_SITTER_CRATE_ARCHIVE = ".buildkite-artifacts/tree-sitter-skip-crate.tar.gz"
# Use parallel pigz when available in the CI image, falling back to gzip -1 so
# archives remain standard .tar.gz readable by every image (e.g. rust:1.99).
GZIP_FAST_PIPE = "(command -v pigz >/dev/null 2>&1 && pigz -1 || gzip -1)"
WORKSPACE_PATHS = [
    "skiplang/compiler/stage1/bin/skc",
    "skiplang/compiler/stage1/lib",
    "skiplang/compiler/stage1/target/host/release/deps/*.sklib",
    "skiplang/compiler/stage0/bin",
    "skiplang/compiler/stage0/lib/*.a",
    "skiplang/compiler/stage0/lib/*.sklib",
    "skiplang/prelude/build/libbacktrace.a",
]
COMPILER_AUX_WORKSPACE_PATHS = [
    "skiplang/compiler/stage1/bin/skfmt",
    "skiplang/compiler/stage1/bin/skargo",
]
STAGE0_WORKSPACE_PATHS = [
    "skiplang/compiler/stage0/bin",
    "skiplang/compiler/stage0/lib/*.a",
    "skiplang/compiler/stage0/lib/*.sklib",
    "skiplang/prelude/build/libbacktrace.a",
]
CANDIDATE_INSTALL_CMD = (
    "bin/ci_install_candidate_toolchain.sh skiplang/compiler/stage0"
)
JUNIT_DIR = "test-results"

RETRY = {
    "automatic": [
        {"exit_status": -1, "limit": 2},
        {"exit_status": 255, "limit": 1},
    ]
}

POSTGRES_ENV = {
    "PGHOST": "localhost",
    "PGDATABASE": "postgres",
    "PGPORT": "5432",
    "PGUSER": "postgres",
    "PGPASSWORD": "secret",
}

SIDECAR_SETS: dict[str, tuple[list[dict[str, Any]], dict[str, str]]] = {
    "postgres-kafka": (
        [
            {
                "name": "postgres",
                "image": POSTGRES_IMAGE,
                "env": [
                    {"name": k, "value": v}
                    for k, v in {
                        **POSTGRES_ENV,
                        "POSTGRES_PASSWORD": "secret",
                    }.items()
                ],
            },
            {
                "name": "kafka",
                "image": KAFKA_IMAGE,
                "command": [
                    "sh",
                    "-c",
                    (
                        "((sleep 15 && /opt/kafka/bin/kafka-topics.sh "
                        "--bootstrap-server 127.0.0.1:9092 --create --topic "
                        "skip-test-topic)&) && /etc/kafka/docker/run"
                    ),
                ],
                "env": [
                    {"name": k, "value": v}
                    for k, v in {
                        "KAFKA_PROCESS_ROLES": "controller,broker",
                        "KAFKA_NODE_ID": "0",
                        "KAFKA_LISTENER_SECURITY_PROTOCOL_MAP": (
                            "PLAINTEXT:PLAINTEXT,CONTROLLER:PLAINTEXT"
                        ),
                        "KAFKA_LISTENERS": (
                            "PLAINTEXT://:9092,CONTROLLER://:9093"
                        ),
                        "KAFKA_CONTROLLER_QUORUM_VOTERS": "0@localhost:9093",
                        "KAFKA_CONTROLLER_LISTENER_NAMES": "CONTROLLER",
                        "KAFKA_OFFSETS_TOPIC_REPLICATION_FACTOR": "1",
                        "KAFKA_TRANSACTION_STATE_LOG_REPLICATION_FACTOR": "1",
                        "KAFKA_TRANSACTION_STATE_LOG_MIN_ISR": "1",
                    }.items()
                ],
            },
        ],
        POSTGRES_ENV,
    ),
    "dockerd": (
        [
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
                        "valueFrom": {
                            "fieldRef": {"fieldPath": "metadata.name"}
                        },
                    }
                ],
                "securityContext": {"privileged": True},
                "resources": {
                    "requests": {"cpu": "500m", "memory": "1Gi"},
                    "limits": {"cpu": "7", "memory": "24Gi"},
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
        ],
        {"DOCKER_HOST": "tcp://127.0.0.1:2375"},
    ),
}

JOBS: dict[str, dict[str, Any]] = {
    "fast-checks": {
        "label": ":lint-roller: fast-checks",
        "size": "medium",
        "submodules": False,
        "env": {"SKIP_CAPACITY": "3G"},
        "timeout": 15,
        "commands": ["bin/ci_fast_checks.sh"],
    },
    "check-ts": {
        "label": ":typescript: check-ts",
        "size": "large",
        "submodules": False,
        "caches": ["npm"],
        "timeout": 30,
        "commands": ["bin/ci_check_ts_matrix.sh"],
    },
    "stage0": {
        "label": ":bricks: stage0 (candidate toolchain)",
        "size": "xlarge",
        "submodules": "bootstrap",
        "env": {"SKIP_CAPACITY": "12G"},
        "caches": ["stage0"],
        "timeout": 30,
        "produces_stage0_workspace": True,
        "commands": ["bin/ci_stage0_build.sh"],
    },
    "compiler": {
        "label": ":hammer: compiler (stage1 skc)",
        "resource_class": "cpu-4x16gi",
        "submodules": "bootstrap",
        "env": {
            "SKIP_CAPACITY": "12G",
            "SKC_COMPILE_WORKERS": "16",
        },
        "caches": ["stage0", "stage1-deps", "stage1-bin"],
        "timeout": 90,
        "produces_workspace": True,
        "artifact_paths": ["skiplang/compiler/runs/**/*"],
        "log_files": [
            "skiplang/compiler/runs/ci-compiler-build/command.log",
        ],
        "commands": ["bin/ci_compiler_build.sh"],
    },
    "compiler-aux": {
        "label": ":wrench: compiler-aux (skfmt + skargo + runtime tests)",
        "size": "large",
        "submodules": "bootstrap",
        "env": {
            "SKIP_CAPACITY": "12G",
            "SKC_COMPILE_WORKERS": "8",
        },
        "caches": ["stage0", "stage1-deps-ro", "stage1-aux"],
        "timeout": 90,
        "produces_aux_workspace": True,
        "artifact_paths": ["skiplang/compiler/runs/**/*"],
        "log_files": [
            "skiplang/compiler/runs/ci-compiler-aux/command.log",
            "/tmp/runtime-regressions.log",
        ],
        "commands": ["bin/ci_compiler_aux.sh"],
    },
    "compiler-tests": {
        "label": ":test_tube: compiler-tests",
        "size": "xlarge",
        "submodules": "libbacktrace",
        "env": {
            "SKIP_CAPACITY": "12G",
            "SKC_COMPILE_WORKERS": "16",
        },
        "depends_on": ["compiler", "compiler-aux"],
        "consumes_workspace": True,
        "consumes_aux_workspace": True,
        "caches": ["compiler-tests-bin"],
        "timeout": 60,
        "artifact_paths": ["skiplang/compiler/runs/**/*"],
        "log_files": ["skiplang/compiler/runs/ci-compiler-tests/command.log"],
        "test_results": True,
        "commands": [f"bin/ci_compiler_tests.sh --junit-dir {JUNIT_DIR}"],
    },
    "backend-regressions": {
        "label": ":microscope: backend-regressions (%n/%t)",
        "size": "xlarge",
        "submodules": "libbacktrace",
        "shards": 2,
        "env": {"SKIP_CAPACITY": "12G"},
        "depends_on": ["compiler"],
        "consumes_workspace": True,
        "timeout": 45,
        "abs_artifacts": [
            (
                "/tmp/skc-backend-checks/runs",
                ".buildkite-artifacts/backend-regressions",
            )
        ],
        "log_files": ["/tmp/skc-backend-checks/runs/regressions-*/command.log"],
        "commands": ["bin/ci_backend_regressions.sh"],
    },
    "skdb": {
        "label": ":database: skdb",
        "size": "xlarge",
        # Uses `sqlite3` (sql/test_{date,diff,sql}.sh), baked into `:latest`.
        "full_image": True,
        "submodules": "libbacktrace",
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKARGO_ONE_SHOT": "1",
            "SKARGO_JOBS": "16",
            "SKC_COMPILE_WORKERS": "16",
            "SKDB_DIFF_JOBS": "16",
        },
        "candidate_toolchain": True,
        "caches": ["skdb-bin"],
        "timeout": 30,
        "log_files": ["/tmp/native-test.out"],
        "commands": ["make test-native"],
    },
    "skdb-wasm": {
        "label": ":globe_with_meridians: skdb-wasm",
        "resource_class": "cpu-8x16gi",
        # Uses JDK 21, Gradle, Playwright browsers, and sqlite3 (`:latest`).
        "full_image": True,
        "submodules": "libbacktrace",
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKIP_NATIVE_BUILDS_IF_PRESENT": "1",
            "SKARGO_ONE_SHOT": "1",
            "SKARGO_JOBS": "8",
            "SKC_COMPILE_WORKERS": "8",
            "PLAYWRIGHT_WORKERS": "8",
        },
        "candidate_toolchain": True,
        "caches": [
            "skdb-bin",
            "skdb-wasm-bin",
            "skdb-server",
            "npm",
            "playwright",
        ],
        "timeout": 30,
        "test_results": True,
        "junit_env": {"PLAYWRIGHT_JUNIT_OUTPUT_NAME": "skdb-wasm.xml"},
        "commands": ["make test-wasm"],
    },
    "skipruntime": {
        "label": ":zap: skipruntime",
        "size": "large",
        "submodules": "libbacktrace",
        "sidecars": "postgres-kafka",
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKIP_NATIVE_BUILDS_IF_PRESENT": "1",
            "SKARGO_ONE_SHOT": "1",
            "SKARGO_JOBS": "8",
            "SKC_COMPILE_WORKERS": "4",
        },
        "candidate_toolchain": True,
        "caches": ["npm", "native"],
        "timeout": 30,
        "test_results": True,
        "junit_env": {"MOCHA_FILE": "skipruntime.xml"},
        "commands": ["make test-skipruntime-ts"],
    },
    "native-addon-unreleased": {
        "label": ":package: native-addon-unreleased",
        "resource_class": "x86-0.5x512mi",
        "submodules": "bootstrap",
        "sidecars": "dockerd",
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKIP_NATIVE_BUILDS_IF_PRESENT": "1",
            "SKARGO_ONE_SHOT": "1",
            "SKARGO_JOBS": "8",
        },
        "caches": ["npm", "docker-so"],
        "timeout": 30,
        "commands": [
            "(cd skipruntime-ts/tests/native_addon_unreleased && ./run.sh)",
        ],
    },
    "skipruntime-bun": {
        "label": ":dumpling: skipruntime-bun",
        "size": "large",
        # Uses pinned `bun` (`:latest`).
        "full_image": True,
        "submodules": "libbacktrace",
        "sidecars": "postgres-kafka",
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKIP_NATIVE_BUILDS_IF_PRESENT": "1",
            "SKARGO_ONE_SHOT": "1",
            "SKARGO_JOBS": "8",
            "SKC_COMPILE_WORKERS": "4",
        },
        "candidate_toolchain": True,
        "caches": ["npm", "native"],
        "timeout": 30,
        "commands": [
            '[ "$(bun --version 2>/dev/null || true)" = "1.3.14" ] || npm install -g bun@1.3.14',
            "make test-skipruntime-ts-bun",
        ],
    },
    "check-examples": {
        "label": ":whale: check-examples (%n/%t)",
        "size": "large",
        "submodules": False,
        "sidecars": "dockerd",
        "shards": 2,
        "env": {"CURL_IMAGE": CURL_IMAGE},
        "timeout": 30,
        "commands": ["bin/ci_check_examples.sh"],
    },
    "tree-sitter-skip": {
        "label": ":evergreen_tree: tree-sitter-skip",
        "size": "medium",
        "submodules": False,
        "timeout": 20,
        "artifact_paths": [TREE_SITTER_CRATE_ARCHIVE],
        "commands": [
            "bin/ci_tree_sitter.sh",
            f"mkdir -p {shlex.quote(str(Path(TREE_SITTER_CRATE_ARCHIVE).parent))}",
            (
                "tar -cf - "
                "--exclude=skiplang/tree-sitter-skip/node_modules "
                "--exclude=skiplang/tree-sitter-skip/target "
                "skiplang/tree-sitter-skip bin/ci_tree_sitter.sh "
                f"| {GZIP_FAST_PIPE} > {shlex.quote(TREE_SITTER_CRATE_ARCHIVE)}"
            ),
        ],
    },
    "tree-sitter-skip-rust": {
        "label": ":crab: tree-sitter-skip (Rust crate)",
        "size": "medium",
        "image": RUST_IMAGE,
        "skip_warden_checkout": True,
        "depends_on": ["tree-sitter-skip"],
        "timeout": 20,
        "commands": [
            '_ts_work=$(mktemp -d /tmp/tree-sitter-rust.XXXXXX) && cd "$_ts_work"',
            f'buildkite-agent artifact download "{TREE_SITTER_CRATE_ARCHIVE}" .',
            f"tar --no-same-owner -xzf {shlex.quote(TREE_SITTER_CRATE_ARCHIVE)}",
            "bin/ci_tree_sitter.sh --rust-only",
        ],
    },
    "check-ci-images": {
        "label": ":mag: check-ci-images",
        "size": "small",
        "submodules": False,
        "timeout": 10,
        "commands": ["./bin/check_ci_images.sh"],
    },
}

PACKAGE_MODES: dict[str, dict[str, Any]] = {
    "build": {
        "size": "small",
        "env": {
            "SKIP_CAPACITY": "2G",
            "SKARGO_JOBS": "2",
            "SKC_COMPILE_WORKERS": "2",
        },
    },
    "tests": {
        "size": "medium",
        "env": {
            "SKIP_CAPACITY": "3G",
            "SKC_COMPILE_WORKERS": "4",
        },
    },
}

PKG_TEST_OVERRIDES: dict[str, dict[str, Any]] = {
    "skiplang/skargo": {
        "size": "xlarge",
        "env": {"SKIP_CAPACITY": "12G", "SKC_COMPILE_WORKERS": "16"},
        "test_jobs": 16,
        "candidate_compiler": True,
        "timeout": 30,
    },
}

DEV_PKG_DEPS_WRITERS = frozenset({"skiplang/sktest", "skiplang/prelude"})


def load_ci_image(repo_root: Path = REPO_ROOT) -> str:
    """Read the default CI image (`:core`) from .buildkite/pipeline.yml."""
    if env_img := os.environ.get("CI_IMAGE", "").strip():
        return env_img
    pipeline_yml = repo_root / ".buildkite/pipeline.yml"
    for line in pipeline_yml.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^\s*(?:-\s+)?image:\s*(\S+)", line)
        if m:
            return m.group(1).strip("'\"")
    raise RuntimeError(f"No `image:` entry found in {pipeline_yml}")


def ci_full_image(image: str) -> str:
    """Resolve the full `:latest` CI image (Java/Gradle/Playwright/Bun/sqlite3)
    corresponding to a slim `:core` image.
    """
    if env_full := os.environ.get("CI_FULL_IMAGE", "").strip():
        return env_full
    if image.endswith(":core"):
        return f"{image[:-len(':core')]}:latest"
    return image


def list_skiplabs_images(repo_root: Path = REPO_ROOT) -> list[str]:
    """Return sorted unique Skip CI images pulled by Buildkite.

    Recognizes both internal ACR (`mistralaishared.azurecr.io/skip/<name>`)
    and legacy Docker Hub (`skiplabs/<name>`) image references.
    """
    pat = re.compile(
        r"(?<![A-Za-z0-9._-])(?:mistralaishared\.azurecr\.io/skip|skiplabs)/([a-z0-9._-]+)(?:[:@][^ \t\"'#,}\]]*)?"
    )
    images: set[str] = set()
    base_img = load_ci_image(repo_root)
    for img in (
        base_img,
        ci_full_image(base_img),
        POSTGRES_IMAGE,
        KAFKA_IMAGE,
        DOCKERD_IMAGE,
        RUST_IMAGE,
        CURL_IMAGE,
    ):
        for m in pat.finditer(img):
            images.add(m.group(1))
    pipeline_yml = repo_root / ".buildkite/pipeline.yml"
    if pipeline_yml.is_file():
        for line in pipeline_yml.read_text(encoding="utf-8").splitlines():
            code = line.split("#", 1)[0]
            for m in pat.finditer(code):
                images.add(m.group(1))
    return sorted(images)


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
        f'if ! git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags --depth=1 origin "$_sha"; then',
        f'  git -c "http.{url}.extraHeader=$_whdr" fetch -q --no-tags --depth=1 origin "refs/pull/$BUILDKITE_PULL_REQUEST/head"',
        "fi",
        "git checkout -qf FETCH_HEAD",
        "unset _wtok _whdr _sha",
    ]


LIBBACKTRACE_MIRROR = "/opt/git-mirrors/libbacktrace.git"
LIBBACKTRACE_SUBMODULE_CMD = (
    "git submodule update --init --depth=1 "
    f"$([ -d {LIBBACKTRACE_MIRROR} ] && echo --reference {LIBBACKTRACE_MIRROR}) "
    "skiplang/prelude/libbacktrace"
)


def libbacktrace_submodule_lines() -> list[str]:
    return [LIBBACKTRACE_SUBMODULE_CMD]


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
        "  git submodule update --init --depth=1 --jobs 2 skiplang/compiler/bootstrap skiplang/prelude/libbacktrace",
        "unset _btok _bhdr",
    ]


def submodule_lines(mode: str | bool | None) -> list[str]:
    if not mode:
        return []
    if mode == "libbacktrace":
        return libbacktrace_submodule_lines()
    if mode in ("bootstrap", True):
        return warden_submodule_lines()
    raise ValueError(f"Unknown submodule mode: {mode!r}")


def parallel_workspace_fetch_lines(
    submodules_mode: str | bool | None, archives: list[str]
) -> list[str]:
    """Fetch libbacktrace submodule and Buildkite workspace archive(s) concurrently."""
    if not archives:
        return submodule_lines(submodules_mode)
    if submodules_mode != "libbacktrace" and len(archives) == 1:
        archive = archives[0]
        return [
            *submodule_lines(submodules_mode),
            f'buildkite-agent artifact download "{archive}" .',
            f"tar -xzf {shlex.quote(archive)}",
        ]
    lines: list[str] = []
    pids: list[str] = []
    if submodules_mode == "libbacktrace":
        lines.append(f"{LIBBACKTRACE_SUBMODULE_CMD} &")
        lines.append("_p_sub=$!")
        pids.append("$_p_sub")
    else:
        lines.extend(submodule_lines(submodules_mode))
    for i, archive in enumerate(archives):
        lines.append(f'buildkite-agent artifact download "{archive}" . &')
        lines.append(f"_p_dl_{i}=$!")
        pids.append(f"$_p_dl_{i}")
    for pid in pids:
        lines.append(f'wait "{pid}"')
    for archive in archives:
        lines.append(f"tar -xzf {shlex.quote(archive)}")
    return lines


def _annotation_trap_lines(
    key: str,
    label: str,
    *,
    junit_dir: str | None = None,
    command_summary: str | None = None,
    log_files: list[str] | None = None,
    artifact_hints: list[str] | None = None,
    abs_artifacts: list[tuple[str, str]] | None = None,
) -> list[str]:
    clean_label = label.replace(" (%n/%t)", "").strip()
    annotate_parts = [
        "python3",
        "bin/ci_bk_annotate.py",
        "job",
        "--exit-code",
        '"$_rc"',
        "--job-key",
        shlex.quote(key),
        "--job-label",
        shlex.quote(clean_label),
    ]
    if junit_dir:
        annotate_parts.extend(["--junit-dir", shlex.quote(junit_dir)])
    if command_summary:
        annotate_parts.extend(["--command", shlex.quote(command_summary)])
    for log_file in log_files or []:
        annotate_parts.extend(["--log-file", shlex.quote(log_file)])
    for hint in artifact_hints or []:
        annotate_parts.extend(["--artifact-hint", shlex.quote(hint)])

    lines = [
        '_bk_repo_root="$PWD"',
        "_bk_on_exit() {",
        "  local _rc=$?",
        '  cd "$_bk_repo_root" 2>/dev/null || true',
    ]
    for src, dst in abs_artifacts or []:
        lines.append(
            f"  if [ -d {shlex.quote(src)} ]; then "
            f"mkdir -p {shlex.quote(dst)}; "
            f'cp -a "{src}/." "{dst}/" || true; fi'
        )
    lines.extend(
        [
            "  if [ -f bin/ci_bk_annotate.py ] && command -v python3 >/dev/null 2>&1; then",
            f"    {' '.join(annotate_parts)} || true",
            "  fi",
            '  exit "$_rc"',
            "}",
            "trap _bk_on_exit EXIT",
        ]
    )
    return lines


def kubernetes_plugins(
    image: str,
    sidecars: list[dict[str, Any]] | None = None,
) -> list[dict[str, Any]]:
    """Build the kubernetes plugin list for a Buildkite step.

    `ci-swedencentral-canary` configures `default-image-pull-policy:
    IfNotPresent` cluster-wide, so mutable `:latest` / `:core` CI image tags
    otherwise stay pinned to whatever older digest a runner node happened to
    pull first. Force `imagePullPolicy: Always` on `container-0` for mutable
    tags so every job picks up freshly published toolchains (a fast manifest
    HEAD when the node already caches the current layers).
    """
    k8s: dict[str, Any] = {}
    if image.endswith((":latest", ":core")):
        k8s["podSpecPatch"] = {
            "containers": [{"name": "container-0", "imagePullPolicy": "Always"}]
        }
    if sidecars:
        k8s["sidecars"] = sidecars
    return [{"kubernetes": k8s}] if k8s else []


def _base_step(
    key: str,
    label: str,
    resource_class: str,
    image: str,
    timeout: int,
    *,
    env: dict[str, str] | None = None,
    depends_on: list[str] | None = None,
    shards: int = 1,
    sidecars: str | None = None,
    artifact_paths: list[str] | None = None,
    junit_dir: str | None = None,
    command_summary: str | None = None,
    log_files: list[str] | None = None,
    abs_artifacts: list[tuple[str, str]] | None = None,
    skip_warden_checkout: bool = False,
    commands: list[str],
) -> dict[str, Any]:
    step: dict[str, Any] = {"label": label, "key": key}
    if depends_on:
        step["depends_on"] = list(depends_on)
    if shards > 1:
        step["parallelism"] = shards
    step["timeout_in_minutes"] = timeout

    env_map = {k: str(v) for k, v in (env or {}).items()}
    containers: list[dict[str, Any]] | None = None
    if sidecars:
        containers, forwarded = SIDECAR_SETS[sidecars]
        for k, v in forwarded.items():
            env_map.setdefault(k, v)
    plugins = kubernetes_plugins(image, containers)
    env_map["BUILDKITE_SKIP_CHECKOUT"] = "true"
    step["env"] = env_map

    step["agents"] = {
        "queue": QUEUE,
        "resource_class": resource_class,
    }
    step["image"] = image
    if not skip_warden_checkout:
        step["secrets"] = {WARDEN_SECRET: WARDEN_SECRET}
    if plugins:
        step["plugins"] = plugins
    step["retry"] = RETRY
    if artifact_paths:
        step["artifact_paths"] = artifact_paths

    artifact_hints = [
        p
        for p in (artifact_paths or [])
        if p not in (WORKSPACE_ARCHIVE, TREE_SITTER_CRATE_ARCHIVE)
    ]
    trap_lines = _annotation_trap_lines(
        key,
        label,
        junit_dir=junit_dir,
        command_summary=command_summary,
        log_files=log_files,
        artifact_hints=artifact_hints or None,
        abs_artifacts=abs_artifacts,
    )
    cmd_lines = [
        "set -euo pipefail",
        *([] if skip_warden_checkout else warden_checkout_lines()),
        *trap_lines,
        *commands,
    ]
    step["command"] = "\n".join(cmd_lines) + "\n"
    return step


# Caches whose keys depend on the installed `/usr/bin/skc` toolchain and
# therefore must run after `CANDIDATE_INSTALL_CMD` when `use_candidate=True`.
TOOLCHAIN_DEPENDENT_CACHES = frozenset({"skdb-bin", "skdb-wasm-bin", "native"})

# Caches whose keys depend on extracted workspace archives (e.g. stage1/bin/skc)
# and therefore must run after workspace archive download/extraction.
WORKSPACE_DEPENDENT_CACHES = frozenset({"compiler-tests-bin"})


def _parallel_blocks(blocks: list[list[str]], prefix: str) -> list[str]:
    """Run independent shell command blocks concurrently and wait for all."""
    non_empty = [b for b in blocks if b]
    if not non_empty:
        return []
    if len(non_empty) == 1:
        return list(non_empty[0])
    lines: list[str] = []
    pids: list[str] = []
    for i, block in enumerate(non_empty):
        if len(block) == 1:
            lines.append(f"{block[0]} &")
        else:
            lines.append("(")
            for line in block:
                lines.append(f"  {line}")
            lines.append(") &")
        pid_var = f"_{prefix}_{i}"
        lines.append(f"{pid_var}=$!")
        pids.append(f"${pid_var}")
    for pid in pids:
        lines.append(f'wait "{pid}"')
    return lines


def _cache_parts(
    cache_name: str, job_key: str
) -> tuple[list[str], list[str], list[str]]:
    """Return (key_lines, restore_lines, save_lines) for a named Azure cache.

    `key_lines` run in the parent shell so key variables remain visible to
    `save_lines` even when `restore_lines` execute in a background subshell.
    """
    if cache_name == "stage0":
        return (
            ['_stage0_key="stage0-v2-$(bin/ci_stage0_cache.sh key)"'],
            [
                'bin/ci_bk_cache.sh restore "$_stage0_key" .',
                "if [ -d .stage0-runtime ]; then "
                "rm -rf /tmp/stage0-runtime && "
                "mv .stage0-runtime /tmp/stage0-runtime; fi",
                "bin/ci_stage0_cache.sh refresh",
            ],
            [
                "if [ -d skiplang/compiler/build ] && "
                "[ -d skiplang/compiler/stage0 ]; then",
                "  rm -rf .stage0-runtime",
                "  if [ -d /tmp/stage0-runtime ]; then "
                "cp -a /tmp/stage0-runtime .stage0-runtime; fi",
                '  bin/ci_bk_cache.sh save "$_stage0_key" '
                "skiplang/compiler/build skiplang/compiler/stage0 "
                ".stage0-runtime",
                "  rm -rf .stage0-runtime",
                "fi",
            ],
        )
    if cache_name in ("stage1-deps", "stage1-deps-ro"):
        save_lines = (
            [
                "_s1d_rc=0",
                'bin/ci_bk_cache.sh exists "$_stage1_deps_key" || _s1d_rc=$?',
                'if [ "$_s1d_rc" -eq 1 ] && '
                "[ -d skiplang/compiler/stage1/target/.fingerprints ]; then",
                "  rm -rf .stage1-deps",
                "  bin/ci_stage1_deps_cache.sh stage "
                "skiplang/compiler/stage1/target .stage1-deps",
                '  bin/ci_bk_cache.sh save "$_stage1_deps_key" '
                "-C .stage1-deps skiplang/compiler/stage1/target",
                "  rm -rf .stage1-deps",
                "fi",
            ]
            if cache_name == "stage1-deps"
            else []
        )
        return (
            [
                '_stage1_deps_key="stage1-deps-v1-'
                '$(bin/ci_stage1_deps_cache.sh key)"'
            ],
            [
                'bin/ci_bk_cache.sh restore "$_stage1_deps_key" .',
                "bin/ci_stage1_deps_cache.sh normalize-mtimes",
            ],
            save_lines,
        )
    if cache_name == "stage1-bin":
        return (
            [
                '_stage1_bin_key="stage1-bin-v1-'
                '$(bin/ci_stage1_bin_cache.sh key-skc)"'
            ],
            [
                "rm -rf .stage1-bin",
                'bin/ci_bk_cache.sh restore "$_stage1_bin_key" .stage1-bin',
                "bin/ci_stage1_bin_cache.sh apply-skc .stage1-bin",
                "rm -rf .stage1-bin",
            ],
            [
                "_s1b_rc=0",
                'bin/ci_bk_cache.sh exists "$_stage1_bin_key" || _s1b_rc=$?',
                'if [ "$_s1b_rc" -eq 1 ]; then',
                "  rm -rf .stage1-bin-stage",
                "  bin/ci_stage1_bin_cache.sh stage-skc .stage1-bin-stage",
                '  bin/ci_bk_cache.sh save "$_stage1_bin_key" '
                "-C .stage1-bin-stage skiplang",
                "  rm -rf .stage1-bin-stage",
                "fi",
            ],
        )
    if cache_name == "stage1-aux":
        return (
            [
                '_stage1_aux_key="stage1-aux-v1-'
                '$(bin/ci_stage1_bin_cache.sh key-aux)"'
            ],
            [
                'bin/ci_bk_cache.sh restore "$_stage1_aux_key" .',
            ],
            [
                'bin/ci_bk_cache.sh save "$_stage1_aux_key" '
                "skiplang/compiler/stage1/bin/skfmt "
                "skiplang/compiler/stage1/bin/skargo",
            ],
        )
    if cache_name == "compiler-tests-bin":
        return (
            [
                '_compiler_tests_bin_key="compiler-tests-bin-v1-'
                '$(bin/ci_compiler_tests_cache.sh key)"'
            ],
            [
                "rm -rf .compiler-tests-bin",
                'bin/ci_bk_cache.sh restore "$_compiler_tests_bin_key" '
                ".compiler-tests-bin",
                "bin/ci_compiler_tests_cache.sh apply .compiler-tests-bin",
                "rm -rf .compiler-tests-bin",
            ],
            [
                "_ctb_rc=0",
                'bin/ci_bk_cache.sh exists "$_compiler_tests_bin_key" '
                "|| _ctb_rc=$?",
                'if [ "$_ctb_rc" -eq 1 ] && '
                "bin/ci_compiler_tests_cache.sh has-bin; then",
                "  rm -rf .compiler-tests-bin-stage",
                "  bin/ci_compiler_tests_cache.sh stage "
                ".compiler-tests-bin-stage",
                '  bin/ci_bk_cache.sh save "$_compiler_tests_bin_key" '
                "-C .compiler-tests-bin-stage skiplang",
                "  rm -rf .compiler-tests-bin-stage",
                "fi",
            ],
        )
    if cache_name == "skdb-bin":
        return (
            ['_skdb_bin_key="skdb-bin-v1-$(bin/ci_skdb_bin_cache.sh key)"'],
            [
                'bin/ci_bk_cache.sh restore "$_skdb_bin_key" .',
                "bin/ci_skdb_bin_cache.sh touch",
            ],
            [
                'bin/ci_bk_cache.sh save "$_skdb_bin_key" '
                "sql/target/host/release/skdb",
            ],
        )
    if cache_name == "skdb-wasm-bin":
        return (
            [
                '_skdb_wasm_key="skdb-wasm-bin-v1-$(bin/ci_skdb_wasm_cache.sh key)"'
            ],
            [
                'bin/ci_bk_cache.sh restore "$_skdb_wasm_key" .',
            ],
            [
                'bin/ci_bk_cache.sh save "$_skdb_wasm_key" '
                "sql/ts/dist/src/libskdb.wasm",
            ],
        )
    if cache_name == "skdb-server":
        return (
            [
                '_skdb_srv_key="skdb-server-v2-$(bin/ci_skdb_server_cache.sh key)"'
            ],
            [
                'bin/ci_bk_cache.sh restore "$_skdb_srv_key" .',
            ],
            [
                'bin/ci_bk_cache.sh save "$_skdb_srv_key" '
                "sql/server-sk/target/host/release/skdb-server",
            ],
        )
    if cache_name == "playwright":
        return (
            [
                'if [ -z "${PLAYWRIGHT_BROWSERS_PATH:-}" ]; then',
                "  _pw_ver=$(jq -er '.packages[\"node_modules/playwright\"].version' package-lock.json)",
                '  _pw_key="playwright-v1-$(uname -m)-${_pw_ver}"',
                "fi",
            ],
            [
                'if [ -z "${PLAYWRIGHT_BROWSERS_PATH:-}" ]; then',
                '  bin/ci_bk_cache.sh restore "$_pw_key" "$HOME/.cache/ms-playwright"',
                "fi",
            ],
            [
                'if [ -z "${PLAYWRIGHT_BROWSERS_PATH:-}" ]; then',
                '  bin/ci_bk_cache.sh save "$_pw_key" -C "$HOME/.cache/ms-playwright" .',
                "fi",
            ],
        )
    if cache_name in ("native", "docker-so"):
        return (
            [
                f'_native_key="skipruntime-{cache_name}-v1-'
                f'$(bin/native_artifacts_cache_key.sh {cache_name})"'
            ],
            [
                'bin/ci_bk_cache.sh restore "$_native_key" .',
            ],
            [
                'bin/ci_bk_cache.sh save "$_native_key" build '
                "skipruntime-ts/wasm/dist/src/libskipruntime.wasm "
                "skipruntime-ts/addon/build",
            ],
        )
    if cache_name == "npm":
        prefix = f"npm-v1-{job_key}-"
        return (
            [
                "cp package-lock.json /tmp/npm-cache-key",
                f'_npm_key="{prefix}'
                "$(sha256sum </tmp/npm-cache-key | cut -d' ' -f1)\"",
            ],
            [
                f'bin/ci_bk_cache.sh restore "$_npm_key" "$HOME/.npm" '
                f"--fallback-prefix {shlex.quote(prefix)}",
                "bin/ci_npm_cache.sh mark || "
                'echo "WARNING: marking failed; this job\'s save will evict less"',
            ],
            [
                "bin/ci_npm_cache.sh prune 5 || "
                'echo "WARNING: pruning failed; saving the cache as is"',
                'bin/ci_bk_cache.sh save "$_npm_key" -C "$HOME/.npm" .',
            ],
        )
    raise ValueError(f"Unknown cache recipe: {cache_name}")


def cache_commands(
    cache_name: str, job_key: str
) -> tuple[list[str], list[str]]:
    """Return (restore_lines, save_lines) for a named Azure Blob cache."""
    key_lines, restore_lines, save_lines = _cache_parts(cache_name, job_key)
    return ([*key_lines, *restore_lines], save_lines)


def build_job_step(key: str, candidate: bool, image: str) -> dict[str, Any]:
    job = JOBS[key]
    deps = list(job.get("depends_on", []))
    use_candidate = bool(job.get("candidate_toolchain")) and candidate
    if use_candidate and "stage0" not in deps:
        deps.append("stage0")

    artifact_paths: list[str] = []
    if job.get("produces_workspace"):
        artifact_paths.append(WORKSPACE_ARCHIVE)
    if job.get("produces_aux_workspace"):
        artifact_paths.append(COMPILER_AUX_WORKSPACE_ARCHIVE)
    if job.get("produces_stage0_workspace"):
        artifact_paths.append(STAGE0_WORKSPACE_ARCHIVE)
    artifact_paths.extend(job.get("artifact_paths", []))
    abs_artifacts: list[tuple[str, str]] = list(job.get("abs_artifacts", []))
    for _, rel_dest in abs_artifacts:
        artifact_paths.append(f"{rel_dest}/**/*")
    if job.get("test_results"):
        artifact_paths.append(f"{JUNIT_DIR}/*.xml")

    caches: list[str] = list(job.get("caches", []))
    env_map = dict(job.get("env", {}))
    if caches:
        for k, v in CACHE_ENV.items():
            env_map.setdefault(k, v)

    cmds: list[str] = []
    archives: list[str] = []
    if job.get("consumes_workspace"):
        archives.append(WORKSPACE_ARCHIVE)
    if job.get("consumes_aux_workspace"):
        archives.append(COMPILER_AUX_WORKSPACE_ARCHIVE)
    if use_candidate:
        archives.append(STAGE0_WORKSPACE_ARCHIVE)

    # On stage0-cached bootstrap jobs (`compiler`, `compiler-aux`, `stage0`),
    # `ci_stage0_cache.sh key` and `ci_stage1_deps_cache.sh key` read only the
    # parent git index and `clang++`, and the caches extract disjoint paths
    # (`compiler/{build,stage0}` and `compiler/stage1/target`), so restore them
    # concurrently with the bootstrap/libbacktrace submodule clones.
    overlap_stage0 = (
        "stage0" in caches
        and job.get("submodules") in ("bootstrap", True)
        and not archives
    )
    overlap_stage1_deps = overlap_stage0 and (
        "stage1-deps" in caches or "stage1-deps-ro" in caches
    )
    overlap_stage1_bin = overlap_stage0 and "stage1-bin" in caches
    overlap_stage1_aux = overlap_stage0 and "stage1-aux" in caches
    pre_caches: list[str] = []
    if overlap_stage0:
        cmds.extend(
            [
                '_stage0_key="stage0-v2-$(bin/ci_stage0_cache.sh key)"',
                'bin/ci_bk_cache.sh restore "$_stage0_key" . &',
                "_p_stage0=$!",
            ]
        )
        if overlap_stage1_deps:
            cmds.extend(
                [
                    '_stage1_deps_key="stage1-deps-v1-'
                    '$(bin/ci_stage1_deps_cache.sh key)"',
                    'bin/ci_bk_cache.sh restore "$_stage1_deps_key" . &',
                    "_p_stage1_deps=$!",
                ]
            )
        if overlap_stage1_bin:
            cmds.extend(
                [
                    '_stage1_bin_key="stage1-bin-v1-'
                    '$(bin/ci_stage1_bin_cache.sh key-skc)"',
                    "rm -rf .stage1-bin",
                    'bin/ci_bk_cache.sh restore "$_stage1_bin_key" '
                    ".stage1-bin &",
                    "_p_stage1_bin=$!",
                ]
            )
        if overlap_stage1_aux:
            cmds.extend(
                [
                    '_stage1_aux_key="stage1-aux-v1-'
                    '$(bin/ci_stage1_bin_cache.sh key-aux)"',
                    'bin/ci_bk_cache.sh restore "$_stage1_aux_key" . &',
                    "_p_stage1_aux=$!",
                ]
            )
        cmds.extend(submodule_lines(job.get("submodules")))
        cmds.extend(
            [
                'wait "$_p_stage0"',
                "if [ -d .stage0-runtime ]; then "
                "rm -rf /tmp/stage0-runtime && "
                "mv .stage0-runtime /tmp/stage0-runtime; fi",
                "bin/ci_stage0_cache.sh refresh",
            ]
        )
        if overlap_stage1_deps:
            cmds.extend(
                [
                    'wait "$_p_stage1_deps"',
                    "bin/ci_stage1_deps_cache.sh normalize-mtimes",
                ]
            )
        if overlap_stage1_bin:
            cmds.extend(
                [
                    'wait "$_p_stage1_bin"',
                    "bin/ci_stage1_bin_cache.sh apply-skc .stage1-bin",
                    "rm -rf .stage1-bin",
                ]
            )
        if overlap_stage1_aux:
            cmds.append('wait "$_p_stage1_aux"')
    else:
        pre_caches = [
            c
            for c in caches
            if (not use_candidate or c not in TOOLCHAIN_DEPENDENT_CACHES)
            and c not in WORKSPACE_DEPENDENT_CACHES
        ]
        post_caches = [c for c in caches if c not in pre_caches]
        pre_restore_blocks: list[list[str]] = []
        for c in pre_caches:
            key_lines, restore_lines, _ = _cache_parts(c, key)
            cmds.extend(key_lines)
            pre_restore_blocks.append(restore_lines)
        if pre_restore_blocks:
            fetch_blocks: list[list[str]] = []
            sub_lines = submodule_lines(job.get("submodules"))
            if sub_lines:
                fetch_blocks.append(sub_lines)
            for archive in archives:
                fetch_blocks.append(
                    [f'buildkite-agent artifact download "{archive}" .']
                )
            cmds.extend(
                _parallel_blocks(
                    [*fetch_blocks, *pre_restore_blocks], "p_fetch"
                )
            )
            for archive in archives:
                cmds.append(f"tar -xzf {shlex.quote(archive)}")
        else:
            cmds.extend(
                parallel_workspace_fetch_lines(job.get("submodules"), archives)
            )
    if use_candidate:
        cmds.append(CANDIDATE_INSTALL_CMD)
    if job.get("junit_env"):
        cmds.append(f"mkdir -p {shlex.quote(JUNIT_DIR)}")
        for var, filename in job["junit_env"].items():
            cmds.append(f'export {var}="$PWD/{JUNIT_DIR}/{filename}"')

    post_restore_blocks: list[list[str]] = []
    save_blocks: list[list[str]] = []
    for cache_name in caches:
        key_lines, restore_lines, save_lines = _cache_parts(cache_name, key)
        already_restored = (
            (overlap_stage0 and cache_name == "stage0")
            or (
                overlap_stage1_deps
                and cache_name in ("stage1-deps", "stage1-deps-ro")
            )
            or (overlap_stage1_bin and cache_name == "stage1-bin")
            or (overlap_stage1_aux and cache_name == "stage1-aux")
            or (not overlap_stage0 and cache_name in pre_caches)
        )
        if not already_restored:
            cmds.extend(key_lines)
            post_restore_blocks.append(restore_lines)
        if save_lines:
            save_blocks.append(save_lines)

    cmds.extend(_parallel_blocks(post_restore_blocks, "p_restore"))
    cmds.extend(job["commands"])
    cmds.extend(_parallel_blocks(save_blocks, "p_save"))

    if job.get("produces_workspace"):
        archive_parent = str(Path(WORKSPACE_ARCHIVE).parent)
        cmds.append(f"mkdir -p {shlex.quote(archive_parent)}")
        cmds.append("shopt -s nullglob")
        tar_paths = " \\\n  ".join(WORKSPACE_PATHS)
        cmds.append(
            f"tar -cf - \\\n  {tar_paths} | {GZIP_FAST_PIPE} > {shlex.quote(WORKSPACE_ARCHIVE)}"
        )
    if job.get("produces_aux_workspace"):
        archive_parent = str(Path(COMPILER_AUX_WORKSPACE_ARCHIVE).parent)
        cmds.append(f"mkdir -p {shlex.quote(archive_parent)}")
        cmds.append("shopt -s nullglob")
        tar_paths = " \\\n  ".join(COMPILER_AUX_WORKSPACE_PATHS)
        cmds.append(
            f"tar -cf - \\\n  {tar_paths} | {GZIP_FAST_PIPE} > {shlex.quote(COMPILER_AUX_WORKSPACE_ARCHIVE)}"
        )
    if job.get("produces_stage0_workspace"):
        archive_parent = str(Path(STAGE0_WORKSPACE_ARCHIVE).parent)
        cmds.append(f"mkdir -p {shlex.quote(archive_parent)}")
        cmds.append("shopt -s nullglob")
        tar_paths = " \\\n  ".join(STAGE0_WORKSPACE_PATHS)
        cmds.append(
            f"tar -cf - \\\n  {tar_paths} | {GZIP_FAST_PIPE} > {shlex.quote(STAGE0_WORKSPACE_ARCHIVE)}"
        )

    step_image = job.get("image") or (
        ci_full_image(image) if job.get("full_image") else image
    )

    return _base_step(
        key,
        job["label"],
        job.get("resource_class") or RESOURCE_CLASSES[job["size"]],
        step_image,
        job["timeout"],
        env=env_map or None,
        depends_on=deps,
        shards=job.get("shards", 1),
        sidecars=job.get("sidecars"),
        artifact_paths=artifact_paths or None,
        junit_dir=JUNIT_DIR if job.get("test_results") else None,
        command_summary=" && ".join(job["commands"]),
        log_files=job.get("log_files"),
        abs_artifacts=abs_artifacts or None,
        skip_warden_checkout=bool(job.get("skip_warden_checkout")),
        commands=cmds,
    )


def build_pkg_step(
    pkg_dir: str, pkg_name: str, mode: str, candidate: bool, image: str
) -> dict[str, Any]:
    if mode not in PACKAGE_MODES:
        raise ValueError(f"Unknown package mode: {mode}")
    mode_defaults = PACKAGE_MODES[mode]
    override = PKG_TEST_OVERRIDES.get(pkg_dir, {}) if mode == "tests" else {}
    candidate_compiler = bool(override.get("candidate_compiler"))
    use_candidate = (not candidate_compiler) and candidate
    size = override.get("size", mode_defaults["size"])
    timeout = override.get("timeout", 20)
    shards = override.get("shards", 1)
    test_jobs = override.get("test_jobs", 4)
    env = {**mode_defaults["env"], **override.get("env", {})}

    label = (
        f":package: {pkg_name}"
        if mode == "tests"
        else f":package: {pkg_name} (build)"
    )
    if shards > 1:
        label = f"{label} (%n/%t)"

    use_dev_deps_cache = (not candidate_compiler) and pkg_dir != "skiplang/cc"
    save_dev_deps_cache = (
        use_dev_deps_cache
        and mode == "tests"
        and pkg_dir in DEV_PKG_DEPS_WRITERS
    )
    if use_dev_deps_cache:
        for k, v in CACHE_ENV.items():
            env.setdefault(k, v)

    deps = (
        ["compiler", "compiler-aux"]
        if candidate_compiler
        else (["stage0"] if use_candidate else [])
    )
    pkg_archives: list[str] = []
    if candidate_compiler:
        pkg_archives.extend([WORKSPACE_ARCHIVE, COMPILER_AUX_WORKSPACE_ARCHIVE])
    elif use_candidate:
        pkg_archives.append(STAGE0_WORKSPACE_ARCHIVE)

    target_dir = f"{pkg_dir}/target"
    if use_dev_deps_cache and not use_candidate:
        cmds = [
            '_dev_deps_key="dev-pkg-deps-v1-$(bin/ci_dev_deps_cache.sh key)"',
            "rm -rf .dev-pkg-deps",
            'bin/ci_bk_cache.sh restore "$_dev_deps_key" .dev-pkg-deps &',
            "_p_dev_deps=$!",
            *parallel_workspace_fetch_lines("libbacktrace", pkg_archives),
            'wait "$_p_dev_deps"',
            "_dev_deps_hit=0",
            "[ -d .dev-pkg-deps/dev-pkg-deps/.fingerprints ] && _dev_deps_hit=1",
            "bin/ci_dev_deps_cache.sh normalize-mtimes",
            f"bin/ci_dev_deps_cache.sh seed .dev-pkg-deps {shlex.quote(target_dir)}",
            "rm -rf .dev-pkg-deps",
        ]
    else:
        cmds = parallel_workspace_fetch_lines("libbacktrace", pkg_archives)
        if use_candidate:
            cmds.append(CANDIDATE_INSTALL_CMD)
        if use_dev_deps_cache:
            cmds.extend(
                [
                    '_dev_deps_key="dev-pkg-deps-v1-$(bin/ci_dev_deps_cache.sh key)"',
                    "rm -rf .dev-pkg-deps",
                    'bin/ci_bk_cache.sh restore "$_dev_deps_key" .dev-pkg-deps',
                    "_dev_deps_hit=0",
                    "[ -d .dev-pkg-deps/dev-pkg-deps/.fingerprints ] && _dev_deps_hit=1",
                    "bin/ci_dev_deps_cache.sh normalize-mtimes",
                    f"bin/ci_dev_deps_cache.sh seed .dev-pkg-deps {shlex.quote(target_dir)}",
                    "rm -rf .dev-pkg-deps",
                ]
            )

    if pkg_dir == "skiplang/sktls":
        cmds.append(
            "if ! command -v pkg-config >/dev/null 2>&1 "
            "|| ! pkg-config --exists openssl "
            "|| ! command -v openssl >/dev/null 2>&1; then "
            "apt-get update -qq && "
            "DEBIAN_FRONTEND=noninteractive apt-get install -y "
            "--no-install-recommends pkg-config libssl-dev openssl; "
            "fi"
        )
    if pkg_dir == "sql/server-pg":
        cmds.append(
            "if ! command -v pkg-config >/dev/null 2>&1 "
            "|| ! pkg-config --exists libpq; then "
            "apt-get update -qq && "
            "DEBIAN_FRONTEND=noninteractive apt-get install -y "
            "--no-install-recommends pkg-config libpq-dev; "
            "fi"
        )

    if mode == "tests":
        cc_flag = " --candidate-compiler" if candidate_compiler else ""
        pkg_cmd = (
            f"bin/ci_package.sh test {shlex.quote(pkg_dir)} "
            f"--jobs {test_jobs}{cc_flag} --junit-dir {shlex.quote(JUNIT_DIR)}"
        )
        cmds.append(pkg_cmd)
        artifact_paths = [f"{JUNIT_DIR}/*.xml"]
        junit_dir: str | None = JUNIT_DIR
    else:
        pkg_cmd = f"bin/ci_package.sh build {shlex.quote(pkg_dir)}"
        cmds.append(pkg_cmd)
        artifact_paths = None
        junit_dir = None

    if save_dev_deps_cache:
        cmds.extend(
            [
                f'if [ "$_dev_deps_hit" -eq 0 ] && [ -d {shlex.quote(target_dir)}/.fingerprints ]; then',
                "  _dd_rc=0",
                '  bin/ci_bk_cache.sh exists "$_dev_deps_key" || _dd_rc=$?',
                '  if [ "$_dd_rc" -eq 1 ]; then',
                "    rm -rf .dev-pkg-deps-stage",
                f"    bin/ci_dev_deps_cache.sh stage {shlex.quote(target_dir)} .dev-pkg-deps-stage",
                '    bin/ci_bk_cache.sh save "$_dev_deps_key" -C .dev-pkg-deps-stage dev-pkg-deps',
                "    rm -rf .dev-pkg-deps-stage",
                "  fi",
                "fi",
            ]
        )

    return _base_step(
        pkg_name,
        label,
        RESOURCE_CLASSES[size],
        image,
        timeout,
        env=env,
        depends_on=deps,
        shards=shards,
        artifact_paths=artifact_paths,
        junit_dir=junit_dir,
        command_summary=pkg_cmd,
        commands=cmds,
    )


def parse_selection(text: str) -> dict[str, Any]:
    candidate = False
    jobs: list[str] = []
    pkgs: list[tuple[str, str, str]] = []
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
        else:
            raise ValueError(f"Unknown selector line: {raw!r}")
    return {"candidate": candidate, "jobs": jobs, "pkgs": pkgs}


def run_selector(repo_root: Path, base: str | None = None) -> dict[str, Any]:
    cmd = [str(repo_root / "bin/ci_select_jobs.sh")]
    if base:
        cmd.extend(["--base", base])
    proc = subprocess.run(cmd, cwd=repo_root, text=True, capture_output=True)
    if proc.stderr:
        sys.stderr.write(proc.stderr)
    if proc.returncode != 0:
        raise RuntimeError(
            f"ci_select_jobs.sh failed (exit {proc.returncode}): "
            f"{proc.stderr.strip()}"
        )
    return parse_selection(proc.stdout)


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


def is_weekly_benchmarks_due(
    repo_root: Path = REPO_ROOT,
    environ: dict[str, str] | os._Environ[str] | None = None,
) -> bool:
    """Return True if the weekly `main`-push benchmark baseline has not run this ISO week."""
    env = os.environ if environ is None else environ
    override = env.get("SKIP_BENCHMARKS_DUE", "").strip()
    if override == "1":
        return True
    if override == "0":
        return False
    # Only probe Azure Blob cache on live Buildkite runs.
    if not env.get("BUILDKITE"):
        return False
    import datetime

    week = datetime.datetime.now(datetime.timezone.utc).strftime("%G-W%V")
    probe_env = {**os.environ, **CACHE_ENV}
    proc = subprocess.run(
        [
            str(repo_root / "bin/ci_bk_cache.sh"),
            "exists",
            f"benchmarks-week-{week}",
        ],
        cwd=repo_root,
        env=probe_env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    # Run only when confirmed absent (HTTP 404 => rc=1); skip on hit or transient error.
    return proc.returncode == 1


def pr_has_run_benchmarks_label(
    environ: dict[str, str] | os._Environ[str] | None = None,
) -> bool:
    """Return True if the PR opted into A/B benchmarks via the `run-benchmarks` label."""
    env = os.environ if environ is None else environ
    override = env.get("SKIP_PR_RUN_BENCHMARKS", "").strip()
    if override == "1":
        return True
    if override == "0":
        return False
    raw = env.get("BUILDKITE_PULL_REQUEST_LABELS", "")
    labels = [
        tok.strip().lower()
        for part in raw.splitlines()
        for tok in part.split(",")
        if tok.strip()
    ]
    return "run-benchmarks" in labels


def generate_pipeline(
    repo_root: Path = REPO_ROOT, base_override: str | None = None
) -> dict[str, Any]:
    image = load_ci_image(repo_root)
    is_pr = os.environ.get("BUILDKITE_PULL_REQUEST", "") not in ("", "false")
    tag = os.environ.get("BUILDKITE_TAG", "").strip()
    branch = os.environ.get("BUILDKITE_BRANCH", "")
    if not branch:
        proc = subprocess.run(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"],
            cwd=repo_root,
            text=True,
            capture_output=True,
        )
        branch = proc.stdout.strip() if proc.returncode == 0 else ""

    select_base = base_override or os.environ.get("CI_SELECT_BASE") or None

    # On pushes to main, PR CI already validated the merge candidate.
    # Run the non-blocking weekly benchmark baseline once per ISO week, gated
    # by an Azure Blob cache marker so no external schedule is required.
    if branch == "main" and not is_pr and not tag and not select_base:
        if is_weekly_benchmarks_due(repo_root):
            import generate_benchmarks as gb

            return {
                "steps": [gb.build_weekly_benchmarks_step(ci_full_image(image))]
            }
        return {"steps": []}

    sel = run_selector(repo_root, base=select_base)
    candidate = sel["candidate"]
    steps: list[dict[str, Any]] = []

    for job_name in sel["jobs"]:
        if job_name not in JOBS:
            raise ValueError(f"Unknown job from selector: {job_name}")
        steps.append(build_job_step(job_name, candidate, image))

    for pkg_dir, pkg_name, mode in sel["pkgs"]:
        steps.append(build_pkg_step(pkg_dir, pkg_name, mode, candidate, image))

    if is_pr and pr_has_run_benchmarks_label():
        import generate_benchmarks as gb

        steps.append(
            gb.build_pr_benchmarks_step(ci_full_image(image), os.environ)
        )

    return {"steps": steps}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--list-images",
        action="store_true",
        help="Print sorted internal Skip image names pulled by Buildkite CI",
    )
    parser.add_argument(
        "--base",
        default=None,
        help="Explicit git base ref for change-impact job selection",
    )
    args = parser.parse_args()

    if args.list_images:
        for img in list_skiplabs_images(REPO_ROOT):
            print(img)
        return 0

    doc = generate_pipeline(REPO_ROOT, base_override=args.base)
    sys.stdout.write(dump_yaml(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
