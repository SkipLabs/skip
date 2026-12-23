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
    assert img == "mistralaishared.azurecr.io/skip/ci:core"
    assert gp.ci_full_image(img) == "mistralaishared.azurecr.io/skip/ci:latest"
    assert (
        gp.ci_full_image("mistralaishared.azurecr.io/skip/ci:20261220-abc")
        == "mistralaishared.azurecr.io/skip/ci:20261220-abc"
    )
    assert gp.list_skiplabs_images() == ["ci"]

    # Slim `:core` default vs full `:latest` jobs.
    full_jobs = {"skdb", "skdb-wasm", "skipruntime-bun"}
    for key in gp.JOBS:
        step = gp.build_job_step(key, candidate=False, image=img)
        if key == "tree-sitter-skip-rust":
            assert step["image"] == gp.RUST_IMAGE
        elif key in full_jobs:
            assert (
                step["image"] == "mistralaishared.azurecr.io/skip/ci:latest"
            ), key
        else:
            assert (
                step["image"] == "mistralaishared.azurecr.io/skip/ci:core"
            ), key

    pkg = gp.build_pkg_step(
        "skiplang/semver", "semver", "tests", candidate=False, image=img
    )
    assert pkg["image"] == "mistralaishared.azurecr.io/skip/ci:core"

    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / ".buildkite").mkdir()
        (root / ".buildkite/pipeline.yml").write_text(
            "steps:\n"
            "  - image: mistralaishared.azurecr.io/skip/ci:latest\n"
            "  - image: mistralaishared.azurecr.io/skip/ci:core\n"
            "  # mistralaishared.azurecr.io/skip/comment-ignored:latest\n"
            "  # skiplabs/comment-ignored:latest\n"
            "  - image: skiplabs/skip:latest\n",
            encoding="utf-8",
        )
        assert gp.list_skiplabs_images(root) == ["ci", "skip"]


def test_warden_checkout() -> None:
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
    assert "skiplang-bootstrap" not in fc["command"]

    comp = gp.build_job_step("compiler", candidate=False, image=img)
    assert (
        "--repository skiplang-bootstrap --perm contents:read"
        in comp["command"]
    )
    assert (
        "http.https://github.com/mistralai/skiplang-bootstrap.git.extraHeader"
        in comp["command"]
    )
    assert (
        "git submodule update --init --depth=1 --jobs 2 skiplang/compiler/bootstrap skiplang/prelude/libbacktrace"
        in comp["command"]
    )
    assert "docs_site" not in comp["command"]

    # Jobs that only compile Skip packages initialize libbacktrace without a
    # Warden call for skiplang-bootstrap.
    for key in ("compiler-tests", "backend-regressions", "skdb", "skipruntime"):
        step = gp.build_job_step(key, candidate=False, image=img)
        assert gp.LIBBACKTRACE_SUBMODULE_CMD in step["command"], key
        assert "skiplang-bootstrap" not in step["command"], key

    # Non-Skip jobs skip submodules altogether.
    for key in ("check-ts", "check-examples", "tree-sitter-skip"):
        step = gp.build_job_step(key, candidate=False, image=img)
        assert "git submodule update" not in step["command"], key
        assert "skiplang-bootstrap" not in step["command"], key

    pkg = gp.build_pkg_step(
        "skiplang/semver", "semver", "tests", candidate=False, image=img
    )
    assert gp.LIBBACKTRACE_SUBMODULE_CMD in pkg["command"]
    assert "skiplang-bootstrap" not in pkg["command"]


