#!/usr/bin/env python3
"""Unit, parity, and agnosticism tests for ci/spec.py and ci/render.py."""

from __future__ import annotations

import copy
import os
from pathlib import Path
import re
import subprocess
import sys

sys.dont_write_bytecode = True
import tempfile

CI_DIR = Path(__file__).resolve().parent
REPO_ROOT = CI_DIR.parent
SPEC_PATH = CI_DIR / "spec.py"
sys.path.insert(0, str(CI_DIR))

import render  # noqa: E402

try:
    import yaml
except ImportError:  # pragma: no cover - local macOS without PyYAML
    if (
        os.environ.get("CI")
        or os.environ.get("CIRCLECI")
        or os.environ.get("BUILDKITE")
    ):
        raise RuntimeError(
            "PyYAML is required when running test_render.py in CI"
        )
    yaml = None


def _parse_yaml(text: str, label: str) -> dict:
    if yaml is None:
        return {}
    doc = yaml.safe_load(text)
    assert isinstance(doc, dict), f"{label}: YAML root is not a mapping"
    return doc


def test_render_is_repo_agnostic() -> None:
    src = (CI_DIR / "render.py").read_text()
    forbidden = [
        "skiplabs",
        "skiplang",
        "skargo",
        "skdb",
        "skipruntime",
        "stage0",
        "playwright",
        "libbacktrace",
        "backend-regressions",
        "ci_package.sh",
        "ci_sync_repos",
        "docker-publish",
        "tree-sitter",
        "UPSTREAM_SYNC_TOKEN",
        "CURL_IMAGE",
    ]
    for token in forbidden:
        assert not re.search(
            re.escape(token), src, re.IGNORECASE
        ), f"ci/render.py must stay repo-agnostic, found {token!r}"


def test_render_synthetic_non_skip_spec() -> None:
    """Verify ci/render.py renders an unrelated repo spec for both providers."""
    synthetic = {
        "PIPELINE": {
            "default_image": "acme/runner:1",
            "image_org_prefix": "acme/",
            "all_checks": {
                "key": "gate",
                "label": "gate",
                "size": "tiny",
                "pr_message": "ok",
                "main_message": "ok main",
            },
        },
        "SIZES": {
            "tiny": {"circleci": "small", "buildkite_rc_env": "BK_TINY"},
            "med": {"circleci": "medium", "buildkite_rc_env": "BK_MED"},
        },
        "CACHES": {
            "deps": {
                "restore": ["restore-deps"],
                "save": ["save-deps"],
            }
        },
        "SERVICES": {
            "redis": {
                "image": "redis:7",
                "env": {"REDIS_PORT": "6379"},
                "forward_env_to_main": True,
            }
        },
        "JOBS": {
            "unit": {
                "label": "unit tests",
                "image": "acme/runner:1",
                "size": "med",
                "services": ["redis"],
                "caches": ["deps"],
                "timeout_minutes": 10,
                "steps": [{"name": "Run tests", "command": "pytest"}],
            }
        },
        "EXTRA_JOBS": {},
        "NAMED_PIPELINES": {},
    }
    sel = render.parse_selection("CANDIDATE=false\nJOB unit\n")
    cc_yaml = render.render_circleci(synthetic, sel, REPO_ROOT)
    bk_step = render._bk_job_step(
        "unit", synthetic["JOBS"]["unit"], synthetic, False, "mirror.local"
    )
    bk_yaml = render.dump_yaml(
        {
            "steps": [
                bk_step,
                render._bk_all_checks_step(
                    ["unit"], "ok", synthetic, "mirror.local"
                ),
            ]
        }
    )
    assert render.list_images(synthetic, REPO_ROOT) == ["runner"]
    if yaml is not None:
        cc_doc = _parse_yaml(cc_yaml, "synthetic circleci")
        assert cc_doc["version"] == 2.1
        assert cc_doc["jobs"]["gate"] == {"type": "no-op"}
        assert cc_doc["jobs"]["unit"]["docker"][1]["image"] == "redis:7"
        assert cc_doc["workflows"]["ci"]["jobs"] == [
            "unit",
            {"gate": {"requires": ["unit"]}},
        ]
        bk_doc = _parse_yaml(bk_yaml, "synthetic buildkite")
        assert bk_doc["steps"][0]["image"] == "mirror.local/acme/runner:1"
        assert bk_doc["steps"][0]["env"]["REDIS_PORT"] == "6379"
        assert bk_doc["steps"][1]["key"] == "gate"


def test_spec_is_pure_literals() -> None:
    spec = render.load_spec(SPEC_PATH)
    for key in (
        "PIPELINE",
        "SIZES",
        "WORKSPACE",
        "CACHES",
        "SERVICES",
        "JOBS",
        "PACKAGE_MODES",
        "EXTRA_JOBS",
        "NAMED_PIPELINES",
    ):
        assert key in spec, f"missing {key} in ci/spec.py"


def test_list_images() -> None:
    spec = render.load_spec(SPEC_PATH)
    images = render.list_images(spec, REPO_ROOT)
    assert images == ["ci"], images


