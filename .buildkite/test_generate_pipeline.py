#!/usr/bin/env python3
"""Unit tests for .buildkite/generate_pipeline.py."""

from __future__ import annotations

from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_pipeline as gp  # noqa: E402


def test_load_ci_image_and_list_images() -> None:
    img = gp.load_ci_image()
    assert img.startswith("mistralaibase.azurecr.io/dockerhub/skiplabs/ci:")
    assert gp.list_skiplabs_images() == ["ci"]

    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / ".buildkite").mkdir()
        (root / ".buildkite/pipeline.yml").write_text(
            "steps:\n"
            "  - image: mistralaibase.azurecr.io/dockerhub/skiplabs/ci:tag1\n"
            "  # skiplabs/comment-ignored:latest\n"
            "  - image: skiplabs/skip:latest\n",
            encoding="utf-8",
        )
        assert gp.list_skiplabs_images(root) == ["ci", "skip"]


def test_warden_checkout_and_all_checks() -> None:
    img = gp.load_ci_image()
    fc = gp.build_job_step("fast-checks", candidate=False, image=img)
    assert fc["env"]["BUILDKITE_SKIP_CHECKOUT"] == "true"
    assert fc["secrets"] == {gp.WARDEN_SECRET: gp.WARDEN_SECRET}
    assert (
        "http.https://github.com/mistralai/skip.git.extraHeader=$_whdr"
        in fc["command"]
    )
    assert "/opt/ci-tools/bin/warden-cli github" in fc["command"]
    assert "git submodule update" not in fc["command"]

    ac = gp.build_all_checks_step(["fast-checks"], "All CI checks passed", img)
    assert ac["key"] == "all-checks"
    assert ac["depends_on"] == ["fast-checks"]
    assert ac["agents"]["resource_class"] == "x86-0.5x512mi"
    assert ac["env"] == {"BUILDKITE_SKIP_CHECKOUT": "true"}
    assert "secrets" not in ac
    assert "warden-cli" not in ac["command"]


def test_sidecars_and_env_forwarding() -> None:
    img = gp.load_ci_image()
    sr = gp.build_job_step("skipruntime", candidate=False, image=img)
    sidecars = sr["plugins"][0]["kubernetes"]["sidecars"]
    assert [c["name"] for c in sidecars] == ["postgres", "kafka"]
    assert sidecars[0]["image"] == gp.POSTGRES_IMAGE
    assert sidecars[1]["image"] == gp.KAFKA_IMAGE
    assert sr["env"]["PGHOST"] == "localhost"
    assert sr["env"]["PGPASSWORD"] == "secret"
    assert (
        'export MOCHA_FILE="$PWD/test-results/skipruntime.xml"' in sr["command"]
    )

    ex = gp.build_job_step("check-examples", candidate=False, image=img)
    ex_sc = ex["plugins"][0]["kubernetes"]["sidecars"]
    assert [c["name"] for c in ex_sc] == ["dockerd"]
    assert ex_sc[0]["image"] == gp.DOCKERD_IMAGE
    assert ex_sc[0]["securityContext"] == {"privileged": True}
    assert any(e["name"] == "POD_NAME" for e in ex_sc[0]["env"])
    mount_paths = {m["mountPath"] for m in ex_sc[0]["volumeMounts"]}
    assert mount_paths == {"/tmp", "/var/lib/docker", "/etc/docker"}
    assert ex["env"]["DOCKER_HOST"] == "tcp://127.0.0.1:2375"
    assert ex["env"]["CURL_IMAGE"] == gp.CURL_IMAGE


def test_workspace_and_candidate_modes() -> None:
    img = gp.load_ci_image()
    comp = gp.build_job_step("compiler", candidate=False, image=img)
    assert gp.WORKSPACE_ARCHIVE in comp["artifact_paths"]
    assert "tar -czf" in comp["command"]

    br = gp.build_job_step("backend-regressions", candidate=False, image=img)
    assert br["depends_on"] == ["compiler"]
    assert br["parallelism"] == 2
    assert "buildkite-agent artifact download" in br["command"]
    assert gp.CANDIDATE_INSTALL_CMD not in br["command"]
    assert 'trap \'if [ -d "/tmp/skc-backend-checks/runs" ]' in br["command"]

    skdb_plain = gp.build_job_step("skdb", candidate=False, image=img)
    assert "depends_on" not in skdb_plain
    assert gp.CANDIDATE_INSTALL_CMD not in skdb_plain["command"]

    skdb_cand = gp.build_job_step("skdb", candidate=True, image=img)
    assert skdb_cand["depends_on"] == ["compiler"]
    assert gp.CANDIDATE_INSTALL_CMD in skdb_cand["command"]


def test_package_steps_and_skargo_override() -> None:
    img = gp.load_ci_image()
    skargo = gp.build_pkg_step(
        "skiplang/skargo", "skargo", "tests", candidate=True, image=img
    )
    assert skargo["label"] == ":package: skargo (%n/%t)"
    assert skargo["parallelism"] == 2
    assert skargo["depends_on"] == ["compiler"]
    assert skargo["agents"]["resource_class"] == "cpu-16x48gi"
    assert skargo["env"]["SKIP_CAPACITY"] == "12G"
    assert "--jobs 8 --candidate-compiler" in skargo["command"]
    assert gp.CANDIDATE_INSTALL_CMD not in skargo["command"]

    semver = gp.build_pkg_step(
        "skiplang/semver", "semver", "tests", candidate=True, image=img
    )
    assert semver["depends_on"] == ["compiler"]
    assert gp.CANDIDATE_INSTALL_CMD in semver["command"]
    assert "--jobs 2 --junit-dir test-results" in semver["command"]

    cc = gp.build_pkg_step(
        "skiplang/cc", "cc", "build", candidate=False, image=img
    )
    assert cc["label"] == ":package: cc (build)"
    assert "depends_on" not in cc
    assert "artifact_paths" not in cc
    assert "bin/ci_package.sh build skiplang/cc" in cc["command"]


def test_yaml_dump_roundtrip() -> None:
    import yaml

    img = gp.load_ci_image()
    steps = [
        gp.build_job_step(k, candidate=True, image=img) for k in gp.JOBS
    ] + [gp.build_all_checks_step(list(gp.JOBS), "All CI checks passed", img)]
    rendered = gp.dump_yaml({"steps": steps})
    parsed = yaml.safe_load(rendered)
    assert [s["key"] for s in parsed["steps"]] == [
        *gp.JOBS.keys(),
        "all-checks",
    ]
    assert "command: |" in rendered


def main() -> int:
    tests = [
        test_load_ci_image_and_list_images,
        test_warden_checkout_and_all_checks,
        test_sidecars_and_env_forwarding,
        test_workspace_and_candidate_modes,
        test_package_steps_and_skargo_override,
        test_yaml_dump_roundtrip,
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_generate_pipeline.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
