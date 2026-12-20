#!/usr/bin/env python3
"""Unit tests for .buildkite/generate_docker_publish.py and bin/ci_acr_login.sh."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile

import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_docker_publish as gdp  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parent.parent


def _git(cwd: Path, *args: str) -> None:
    env = {
        **os.environ,
        "GIT_AUTHOR_NAME": "test",
        "GIT_AUTHOR_EMAIL": "test@example.com",
        "GIT_COMMITTER_NAME": "test",
        "GIT_COMMITTER_EMAIL": "test@example.com",
    }
    subprocess.run(
        ["git", *args],
        cwd=cwd,
        env=env,
        check=True,
        capture_output=True,
        text=True,
    )


def _commit_file(repo: Path, rel: str, content: str, msg: str) -> None:
    p = repo / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content, encoding="utf-8")
    _git(repo, "add", rel)
    _git(repo, "commit", "-q", "-m", msg)


def test_entrypoint_yaml() -> None:
    yml = (REPO_ROOT / ".buildkite/docker-publish.yml").read_text(
        encoding="utf-8"
    )
    doc = yaml.safe_load(yml)
    assert doc["agents"]["queue"] == gdp.QUEUE
    assert len(doc["steps"]) == 1
    setup = doc["steps"][0]
    assert setup["key"] == "setup"
    assert setup["env"]["BUILDKITE_SKIP_CHECKOUT"] == "true"
    assert setup["secrets"] == {gdp.WARDEN_SECRET: gdp.WARDEN_SECRET}
    assert "No Docker image inputs changed." in setup["command"]
    assert "generate_docker_publish.py" in setup["command"]


def test_path_filtering_and_force_modes() -> None:
    saved_env = {
        k: os.environ.pop(k, None)
        for k in (
            "SKIP_DOCKER_PUBLISH_FORCE",
            "BUILDKITE_REBUILT_FROM_BUILD_ID",
            "BUILDKITE_SOURCE",
        )
    }
    try:
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            _git(repo, "init", "-q", "-b", "main")
            _commit_file(repo, "README.md", "init\n", "init")

            # Root commit has no HEAD~1 -> fail safe to True.
            assert gdp.should_publish(repo) is True

            # Non-Docker changes must not trigger a publish.
            for rel in (
                "README.md",
                "skiplang/prelude/tests/a.sk",
                "skiplang/prelude/runtime/tests/a.c",
                "skiplang/prelude/ts/a.ts",
                "skiplang/prelude/README.md",
                "examples/blogger/index.ts",
            ):
                _commit_file(repo, rel, f"change {rel}\n", f"touch {rel}")
                assert (
                    gdp.should_publish(repo) is False
                ), f"{rel} should not trigger publish"

            # Force triggers override unchanged diff.
            assert gdp.should_publish(repo, force=True) is True
            os.environ["SKIP_DOCKER_PUBLISH_FORCE"] = "1"
            assert gdp.should_publish(repo) is True
            del os.environ["SKIP_DOCKER_PUBLISH_FORCE"]

            os.environ["BUILDKITE_REBUILT_FROM_BUILD_ID"] = "prev-build"
            assert gdp.should_publish(repo) is True
            del os.environ["BUILDKITE_REBUILT_FROM_BUILD_ID"]

            os.environ["BUILDKITE_SOURCE"] = "ui"
            assert gdp.should_publish(repo) is True
            del os.environ["BUILDKITE_SOURCE"]

            # Docker input changes must trigger a publish.
            for rel in (
                "Dockerfile",
                "skiplang/Dockerfile",
                "sql/Dockerfile",
                "docker-bake.hcl",
                ".dockerignore",
                "bin/apt-install.sh",
                "bin/ci_docker_publish.sh",
                "bin/ci_acr_login.sh",
                "skiplang/compiler/Makefile",
                "skiplang/prelude/src/core/x.sk",
                ".buildkite/docker-publish.yml",
                ".buildkite/generate_docker_publish.py",
            ):
                _commit_file(repo, rel, f"change {rel}\n", f"touch {rel}")
                assert (
                    gdp.should_publish(repo) is True
                ), f"{rel} should trigger publish"
    finally:
        for k, v in saved_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


def test_generated_steps_and_yaml_roundtrip() -> None:
    doc = gdp.generate_pipeline(REPO_ROOT, force=True)
    rendered = gdp.dump_yaml(doc)
    parsed = yaml.safe_load(rendered)
    steps = {s["key"]: s for s in parsed["steps"]}
    assert list(steps.keys()) == ["build-amd64", "build-arm64", "merge"]

    for arch, rclass, plat in (
        ("amd64", "cpu-8x32gi", "linux/amd64"),
        ("arm64", "arm-8x16gi", "linux/arm64"),
    ):
        s = steps[f"build-{arch}"]
        assert s["agents"]["resource_class"] == rclass
        assert s["agents"]["queue"] == gdp.QUEUE
        assert s["env"]["BUILDKITE_SKIP_CHECKOUT"] == "true"
        assert s["env"]["BUILDKIT_HOST"] == "tcp://localhost:1234"
        assert "DOCKER_HOST" not in s["env"]
        assert s["env"]["AZURE_TENANT_ID"] == gdp.AZURE_TENANT_ID
        assert s["secrets"] == {gdp.WARDEN_SECRET: gdp.WARDEN_SECRET}
        assert s["artifact_paths"] == [f"{gdp.META_ARTIFACT_DIR}/{arch}.json"]

        sidecars = s["plugins"][0]["kubernetes"]["sidecars"]
        assert len(sidecars) == 1
        assert sidecars[0]["name"] == "buildkitd"
        assert sidecars[0]["image"] == gdp.BUILDKITD_IMAGE
        assert sidecars[0]["securityContext"]["runAsUser"] == 1000
        assert "privileged" not in sidecars[0]["securityContext"]

        cmd = s["command"]
        assert "DOCKER_CONFIG=$(mktemp -d)" in cmd
        assert "trap 'rm -rf \"$DOCKER_CONFIG\"' EXIT" in cmd
        assert "--repository skip --perm contents:read" in cmd
        assert "--repository skiplang-bootstrap --perm contents:read" in cmd
        assert (
            "bin/ci_acr_login.sh --registry mistralaishared.azurecr.io" in cmd
        )
        assert (
            'docker buildx create --name ci-buildkit --driver remote "$BUILDKIT_HOST" --use'
            in cmd
        )
        assert (
            "bin/ci_docker_publish.sh build-arch "
            "--target ci-image:latest --target skip:core "
            "--image mistralaishared.azurecr.io/skip/ci "
            f"{arch} {plat} {gdp.META_ARTIFACT_DIR}/{arch}.json"
        ) in cmd

    merge = steps["merge"]
    assert merge["depends_on"] == ["build-amd64", "build-arm64"]
    assert merge["agents"]["resource_class"] == "x86-2x4gi"
    assert "sidecars" not in merge["plugins"][0]["kubernetes"]
    assert merge["plugins"][0]["kubernetes"]["podSpecPatch"] == {
        "containers": [{"name": "container-0", "imagePullPolicy": "Always"}]
    }
    mcmd = merge["command"]
    assert "DOCKER_CONFIG=$(mktemp -d)" in mcmd
    assert "trap 'rm -rf \"$DOCKER_CONFIG\"' EXIT" in mcmd
    assert "--flat" not in mcmd
    assert (
        f'buildkite-agent artifact download "{gdp.META_ARTIFACT_DIR}/*.json" .'
        in mcmd
    )
    assert (
        f"bin/ci_docker_publish.sh merge --expected-platforms 2 "
        f"{gdp.META_ARTIFACT_DIR}" in mcmd
    )


def test_ci_acr_login_script() -> None:
    script = REPO_ROOT / "bin/ci_acr_login.sh"

    # Default AZURE_CLIENT_ID must be a real Entra UUID, and invalid values
    # must fail loudly.
    assert re.fullmatch(
        r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}",
        gdp.AZURE_CLIENT_ID,
    )
    bad = subprocess.run(
        [str(script)],
        env={
            "PATH": os.environ["PATH"],
            "AZURE_CLIENT_ID": "not-a-uuid",
        },
        capture_output=True,
        text=True,
    )
    assert bad.returncode != 0
    assert "AZURE_CLIENT_ID" in bad.stderr

    # Full OIDC -> Entra -> ACR exchange -> docker login flow with stubs.
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        log_file = tmp / "calls.log"
        docker_cfg = tmp / "docker-cfg"
        docker_cfg.mkdir()

        def _write_stub(name: str, body: str) -> None:
            p = bin_dir / name
            p.write_text(body, encoding="utf-8")
            p.chmod(p.stat().st_mode | stat.S_IXUSR)

        _write_stub(
            "buildkite-agent",
            f"""#!/bin/bash