def test_circleci_render_parity() -> None:
    spec = render.load_spec(SPEC_PATH)
    sel = render.parse_selection(
        "\n".join(
            [
                "CANDIDATE=true",
                "JOB fast-checks",
                "JOB check-ts",
                "JOB skdb",
                "PKG skiplang/skargo skargo tests",
                "PKG skiplang/semver semver tests",
                "PKG skiplang/cli cli build",
                "JOB compiler",
                "JOB compiler-tests",
                "JOB backend-regressions",
                "JOB skdb-wasm",
                "JOB skipruntime",
                "JOB skipruntime-bun",
                "JOB native-addon-unreleased",
                "JOB check-examples",
                "EXTRA_JOB tree-sitter-skip",
            ]
        )
    )
    out = render.render_circleci(spec, sel, REPO_ROOT)
    if yaml is None:
        assert "all-checks:" in out and "type: no-op" in out
        return

    doc = _parse_yaml(out, "circleci full")
    assert doc["version"] == 2.1
    assert "custom-checkout" in doc["commands"]
    assert "use-candidate-toolchain" in doc["commands"]

    jobs = doc["jobs"]
    assert jobs["all-checks"] == {"type": "no-op"}
    assert jobs["fast-checks"]["resource_class"] == "medium.gen2"
    assert jobs["fast-checks"]["environment"] == {"SKIP_CAPACITY": "3G"}
    assert jobs["check-ts"]["resource_class"] == "large.gen2"
    assert jobs["skdb"]["environment"]["SKARGO_JOBS"] == "8"
    assert jobs["compiler"]["resource_class"] == "xlarge.gen2"
    assert jobs["compiler"]["environment"] == {"SKIP_CAPACITY": "12G"}
    assert (
        jobs["backend-regressions"]["parallelism"] == "<< parameters.shards >>"
    )
    assert jobs["backend-regressions"]["parameters"]["shards"]["default"] == 2
    assert jobs["skip-package-build"]["resource_class"] == "medium.gen2"
    assert jobs["skip-package-build"]["environment"] == {"SKIP_CAPACITY": "3G"}
    assert (
        jobs["skip-package-tests"]["parameters"]["resource_class"]["default"]
        == "medium.gen2"
    )
    assert jobs["skip-package-tests"]["environment"] == {
        "SKIP_CAPACITY": "<< parameters.env_skip_capacity >>"
    }
    assert jobs["skip-package-tests"]["parameters"]["env_skip_capacity"] == {
        "type": "string",
        "default": "3G",
    }
    assert (
        jobs["skip-package-tests"]["parallelism"] == "<< parameters.shards >>"
    )
    assert jobs["skip-package-tests"]["parameters"]["shards"]["default"] == 1
    # Sidecars on skipruntime & skipruntime-bun
    for rt_job in ("skipruntime", "skipruntime-bun"):
        imgs = [d["image"] for d in jobs[rt_job]["docker"]]
        assert imgs == [
            "skiplabs/ci:latest",
            "cimg/postgres:17.0",
            "apache/kafka:4.1.1",
        ], imgs

    # Workflow wiring
    wf_jobs = doc["workflows"]["ci"]["jobs"]
    by_name = {}
    for item in wf_jobs:
        if isinstance(item, str):
            by_name[item] = {}
        else:
            k, v = next(iter(item.items()))
            if k in ("skip-package-tests", "skip-package-build"):
                by_name[v["name"]] = (k, v)
            else:
                by_name[k] = v

    # Candidate toolchain jobs depend on compiler and pass candidate_toolchain
    for cand_job in ("skdb", "skdb-wasm", "skipruntime", "skipruntime-bun"):
        assert by_name[cand_job]["candidate_toolchain"] is True
        assert "compiler" in by_name[cand_job]["requires"]
    # native-addon-unreleased builds its own toolchain in Docker -> no requires
    assert by_name["native-addon-unreleased"] == {}
    # skargo uses candidate_compiler + xlarge.gen2 + 2 shards + 8 test_jobs + 12G capacity
    tpl, skargo_cfg = by_name["skargo"]
    assert tpl == "skip-package-tests"
    assert skargo_cfg["candidate_compiler"] is True
    assert skargo_cfg["resource_class"] == "xlarge.gen2"
    assert skargo_cfg["shards"] == 2
    assert skargo_cfg["test_jobs"] == 8
    assert skargo_cfg["env_skip_capacity"] == "12G"
    assert skargo_cfg["requires"] == ["compiler"]
    # Regular package uses candidate_toolchain and inherits 3G default capacity
    tpl, semver_cfg = by_name["semver"]
    assert tpl == "skip-package-tests"
    assert semver_cfg["candidate_toolchain"] is True
    assert "env_skip_capacity" not in semver_cfg
    assert semver_cfg["requires"] == ["compiler"]
    tpl, cli_cfg = by_name["cli"]
    assert tpl == "skip-package-build"
    assert cli_cfg["candidate_toolchain"] is True
    # CircleCI ignores EXTRA_JOB
    assert "tree-sitter-skip" not in by_name
    # all-checks requires every scheduled job
    expected_reqs = {
        "fast-checks",
        "check-ts",
        "skdb",
        "skargo",
        "semver",
        "cli",
        "compiler",
        "compiler-tests",
        "backend-regressions",
        "skdb-wasm",
        "skipruntime",
        "skipruntime-bun",
        "native-addon-unreleased",
        "check-examples",
    }
    assert set(by_name["all-checks"]["requires"]) == expected_reqs

    # Empty selection emits bare `all-checks`
    empty_doc = _parse_yaml(
        render.render_circleci(
            spec, render.parse_selection("CANDIDATE=false"), REPO_ROOT
        ),
        "circleci empty",
    )
    assert empty_doc["workflows"]["ci"]["jobs"] == ["all-checks"]


