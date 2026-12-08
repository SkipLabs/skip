#!/usr/bin/env python3
"""Unit and parity tests for ci/spec.py and ci/render.py (run by `make check-sh`)."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
import tempfile

CI_DIR = Path(__file__).resolve().parent
REPO_ROOT = CI_DIR.parent
sys.path.insert(0, str(CI_DIR))

import render  # noqa: E402

try:
    import yaml
except ImportError:  # pragma: no cover - local macOS without PyYAML
    yaml = None


def _parse_yaml(text: str, label: str) -> dict:
    if yaml is None:
        return {}
    doc = yaml.safe_load(text)
    assert isinstance(doc, dict), f"{label}: YAML root is not a mapping"
    return doc


def test_spec_is_pure_literals() -> None:
    spec = render.load_spec()
    for key in (
        "SIZES",
        "COMPILER_WORKSPACE_PATHS",
        "SERVICES",
        "JOBS",
        "EXTRA_JOBS",
        "DOCKER_PUBLISH_STEPS",
    ):
        assert key in spec, f"missing {key} in ci/spec.py"


def test_list_images() -> None:
    spec = render.load_spec()
    images = render.list_skiplabs_images(spec)
    assert images == ["skdb-base", "skip", "skiplang"], images


def test_circleci_render_parity() -> None:
    spec = render.load_spec()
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
    out = render.render_circleci(spec, sel)
    if yaml is None:
        assert "all-checks:" in out and "type: no-op" in out
        return

    doc = _parse_yaml(out, "circleci full")
    assert doc["version"] == 2.1
    assert "custom-checkout" in doc["commands"]
    assert "use-candidate-toolchain" in doc["commands"]

    jobs = doc["jobs"]
    assert jobs["all-checks"] == {"type": "no-op"}
    assert jobs["compiler"]["resource_class"] == "xlarge.gen2"
    assert jobs["compiler"]["environment"] == {"SKIP_CAPACITY": "12G"}
    assert (
        jobs["backend-regressions"]["parallelism"] == "<< parameters.shards >>"
    )
    assert jobs["backend-regressions"]["parameters"]["shards"]["default"] == 2
    assert jobs["skip-package-build"]["resource_class"] == "medium"
    assert (
        jobs["skip-package-tests"]["parameters"]["resource_class"]["default"]
        == "medium"
    )
    # Sidecars on skipruntime & skipruntime-bun
    for rt_job in ("skipruntime", "skipruntime-bun"):
        imgs = [d["image"] for d in jobs[rt_job]["docker"]]
        assert imgs == [
            "skiplabs/skip:latest",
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
    # skargo uses candidate_compiler + xlarge.gen2 + 8 test_jobs
    tpl, skargo_cfg = by_name["skargo"]
    assert tpl == "skip-package-tests"
    assert skargo_cfg["candidate_compiler"] is True
    assert skargo_cfg["resource_class"] == "xlarge.gen2"
    assert skargo_cfg["test_jobs"] == 8
    assert skargo_cfg["requires"] == ["compiler"]
    # Regular package uses candidate_toolchain
    tpl, semver_cfg = by_name["semver"]
    assert tpl == "skip-package-tests"
    assert semver_cfg["candidate_toolchain"] is True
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
        render.render_circleci(spec, render.parse_selection("CANDIDATE=false")),
        "circleci empty",
    )
    assert empty_doc["workflows"]["ci"]["jobs"] == ["all-checks"]


def test_buildkite_render_all_features() -> None:
    spec = render.load_spec()
    env_backup = dict(os.environ)
    try:
        os.environ.update(
            {
                "CI_IMAGE_PREFIX": "mirror.example/hub",
                "BUILDKITE_QUEUE_K8S": "k8s-q",
                "BUILDKITE_QUEUE_DOCKER_SMALL": "dk-sm",
                "BUILDKITE_QUEUE_DOCKER_LARGE": "dk-lg",
                "BUILDKITE_QUEUE_DOCKER_ARM64": "dk-arm",
                "BUILDKITE_RC_TINY": "tiny",
                "BUILDKITE_RC_SETUP": "setup",
                "BUILDKITE_RC_SMALL": "sm",
                "BUILDKITE_RC_MEDIUM": "md",
                "BUILDKITE_RC_LARGE": "lg",
                "BUILDKITE_RC_XLARGE": "xl",
            }
        )

        # Build steps directly for every job + package + extra job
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
        for extra in ("tree-sitter-skip", "check-ci-images"):
            step_list.append(
                render._bk_job_step(
                    extra,
                    spec["EXTRA_JOBS"][extra],
                    spec,
                    False,
                    "mirror.example/hub",
                )
            )
        step_list.extend(render._bk_docker_publish_steps(spec))
        step_list.append(
            render._bk_sync_step("to-upstream", "mirror.example/hub")
        )

        yaml_text = render.dump_yaml({"steps": step_list})
        if yaml is None:
            return
        doc = _parse_yaml(yaml_text, "buildkite full")
        by_key = {s["key"]: s for s in doc["steps"]}

        # Mirror prefix applied to images & sidecars & CURL_IMAGE
        assert (
            by_key["compiler"]["image"]
            == "mirror.example/hub/skiplabs/skip:latest"
        )
        assert (
            by_key["skdb"]["image"]
            == "mirror.example/hub/skiplabs/skdb-base:latest"
        )
        assert (
            by_key["check-examples"]["env"]["CURL_IMAGE"]
            == "mirror.example/hub/cimg/base:2025.01"
        )
        # Sidecars inherit mirror prefix & PG env forwarded to main step
        sidecars = by_key["skipruntime"]["plugins"][0]["kubernetes"][
            "podSpecPatch"
        ]["containers"]
        assert [c["image"] for c in sidecars] == [
            "mirror.example/hub/cimg/postgres:17.0",
            "mirror.example/hub/apache/kafka:4.1.1",
        ]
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
        # native-addon-unreleased runs inside skiplabs/skip:latest on docker queue
        assert by_key["native-addon-unreleased"]["agents"] == {"queue": "dk-lg"}
        assert "docker run --rm" in by_key["native-addon-unreleased"]["command"]
        assert (
            "mirror.example/hub/skiplabs/skip:latest"
            in by_key["native-addon-unreleased"]["command"]
        )
        # docker-publish queues
        assert by_key["docker-publish-amd64"]["agents"] == {"queue": "dk-lg"}
        assert by_key["docker-publish-arm64"]["agents"] == {"queue": "dk-arm"}
        assert by_key["docker-publish-merge"]["agents"] == {"queue": "dk-sm"}
    finally:
        os.environ.clear()
        os.environ.update(env_backup)


def test_diff_jobs_granularity() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        (tmp_path / "ci").mkdir()
        spec_src = (CI_DIR / "spec.py").read_text()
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

        # 3. Editing SIZES returns wildcard `*`
        edited_sizes = spec_src.replace(
            '"small": {"circleci": "small"', '"small": {"circleci": "medium"', 1
        )
        assert edited_sizes != spec_src
        assert commit_spec(edited_sizes, "edit SIZES") == ["*"]


def test_yaml_serializer_edge_cases() -> None:
    sample = {
        "leading_space_block": "  indented\nline2\n",
        "leading_space_strip": "  indented\nline2",
        "leading_blank_then_indented": "\n  indented\nline2\n",
        "multi_trailing_newlines": "line1\n\n",
        "booleans_as_str": ["true", "false", "yes", "no", "null", "5432", "0"],
        "templates": ["<< parameters.dir >>", '{{ checksum "/tmp/k" }}'],
        "specials": ["a: b", "#comment", "-dash", "plain_ok"],
        "empty_dict": {},
        "empty_list": [],
    }
    dumped = render.dump_yaml(sample)
    if yaml is not None:
        assert yaml.safe_load(dumped) == sample, dumped


def test_docker_publish_arches_run_in_parallel() -> None:
    spec = render.load_spec()
    groups = {
        s["key"]: s.get("concurrency_group")
        for s in spec["DOCKER_PUBLISH_STEPS"]
        if "concurrency_group" in s
    }
    assert groups["docker-publish-amd64"] != groups["docker-publish-arm64"]
    assert groups["docker-publish-merge"] != groups["docker-publish-amd64"]


def test_circleci_shards_and_candidate_params_compose() -> None:
    spec = render.load_spec()
    job = dict(spec["JOBS"]["backend-regressions"])
    job["candidate_toolchain"] = True
    cc_job = render._circleci_job_def("backend-regressions", job, spec)
    assert set(cc_job["parameters"].keys()) == {"shards", "candidate_toolchain"}


def test_circleci_pkg_override_preserves_candidate_toolchain() -> None:
    spec = render.load_spec()
    spec["JOBS"]["skip-package-tests"]["overrides"]["skiplang/semver"] = {
        "test_jobs": 4,
    }
    sel = render.parse_selection(
        "CANDIDATE=true\nPKG skiplang/semver semver tests\n"
    )
    out = render.render_circleci(spec, sel)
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


def main() -> int:
    tests = [
        test_circleci_shards_and_candidate_params_compose,
        test_circleci_pkg_override_preserves_candidate_toolchain,
        test_spec_is_pure_literals,
        test_list_images,
        test_circleci_render_parity,
        test_buildkite_render_all_features,
        test_diff_jobs_granularity,
        test_yaml_serializer_edge_cases,
        test_docker_publish_arches_run_in_parallel,
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_render.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