echo "buildkite-agent $*" >> "{log_file}"
echo "fake-oidc-jwt"
""",
        )
        _write_stub(
            "curl",
            f"""#!/bin/bash
body=$(cat)
echo "curl $* | $body" >> "{log_file}"
url="${{@: -1}}"
case "$url" in
  *oauth2/v2.0/token)
    echo '{{"access_token":"fake-aad-token"}}'
    ;;
  *oauth2/exchange)
    echo '{{"refresh_token":"fake-acr-refresh"}}'
    ;;
  *)
    exit 1
    ;;
esac
""",
        )
        _write_stub(
            "docker",
            f"""#!/bin/bash
pw=$(cat)
echo "docker $* | pw=$pw" >> "{log_file}"
""",
        )

        test_client = "11111111-2222-3333-4444-555555555555"
        proc = subprocess.run(
            [str(script), "--registry", "mistralaishared.azurecr.io"],
            env={
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "AZURE_CLIENT_ID": test_client,
                "AZURE_TENANT_ID": gdp.AZURE_TENANT_ID,
                "DOCKER_CONFIG": str(docker_cfg),
            },
            capture_output=True,
            text=True,
        )
        assert proc.returncode == 0, proc.stderr

        calls = log_file.read_text(encoding="utf-8").splitlines()
        assert len(calls) == 4
        assert (
            "buildkite-agent oidc request-token --audience "
            "api://AzureADTokenExchange"
        ) in calls[0]
        assert (
            f"https://login.microsoftonline.com/{gdp.AZURE_TENANT_ID}"
            "/oauth2/v2.0/token"
        ) in calls[1]
        assert "client_assertion=fake-oidc-jwt" in calls[1]
        assert "https://mistralaishared.azurecr.io/oauth2/exchange" in calls[2]
        assert "access_token=fake-aad-token" in calls[2]
        acr_zero_guid = "-".join(
            ["00000000", "0000", "0000", "0000", "000000000000"]
        )
        assert (
            f"docker login mistralaishared.azurecr.io -u {acr_zero_guid} "
            "--password-stdin | pw=fake-acr-refresh"
        ) == calls[3]


def test_retag_latest_mode_and_script() -> None:
    # Generator emits only the fast retag-latest step when retag_latest is set.
    doc = gdp.generate_pipeline(REPO_ROOT, retag_latest="20261216-fb94a27c94df")
    parsed = yaml.safe_load(gdp.dump_yaml(doc))
    assert [s["key"] for s in parsed["steps"]] == ["retag-latest"]
    step = parsed["steps"][0]
    assert step["agents"]["resource_class"] == "x86-2x4gi"
    assert "sidecars" not in step["plugins"][0]["kubernetes"]
    assert step["plugins"][0]["kubernetes"]["podSpecPatch"] == {
        "containers": [{"name": "container-0", "imagePullPolicy": "Always"}]
    }
    assert (
        "bin/ci_docker_publish.sh retag-latest --expected-platforms 2 "
        "mistralaishared.azurecr.io/skip/ci 20261216-fb94a27c94df"
        in step["command"]
    )

    # Generator also supports retagging :core via retag_target or RETAG_TARGET_TAG.
    doc_core = gdp.generate_pipeline(
        REPO_ROOT,
        retag_latest="core-20261216-fb94a27c94df",
        retag_target="core",
    )
    step_core = yaml.safe_load(gdp.dump_yaml(doc_core))["steps"][0]
    assert (
        "bin/ci_docker_publish.sh retag-latest --expected-platforms 2 "
        "--tag core mistralaishared.azurecr.io/skip/ci "
        "core-20261216-fb94a27c94df" in step_core["command"]
    )
    assert ":core -> core-20261216-fb94a27c94df" in step_core["label"]

    saved_retag_target = os.environ.get("RETAG_TARGET_TAG")
    try:
        os.environ["RETAG_TARGET_TAG"] = "core"
        doc_env_core = gdp.generate_pipeline(
            REPO_ROOT, retag_latest="core-20261216-fb94a27c94df"
        )
        assert "--tag core" in doc_env_core["steps"][0]["command"]
    finally:
        if saved_retag_target is None:
            os.environ.pop("RETAG_TARGET_TAG", None)
        else:
            os.environ["RETAG_TARGET_TAG"] = saved_retag_target

    # Rejects literal target tag and invalid refs/targets.
    for bad in ("latest", "bad ref", "../escape", "sha256:short"):
        try:
            gdp.generate_pipeline(REPO_ROOT, retag_latest=bad)
        except ValueError:
            pass
        else:
            raise AssertionError(f"expected ValueError for {bad!r}")

    for bad_src, bad_tgt in (
        ("core", "core"),
        ("core-20261216-fb94a27c94df", "bad tag"),
        ("core-20261216-fb94a27c94df", ""),
    ):
        try:
            gdp.generate_pipeline(
                REPO_ROOT, retag_latest=bad_src, retag_target=bad_tgt
            )
        except ValueError:
            pass
        else:
            raise AssertionError(
                f"expected ValueError for ({bad_src!r}, {bad_tgt!r})"
            )

    # End-to-end test of bin/ci_docker_publish.sh retag-latest with stubbed docker.
    script = REPO_ROOT / "bin/ci_docker_publish.sh"
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        log_file = tmp / "docker.log"
        stub = bin_dir / "docker"
        manifest_json = (
            '{"manifests":['
            '{"platform":{"architecture":"amd64"}},'
            '{"platform":{"architecture":"arm64"}},'
            '{"annotations":{"vnd.docker.reference.type":"attestation-manifest"}},'
            '{"annotations":{"vnd.docker.reference.type":"attestation-manifest"}}'
            "]}"
        )
        stub.write_text(
            f"""#!/bin/bash