def test_buildkite_render_all_features() -> None:
    spec = render.load_spec(SPEC_PATH)
    env_backup = dict(os.environ)
    try:
        os.environ.pop("CI_IMAGE_TAG", None)
        os.environ.pop("BUILDKITE_POSTGRES_IMAGE", None)
        os.environ.pop("BUILDKITE_KAFKA_IMAGE", None)
        os.environ.pop("BUILDKITE_BUILDKITD_IMAGE", None)
        os.environ.pop("BUILDKITE_PRE_SUBMODULE_CMD", None)
        os.environ.pop("BUILDKITE_WARDEN_REPO", None)
        os.environ.update(
            {
                "CI_IMAGE_PREFIX": "mirror.example/hub",
                "BUILDKITE_QUEUE_K8S": "k8s-q",
                "BUILDKITE_QUEUE_ARM64": "arm64-q",
                "BUILDKITE_RC_TINY": "tiny",
                "BUILDKITE_RC_SETUP": "setup",
                "BUILDKITE_RC_SMALL": "sm",
                "BUILDKITE_RC_MEDIUM": "md",
                "BUILDKITE_RC_LARGE": "lg",
                "BUILDKITE_RC_XLARGE": "xl",
                "BUILDKITE_RC_ARM64": "arm64",
                "BUILDKITE_DOCKERD_IMAGE": "reg.example/docker:dind",
                "BUILDKITE_DOCKERD_CONFIG_VOLUME": "dockerd-cfg",
                "BUILDKITE_SIDECAR_WORKSPACE_VOLUME": "workspace",
                "BUILDKITE_BUILDKITD_CONFIG_VOLUME": "buildkitd-cfg",
            }
        )

        step_list = []
        for name in (
            "fast-checks",
            "check-ts",
            "compiler",
            "compiler-tests",
            "backend-regressions",
            "skdb",
            "skdb-wasm",
            "skipruntime",
            "skipruntime-bun",
            "native-addon-unreleased",
            "check-examples",
        ):
            step_list.append(
                render._bk_job_step(
                    name, spec["JOBS"][name], spec, True, "mirror.example/hub"
                )
            )
        step_list.append(
            render._bk_pkg_step(
                "skiplang/skargo",
                "skargo",
                "tests",
                spec,
                True,
                "mirror.example/hub",
            )
        )
        step_list.append(
            render._bk_pkg_step(
                "skiplang/semver",
                "semver",
                "tests",
                spec,
                True,
                "mirror.example/hub",
            )
        )
        step_list.append(
            render._bk_pkg_step(
                "skiplang/cli",
                "cli",
                "build",
                spec,
                True,
                "mirror.example/hub",
            )
        )
        for extra in (
            "tree-sitter-skip",
            "check-ci-images",
        ):
            step_list.append(
                render._bk_job_step(
                    extra,
                    spec["EXTRA_JOBS"][extra],
                    spec,
                    False,
                    "mirror.example/hub",
                )
            )
        step_list.extend(
            render._bk_named_pipeline_steps(
                "docker-publish", spec, "mirror.example/hub"
            )
        )

        yaml_text = render.dump_yaml({"steps": step_list})
        if yaml is None:
            return
        doc = _parse_yaml(yaml_text, "buildkite full")
        by_key = {s["key"]: s for s in doc["steps"]}

        # Mirror prefix applied to images & sidecars & CURL_IMAGE
        assert (
            by_key["compiler"]["image"]
            == "mirror.example/hub/skiplabs/ci:latest"
        )
        assert (
            by_key["skdb"]["image"] == "mirror.example/hub/skiplabs/ci:latest"
        )
        assert (
            by_key["check-examples"]["env"]["CURL_IMAGE"]
            == "curlimages/curl:8.11.1"
        )
        # Sidecars inherit mirror prefix & PG env forwarded to main step
        sidecars = by_key["skipruntime"]["plugins"][0]["kubernetes"]["sidecars"]
        assert [c["image"] for c in sidecars] == [
            "mirror.example/hub/cimg/postgres:17.0",
            "mirror.example/hub/apache/kafka:4.1.1",
        ]
        # Service image_env overrides CI_IMAGE_PREFIX per service
        os.environ["BUILDKITE_POSTGRES_IMAGE"] = "reg.example/postgres:17"
        try:
            ovr_step = render._bk_job_step(
                "skipruntime",
                spec["JOBS"]["skipruntime"],
                spec,
                False,
                "mirror.example/hub",
            )
            ovr_sidecars = ovr_step["plugins"][0]["kubernetes"]["sidecars"]
            assert [c["image"] for c in ovr_sidecars] == [
                "reg.example/postgres:17",
                "mirror.example/hub/apache/kafka:4.1.1",
            ]
        finally:
            os.environ.pop("BUILDKITE_POSTGRES_IMAGE", None)
        # CI_IMAGE_TAG rewrites org-prefixed :latest images only
        os.environ["CI_IMAGE_TAG"] = "20261214-abcdef012345"
        try:
            tag_step = render._bk_job_step(
                "skipruntime",
                spec["JOBS"]["skipruntime"],
                spec,
                False,
                "mirror.example/hub",
            )
            assert (
                tag_step["image"]
                == "mirror.example/hub/skiplabs/ci:20261214-abcdef012345"
            )
            tag_sc = tag_step["plugins"][0]["kubernetes"]["sidecars"]
            assert [c["image"] for c in tag_sc] == [
                "mirror.example/hub/cimg/postgres:17.0",
                "mirror.example/hub/apache/kafka:4.1.1",
            ]
            tag_pkg = render._bk_pkg_step(
                "skiplang/cli",
                "cli",
                "build",
                spec,
                False,
                "mirror.example/hub",
            )
            assert (
                tag_pkg["image"]
                == "mirror.example/hub/skiplabs/ci:20261214-abcdef012345"
            )
            tag_ac = render._bk_all_checks_step(
                [], "ok", spec, "mirror.example/hub"
            )
            assert (
                tag_ac["image"]
                == "mirror.example/hub/skiplabs/ci:20261214-abcdef012345"
            )
        finally:
            os.environ.pop("CI_IMAGE_TAG", None)
        assert by_key["skipruntime"]["env"]["PGPASSWORD"] == "secret"
        # JUnit env wired to repo-relative test-results/
        assert (
            'MOCHA_FILE="$PWD/test-results/skipruntime.xml"'
            in by_key["skipruntime"]["command"]
        )
        assert (
            'PLAYWRIGHT_JUNIT_OUTPUT_NAME="$PWD/test-results/skdb-wasm.xml"'
            in by_key["skdb-wasm"]["command"]
        )
        # Absolute artifact paths are copied via EXIT trap into repo-relative dir
        assert by_key["backend-regressions"]["artifact_paths"] == [
            ".buildkite-artifacts/backend-regressions/**/*"
        ]
        assert (
            "/tmp/skc-backend-checks/runs"
            in by_key["backend-regressions"]["command"]
        )
        assert "trap '" in by_key["backend-regressions"]["command"]
        # Every artifact_path across all steps is relative (no leading `/`)
        for key, st in by_key.items():
            for ap in st.get("artifact_paths", []):
                assert not ap.startswith(
                    "/"
                ), f"{key}: absolute artifact_path {ap}"
        # native-addon-unreleased and check-examples run on K8s queue with dockerd sidecar
        for dk_key in ("native-addon-unreleased", "check-examples"):
            assert by_key[dk_key]["agents"] == {
                "queue": "k8s-q",
                "resource_class": "lg",
            }
            assert (
                by_key[dk_key]["env"]["DOCKER_HOST"] == "tcp://127.0.0.1:2375"
            )
            dk_sc = by_key[dk_key]["plugins"][0]["kubernetes"]["sidecars"][0]
            assert dk_sc["name"] == "dockerd"
            assert dk_sc["image"] == "reg.example/docker:dind"
            assert dk_sc["securityContext"] == {"privileged": True}
            assert "--config-file=/etc/docker/daemon.json" in dk_sc["args"]
            mount_names = [m["name"] for m in dk_sc["volumeMounts"]]
            assert mount_names == ["workspace", "workspace", "dockerd-cfg"]
            assert dk_sc["env"] == [
                {
                    "name": "POD_NAME",
                    "valueFrom": {"fieldRef": {"fieldPath": "metadata.name"}},
                }
            ]
        # Without BUILDKITE_SIDECAR_WORKSPACE_VOLUME, no workspace mounts or POD_NAME env
        saved_ws = os.environ.pop("BUILDKITE_SIDECAR_WORKSPACE_VOLUME", None)
        try:
            no_ws_step = render._bk_job_step(
                "check-examples",
                spec["JOBS"]["check-examples"],
                spec,
                False,
                "mirror.example/hub",
            )
            no_ws_sc = no_ws_step["plugins"][0]["kubernetes"]["sidecars"][0]
            assert [m["name"] for m in no_ws_sc["volumeMounts"]] == [
                "dockerd-cfg"
            ]
            assert "env" not in no_ws_sc
        finally:
            if saved_ws is not None:
                os.environ["BUILDKITE_SIDECAR_WORKSPACE_VOLUME"] = saved_ws
        # docker-publish runs on K8s/arm64 queues with rootless buildkitd sidecar
        assert by_key["docker-publish-amd64"]["agents"] == {
            "queue": "k8s-q",
            "resource_class": "lg",
        }
        assert by_key["docker-publish-arm64"]["agents"] == {
            "queue": "arm64-q",
            "resource_class": "arm64",
        }
        assert by_key["docker-publish-merge"]["agents"] == {
            "queue": "k8s-q",
            "resource_class": "sm",
        }
        for arch_key in ("docker-publish-amd64", "docker-publish-arm64"):
            assert (
                by_key[arch_key]["env"]["BUILDKIT_HOST"]
                == "tcp://localhost:1234"
            )
            bk_sc = by_key[arch_key]["plugins"][0]["kubernetes"]["sidecars"][0]
            assert bk_sc["name"] == "buildkitd"
            assert (
                bk_sc["image"]
                == "mirror.example/hub/moby/buildkit:v0.33.1-rootless"
            )
            assert "--config" in bk_sc["args"]
            assert bk_sc["volumeMounts"] == [
                {
                    "name": "buildkitd-cfg",
                    "mountPath": "/etc/buildkit",
                    "readOnly": True,
                }
            ]
            assert (
                "docker buildx create --name ci-buildkit --driver remote"
                in by_key[arch_key]["command"]
            )
        for pub_key in (
            "docker-publish-amd64",
            "docker-publish-arm64",
            "docker-publish-merge",
        ):
            assert "DOCKER_CONFIG=$(mktemp -d)" in by_key[pub_key]["command"]
            assert "docker logout" in by_key[pub_key]["command"]
        assert "--flat" not in by_key["docker-publish-merge"]["command"]
        assert (
            ".buildkite-artifacts/docker-meta"
            in by_key["docker-publish-merge"]["command"]
        )
        # Package jobs carry gen2 SKIP_CAPACITY without capping skargo's xlarge
        assert by_key["semver"]["env"] == {"SKIP_CAPACITY": "3G"}
        assert by_key["cli"]["env"] == {"SKIP_CAPACITY": "3G"}
        assert by_key["skargo"]["env"] == {"SKIP_CAPACITY": "12G"}
        assert by_key["fast-checks"]["env"] == {"SKIP_CAPACITY": "3G"}
        # skargo package step uses 2 parallel shards with (%n/%t) label
        assert by_key["skargo"]["parallelism"] == 2
        assert by_key["skargo"]["label"] == ":package: skargo (%n/%t)"
        assert "--jobs 8" in by_key["skargo"]["command"]
        assert "parallelism" not in by_key["semver"]
    finally:
        os.environ.clear()
        os.environ.update(env_backup)


