#!/usr/bin/env python3
"""Unit tests for .buildkite/generate_docker_publish.py and bin/ci_acr_login.sh."""

from __future__ import annotations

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
            "bin/ci_docker_publish.sh build-arch --target ci-image "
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

    # Rejects literal 'latest' and invalid refs.
    for bad in ("latest", "bad ref", "../escape", "sha256:short"):
        try:
            gdp.generate_pipeline(REPO_ROOT, retag_latest=bad)
        except ValueError:
            pass
        else:
            raise AssertionError(f"expected ValueError for {bad!r}")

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
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_docker_publish.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