def test_sidecars_and_env_forwarding() -> None:
    img = gp.load_ci_image()
    sr = gp.build_job_step("skipruntime", candidate=False, image=img)
    k8s = sr["plugins"][0]["kubernetes"]
    sidecars = k8s["sidecars"]
    assert [c["name"] for c in sidecars] == ["postgres", "kafka"]
    assert k8s["podSpecPatch"] == {
        "containers": [{"name": "container-0", "imagePullPolicy": "Always"}]
    }
    assert sidecars[0]["image"] == gp.POSTGRES_IMAGE
    assert sidecars[1]["image"] == gp.KAFKA_IMAGE
    assert sr["env"]["PGHOST"] == "localhost"
    assert sr["env"]["PGPASSWORD"] == "secret"
    assert (
        'export MOCHA_FILE="$PWD/test-results/skipruntime.xml"' in sr["command"]
    )

    # Non-:latest images (e.g. pinned Rust image) keep cluster default pull policy.
    ts_rust = gp.build_job_step(
        "tree-sitter-skip-rust", candidate=False, image=img
    )
    assert "plugins" not in ts_rust

    # Plain :latest and :core jobs without sidecars still set imagePullPolicy: Always.
    for mutable_img in (img, gp.ci_full_image(img)):
        fc = gp.build_job_step(
            "fast-checks", candidate=False, image=mutable_img
        )
        assert fc["plugins"] == [
            {
                "kubernetes": {
                    "podSpecPatch": {
                        "containers": [
                            {"name": "container-0", "imagePullPolicy": "Always"}
                        ]
                    }
                }
            }
        ], mutable_img
    assert (
        gp.kubernetes_plugins(
            "mistralaishared.azurecr.io/skip/ci:20261220-abcdef012345"
        )
        == []
    )

    ex = gp.build_job_step("check-examples", candidate=False, image=img)
    assert ex["parallelism"] == 2
    assert ex["label"] == ":whale: check-examples (%n/%t)"
    ex_sc = ex["plugins"][0]["kubernetes"]["sidecars"]
    assert [c["name"] for c in ex_sc] == ["dockerd"]
    assert ex_sc[0]["image"] == gp.DOCKERD_IMAGE
    assert ex_sc[0]["securityContext"] == {"privileged": True}
    assert ex_sc[0]["resources"]["limits"] == {"cpu": "7", "memory": "24Gi"}
    assert any(e["name"] == "POD_NAME" for e in ex_sc[0]["env"])
    mount_paths = {m["mountPath"] for m in ex_sc[0]["volumeMounts"]}
    assert mount_paths == {"/tmp", "/var/lib/docker", "/etc/docker"}
    assert ex["env"]["DOCKER_HOST"] == "tcp://127.0.0.1:2375"
    assert ex["env"]["CURL_IMAGE"] == gp.CURL_IMAGE

    nau = gp.build_job_step(
        "native-addon-unreleased", candidate=False, image=img
    )
    assert nau["agents"]["resource_class"] == "x86-0.5x512mi"
    nau_sc = nau["plugins"][0]["kubernetes"]["sidecars"]
    assert [c["name"] for c in nau_sc] == ["dockerd"]


