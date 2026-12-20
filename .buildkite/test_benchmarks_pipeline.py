#!/usr/bin/env python3
"""Unit tests for .buildkite/generate_benchmarks.py."""

from __future__ import annotations

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_benchmarks as gb  # noqa: E402
import generate_pipeline as gp  # noqa: E402


def test_default_pr_diff_ab_pipeline() -> None:
    import yaml

    doc = gb.generate_benchmarks_pipeline(environ={})
    assert len(doc["steps"]) == 1
    step = doc["steps"][0]

    assert step["key"] == "benchmarks"
    assert step["label"] == ":stopwatch: benchmarks"
    assert step["image"] == gp.ci_full_image(gp.load_ci_image())
    assert step["timeout_in_minutes"] == 120
    assert step["agents"] == {
        "queue": gp.QUEUE,
        "resource_class": gp.RESOURCE_CLASSES["xlarge"],
    }
    assert step["secrets"] == {gp.WARDEN_SECRET: gp.WARDEN_SECRET}
    assert step["artifact_paths"] == ["bench-out/**/*"]
    assert step["plugins"] == [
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

    env = step["env"]
    assert env["BUILDKITE_SKIP_CHECKOUT"] == "true"
    assert env["EVENT_NAME"] == "workflow_dispatch"
    assert env["INPUT_SUITE"] == ""
    assert env["INPUT_BENCHMARKS"] == ""
    assert env["INPUT_BASE_REF"] == "origin/main"
    assert env["INPUT_QUICK"] == "true"
    assert env["INPUT_RUNS"] == "3"
    assert env["BENCH_BUILD_SKDB_WASM"] == "1"
    assert env["BENCH_BUILD_SKIPRUNTIME"] == "1"
    assert "ci-swedencentral-canary" in env["BENCH_RUNNER_LABEL"]

    cmd = step["command"]
    assert "--depth=1" not in cmd.split("git submodule update", 1)[0]
    assert "--filter=blob:none" not in cmd
    assert "+refs/heads/main:refs/remotes/origin/main" in cmd
    assert (
        "git submodule update --init --depth=1 --jobs 2 skiplang/compiler/bootstrap skiplang/prelude/libbacktrace"
        in cmd
    )
    assert "python3 bin/ci_benchmarks.py run" in cmd
    assert "buildkite-agent annotate --style info --context benchmarks" in cmd
    assert "trap _bk_on_exit EXIT" in cmd

    rendered = gp.dump_yaml(doc)
    parsed = yaml.safe_load(rendered)
    assert parsed["steps"][0]["key"] == "benchmarks"


def test_custom_options_and_single_commit_mode() -> None:
    doc = gb.generate_benchmarks_pipeline(
        environ={
            "BENCH_SUITE": "runtime-gc",
            "BENCH_BASE_REF": "",
            "BENCH_QUICK": "false",
            "BENCH_RUNS": "5",
        }
    )
    step = doc["steps"][0]
    assert step["label"] == ":stopwatch: benchmarks (runtime-gc)"
    assert step["env"]["INPUT_SUITE"] == "runtime-gc"
    assert step["env"]["INPUT_BASE_REF"] == ""
    assert step["env"]["INPUT_QUICK"] == "false"
    assert step["env"]["INPUT_RUNS"] == "5"
    assert "sidecars" not in step["plugins"][0]["kubernetes"]


def test_input_env_fallback_and_custom_base_ref() -> None:
    doc = gb.generate_benchmarks_pipeline(
        environ={
            "INPUT_BENCHMARKS": "compiler/static-never-audit",
            "INPUT_BASE_REF": "origin/release",
        }
    )
    step = doc["steps"][0]
    assert step["label"] == ":stopwatch: benchmarks (custom)"
    assert step["env"]["INPUT_BENCHMARKS"] == "compiler/static-never-audit"
    assert step["env"]["INPUT_BASE_REF"] == "origin/release"
    assert "+refs/heads/release:refs/remotes/origin/release" in step["command"]


def test_dockerd_sidecar_activation() -> None:
    for environ in (
        {"BENCH_SUITE": "docker"},
        {"BENCH_BENCHMARKS": "docker/ci-context-size"},
        {"BENCH_DOCKERD": "true"},
    ):
        step = gb.generate_benchmarks_pipeline(environ=environ)["steps"][0]
        sidecars = step["plugins"][0]["kubernetes"]["sidecars"]
        assert [c["name"] for c in sidecars] == ["dockerd"]
        assert step["env"]["DOCKER_HOST"] == "tcp://127.0.0.1:2375"


def test_pipeline_yml_dispatches_benchmarks_runtype() -> None:
    import yaml

    pipeline_yml = yaml.safe_load(
        (gp.REPO_ROOT / ".buildkite/pipeline.yml").read_text(encoding="utf-8")
    )
    setup_cmd = pipeline_yml["steps"][0]["command"]
    assert '[ "${_PIPELINE_RUNTYPE:-}" = "benchmarks" ]' in setup_cmd
    assert "python3 .buildkite/generate_benchmarks.py" in setup_cmd


def test_weekly_and_pr_label_steps() -> None:
    import subprocess
    import yaml

    full_img = gp.ci_full_image(gp.load_ci_image())
    weekly = gb.build_weekly_benchmarks_step(full_img)
    assert weekly["key"] == "benchmarks-weekly"
    assert weekly["image"] == "mistralaishared.azurecr.io/skip/ci:latest"
    assert weekly["soft_fail"] is True
    assert weekly["env"]["INPUT_BASE_REF"] == ""
    assert weekly["env"]["INPUT_QUICK"] == "false"
    assert weekly["env"]["BK_CACHE_CONTAINER_URL"] == gp.BK_CACHE_CONTAINER_URL
    assert (
        'bin/ci_bk_cache.sh save "benchmarks-week-${_bench_week}"'
        in weekly["command"]
    )
    assert (
        'bin/ci_bk_cache.sh save "benchmarks-snapshot-${_bench_week}" bench-out'
        in weekly["command"]
    )
    subprocess.run(
        ["bash", "-n"], input=weekly["command"], text=True, check=True
    )

    pr_step = gb.build_pr_benchmarks_step(
        full_img,
        {"BUILDKITE_PULL_REQUEST_BASE_BRANCH": "release-1"},
    )
    assert pr_step["key"] == "benchmarks"
    assert pr_step["image"] == "mistralaishared.azurecr.io/skip/ci:latest"
    assert pr_step["soft_fail"] is True
    assert pr_step["env"]["INPUT_BASE_REF"] == "origin/release-1"
    assert pr_step["env"]["INPUT_QUICK"] == "false"
    subprocess.run(
        ["bash", "-n"], input=pr_step["command"], text=True, check=True
    )

    # Label parsing & weekly gate override helpers
    assert gp.pr_has_run_benchmarks_label(
        {"BUILDKITE_PULL_REQUEST_LABELS": "bug,run-benchmarks,enhancement"}
    )
    assert not gp.pr_has_run_benchmarks_label(
        {"BUILDKITE_PULL_REQUEST_LABELS": "bug,documentation"}
    )
    assert gp.pr_has_run_benchmarks_label({"SKIP_PR_RUN_BENCHMARKS": "1"})
    assert not gp.pr_has_run_benchmarks_label(
        {
            "SKIP_PR_RUN_BENCHMARKS": "0",
            "BUILDKITE_PULL_REQUEST_LABELS": "run-benchmarks",
        }
    )
    assert gp.is_weekly_benchmarks_due(environ={"SKIP_BENCHMARKS_DUE": "1"})
    assert not gp.is_weekly_benchmarks_due(environ={"SKIP_BENCHMARKS_DUE": "0"})
    assert not gp.is_weekly_benchmarks_due(environ={})

    # Verify YAML round-trip
    rendered = gp.dump_yaml({"steps": [weekly, pr_step]})
    parsed = yaml.safe_load(rendered)
    assert [s["key"] for s in parsed["steps"]] == [
        "benchmarks-weekly",
        "benchmarks",
    ]


def main() -> int:
    tests = [
        test_default_pr_diff_ab_pipeline,
        test_custom_options_and_single_commit_mode,
        test_input_env_fallback_and_custom_base_ref,
        test_dockerd_sidecar_activation,
        test_pipeline_yml_dispatches_benchmarks_runtype,
        test_weekly_and_pr_label_steps,
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_benchmarks_pipeline.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
