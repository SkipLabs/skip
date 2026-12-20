#!/usr/bin/env python3
"""Unit tests for .buildkite/generate_bump_bootstrap.py and bootstrap helpers."""

from __future__ import annotations

import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile

import yaml

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_bump_bootstrap as gbb  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parent.parent


def _git(cwd: Path, *args: str) -> str:
    env = {
        **os.environ,
        "GIT_AUTHOR_NAME": "test",
        "GIT_AUTHOR_EMAIL": "test@example.com",
        "GIT_COMMITTER_NAME": "test",
        "GIT_COMMITTER_EMAIL": "test@example.com",
    }
    proc = subprocess.run(
        ["git", "-c", "commit.gpgsign=false", "-c", "tag.gpgsign=false", *args],
        cwd=cwd,
        env=env,
        check=True,
        capture_output=True,
        text=True,
    )
    return proc.stdout.strip()


def _write_stub(bin_dir: Path, name: str, body: str) -> None:
    p = bin_dir / name
    p.write_text(body, encoding="utf-8")
    p.chmod(p.stat().st_mode | stat.S_IXUSR)


def test_entrypoint_yaml() -> None:
    yml = (REPO_ROOT / ".buildkite/bump-bootstrap.yml").read_text(
        encoding="utf-8"
    )
    doc = yaml.safe_load(yml)
    assert doc["agents"]["queue"] == gbb.QUEUE
    assert len(doc["steps"]) == 1
    step = doc["steps"][0]
    # Exact key required by Warden write policy (vortex#118847).
    assert step["key"] == "preflight"
    assert step["agents"]["resource_class"] == "x86-2x4gi"
    assert step["env"]["BUILDKITE_SKIP_CHECKOUT"] == "true"
    assert step["secrets"] == {gbb.WARDEN_SECRET: gbb.WARDEN_SECRET}
    cmd = step["command"]
    assert "--filter=blob:none" in cmd
    assert "bin/ci_bump_bootstrap.sh preflight" in cmd
    assert "apt-install.sh" not in cmd
    assert "x-access-token:@" not in cmd

    # `.buildkite/pipeline.yml` dispatches _PIPELINE_RUNTYPE=bump-bootstrap.
    main_yml = (REPO_ROOT / ".buildkite/pipeline.yml").read_text(
        encoding="utf-8"
    )
    main_doc = yaml.safe_load(main_yml)
    setup_cmd = main_doc["steps"][0]["command"]
    assert '"${_PIPELINE_RUNTYPE:-}" = "bump-bootstrap"' in setup_cmd
    assert (
        "pipeline upload --no-interpolation .buildkite/bump-bootstrap.yml"
        in setup_cmd
    )