def test_workspace_and_candidate_modes() -> None:
    img = gp.load_ci_image()
    comp = gp.build_job_step("compiler", candidate=False, image=img)
    assert gp.WORKSPACE_ARCHIVE in comp["artifact_paths"]
    assert "gzip -1" in comp["command"]

    aux = gp.build_job_step("compiler-aux", candidate=False, image=img)
    assert gp.COMPILER_AUX_WORKSPACE_ARCHIVE in aux["artifact_paths"]
    assert "bin/ci_compiler_aux.sh" in aux["command"]
    assert "gzip -1" in aux["command"]

    ct = gp.build_job_step("compiler-tests", candidate=False, image=img)
    assert ct["depends_on"] == ["compiler", "compiler-aux"]
    assert gp.WORKSPACE_ARCHIVE in ct["command"]
    assert gp.COMPILER_AUX_WORKSPACE_ARCHIVE in ct["command"]
    assert "skiplang/prelude/libbacktrace &" in ct["command"]
    assert 'wait "$_p_sub"' in ct["command"]
    assert 'wait "$_p_dl_0"' in ct["command"]
    assert 'wait "$_p_dl_1"' in ct["command"]

    br = gp.build_job_step("backend-regressions", candidate=False, image=img)
    assert br["depends_on"] == ["compiler"]
    assert gp.COMPILER_AUX_WORKSPACE_ARCHIVE not in br["command"]
    assert br["label"] == ":microscope: backend-regressions (%n/%t)"
    assert br["parallelism"] == 2
    assert br["agents"]["resource_class"] == "cpu-16x48gi"
    assert "buildkite-agent artifact download" in br["command"]
    assert gp.CANDIDATE_INSTALL_CMD not in br["command"]
    assert "if [ -d /tmp/skc-backend-checks/runs ]; then" in br["command"]
    assert "trap _bk_on_exit EXIT" in br["command"]

    stage0 = gp.build_job_step("stage0", candidate=True, image=img)
    assert gp.STAGE0_WORKSPACE_ARCHIVE in stage0["artifact_paths"]
    assert "bin/ci_stage0_build.sh" in stage0["command"]
    assert "gzip -1" in stage0["command"]

    skdb_plain = gp.build_job_step("skdb", candidate=False, image=img)
    assert "depends_on" not in skdb_plain
    assert gp.CANDIDATE_INSTALL_CMD not in skdb_plain["command"]

    skdb_cand = gp.build_job_step("skdb", candidate=True, image=img)
    assert skdb_cand["depends_on"] == ["stage0"]
    assert gp.STAGE0_WORKSPACE_ARCHIVE in skdb_cand["command"]
    assert gp.CANDIDATE_INSTALL_CMD in skdb_cand["command"]

    ts_js = gp.build_job_step("tree-sitter-skip", candidate=False, image=img)
    assert ts_js["image"] == img
    assert gp.TREE_SITTER_CRATE_ARCHIVE in ts_js["artifact_paths"]
    assert "bin/ci_tree_sitter.sh" in ts_js["command"]
    assert "gzip -1" in ts_js["command"]

    ts_rust = gp.build_job_step(
        "tree-sitter-skip-rust", candidate=False, image=img
    )
    assert ts_rust["image"] == gp.RUST_IMAGE
    assert ts_rust["depends_on"] == ["tree-sitter-skip"]
    assert "secrets" not in ts_rust
    assert "warden-cli" not in ts_rust["command"]
    assert (
        f'buildkite-agent artifact download "{gp.TREE_SITTER_CRATE_ARCHIVE}" .'
        in ts_rust["command"]
    )
    assert "bin/ci_tree_sitter.sh --rust-only" in ts_rust["command"]