def test_diff_jobs_granularity() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        (tmp_path / "ci").mkdir()
        spec_src = SPEC_PATH.read_text()
        (tmp_path / "ci/spec.py").write_text(spec_src)
        (tmp_path / "ci/render.py").write_text(
            (CI_DIR / "render.py").read_text()
        )

        env = {
            **os.environ,
            "GIT_AUTHOR_NAME": "test",
            "GIT_AUTHOR_EMAIL": "test@example.com",
            "GIT_COMMITTER_NAME": "test",
            "GIT_COMMITTER_EMAIL": "test@example.com",
        }
        subprocess.run(
            ["git", "init", "-q", "-b", "main"],
            cwd=tmp_path,
            check=True,
            env=env,
        )
        subprocess.run(["git", "add", "ci"], cwd=tmp_path, check=True, env=env)
        subprocess.run(
            ["git", "commit", "-q", "-m", "base"],
            cwd=tmp_path,
            check=True,
            env=env,
        )

        def commit_spec(contents: str, msg: str) -> list[str]:
            subprocess.run(
                ["git", "checkout", "-q", "-B", "case", "main"],
                cwd=tmp_path,
                check=True,
                env=env,
            )
            (tmp_path / "ci/spec.py").write_text(contents)
            subprocess.run(
                ["git", "commit", "-q", "-am", msg],
                cwd=tmp_path,
                check=True,
                env=env,
            )
            return subprocess.check_output(
                [sys.executable, "ci/render.py", "--diff-jobs", "main"],
                cwd=tmp_path,
                text=True,
            ).splitlines()

        # 1. Editing one job returns only that job (and ignores dirty worktree)
        edited = spec_src.replace(
            '"timeout_minutes": 45,', '"timeout_minutes": 50,', 1
        )
        assert edited != spec_src
        out = commit_spec(edited, "edit backend-regressions")
        assert out == ["backend-regressions"], out
        (tmp_path / "ci/spec.py").write_text("NOT_COMMITTED = 1\n")
        out_dirty = subprocess.check_output(
            [sys.executable, "ci/render.py", "--diff-jobs", "main"],
            cwd=tmp_path,
            text=True,
        ).splitlines()
        assert out_dirty == ["backend-regressions"], out_dirty
        subprocess.run(
            ["git", "checkout", "--", "ci/spec.py"],
            cwd=tmp_path,
            check=True,
            env=env,
        )

        # 2. Editing a service returns only jobs that use that service
        edited_svc = spec_src.replace(
            "cimg/postgres:17.0", "cimg/postgres:17.1", 1
        )
        assert edited_svc != spec_src
        assert commit_spec(edited_svc, "edit postgres") == [
            "skipruntime",
            "skipruntime-bun",
        ]

        # 3. Editing a cache returns only jobs that use that cache
        edited_cache = spec_src.replace(
            '"skdb-bin-cache-restore"', '"skdb-bin-cache-restore-v2"', 1
        )
        assert edited_cache != spec_src
        assert commit_spec(edited_cache, "edit skdb-bin cache") == [
            "skdb",
            "skdb-wasm",
        ]

        # 4. Editing SIZES returns wildcard `*`
        edited_sizes = spec_src.replace(
            '"small": {"circleci": "small"', '"small": {"circleci": "medium"', 1
        )
        assert edited_sizes != spec_src
        assert commit_spec(edited_sizes, "edit SIZES") == ["*"]

        # 5. Editing both PIPELINE and NAMED_PIPELINES emits BOTH `*` and `extra:docker-publish`
        edited_both = spec_src.replace(
            '"main_message": "All main checks completed"',
            '"main_message": "All main checks done"',
            1,
        ).replace(
            '"key": "docker-publish-merge"',
            '"key": "docker-publish-merge-v2"',
            1,
        )
        both_out = commit_spec(edited_both, "edit pipeline and docker-publish")
        assert "*" in both_out and "extra:docker-publish" in both_out, both_out

        # 6. Editing WORKSPACE candidate_install_command emits `workspace:install`
        edited_ws = spec_src.replace(
            "bin/ci_install_candidate_toolchain.sh skiplang/compiler/stage0",
            "bin/ci_install_candidate_toolchain.sh skiplang/compiler/stage0 --v2",
            1,
        )
        assert edited_ws != spec_src
        ws_out = commit_spec(
            edited_ws, "edit workspace candidate_install_command"
        )
        assert "workspace:install" in ws_out, ws_out

        # 7. Type-strict diff detects bool vs int change (True vs 1)
        edited_type = spec_src.replace(
            '"submodules": False,', '"submodules": 0,', 1
        )
        assert edited_type != spec_src
        type_out = commit_spec(edited_type, "bool vs int change")
        assert type_out, "bool -> int change must not be treated as equal"

        # 8. External --spec auto-detects repo root for --diff-jobs
        ext_out = subprocess.check_output(
            [
                sys.executable,
                str(CI_DIR / "render.py"),
                "--spec",
                str(tmp_path / "ci/spec.py"),
                "--diff-jobs",
                "main",
            ],
            cwd=REPO_ROOT,
            text=True,
        ).splitlines()
        assert ext_out == type_out, (ext_out, type_out)