def test_dag_and_warden_step_keys() -> None:
    saved_dry = os.environ.pop("DRY_RUN", None)
    try:
        doc = gbb.generate_pipeline(REPO_ROOT, stage="all", dry_run=False)
        rendered = gbb.dump_yaml(doc)
        parsed = yaml.safe_load(rendered)
        steps = {s["key"]: s for s in parsed["steps"]}

        expected_keys = [
            "promote-skc",
            "promote-aux",
            "build-stage0",
            "verify-fixpoint",
            "verify-tests",
            "verify-skfmt",
            "publish",
        ]
        assert list(steps.keys()) == expected_keys

        # Dependencies match the 7-job DAG.
        assert "depends_on" not in steps["promote-skc"]
        assert "depends_on" not in steps["promote-aux"]
        assert steps["build-stage0"]["depends_on"] == [
            "promote-skc",
            "promote-aux",
        ]
        for vkey in ("verify-fixpoint", "verify-tests", "verify-skfmt"):
            assert steps[vkey]["depends_on"] == ["build-stage0"]
        assert steps["publish"]["depends_on"] == [
            "build-stage0",
            "verify-fixpoint",
            "verify-tests",
            "verify-skfmt",
        ]

        # Resource classes: x86-2x4gi for publish, cpu-16x48gi for build/verify.
        assert steps["publish"]["agents"]["resource_class"] == "x86-2x4gi"
        for k in expected_keys[:-1]:
            assert steps[k]["agents"]["resource_class"] == "cpu-16x48gi"
        for k in expected_keys:
            assert (
                steps[k]["image"] == "mistralaishared.azurecr.io/skip/ci:core"
            )
            assert steps[k]["plugins"] == [
                {
                    "kubernetes": {
                        "podSpecPatch": {
                            "containers": [
                                {
                                    "name": "container-0",
                                    "imagePullPolicy": "Always",
                                }
                            ]
                        }
                    }
                }
            ]

        # Promote steps reuse /usr stage0 in the CI image.
        assert steps["promote-skc"]["env"]["STAGE0_PREBUILT_PREFIX"] == "/usr"
        assert steps["promote-aux"]["env"]["STAGE0_PREBUILT_PREFIX"] == "/usr"

        # All cpu-16x48gi build/verify steps saturate all 16 vCPUs across make,
        # skargo, and skc clang++/lld workers.
        for k in expected_keys[:-1]:
            assert steps[k]["env"]["JOBS"] == "16"
            assert steps[k]["env"]["SKARGO_JOBS"] == "16"
            assert steps[k]["env"]["SKC_COMPILE_WORKERS"] == "16"
        assert steps["verify-tests"]["env"]["SKARGO_BUILD_JOBS"] == "16"

        # Compressed stage0 tarball and overlapped artifact/submodule setup.
        assert gbb.STAGE0_TAR.endswith(".tar.gz")
        for k in ("verify-fixpoint", "verify-tests", "verify-skfmt"):
            assert "tar -xzf .buildkite-artifacts/stage0-toolchain.tar.gz" in (
                steps[k]["command"]
            )
            assert 'wait "$_dl_s0_pid"' in steps[k]["command"]

        # No apt-install.sh, no write scopes in read-only steps, no URL tokens,
        # and blobless checkout carries the Warden extraHeader for promisor fetches.
        for k, s in steps.items():
            cmd = s["command"]
            assert "apt-install.sh" not in cmd
            assert "https://x-access-token:" not in cmd
            assert "extraHeader" in cmd
            assert (
                'git -c "http.https://github.com/mistralai/skip.git.extraHeader=$_whdr" '
                "checkout -qf FETCH_HEAD" in cmd
            )
            if k != "publish":
                assert "contents:write" not in cmd
                assert "pull_requests:write" not in cmd

        # Stage split & DRY_RUN omits publish.
        promote_doc = gbb.generate_pipeline(REPO_ROOT, stage="promote")
        assert [s["key"] for s in promote_doc["steps"]] == [
            "promote-skc",
            "promote-aux",
            "build-stage0",
        ]

        verify_dry = gbb.generate_pipeline(
            REPO_ROOT, stage="verify", dry_run=True
        )
        assert [s["key"] for s in verify_dry["steps"]] == [
            "verify-fixpoint",
            "verify-tests",
            "verify-skfmt",
        ]

        os.environ["DRY_RUN"] = "true"
        verify_env_dry = gbb.generate_pipeline(REPO_ROOT, stage="verify")
        assert [s["key"] for s in verify_env_dry["steps"]] == [
            "verify-fixpoint",
            "verify-tests",
            "verify-skfmt",
        ]
    finally:
        if saved_dry is None:
            os.environ.pop("DRY_RUN", None)
        else:
            os.environ["DRY_RUN"] = saved_dry