def test_package_steps_and_skargo_override() -> None:
    img = gp.load_ci_image()
    skargo = gp.build_pkg_step(
        "skiplang/skargo", "skargo", "tests", candidate=True, image=img
    )
    assert skargo["label"] == ":package: skargo"
    assert "parallelism" not in skargo
    assert skargo["depends_on"] == ["compiler", "compiler-aux"]
    assert gp.WORKSPACE_ARCHIVE in skargo["command"]
    assert gp.COMPILER_AUX_WORKSPACE_ARCHIVE in skargo["command"]
    assert skargo["agents"]["resource_class"] == "cpu-16x48gi"
    assert skargo["env"]["SKIP_CAPACITY"] == "12G"
    assert skargo["env"]["SKC_COMPILE_WORKERS"] == "16"
    assert "--jobs 16 --candidate-compiler" in skargo["command"]
    assert gp.CANDIDATE_INSTALL_CMD not in skargo["command"]
    assert "dev-pkg-deps-v1" not in skargo["command"]

    for job_name in ("compiler-tests", "skdb"):
        st = gp.build_job_step(job_name, candidate=True, image=img)
        assert st["agents"]["resource_class"] == "cpu-16x48gi", job_name
        assert st["env"]["SKC_COMPILE_WORKERS"] == "16", job_name

    comp = gp.build_job_step("compiler", candidate=True, image=img)
    assert comp["agents"]["resource_class"] == "cpu-4x16gi"
    assert comp["env"]["SKC_COMPILE_WORKERS"] == "16"

    wasm = gp.build_job_step("skdb-wasm", candidate=True, image=img)
    assert wasm["agents"]["resource_class"] == "cpu-8x16gi"
    assert wasm["env"]["SKARGO_JOBS"] == "8"
    assert wasm["env"]["SKC_COMPILE_WORKERS"] == "8"
    assert wasm["env"]["PLAYWRIGHT_WORKERS"] == "8"

    for pkg_dir, pkg_name in (
        ("skiplang/semver", "semver"),
        ("skiplang/filin", "filin"),
        ("skiplang/prelude", "prelude"),
        ("skiplang/sktest", "sktest"),
    ):
        step = gp.build_pkg_step(
            pkg_dir, pkg_name, "tests", candidate=True, image=img
        )
        assert step["agents"]["resource_class"] == "x86-4x8gi"
        assert step["env"]["SKIP_CAPACITY"] == "3G"
        assert step["env"]["SKC_COMPILE_WORKERS"] == "4"
        assert step["depends_on"] == ["stage0"]
        assert gp.STAGE0_WORKSPACE_ARCHIVE in step["command"]
        assert gp.CANDIDATE_INSTALL_CMD in step["command"]
        assert "--jobs 4 --junit-dir test-results" in step["command"]
        assert "dev-pkg-deps-v1-" in step["command"]
        assert (
            f"bin/ci_dev_deps_cache.sh seed .dev-pkg-deps {pkg_dir}/target"
            in step["command"]
        )
        if pkg_dir in gp.DEV_PKG_DEPS_WRITERS:
            assert (
                f"bin/ci_dev_deps_cache.sh stage {pkg_dir}/target"
                in step["command"]
            )
        else:
            assert "bin/ci_dev_deps_cache.sh stage" not in step["command"]

    # Non-candidate package pods overlap dev-pkg-deps restore with libbacktrace.
    skjson = gp.build_pkg_step(
        "skiplang/skjson", "skjson", "tests", candidate=False, image=img
    )
    assert (
        'bin/ci_bk_cache.sh restore "$_dev_deps_key" .dev-pkg-deps &'
        in skjson["command"]
    )
    assert skjson["env"]["BK_CACHE_CONTAINER_URL"] == gp.BK_CACHE_CONTAINER_URL

    sqlparser = gp.build_pkg_step(
        "skiplang/sqlparser", "sqlparser", "build", candidate=False, image=img
    )
    assert "dev-pkg-deps-v1-" in sqlparser["command"]
    assert "bin/ci_dev_deps_cache.sh stage" not in sqlparser["command"]

    cc = gp.build_pkg_step(
        "skiplang/cc", "cc", "build", candidate=False, image=img
    )
    assert cc["label"] == ":package: cc (build)"
    assert cc["agents"]["resource_class"] == "x86-2x4gi"
    assert cc["env"]["SKIP_CAPACITY"] == "2G"
    assert cc["env"]["SKARGO_JOBS"] == "2"
    assert cc["env"]["SKC_COMPILE_WORKERS"] == "2"
    assert "depends_on" not in cc
    assert "artifact_paths" not in cc
    assert "bin/ci_package.sh build skiplang/cc" in cc["command"]
    assert "dev-pkg-deps-v1-" not in cc["command"]