def test_yaml_serializer_edge_cases() -> None:
    sample = {
        "leading_space_block": "  indented\nline2\n",
        "leading_space_strip": "  indented\nline2",
        "leading_blank_then_indented": "\n  indented\nline2\n",
        "multi_trailing_newlines": "line1\n\n",
        "only_newline": "\n",
        "only_newlines": "\n\n",
        "cr_in_multiline": "line1\r\nline2\n",
        "control_chars": "a\x00b\x0bc\x0cd\x1be\u2028f\u2029g",
        "key\nwith\nnewlines": "val",
        "nested_lists": [[1, 2], ["x\ny", "  z"], []],
        "booleans_as_str": ["true", "false", "yes", "no", "null", "5432", "0"],
        "yaml11_scalars": [
            "=",
            "1:30",
            "12:34:56",
            "1_000",
            "0b101",
            "0777",
            ".5",
            "1.",
            "2026-01-01",
            ".inf",
            "-.inf",
            ".nan",
        ],
        "templates": ["<< parameters.dir >>", '{{ checksum "/tmp/k" }}'],
        "specials": ["a: b", "#comment", "-dash", "plain_ok"],
        "empty_dict": {},
        "empty_list": [],
    }
    dumped = render.dump_yaml(sample)
    if yaml is not None:
        assert yaml.safe_load(dumped) == sample, dumped
        assert (
            yaml.safe_load(render.dump_yaml("root\nwith\nnewline"))
            == "root\nwith\nnewline"
        )


def test_parse_selection_and_list_images_edge_cases() -> None:
    # Reject malformed selector lines and unsafe package dirs
    for bad in (
        "JOB",
        "PKG only_two",
        "EXTRA_JOB a b",
        "PKG skiplang/p$(id) p tests",
        "PKG ../escape esc tests",
    ):
        try:
            render.parse_selection(bad)
        except ValueError:
            pass
        else:
            raise AssertionError(f"Expected ValueError for {bad!r}")

    # list_images includes all_checks.image, buildkite_image_env, untagged bootstrap
    # images, and ignores inline comments
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        (tmp_path / "boot.yml").write_text(
            'image: "acme/boot-untagged"\n'
            'image: "acme/boot-real:v1" # acme/commented:v1\n'
            "# acme/full-comment:v1\n",
            encoding="utf-8",
        )
        syn_spec = {
            "PIPELINE": {
                "default_image": "acme/default:latest",
                "image_org_prefix": "acme/",
                "buildkite_bootstrap": "boot.yml",
                "all_checks": {"image": "acme/gate:latest"},
            },
            "JOBS": {
                "j1": {
                    "buildkite_image_env": {"HELPER_IMG": "acme/env-img:1.0"},
                }
            },
        }
        imgs = render.list_images(syn_spec, tmp_path)
        assert imgs == [
            "boot-real",
            "boot-untagged",
            "default",
            "env-img",
            "gate",
        ], imgs