def test_check_bootstrap_token_script() -> None:
    script = REPO_ROOT / "bin/check_bootstrap_token.sh"
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        log_file = tmp / "curl.log"

        _write_stub(
            bin_dir,
            "curl",
            f"""#!/bin/bash
cat >/dev/null
url="${{@: -1}}"
echo "$url" >> "{log_file}"
case "${{TEST_MODE:-pat_ok}}:$url" in
  pat_ok:*/repos/mistralai/*)
    echo '{{"permissions":{{"push":true}}}}'
    ;;
  pat_ro:*/repos/mistralai/skip)
    echo '{{"permissions":{{"push":false}}}}'
    ;;
  pat_ro:*/repos/mistralai/skiplang-bootstrap)
    echo '{{"permissions":{{"push":true}}}}'
    ;;
  pat_ro:*/info/refs?service=git-receive-pack)
    printf '403'
    ;;
  app_ok:*/repos/mistralai/*)
    echo '{{"full_name":"mistralai/skip","permissions":{{"push":false,"pull":true}}}}'
    ;;
  app_ok:*/info/refs?service=git-receive-pack)
    printf '200'
    ;;
  app_ro:*/repos/mistralai/*)
    echo '{{"full_name":"mistralai/skip"}}'
    ;;
  app_ro:*/info/refs?service=git-receive-pack)
    printf '403'
    ;;
  *)
    exit 22
    ;;
esac
""",
        )

        base_env = {
            "PATH": f"{bin_dir}:{os.environ['PATH']}",
            "GH_TOKEN": "test-tok",
            "GITHUB_API_URL": "https://api.test.local",
            "GITHUB_GIT_URL": "https://git.test.local",
        }

        # Default repos must be mistralai/* (not SkipLabs/*) and pass on PAT.
        ok = subprocess.run(
            [str(script)],
            env={**base_env, "TEST_MODE": "pat_ok"},
            capture_output=True,
            text=True,
        )
        assert ok.returncode == 0, ok.stderr
        urls = log_file.read_text(encoding="utf-8").splitlines()
        assert (
            "https://api.test.local/repos/mistralai/skiplang-bootstrap" in urls
        )
        assert "https://api.test.local/repos/mistralai/skip" in urls
        assert all("SkipLabs" not in u for u in urls)

        # Read-only PAT fails.
        ro = subprocess.run(
            [str(script)],
            env={**base_env, "TEST_MODE": "pat_ro"},
            capture_output=True,
            text=True,
        )
        assert ro.returncode != 0
        assert "NO push access" in ro.stderr

        # GitHub App installation token (Warden) falls back to git-receive-pack
        # smart-HTTP probe and passes on HTTP 200.
        app_ok = subprocess.run(
            [str(script), "mistralai/skip"],
            env={**base_env, "TEST_MODE": "app_ok"},
            capture_output=True,
            text=True,
        )
        assert app_ok.returncode == 0, app_ok.stderr

        # GitHub App installation token fails on HTTP 403.
        app_ro = subprocess.run(
            [str(script), "mistralai/skip"],
            env={**base_env, "TEST_MODE": "app_ro"},
            capture_output=True,
            text=True,
        )
        assert app_ro.returncode != 0