def test_job_scoped_annotations() -> None:
    import yaml

    img = gp.load_ci_image()
    for key in gp.JOBS:
        step = gp.build_job_step(key, candidate=False, image=img)
        cmd = step["command"]
        assert "trap _bk_on_exit EXIT" in cmd, key
        assert (
            'python3 bin/ci_bk_annotate.py job --exit-code "$_rc"' in cmd
        ), key
        assert f"--job-key {key}" in cmd, key
        assert 'exit "$_rc"' in cmd, key
        assert "(%n/%t)" not in cmd.split("trap _bk_on_exit EXIT", 1)[0], key
        if gp.JOBS[key].get("test_results"):
            assert "--junit-dir test-results" in cmd, key
        else:
            assert "--junit-dir" not in cmd, key

    comp = gp.build_job_step("compiler", candidate=False, image=img)
    assert (
        "--log-file skiplang/compiler/runs/ci-compiler-build/command.log"
        in comp["command"]
    )
    assert (
        gp.WORKSPACE_ARCHIVE
        not in comp["command"].split("trap _bk_on_exit EXIT", 1)[0]
    )

    aux = gp.build_job_step("compiler-aux", candidate=False, image=img)
    assert (
        "--log-file skiplang/compiler/runs/ci-compiler-aux/command.log"
        in aux["command"]
    )
    assert "--log-file /tmp/runtime-regressions.log" in aux["command"]

    skdb = gp.build_job_step("skdb", candidate=False, image=img)
    assert "--log-file /tmp/native-test.out" in skdb["command"]

    pkg_test = gp.build_pkg_step(
        "skiplang/semver", "semver", "tests", candidate=False, image=img
    )
    assert "--junit-dir test-results" in pkg_test["command"]
    assert "trap _bk_on_exit EXIT" in pkg_test["command"]

    pkg_build = gp.build_pkg_step(
        "skiplang/cc", "cc", "build", candidate=False, image=img
    )
    assert "--junit-dir" not in pkg_build["command"]
    assert "trap _bk_on_exit EXIT" in pkg_build["command"]

    pipeline_yml = yaml.safe_load(
        (gp.REPO_ROOT / ".buildkite/pipeline.yml").read_text(encoding="utf-8")
    )
    setup_cmd = pipeline_yml["steps"][0]["command"]
    assert (
        "python3 bin/ci_bk_annotate.py setup --pipeline /tmp/buildkite-pipeline.yml"
        in setup_cmd
    )
    assert "bin/ci_check_semi_linear.sh --pr" in setup_cmd
    assert "trap _setup_on_exit EXIT" in setup_cmd