def test_docker_publish_arches_run_in_parallel() -> None:
    spec = render.load_spec(SPEC_PATH)
    groups = {
        s["key"]: s.get("concurrency_group")
        for s in spec["NAMED_PIPELINES"]["docker-publish"]["steps"]
        if "concurrency_group" in s
    }
    assert groups["docker-publish-amd64"] != groups["docker-publish-arm64"]
    assert groups["docker-publish-merge"] != groups["docker-publish-amd64"]


def test_circleci_shards_and_candidate_params_compose() -> None:
    spec = render.load_spec(SPEC_PATH)
    job = dict(spec["JOBS"]["backend-regressions"])
    job["candidate_toolchain"] = True
    cc_job = render._circleci_job_def(job, spec)
    assert set(cc_job["parameters"].keys()) == {"shards", "candidate_toolchain"}


def test_circleci_pkg_override_preserves_candidate_toolchain() -> None:
    spec = render.load_spec(SPEC_PATH)
    spec["PACKAGE_MODES"]["tests"]["overrides"]["skiplang/semver"] = {
        "test_jobs": 4,
    }
    sel = render.parse_selection(
        "CANDIDATE=true\nPKG skiplang/semver semver tests\n"
    )
    out = render.render_circleci(spec, sel, REPO_ROOT)
    if yaml is not None:
        doc = yaml.safe_load(out)
        wf = doc["workflows"]["ci"]["jobs"]
        semver = [
            j["skip-package-tests"]
            for j in wf
            if isinstance(j, dict) and "skip-package-tests" in j
        ][0]
        assert semver["test_jobs"] == 4
        assert semver["candidate_toolchain"] is True
        assert semver["requires"] == ["compiler"]


def test_buildkite_main_push_guards_and_ordering() -> None:
    real_spec = render.load_spec(SPEC_PATH)
    # Build a synthetic main_push spec copy to keep exercising renderer
    # ordering guards even when main_push auto-publish/post-merge jobs are off.
    spec = copy.deepcopy(real_spec)
    spec["EXTRA_JOBS"]["post-merge-hook"] = {
        "label": "post-merge-hook",
        "image": "skiplabs/skip:latest",
        "size": "setup",
        "submodules": False,
        "timeout_minutes": 10,
        "steps": [{"name": "hook", "command": "true"}],
    }
    spec["PIPELINE"]["main_push"] = {
        "branch": "main",
        "extra_pipelines": [
            {
                "trigger_extra_job": "docker-publish",
                "pipeline": "docker-publish",
                "gate_key": "docker-publish-merge",
            }
        ],
        "post_merge_extra_jobs": ["post-merge-hook"],
        "skip_post_merge_sources": ["schedule"],
    }
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        for rel in (
            "ci/spec.py",
            "ci/render.py",
            "bin/ci_select_jobs.sh",
            "package.json",
            "skiplang/semver/Skargo.toml",
        ):
            dst = tmp_path / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text((REPO_ROOT / rel).read_text())
        os.chmod(tmp_path / "bin/ci_select_jobs.sh", 0o755)
        (tmp_path / "Dockerfile").write_text("FROM scratch\n")
        (tmp_path / "README.md").write_text("hi\n")

        git_env = {
            **os.environ,
            "GIT_AUTHOR_NAME": "test",
            "GIT_AUTHOR_EMAIL": "test@example.com",
            "GIT_COMMITTER_NAME": "test",
            "GIT_COMMITTER_EMAIL": "test@example.com",
        }
        subprocess.run(
            ["git", "init", "-q", "-b", "main"],
            cwd=tmp_path,
            check=True,
            env=git_env,
        )
        subprocess.run(
            ["git", "add", "-A"], cwd=tmp_path, check=True, env=git_env
        )
        subprocess.run(
            ["git", "commit", "-q", "-m", "base"],
            cwd=tmp_path,
            check=True,
            env=git_env,
        )
        base_sha = subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=tmp_path, text=True
        ).strip()

        # Commit 1 touches Dockerfile, commit 2 touches README.md
        (tmp_path / "Dockerfile").write_text("FROM scratch\nLABEL x=1\n")
        subprocess.run(
            ["git", "commit", "-q", "-am", "touch Dockerfile"],
            cwd=tmp_path,
            check=True,
            env=git_env,
        )
        (tmp_path / "README.md").write_text("hi2\n")
        subprocess.run(
            ["git", "commit", "-q", "-am", "touch README"],
            cwd=tmp_path,
            check=True,
            env=git_env,
        )

        env_backup = os.environ.copy()
        try:
            # 1. Fork PR from branch `main` MUST NOT enter main_push!
            os.environ["BUILDKITE_BRANCH"] = "main"
            os.environ["BUILDKITE_PULL_REQUEST"] = "123"
            os.environ["BUILDKITE_SOURCE"] = "webhook"
            os.environ.pop("_PIPELINE_RUNTYPE", None)
            os.environ.pop("CI_BEFORE_COMMIT", None)
            pr_yaml = render.render_buildkite(
                spec, tmp_path, base_override=base_sha
            )
            if yaml is not None:
                pr_doc = _parse_yaml(pr_yaml, "fork pr from main")
                pr_keys = {s["key"] for s in pr_doc["steps"]}
                assert "post-merge-hook" not in pr_keys, pr_keys
                assert "docker-publish-merge" not in pr_keys, pr_keys
                assert "all-checks" in pr_keys

            # Even without base_override, BUILDKITE_PULL_REQUEST=123 stays out of main_push
            subprocess.run(
                ["git", "update-ref", "refs/remotes/origin/main", base_sha],
                cwd=tmp_path,
                check=True,
                env=git_env,
            )
            pr_yaml2 = render.render_buildkite(spec, tmp_path)
            if yaml is not None:
                pr_doc2 = _parse_yaml(pr_yaml2, "fork pr no override")
                pr_keys2 = {s["key"] for s in pr_doc2["steps"]}
                assert "post-merge-hook" not in pr_keys2, pr_keys2
                assert "docker-publish-merge" not in pr_keys2, pr_keys2

            # 2. Scheduled build on main without _PIPELINE_RUNTYPE skips both publish and sync
            os.environ["BUILDKITE_PULL_REQUEST"] = "false"
            os.environ["BUILDKITE_SOURCE"] = "schedule"
            os.environ["CI_BEFORE_COMMIT"] = base_sha
            sched_yaml = render.render_buildkite(spec, tmp_path)
            if yaml is not None:
                sched_doc = _parse_yaml(sched_yaml, "scheduled main")
                sched_keys = {s["key"] for s in sched_doc["steps"]}
                assert sched_keys == {"all-checks"}, sched_keys

            # 3. Multi-commit main push with CI_BEFORE_COMMIT schedules docker-publish
            #    AND makes post-merge-hook depend on docker-publish-merge
            os.environ["BUILDKITE_SOURCE"] = "webhook"
            os.environ["CI_BEFORE_COMMIT"] = base_sha
            main_yaml = render.render_buildkite(spec, tmp_path)
            if yaml is not None:
                main_doc = _parse_yaml(main_yaml, "main multi-commit push")
                by_key = {s["key"]: s for s in main_doc["steps"]}
                assert "docker-publish-merge" in by_key, by_key.keys()
                assert "post-merge-hook" in by_key, by_key.keys()
                assert "docker-publish-merge" in by_key["post-merge-hook"].get(
                    "depends_on", []
                ), by_key["post-merge-hook"]

            # 4. Default spec emits only all-checks on main push
            real_main_yaml = render.render_buildkite(real_spec, tmp_path)
            if yaml is not None:
                real_main_doc = _parse_yaml(real_main_yaml, "default main")
                assert {s["key"] for s in real_main_doc["steps"]} == {
                    "all-checks"
                }
        finally:
            os.environ.clear()
            os.environ.update(env_backup)