echo "docker $*" >> "{log_file}"
if [ "$1" = "buildx" ] && [ "$2" = "imagetools" ] && [ "$3" = "inspect" ]; then
  echo '{manifest_json}'
fi
""",
            encoding="utf-8",
        )
        stub.chmod(stub.stat().st_mode | stat.S_IXUSR)

        proc = subprocess.run(
            [
                str(script),
                "retag-latest",
                "--expected-platforms",
                "2",
                "mistralaishared.azurecr.io/skip/ci",
                "20261216-fb94a27c94df",
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc.returncode == 0, proc.stderr
        calls = log_file.read_text(encoding="utf-8").splitlines()
        assert calls == [
            "docker buildx imagetools inspect mistralaishared.azurecr.io/skip/ci:20261216-fb94a27c94df --raw",
            "docker buildx imagetools create -t mistralaishared.azurecr.io/skip/ci:latest mistralaishared.azurecr.io/skip/ci:20261216-fb94a27c94df",
            "docker buildx imagetools inspect mistralaishared.azurecr.io/skip/ci:latest --raw",
        ], calls

        # Retagging :core via --tag core.
        log_file.unlink()
        proc_core = subprocess.run(
            [
                str(script),
                "retag-latest",
                "--expected-platforms",
                "2",
                "--tag",
                "core",
                "mistralaishared.azurecr.io/skip/ci",
                "core-20261216-fb94a27c94df",
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc_core.returncode == 0, proc_core.stderr
        core_calls = log_file.read_text(encoding="utf-8").splitlines()
        assert core_calls == [
            "docker buildx imagetools inspect mistralaishared.azurecr.io/skip/ci:core-20261216-fb94a27c94df --raw",
            "docker buildx imagetools create -t mistralaishared.azurecr.io/skip/ci:core mistralaishared.azurecr.io/skip/ci:core-20261216-fb94a27c94df",
            "docker buildx imagetools inspect mistralaishared.azurecr.io/skip/ci:core --raw",
        ], core_calls

        # Rejects source equal to --tag target.
        proc_same = subprocess.run(
            [
                str(script),
                "retag-latest",
                "--tag",
                "core",
                "mistralaishared.azurecr.io/skip/ci",
                "core",
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc_same.returncode == 2


def test_build_arch_multi_target_script() -> None:
    """build-arch builds multiple targets in one bake invocation and records tags."""
    script = REPO_ROOT / "bin/ci_docker_publish.sh"
    repo = "mistralaishared.azurecr.io/skip/ci"
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        log_file = tmp / "docker.log"
        meta_out = tmp / "meta" / "amd64.json"
        stub = bin_dir / "docker"
        bake_plan = json.dumps(
            {
                "target": {
                    "ci-image": {},
                    "skip": {},
                    "skip-base": {},
                    "skiplang-toolchain": {},
                    "stage0-objs": {},
                }
            }
        )
        raw_meta = json.dumps(
            {
                "buildx.build.warnings": [],
                "skip-base": {},
                "ci-image": {
                    "image.name": repo,
                    "containerimage.digest": "sha256:fullamd64",
                },
                "skip": {
                    "image.name": repo,
                    "containerimage.digest": "sha256:coreamd64",
                },
            }
        )
        stub.write_text(
            f"""#!/bin/bash