def test_publish_reparenting_and_rest_pr() -> None:
    script = REPO_ROOT / "bin/ci_bump_bootstrap.sh"
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        pr_payload_file = tmp / "pr-payload.json"

        _write_stub(
            bin_dir,
            "curl",
            f"""#!/bin/bash
cat > "{pr_payload_file}"
echo '{{"html_url":"https://github.com/mistralai/skip/pull/999"}}'
""",
        )

        # Create bare remote bootstrap repo with commit A (pinned) and commit B
        # (ahead on main, simulating an earlier unmerged bump).
        boot_bare = tmp / "skiplang-bootstrap.git"
        _git(tmp, "init", "--bare", "-q", "-b", "main", str(boot_bare))
        boot_work = tmp / "boot-work"
        _git(tmp, "clone", "-q", str(boot_bare), str(boot_work))
        (boot_work / "skc_out64.ll.gz").write_bytes(b"old-ir-A")
        _git(boot_work, "add", "skc_out64.ll.gz")
        _git(boot_work, "commit", "-q", "-m", "Update to 0000001")
        _git(boot_work, "push", "-q", "origin", "main")
        sha_a = _git(boot_work, "rev-parse", "HEAD")

        (boot_work / "skc_out64.ll.gz").write_bytes(b"ahead-ir-B")
        _git(boot_work, "add", "skc_out64.ll.gz")
        _git(boot_work, "commit", "-q", "-m", "Update to 0000002")
        _git(boot_work, "push", "-q", "origin", "main")
        sha_b = _git(boot_work, "rev-parse", "HEAD")

        # Create bare remote skip repo pinning bootstrap at commit A.
        skip_bare = tmp / "skip.git"
        _git(tmp, "init", "--bare", "-q", "-b", "main", str(skip_bare))
        skip_work = tmp / "skip-work"
        _git(tmp, "clone", "-q", str(skip_bare), str(skip_work))
        (skip_work / "README.md").write_text("skip\n", encoding="utf-8")
        _git(skip_work, "add", "README.md")
        _git(skip_work, "commit", "-q", "-m", "init")
        _git(
            skip_work,
            "-c",
            "protocol.file.allow=always",
            "submodule",
            "add",
            "-q",
            str(boot_bare),
            "skiplang/compiler/bootstrap",
        )
        _git(skip_work / "skiplang/compiler/bootstrap", "checkout", "-q", sha_a)
        _git(skip_work, "add", ".gitmodules", "skiplang/compiler/bootstrap")
        _git(skip_work, "commit", "-q", "-m", "pin bootstrap at A")
        _git(skip_work, "push", "-q", "origin", "main")
        short_skip = _git(skip_work, "rev-parse", "--short", "HEAD")

        # Stage promoted IR artifact.
        ir_dir = skip_work / gbb.IR_ARTIFACT_DIR
        ir_dir.mkdir(parents=True)
        (ir_dir / "skc_out64.ll.gz").write_bytes(b"new-promoted-ir-C")

        env = {
            **os.environ,
            "PATH": f"{bin_dir}:{os.environ['PATH']}",
            "SKIP_GH_TOKEN": "fake-skip-token",
            "BOOTSTRAP_GH_TOKEN": "fake-boot-token",
            "SKIP_REMOTE_URL": str(skip_bare),
            "BOOTSTRAP_REMOTE_URL": str(boot_bare),
            "GITHUB_API_URL": "https://api.test.local",
            "BUILDKITE_SOURCE": "schedule",
        }

        # DRY_RUN=true skips publishing.
        dry = subprocess.run(
            [str(script), "publish"],
            cwd=skip_work,
            env={**env, "DRY_RUN": "true"},
            capture_output=True,
            text=True,
        )
        assert dry.returncode == 0, dry.stderr
        assert not pr_payload_file.exists()

        # Real publish reparents onto remote bootstrap main (sha_b), pushes
        # fast-forward, pushes skip branch, and opens PR via REST API.
        pub = subprocess.run(
            [str(script), "publish"],
            cwd=skip_work,
            env={**env, "DRY_RUN": "false"},
            capture_output=True,
            text=True,
        )
        assert pub.returncode == 0, pub.stderr
        assert "https://github.com/mistralai/skip/pull/999" in pub.stdout

        new_boot_head = _git(boot_bare, "rev-parse", "refs/heads/main")
        new_boot_parent = _git(boot_bare, "rev-parse", "refs/heads/main~1")
        assert (
            new_boot_parent == sha_b
        ), "bootstrap commit was not reparented onto main tip"
        assert new_boot_head != sha_b

        pushed_branch = f"bump-bootstrap-{short_skip}"
        branch_sha = _git(skip_bare, "rev-parse", f"refs/heads/{pushed_branch}")
        assert branch_sha

        payload = json.loads(pr_payload_file.read_text(encoding="utf-8"))
        assert payload["title"] == f"Update bootstrap compiler to {short_skip}"
        assert payload["head"] == pushed_branch
        assert payload["base"] == "main"
        assert "mistralai/skiplang-bootstrap@" in payload["body"]
        assert "nightly schedule" in payload["body"]


def main() -> int:
    tests = [
        test_entrypoint_yaml,
        test_dag_and_warden_step_keys,
        test_check_bootstrap_token_script,
        test_publish_reparenting_and_rest_pr,
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_bump_bootstrap.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