def test_buildkite_pre_submodule_cmd() -> None:
    if yaml is None:
        return
    spec = render.load_spec(SPEC_PATH)
    env_backup = dict(os.environ)
    orig_selector = render.run_selector
    try:
        os.environ.update(
            {
                "BUILDKITE_QUEUE_K8S": "k8s-q",
                "BUILDKITE_QUEUE_ARM64": "arm64-q",
                "BUILDKITE_RC_SMALL": "sm",
                "BUILDKITE_RC_LARGE": "lg",
                "BUILDKITE_RC_ARM64": "arm64",
                "BUILDKITE_PRE_SUBMODULE_CMD": (
                    "git config --global url.https://example.invalid/.insteadOf "
                    "https://github.com/"
                ),
                "BUILDKITE_BRANCH": "feat",
                "BUILDKITE_PULL_REQUEST": "false",
                "_PIPELINE_RUNTYPE": "",
            }
        )
        render.run_selector = lambda *a, **kw: render.parse_selection(
            "JOB compiler\nPKG skiplang/skjson skjson tests\n"
        )
        parsed = _parse_yaml(
            render.render_buildkite(spec, REPO_ROOT), "pre-submodule-pr"
        )
        by_key = {s["key"]: s for s in parsed["steps"]}
        for key in ("compiler", "skjson"):
            cmd = by_key[key]["command"]
            pre_idx = cmd.index("url.https://example.invalid/.insteadOf")
            sub_idx = cmd.index("git submodule update --init")
            assert pre_idx < sub_idx, key

        os.environ["_PIPELINE_RUNTYPE"] = "docker-publish"
        dp = _parse_yaml(
            render.render_buildkite(spec, REPO_ROOT), "pre-submodule-dp"
        )
        dp_by_key = {s["key"]: s for s in dp["steps"]}
        for key in ("docker-publish-amd64", "docker-publish-arm64"):
            cmd = dp_by_key[key]["command"]
            pre_idx = cmd.index("url.https://example.invalid/.insteadOf")
            sub_idx = cmd.index(
                "git submodule update --init --depth=1 "
                "skiplang/compiler/bootstrap skiplang/prelude/libbacktrace"
            )
            assert pre_idx < sub_idx, key
        assert (
            "url.https://example.invalid/"
            not in dp_by_key["check-ci-images"]["command"]
        )
    finally:
        render.run_selector = orig_selector
        os.environ.clear()
        os.environ.update(env_backup)