def test_azure_blob_caches() -> None:
    img = gp.load_ci_image()

    # Uncached jobs do not receive Azure cache env vars or restore/save calls.
    fc = gp.build_job_step("fast-checks", candidate=False, image=img)
    assert "BK_CACHE_CONTAINER_URL" not in fc["env"]
    assert "ci_bk_cache.sh" not in fc["command"]

    # #7: stage0 cache on compiler.
    comp = gp.build_job_step("compiler", candidate=False, image=img)
    assert comp["env"]["BK_CACHE_CONTAINER_URL"] == gp.BK_CACHE_CONTAINER_URL
    assert comp["env"]["BK_AZURE_TENANT_ID"] == gp.BK_AZURE_TENANT_ID
    assert gp.BK_AZURE_CLIENT_ID
    assert comp["env"]["BK_AZURE_CLIENT_ID"] == gp.BK_AZURE_CLIENT_ID
    cmd = comp["command"].split("trap _bk_on_exit EXIT\n", 1)[1]
    assert "stage0-v2-$(bin/ci_stage0_cache.sh key)" in cmd
    assert 'bin/ci_bk_cache.sh restore "$_stage0_key" . &' in cmd
    assert 'wait "$_p_stage0"' in cmd
    assert cmd.index(
        'bin/ci_bk_cache.sh restore "$_stage0_key" . &'
    ) < cmd.index("git submodule update --init --depth=1 --jobs 2")
    assert cmd.index('wait "$_p_stage0"') < cmd.index(
        "bin/ci_stage0_cache.sh refresh"
    )
    assert "bin/ci_stage0_cache.sh refresh" in cmd
    assert (
        'bin/ci_bk_cache.sh save "$_stage0_key" skiplang/compiler/build '
        "skiplang/compiler/stage0 .stage0-runtime" in cmd
    )
    assert cmd.index("ci_stage0_cache.sh refresh") < cmd.index(
        "bin/ci_compiler_build.sh"
    )
    assert cmd.index("bin/ci_compiler_build.sh") < cmd.index(
        'bin/ci_bk_cache.sh save "$_stage0_key"'
    )
    assert "stage1-deps-v1-$(bin/ci_stage1_deps_cache.sh key)" in cmd
    assert 'bin/ci_bk_cache.sh restore "$_stage1_deps_key" . &' in cmd
    assert 'wait "$_p_stage1_deps"' in cmd
    assert cmd.index(
        'bin/ci_bk_cache.sh restore "$_stage1_deps_key" . &'
    ) < cmd.index("git submodule update --init --depth=1 --jobs 2")
    assert cmd.index(
        "bin/ci_stage1_deps_cache.sh normalize-mtimes"
    ) < cmd.index("bin/ci_compiler_build.sh")
    assert cmd.index("bin/ci_compiler_build.sh") < cmd.index(
        'bin/ci_bk_cache.sh save "$_stage1_deps_key"'
    )
    assert "stage1-bin-v1-$(bin/ci_stage1_bin_cache.sh key-skc)" in cmd
    assert 'bin/ci_bk_cache.sh restore "$_stage1_bin_key" .stage1-bin &' in cmd
    assert 'wait "$_p_stage1_bin"' in cmd
    assert cmd.index(
        'bin/ci_bk_cache.sh restore "$_stage1_bin_key" .stage1-bin &'
    ) < cmd.index("git submodule update --init --depth=1 --jobs 2")
    assert cmd.index(
        "bin/ci_stage1_bin_cache.sh apply-skc .stage1-bin"
    ) < cmd.index("bin/ci_compiler_build.sh")
    assert cmd.index("bin/ci_compiler_build.sh") < cmd.index(
        'bin/ci_bk_cache.sh save "$_stage1_bin_key"'
    )

    aux = gp.build_job_step("compiler-aux", candidate=False, image=img)
    aux_cmd = aux["command"].split("trap _bk_on_exit EXIT\n", 1)[1]
    assert 'bin/ci_bk_cache.sh restore "$_stage1_deps_key" . &' in aux_cmd
    assert 'bin/ci_bk_cache.sh save "$_stage1_deps_key"' not in aux_cmd
    assert "stage1-aux-v1-$(bin/ci_stage1_bin_cache.sh key-aux)" in aux_cmd
    assert 'bin/ci_bk_cache.sh restore "$_stage1_aux_key" . &' in aux_cmd
    assert 'wait "$_p_stage1_aux"' in aux_cmd
    assert aux_cmd.index(
        'bin/ci_bk_cache.sh restore "$_stage1_aux_key" . &'
    ) < aux_cmd.index("git submodule update --init --depth=1 --jobs 2")
    assert aux_cmd.index("bin/ci_compiler_aux.sh") < aux_cmd.index(
        'bin/ci_bk_cache.sh save "$_stage1_aux_key"'
    )

    # compiler-tests binary cache runs after workspace archive extraction.
    ct = gp.build_job_step("compiler-tests", candidate=False, image=img)
    ct_cmd = ct["command"].split("trap _bk_on_exit EXIT\n", 1)[1]
    assert (
        "compiler-tests-bin-v1-$(bin/ci_compiler_tests_cache.sh key)" in ct_cmd
    )
    assert ct_cmd.index(f"tar -xzf {gp.WORKSPACE_ARCHIVE}") < ct_cmd.index(
        "bin/ci_compiler_tests_cache.sh key"
    )
    assert ct_cmd.index(
        "bin/ci_compiler_tests_cache.sh apply .compiler-tests-bin"
    ) < ct_cmd.index("bin/ci_compiler_tests.sh")
    assert ct_cmd.index("bin/ci_compiler_tests.sh") < ct_cmd.index(
        'bin/ci_bk_cache.sh save "$_compiler_tests_bin_key"'
    )
    for k in gp.CACHE_ENV:
        assert ct["env"][k] == gp.CACHE_ENV[k]

    # #8: skdb binary cache on skdb (computed after candidate toolchain install).
    skdb = gp.build_job_step("skdb", candidate=True, image=img)
    cmd = skdb["command"].split("trap _bk_on_exit EXIT\n", 1)[1]
    assert "skdb-bin-v1-$(bin/ci_skdb_bin_cache.sh key)" in cmd
    assert cmd.index(gp.CANDIDATE_INSTALL_CMD) < cmd.index(
        "bin/ci_skdb_bin_cache.sh key"
    )
    assert cmd.index("bin/ci_skdb_bin_cache.sh touch") < cmd.index(
        "make test-native"
    )
    assert cmd.index("make test-native") < cmd.index(
        'bin/ci_bk_cache.sh save "$_skdb_bin_key" sql/target/host/release/skdb'
    )

    # #8 + #9 + #11: skdb-wasm combines skdb-bin, skdb-wasm-bin, npm (with fallback), playwright.
    wasm = gp.build_job_step("skdb-wasm", candidate=True, image=img)
    cmd = wasm["command"].split("trap _bk_on_exit EXIT\n", 1)[1]
    assert wasm["env"]["SKIP_NATIVE_BUILDS_IF_PRESENT"] == "1"
    assert "skdb-bin-v1-$(bin/ci_skdb_bin_cache.sh key)" in cmd
    assert "skdb-wasm-bin-v1-$(bin/ci_skdb_wasm_cache.sh key)" in cmd
    assert "skdb-server-v2-$(bin/ci_skdb_server_cache.sh key)" in cmd
    assert cmd.index(gp.CANDIDATE_INSTALL_CMD) < cmd.index(
        "bin/ci_skdb_wasm_cache.sh key"
    )
    assert cmd.index("make test-wasm") < cmd.index(
        'bin/ci_bk_cache.sh save "$_skdb_wasm_key" sql/ts/dist/src/libskdb.wasm'
    )
    assert cmd.index("make test-wasm") < cmd.index(
        'bin/ci_bk_cache.sh save "$_skdb_srv_key" '
        "sql/server-sk/target/host/release/skdb-server"
    )
    assert 'if [ -z "${PLAYWRIGHT_BROWSERS_PATH:-}" ]; then' in cmd
    assert cmd.count('if [ -z "${PLAYWRIGHT_BROWSERS_PATH:-}" ]; then') == 3
    assert "playwright-v1-$(uname -m)-${_pw_ver}" in cmd
    assert cmd.index(
        'bin/ci_bk_cache.sh restore "$_skdb_srv_key" . &'
    ) < cmd.index(gp.CANDIDATE_INSTALL_CMD)
    assert cmd.index('wait "$_p_restore_0"') < cmd.index("make test-wasm")
    assert cmd.index("make test-wasm") < cmd.index('wait "$_p_save_0"')
    assert (
        'bin/ci_bk_cache.sh restore "$_pw_key" "$HOME/.cache/ms-playwright"'
        in cmd
    )
    assert (
        'bin/ci_bk_cache.sh save "$_pw_key" -C "$HOME/.cache/ms-playwright" .'
        in cmd
    )
    assert "--fallback-prefix npm-v1-skdb-wasm-" in cmd
    assert "bin/ci_npm_cache.sh mark" in cmd
    assert "bin/ci_npm_cache.sh prune 5" in cmd

    # #10 + #11: skipruntime, skipruntime-bun (native) and native-addon-unreleased (docker-so).
    for job_name in ("skipruntime", "skipruntime-bun"):
        st = gp.build_job_step(job_name, candidate=True, image=img)
        c = st["command"].split("trap _bk_on_exit EXIT\n", 1)[1]
        assert st["env"]["SKIP_NATIVE_BUILDS_IF_PRESENT"] == "1"
        assert st["env"]["SKC_COMPILE_WORKERS"] == "4"
        assert (
            "skipruntime-native-v1-$(bin/native_artifacts_cache_key.sh native)"
            in c
        )
        assert c.index(gp.CANDIDATE_INSTALL_CMD) < c.index(
            "native_artifacts_cache_key.sh native"
        )
        assert c.index(f"--fallback-prefix npm-v1-{job_name}-") < c.index(
            gp.CANDIDATE_INSTALL_CMD
        )
        assert 'wait "$_p_save_0"' in c

    nau = gp.build_job_step(
        "native-addon-unreleased", candidate=False, image=img
    )
    c = nau["command"].split("trap _bk_on_exit EXIT\n", 1)[1]
    assert nau["env"]["SKIP_NATIVE_BUILDS_IF_PRESENT"] == "1"
    assert (
        "skipruntime-docker-so-v1-$(bin/native_artifacts_cache_key.sh docker-so)"
        in c
    )
    assert "--fallback-prefix npm-v1-native-addon-unreleased-" in c
    assert "(cd skipruntime-ts/tests/native_addon_unreleased && ./run.sh)" in c

    # #11: check-ts has npm cache with fallback prefix.
    cts = gp.build_job_step("check-ts", candidate=False, image=img)
    assert "--fallback-prefix npm-v1-check-ts-" in cts["command"]
    assert "cp package-lock.json /tmp/npm-cache-key" in cts["command"]