echo "docker $*" >> "{log_file}"
meta_file=""
is_print=false
prev=""
for arg in "$@"; do
  if [ "$arg" = "--print" ]; then
    is_print=true
  fi
  if [ "$prev" = "--metadata-file" ]; then
    meta_file="$arg"
  fi
  prev="$arg"
done
if [ "$is_print" = true ]; then
  printf '%s\\n' '{bake_plan}'
elif [ -n "$meta_file" ]; then
  printf '%s\\n' '{raw_meta}' > "$meta_file"
fi
""",
            encoding="utf-8",
        )
        stub.chmod(stub.stat().st_mode | stat.S_IXUSR)

        proc = subprocess.run(
            [
                str(script),
                "build-arch",
                "--target",
                "ci-image:latest",
                "--target",
                "skip:core",
                "--image",
                repo,
                "amd64",
                "linux/amd64",
                str(meta_out),
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc.returncode == 0, proc.stderr

        calls = log_file.read_text(encoding="utf-8").splitlines()
        assert len(calls) == 2, calls
        assert calls[0] == (
            "docker buildx bake -f docker-bake.hcl --print ci-image skip"
        )
        bake_cmd = calls[1]
        assert bake_cmd.endswith(" ci-image skip"), bake_cmd
        for expected_flag in (
            f"--set ci-image.tags={repo}",
            "--set ci-image.attest=type=provenance,mode=max",
            "--set ci-image.attest=type=sbom",
            f"--set ci-image.cache-from=type=registry,ref={repo}:latest",
            "--set ci-image.cache-to=type=inline",
            f"--set skip.tags={repo}",
            "--set skip.attest=type=provenance,mode=max",
            "--set skip.attest=type=sbom",
            f"--set skip.cache-from=type=registry,ref={repo}:core",
            f"--set skip.cache-from=type=registry,ref={repo}:latest",
            "--set skip.cache-to=type=inline",
            f"--set stage0-objs.cache-from=type=registry,ref={repo}:latest",
            f"--set skip-base.cache-from=type=registry,ref={repo}:latest",
            f"--set skiplang-toolchain.cache-from=type=registry,ref={repo}:latest",
        ):
            assert (
                expected_flag in bake_cmd
            ), f"missing {expected_flag} in {bake_cmd}"
        # Cacheonly helper targets must never get attestations.
        assert "skip-base.attest=" not in bake_cmd
        assert "stage0-objs.attest=" not in bake_cmd

        meta = json.loads(meta_out.read_text(encoding="utf-8"))
        assert sorted(meta, key=lambda item: item["tag"]) == [
            {"image": repo, "tag": "core", "digest": "sha256:coreamd64"},
            {"image": repo, "tag": "latest", "digest": "sha256:fullamd64"},
        ]

        # Backwards compatibility: single --target without :tag defaults to latest.
        raw_meta_single = json.dumps(
            {
                "ci-image": {
                    "image.name": repo,
                    "containerimage.digest": "sha256:single",
                }
            }
        )
        stub.write_text(
            f"""#!/bin/bash