def test_package_mode_env_and_overrides() -> None:
    """Package mode templates forward env and allow per-package overrides."""
    synthetic = {
        "PIPELINE": {
            "default_image": "acme/runner:1",
            "all_checks": {"key": "gate", "size": "med"},
        },
        "SIZES": {
            "med": {"circleci": "medium.gen2", "buildkite_rc_env": "BK_MED"},
            "xl": {"circleci": "xlarge.gen2", "buildkite_rc_env": "BK_XL"},
        },
        "JOBS": {},
        "PACKAGE_MODES": {
            "build": {
                "job": "pkg-build",
                "image": "acme/runner:1",
                "size": "med",
                "env": {"HEAP_LIMIT": "3G"},
                "timeout_minutes": 10,
                "circleci_step_name": "Build << parameters.dir >>",
                "circleci_command": "build '<< parameters.dir >>'",
                "buildkite_command": "build {dir_q}",
            },
            "tests": {
                "job": "pkg-tests",
                "image": "acme/runner:1",
                "size": "med",
                "env": {"HEAP_LIMIT": "3G", "STATIC_VAR": "on"},
                "timeout_minutes": 10,
                "circleci_step_name": "Test << parameters.dir >>",
                "circleci_command": "test '<< parameters.dir >>'",
                "buildkite_command": "test {dir_q}",
                "overrides": {
                    "pkgs/heavy": {
                        "size": "xl",
                        "env": {"HEAP_LIMIT": "12G"},
                    }
                },
            },
        },
    }
    sel = render.parse_selection(
        "CANDIDATE=false\n"
        "PKG pkgs/light light tests\n"
        "PKG pkgs/heavy heavy tests\n"
        "PKG pkgs/lib lib build\n"
    )
    cc_yaml = render.render_circleci(synthetic, sel, REPO_ROOT)
    if yaml is not None:
        doc = _parse_yaml(cc_yaml, "pkg env circleci")
        assert doc["jobs"]["pkg-build"]["environment"] == {"HEAP_LIMIT": "3G"}
        assert "env_heap_limit" not in doc["jobs"]["pkg-build"]["parameters"]
        assert doc["jobs"]["pkg-tests"]["environment"] == {
            "HEAP_LIMIT": "<< parameters.env_heap_limit >>",
            "STATIC_VAR": "on",
        }
        assert doc["jobs"]["pkg-tests"]["parameters"]["env_heap_limit"] == {
            "type": "string",
            "default": "3G",
        }
        wf = {
            next(iter(item.values()))["name"]: next(iter(item.values()))
            for item in doc["workflows"]["ci"]["jobs"]
            if isinstance(item, dict) and "gate" not in item
        }
        assert "env_heap_limit" not in wf["light"]
        assert wf["heavy"]["env_heap_limit"] == "12G"
        assert wf["heavy"]["resource_class"] == "xlarge.gen2"

    bk_light = render._bk_pkg_step(
        "pkgs/light", "light", "tests", synthetic, False, ""
    )
    bk_heavy = render._bk_pkg_step(
        "pkgs/heavy", "heavy", "tests", synthetic, False, ""
    )
    bk_lib = render._bk_pkg_step(
        "pkgs/lib", "lib", "build", synthetic, False, ""
    )
    assert bk_light["env"] == {"HEAP_LIMIT": "3G", "STATIC_VAR": "on"}
    assert bk_heavy["env"] == {"HEAP_LIMIT": "12G", "STATIC_VAR": "on"}
    assert bk_lib["env"] == {"HEAP_LIMIT": "3G"}


def test_package_mode_shards_circleci_and_buildkite() -> None:
    spec = render.load_spec(SPEC_PATH)
    spec["PACKAGE_MODES"]["tests"]["supports_shards"] = True
    spec["PACKAGE_MODES"]["tests"]["shards_description"] = "Parallel shards."
    spec["PACKAGE_MODES"]["tests"]["overrides"]["skiplang/semver"] = {
        "shards": 3,
    }
    sel = render.parse_selection(
        "\n".join(
            [
                "CANDIDATE=false",
                "PKG skiplang/semver semver tests",
                "PKG skiplang/cli cli tests",
            ]
        )
    )
    cc_out = render.render_circleci(spec, sel, REPO_ROOT)
    if yaml is not None:
        cc_doc = _parse_yaml(cc_out, "circleci pkg shards")
        tpl_job = cc_doc["jobs"]["skip-package-tests"]
        assert tpl_job["parallelism"] == "<< parameters.shards >>"
        assert tpl_job["parameters"]["shards"] == {
            "description": "Parallel shards.",
            "type": "integer",
            "default": 1,
        }
        assert "parallelism" not in cc_doc["jobs"]["skip-package-build"]

        wf = {
            j["skip-package-tests"]["name"]: j["skip-package-tests"]
            for j in cc_doc["workflows"]["ci"]["jobs"]
            if isinstance(j, dict) and "skip-package-tests" in j
        }
        assert wf["semver"]["shards"] == 3
        assert "shards" not in wf["cli"]

    bk_sharded = render._bk_pkg_step(
        "skiplang/semver", "semver", "tests", spec, False, ""
    )
    assert bk_sharded["parallelism"] == 3
    assert bk_sharded["label"].endswith(" (%n/%t)")

    bk_unsharded = render._bk_pkg_step(
        "skiplang/cli", "cli", "tests", spec, False, ""
    )
    assert "parallelism" not in bk_unsharded
    assert "(%n/%t)" not in bk_unsharded["label"]


def test_buildkite_warden_checkout() -> None:
    spec = render.load_spec(SPEC_PATH)
    old = os.environ.get("BUILDKITE_WARDEN_REPO")
    os.environ["BUILDKITE_WARDEN_REPO"] = "acme/widget"
    try:
        steps = [
            render._bk_job_step(
                "fast-checks", spec["JOBS"]["fast-checks"], spec, False, ""
            ),
            render._bk_all_checks_step(["fast-checks"], "ok", spec, ""),
        ]
        render._bk_apply_warden_checkout(steps, "all-checks")
        fc, ac = steps
        assert fc["env"]["BUILDKITE_SKIP_CHECKOUT"] == "true"
        assert "X_PRIVATE_ACCESS_STAGING" in fc["secrets"]
        assert "/opt/ci-tools/bin/warden-cli github" in fc["command"]
        assert "--repository widget" in fc["command"]
        assert "https://github.com/acme/widget.git" in fc["command"]
        assert (
            "http.https://github.com/acme/widget.git.extraHeader="
            in fc["command"]
        )
        assert ac["env"]["BUILDKITE_SKIP_CHECKOUT"] == "true"
        assert "secrets" not in ac
        assert "warden-cli" not in ac["command"]
    finally:
        if old is None:
            os.environ.pop("BUILDKITE_WARDEN_REPO", None)
        else:
            os.environ["BUILDKITE_WARDEN_REPO"] = old


def main() -> int:
    tests = [
        test_render_is_repo_agnostic,
        test_render_synthetic_non_skip_spec,
        test_package_mode_env_and_overrides,
        test_buildkite_main_push_guards_and_ordering,
        test_circleci_shards_and_candidate_params_compose,
        test_circleci_pkg_override_preserves_candidate_toolchain,
        test_package_mode_shards_circleci_and_buildkite,
        test_spec_is_pure_literals,
        test_list_images,
        test_circleci_render_parity,
        test_buildkite_render_all_features,
        test_diff_jobs_granularity,
        test_yaml_serializer_edge_cases,
        test_parse_selection_and_list_images_edge_cases,
        test_docker_publish_arches_run_in_parallel,
        test_buildkite_pre_submodule_cmd,
        test_buildkite_warden_checkout,
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_render.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