def test_job_size_or_resource_class() -> None:
    for key, job in gp.JOBS.items():
        assert ("size" in job) != ("resource_class" in job), key


def test_yaml_dump_roundtrip() -> None:
    import yaml

    img = gp.load_ci_image()
    steps = [gp.build_job_step(k, candidate=True, image=img) for k in gp.JOBS]
    rendered = gp.dump_yaml({"steps": steps})
    parsed = yaml.safe_load(rendered)
    assert [s["key"] for s in parsed["steps"]] == list(gp.JOBS.keys())
    assert "command: |" in rendered


def test_run_selector_surfaces_stderr() -> None:
    import contextlib
    import io
    import stat
    import tempfile

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        sel = root / "bin" / "ci_select_jobs.sh"
        sel.parent.mkdir(parents=True)

        # Warnings on stderr must be forwarded even when exit code is 0.
        sel.write_text(
            "#!/bin/bash\n"
            "echo 'warn: selector notice' >&2\n"
            "echo 'CANDIDATE=false'\n"
            "echo 'JOB fast-checks'\n",
            encoding="utf-8",
        )
        sel.chmod(sel.stat().st_mode | stat.S_IXUSR)
        buf = io.StringIO()
        with contextlib.redirect_stderr(buf):
            out = gp.run_selector(root)
        assert out == {
            "candidate": False,
            "jobs": ["fast-checks"],
            "pkgs": [],
        }
        assert "warn: selector notice" in buf.getvalue()

        # Non-zero exit must surface stderr in both sys.stderr and the exception.
        sel.write_text(
            "#!/bin/bash\n"
            "echo 'fatal: promisor fetch failed' >&2\n"
            "exit 128\n",
            encoding="utf-8",
        )
        buf = io.StringIO()
        try:
            with contextlib.redirect_stderr(buf):
                gp.run_selector(root)
        except RuntimeError as exc:
            assert "exit 128" in str(exc)
            assert "fatal: promisor fetch failed" in str(exc)
        else:
            raise AssertionError("expected RuntimeError on selector failure")
        assert "fatal: promisor fetch failed" in buf.getvalue()


def main() -> int:
    tests = [
        test_load_ci_image_and_list_images,
        test_warden_checkout,
        test_sidecars_and_env_forwarding,
        test_workspace_and_candidate_modes,
        test_package_steps_and_skargo_override,
        test_job_scoped_annotations,
        test_azure_blob_caches,
        test_job_size_or_resource_class,
        test_yaml_dump_roundtrip,
        test_run_selector_surfaces_stderr,
    ]
    for fn in tests:
        fn()
        print(f"ok   {fn.__name__}")
    print("test_generate_pipeline.py: all passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