meta_file=""
is_print=false
prev=""
for arg in "$@"; do
  [ "$arg" = "--print" ] && is_print=true
  [ "$prev" = "--metadata-file" ] && meta_file="$arg"
  prev="$arg"
done
if [ "$is_print" = true ]; then
  printf '%s\\n' '{{"target":{{"ci-image":{{}}}}}}'
elif [ -n "$meta_file" ]; then
  printf '%s\\n' '{raw_meta_single}' > "$meta_file"
fi
""",
            encoding="utf-8",
        )
        single_out = tmp / "meta" / "single.json"
        proc_single = subprocess.run(
            [
                str(script),
                "build-arch",
                "--target",
                "ci-image",
                "--image",
                repo,
                "amd64",
                "linux/amd64",
                str(single_out),
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc_single.returncode == 0, proc_single.stderr
        assert json.loads(single_out.read_text(encoding="utf-8")) == [
            {"image": repo, "tag": "latest", "digest": "sha256:single"}
        ]

        # Reject duplicate targets and duplicate destination tags.
        for bad_args in (
            [
                "--target",
                "ci-image:latest",
                "--target",
                "ci-image:core",
                "--image",
                repo,
            ],
            [
                "--target",
                "ci-image:latest",
                "--target",
                "skip:latest",
                "--image",
                repo,
            ],
            ["--target", "ci-image:bad tag", "--image", repo],
        ):
            bad_proc = subprocess.run(
                [
                    str(script),
                    "build-arch",
                    *bad_args,
                    "amd64",
                    "linux/amd64",
                    str(tmp / "bad.json"),
                ],
                env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
                capture_output=True,
                text=True,
            )
            assert bad_proc.returncode == 2, (bad_args, bad_proc.stderr)


def test_merge_multi_tag_script() -> None:
    """merge groups by (image, tag), publishes versioned tags, and enforces all-or-nothing."""
    script = REPO_ROOT / "bin/ci_docker_publish.sh"
    repo = "mistralaishared.azurecr.io/skip/ci"
    version_tag = "20261220-abcdef012345"
    good_manifest = (
        '{"manifests":['
        '{"platform":{"architecture":"amd64"}},'
        '{"platform":{"architecture":"arm64"}},'
        '{"annotations":{"vnd.docker.reference.type":"attestation-manifest"}},'
        '{"annotations":{"vnd.docker.reference.type":"attestation-manifest"}}'
        "]}"
    )

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        log_file = tmp / "docker.log"
        stub = bin_dir / "docker"
        stub.write_text(
            f"""#!/bin/bash
echo "docker $*" >> "{log_file}"
if [ "$1" = "buildx" ] && [ "$2" = "imagetools" ] && [ "$3" = "inspect" ]; then
  ref="$4"
  if [ "${{FAIL_ATTEST_REF:-}}" = "$ref" ]; then
    echo '{{"manifests":[{{"platform":{{"architecture":"amd64"}}}}]}}'
  elif [ "${{DIFF_MANIFEST_REF:-}}" = "$ref" ]; then
    echo '{{"manifests":[{{"platform":{{"architecture":"amd64"}}}},{{"platform":{{"architecture":"arm64"}}}},{{"annotations":{{"vnd.docker.reference.type":"attestation-manifest"}}}},{{"annotations":{{"vnd.docker.reference.type":"attestation-manifest"}}}}],"extra":true}}'
  else
    echo '{good_manifest}'
  fi
fi
""",
            encoding="utf-8",
        )
        stub.chmod(stub.stat().st_mode | stat.S_IXUSR)

        meta_dir = tmp / "meta"
        meta_dir.mkdir()
        (meta_dir / "amd64.json").write_text(
            json.dumps(
                [
                    {
                        "image": repo,
                        "tag": "latest",
                        "digest": "sha256:fullamd64",
                    },
                    {
                        "image": repo,
                        "tag": "core",
                        "digest": "sha256:coreamd64",
                    },
                ]
            ),
            encoding="utf-8",
        )
        (meta_dir / "arm64.json").write_text(
            json.dumps(
                [
                    {
                        "image": repo,
                        "tag": "latest",
                        "digest": "sha256:fullarm64",
                    },
                    {
                        "image": repo,
                        "tag": "core",
                        "digest": "sha256:corearm64",
                    },
                ]
            ),
            encoding="utf-8",
        )

        proc = subprocess.run(
            [
                str(script),
                "merge",
                "--expected-platforms",
                "2",
                "--version-tag",
                version_tag,
                str(meta_dir),
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc.returncode == 0, proc.stderr

        calls = set(log_file.read_text(encoding="utf-8").splitlines())
        assert calls == {
            f"docker buildx imagetools create -t {repo}:core -t {repo}:core-{version_tag} {repo}@sha256:coreamd64 {repo}@sha256:corearm64",
            f"docker buildx imagetools create -t {repo}:latest -t {repo}:{version_tag} {repo}@sha256:fullamd64 {repo}@sha256:fullarm64",
            f"docker buildx imagetools inspect {repo}:core --raw",
            f"docker buildx imagetools inspect {repo}:core-{version_tag} --raw",
            f"docker buildx imagetools inspect {repo}:latest --raw",
            f"docker buildx imagetools inspect {repo}:{version_tag} --raw",
        }, calls

        # Backward compatibility: legacy metadata without `tag` defaults to `latest`.
        legacy_dir = tmp / "legacy"
        legacy_dir.mkdir()
        (legacy_dir / "amd64.json").write_text(
            json.dumps([{"image": repo, "digest": "sha256:legamd64"}]),
            encoding="utf-8",
        )
        (legacy_dir / "arm64.json").write_text(
            json.dumps([{"image": repo, "digest": "sha256:legarm64"}]),
            encoding="utf-8",
        )
        log_file.unlink()
        proc_legacy = subprocess.run(
            [
                str(script),
                "merge",
                "--expected-platforms",
                "2",
                "--version-tag",
                version_tag,
                str(legacy_dir),
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc_legacy.returncode == 0, proc_legacy.stderr
        legacy_calls = set(log_file.read_text(encoding="utf-8").splitlines())
        assert (
            f"docker buildx imagetools create -t {repo}:latest -t {repo}:{version_tag} {repo}@sha256:legamd64 {repo}@sha256:legarm64"
            in legacy_calls
        )

        # Split-digest rejection: arm64 missing :core must abort before creating ANY tag.
        split_dir = tmp / "split"
        split_dir.mkdir()
        (split_dir / "amd64.json").write_text(
            json.dumps(
                [
                    {
                        "image": repo,
                        "tag": "latest",
                        "digest": "sha256:fullamd64",
                    },
                    {
                        "image": repo,
                        "tag": "core",
                        "digest": "sha256:coreamd64",
                    },
                ]
            ),
            encoding="utf-8",
        )
        (split_dir / "arm64.json").write_text(
            json.dumps(
                [
                    {
                        "image": repo,
                        "tag": "latest",
                        "digest": "sha256:fullarm64",
                    },
                ]
            ),
            encoding="utf-8",
        )
        log_file.unlink()
        proc_split = subprocess.run(
            [
                str(script),
                "merge",
                "--expected-platforms",
                "2",
                "--version-tag",
                version_tag,
                str(split_dir),
            ],
            env={"PATH": f"{bin_dir}:{os.environ['PATH']}"},
            capture_output=True,
            text=True,
        )
        assert proc_split.returncode != 0
        assert f"{repo}:core has 1 digest(s), expected 2" in proc_split.stderr
        assert not log_file.exists(), "must not publish any tag on split digest"

        # Attestation failure on :core fails the merge.
        proc_attest = subprocess.run(
            [
                str(script),
                "merge",
                "--expected-platforms",
                "2",
                "--version-tag",
                version_tag,
                str(meta_dir),
            ],
            env={
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "FAIL_ATTEST_REF": f"{repo}:core",
            },
            capture_output=True,
            text=True,
        )
        assert proc_attest.returncode != 0
        assert f"ERROR: {repo}:core: expected 4 manifests" in proc_attest.stdout

        # Versioned tag mismatch on :core-<version> fails the merge.
        proc_diff = subprocess.run(
            [
                str(script),
                "merge",
                "--expected-platforms",
                "2",
                "--version-tag",
                version_tag,
                str(meta_dir),
            ],
            env={
                "PATH": f"{bin_dir}:{os.environ['PATH']}",
                "DIFF_MANIFEST_REF": f"{repo}:core-{version_tag}",
            },
            capture_output=True,
            text=True,
        )
        assert proc_diff.returncode != 0
        assert (
            f"ERROR: {repo}:core-{version_tag} manifest differs from {repo}:core"
            in proc_diff.stdout
        )


def test_blobless_clone_delete_add_no_promisor_fetch() -> None:
    """docker_inputs_changed must pass --no-renames so blobless clones do not fetch deleted blobs."""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        src = root / "src"
        srv = root / "srv.git"
        cli = root / "cli"
        src.mkdir()
        _git(src, "init", "-q", "-b", "main")
        _commit_file(
            src,
            "skiplang/prelude/src/core/old.sk",
            "".join(f"fun f{i}(): void {{ void }}\n" for i in range(40)),
            "add old.sk",
        )
        _git(src, "rm", "-q", "skiplang/prelude/src/core/old.sk")
        _commit_file(
            src,
            "skiplang/prelude/src/core/new.sk",
            "".join(f"fun g{i}(): void {{ void }}\n" for i in range(40)),
            "replace old.sk with new.sk",
        )

        srv.mkdir()
        _git(srv, "init", "--bare", "-q")
        _git(srv, "config", "uploadpack.allowFilter", "true")
        _git(srv, "config", "uploadpack.allowAnySHA1InWant", "true")
        _git(src, "push", "-q", str(srv), "main:refs/heads/main")

        cli.mkdir()
        _git(cli, "init", "-q")
        _git(cli, "remote", "add", "origin", f"file://{srv}")
        _git(
            cli,
            "fetch",
            "-q",
            "--no-tags",
            "--filter=blob:none",
            "origin",
            "refs/heads/main",
        )
        _git(cli, "checkout", "-qf", "FETCH_HEAD")
        _git(
            cli,
            "remote",
            "set-url",
            "origin",
            f"file://{root / 'removed-origin.git'}",
        )

        assert gdp.docker_inputs_changed(cli) is True


def main() -> int:
    tests = [
        test_entrypoint_yaml,
        test_path_filtering_and_force_modes,
        test_blobless_clone_delete_add_no_promisor_fetch,
        test_generated_steps_and_yaml_roundtrip,
        test_ci_acr_login_script,
        test_retag_latest_mode_and_script,
        test_build_arch_multi_target_script,
        test_merge_multi_tag_script,
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_docker_publish.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
