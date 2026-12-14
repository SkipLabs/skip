"""Abstract CI specification for skip, rendered to CircleCI and Buildkite.

Every repo-specific CI setting — pipeline wiring, workspace artifact paths,
CircleCI cache recipes, sidecar services, core jobs, package templates, extra
jobs, and named pipelines — lives here as pure Python literals (parsed with
``ast.literal_eval`` by ``ci/render.py`` for safe structural diffing against
``main``). ``ci/render.py`` itself is completely agnostic to this repository.
"""

# Top-level pipeline wiring and defaults.
PIPELINE = {
    "selector": "bin/ci_select_jobs.sh",
    "default_image": "skiplabs/ci:latest",
    "image_org_prefix": "skiplabs/",
    "circleci_preamble": "ci/circleci_preamble.yml",
    "buildkite_bootstrap": ".buildkite/pipeline.yml",
    "test_results_circleci_dir": "~/test-results",
    "test_results_buildkite_dir": "test-results",
    "all_checks": {
        "key": "all-checks",
        "label": ":white_check_mark: all-checks",
        "size": "tiny",
        "pr_message": "All CI checks passed",
        "main_message": "All main checks completed",
    },
    # Buildkite behavior on pushes to `main` (PR CI already validated the merge
    # candidate). Mirror sync is disabled, and `docker-publish` stays manual
    # (`_PIPELINE_RUNTYPE=docker-publish`) until registry push auth is wired.
    "main_push": {
        "branch": "main",
        "extra_pipelines": [],
        "post_merge_extra_jobs": [],
        "skip_post_merge_sources": ["schedule"],
    },
}

# Logical size -> provider resource mapping.
# CircleCI uses the literal resource_class (when applicable); Buildkite maps
# each tier to an optional BUILDKITE_RC_<TIER> environment variable injected by
# the pipeline bootstrap (omitted when unset).
SIZES = {
    "tiny": {"buildkite_rc_env": "BUILDKITE_RC_TINY"},
    "setup": {"buildkite_rc_env": "BUILDKITE_RC_SETUP"},
    "small": {"circleci": "small", "buildkite_rc_env": "BUILDKITE_RC_SMALL"},
    "medium-legacy": {
        "circleci": "medium",
        "buildkite_rc_env": "BUILDKITE_RC_SMALL",
    },
    "medium": {
        "circleci": "medium.gen2",
        "buildkite_rc_env": "BUILDKITE_RC_MEDIUM",
    },
    "large": {
        "circleci": "large.gen2",
        "buildkite_rc_env": "BUILDKITE_RC_LARGE",
    },
    "xlarge": {
        "circleci": "xlarge.gen2",
        "buildkite_rc_env": "BUILDKITE_RC_XLARGE",
    },
    "arm64": {
        "buildkite_queue_env": "BUILDKITE_QUEUE_ARM64",
        "buildkite_rc_env": "BUILDKITE_RC_ARM64",
    },
}

# Workspace artifact produced by `compiler` and consumed by `compiler-tests`,
# `backend-regressions`, `skargo`, and candidate-toolchain jobs.
# - compiler-tests and skargo use stage1/{bin,lib}.
# - backend-regressions also needs the matching .sklib archives (not the much
#   larger .ll intermediates) and stage0/bin/skc for archive compatibility.
# - stage0/{bin,lib} is the toolchain the images ship; candidate_toolchain jobs
#   install it over the image toolchain (see bin/ci_install_candidate_toolchain.sh).
# - prelude/build/libbacktrace.a lets compiler-tests and skargo skip re-running
#   libbacktrace's configure+make in prelude/build.sk (#1955, #1961).
WORKSPACE = {
    "producer": "compiler",
    "archive": ".buildkite-artifacts/compiler-workspace.tar.gz",
    "candidate_install_command": (
        "bin/ci_install_candidate_toolchain.sh skiplang/compiler/stage0"
    ),
    "paths": [
        "skiplang/compiler/stage1/bin",
        "skiplang/compiler/stage1/lib",
        "skiplang/compiler/stage1/target/host/release/deps/*.sklib",
        "skiplang/compiler/stage0/bin",
        "skiplang/compiler/stage0/lib/*.a",
        "skiplang/compiler/stage0/lib/*.sklib",
        "skiplang/prelude/build/libbacktrace.a",
    ],
}

# CircleCI cache recipes referenced by name from `JOBS[*]["caches"]`.
CACHES = {
    "npm": {
        "restore": ["npm-cache-restore"],
        "save": ["npm-cache-save"],
    },
    "skdb-bin": {
        "restore": ["skdb-bin-cache-restore"],
        "save": ["skdb-bin-cache-save"],
    },
    "playwright": {
        "restore": ["playwright-cache-restore"],
        "save": ["playwright-cache-save"],
    },
    "native": {
        "restore": [{"native-cache-restore": {"kind": "native"}}],
        "save": [{"native-cache-save": {"kind": "native"}}],
    },
    "docker-so": {
        "restore": [{"native-cache-restore": {"kind": "docker-so"}}],
        "save": [{"native-cache-save": {"kind": "docker-so"}}],
    },
    "stage0": {
        "restore": [
            {
                "run": {
                    "name": "Compute the stage0 cache key",
                    "command": (
                        "bin/ci_stage0_cache.sh key > /tmp/stage0-cache-key"
                    ),
                }
            },
            {
                "restore_cache": {
                    "keys": ['stage0-v2-{{ checksum "/tmp/stage0-cache-key" }}']
                }
            },
            {
                "run": {
                    "name": "Refresh restored stage0 mtimes",
                    "command": "bin/ci_stage0_cache.sh refresh",
                }
            },
        ],
        "save": [
            {
                "save_cache": {
                    "key": 'stage0-v2-{{ checksum "/tmp/stage0-cache-key" }}',
                    "paths": [
                        "skiplang/compiler/build",
                        "skiplang/compiler/stage0",
                        "/tmp/stage0-runtime",
                    ],
                }
            }
        ],
    },
}

# Sidecar containers shared by CircleCI (`docker:` secondary images) and
# Buildkite (`kubernetes.podSpecPatch.containers`).
SERVICES = {
    "postgres": {
        "image": "cimg/postgres:17.0",
        "image_env": "BUILDKITE_POSTGRES_IMAGE",
        "env": {
            "PGHOST": "localhost",
            "PGDATABASE": "postgres",
            "PGPORT": "5432",
            "PGUSER": "postgres",
            "PGPASSWORD": "secret",
        },
        # In Kubernetes pods, POSTGRES_PASSWORD is also honored by standard
        # postgres entrypoints; client env vars are also forwarded to the main
        # container on Buildkite.
        "buildkite_extra_env": {
            "POSTGRES_PASSWORD": "secret",
        },
        "forward_env_to_main": True,
    },
    "kafka": {
        "image": "apache/kafka:4.1.1",
        "image_env": "BUILDKITE_KAFKA_IMAGE",
        "command": (
            'sh -c "((sleep 15 && /opt/kafka/bin/kafka-topics.sh '
            "--bootstrap-server 127.0.0.1:9092 --create --topic "
            'skip-test-topic)&) && /etc/kafka/docker/run"'
        ),
        "buildkite_command": [
            "sh",
            "-c",
            (
                "((sleep 15 && /opt/kafka/bin/kafka-topics.sh "
                "--bootstrap-server 127.0.0.1:9092 --create --topic "
                "skip-test-topic)&) && /etc/kafka/docker/run"
            ),
        ],
        "env": {
            "KAFKA_PROCESS_ROLES": "controller,broker",
            "KAFKA_NODE_ID": "0",
            "KAFKA_LISTENER_SECURITY_PROTOCOL_MAP": (
                "PLAINTEXT:PLAINTEXT,CONTROLLER:PLAINTEXT"
            ),
            "KAFKA_LISTENERS": "PLAINTEXT://:9092,CONTROLLER://:9093",
            "KAFKA_CONTROLLER_QUORUM_VOTERS": "0@localhost:9093",
            "KAFKA_CONTROLLER_LISTENER_NAMES": "CONTROLLER",
            "KAFKA_OFFSETS_TOPIC_REPLICATION_FACTOR": "1",
            "KAFKA_TRANSACTION_STATE_LOG_REPLICATION_FACTOR": "1",
            "KAFKA_TRANSACTION_STATE_LOG_MIN_ISR": "1",
        },
    },
}

# Core CI jobs scheduled by the selector and rendered for BOTH CircleCI and
# Buildkite.
# Kubernetes sidecars attached on Buildkite pods that have no host Docker
# daemon. Default images come from Docker Hub (prefixed by CI_IMAGE_PREFIX if
# set) and can be overridden with BUILDKITE_DOCKERD_IMAGE /
# BUILDKITE_BUILDKITD_IMAGE; optional cluster ConfigMap/workspace mounts are
# wired via BUILDKITE_{DOCKERD,BUILDKITD}_CONFIG_VOLUME and
# BUILDKITE_SIDECAR_WORKSPACE_VOLUME.
BUILDKITE_SIDECARS = {
    "dockerd": {
        "image": "docker:29.10.1-dind",
        "image_env": "BUILDKITE_DOCKERD_IMAGE",
        "env": {
            "DOCKER_HOST": "tcp://127.0.0.1:2375",
        },
        "args": [
            "dockerd",
            "--host=unix:///var/run/docker.sock",
            "--host=tcp://127.0.0.1:2375",
            "--tls=false",
        ],
        "config_volume_env": "BUILDKITE_DOCKERD_CONFIG_VOLUME",
        "config_mount_path": "/etc/docker",
        "config_args": ["--config-file=/etc/docker/daemon.json"],
        "workspace_volume_env": "BUILDKITE_SIDECAR_WORKSPACE_VOLUME",
        "workspace_env": [
            {
                "name": "POD_NAME",
                "valueFrom": {"fieldRef": {"fieldPath": "metadata.name"}},
            },
        ],
        "workspace_mounts": [
            {
                "mountPath": "/tmp",
                "subPathExpr": "$(POD_NAME)/tmp",
            },
            {
                "mountPath": "/var/lib/docker",
                "subPathExpr": "$(POD_NAME)/dockerd",
            },
        ],
        "securityContext": {
            "privileged": True,
        },
        "resources": {
            "requests": {
                "cpu": "500m",
                "memory": "1Gi",
            },
            "limits": {
                "cpu": "4",
                "memory": "8Gi",
            },
        },
        "startupProbe": {
            "exec": {
                "command": [
                    "docker",
                    "--host",
                    "tcp://127.0.0.1:2375",
                    "info",
                ],
            },
            "periodSeconds": 2,
            "failureThreshold": 60,
        },
    },
    "buildkitd": {
        "image": "moby/buildkit:v0.33.1-rootless",
        "image_env": "BUILDKITE_BUILDKITD_IMAGE",
        "env": {
            "BUILDKIT_HOST": "tcp://localhost:1234",
        },
        "args": [
            "--addr",
            "tcp://0.0.0.0:1234",
            "--oci-worker-no-process-sandbox",
        ],
        "config_volume_env": "BUILDKITE_BUILDKITD_CONFIG_VOLUME",
        "config_mount_path": "/etc/buildkit",
        "config_args": ["--config", "/etc/buildkit/buildkitd.toml"],
        "securityContext": {
            "runAsUser": 1000,
            "runAsGroup": 1000,
            "seccompProfile": {"type": "Unconfined"},
            "appArmorProfile": {"type": "Unconfined"},
        },
        "resources": {
            "requests": {
                "cpu": "500m",
                "memory": "1Gi",
            },
            "limits": {
                "cpu": "4",
                "memory": "8Gi",
            },
        },
        "startupProbe": {
            "exec": {
                "command": [
                    "buildctl",
                    "--addr",
                    "tcp://localhost:1234",
                    "debug",
                    "workers",
                ],
            },
            "periodSeconds": 2,
            "failureThreshold": 60,
        },
    },
}

JOBS = {
    # Formatting and shell gate (`make check-fmt` + `make check-sh`). Scheduled
    # only when the diff touches a file those targets cover, so doc-only changes
    # run no job beyond setup and all-checks.
    "fast-checks": {
        "label": ":lint-roller: fast-checks",
        "image": "skiplabs/ci:latest",
        "size": "medium",
        "submodules": False,
        "env": {"SKIP_CAPACITY": "3G"},
        "timeout_minutes": 15,
        "steps": [
            {"name": "Check code is formatted", "command": "make check-fmt"},
            {"name": "Check shell scripts", "command": "make check-sh"},
        ],
    },
    "check-ts": {
        "label": ":typescript: check-ts",
        "image": "skiplabs/ci:latest",
        "size": "large",
        "submodules": True,
        "caches": ["npm"],
        "timeout_minutes": 30,
        "steps": [
            {
                "name": (
                    "Typecheck, lint, verify TScert, and test TS version matrix"
                ),
                "command": "bin/ci_check_ts_matrix.sh",
            },
        ],
    },
    "compiler": {
        "label": ":hammer: compiler (stage1 + runtime regressions)",
        "image": "skiplabs/ci:latest",
        "size": "xlarge",
        "submodules": True,
        "env": {"SKIP_CAPACITY": "12G"},
        "caches": ["stage0"],
        "timeout_minutes": 90,
        "produces_workspace": True,
        "artifacts": [
            {"path": "skiplang/compiler/runs", "dest": "compiler-resources"},
        ],
        "steps": [
            {
                "name": "Build stage1 (runtime regressions run alongside)",
                "command": "bin/ci_compiler_build.sh",
                "no_output_timeout": "30m",
            },
        ],
    },
    # The language suite, on the compiler job's stage1 build. Runs beside the
    # other jobs that wait for that build (skargo, backend-regressions) instead
    # of extending the compiler job on the critical path.
    "compiler-tests": {
        "label": ":test_tube: compiler-tests",
        "image": "skiplabs/ci:latest",
        "size": "xlarge",
        "submodules": True,
        "env": {"SKIP_CAPACITY": "12G"},
        "requires": ["compiler"],
        "consumes_workspace": True,
        "timeout_minutes": 60,
        "artifacts": [
            {"path": "skiplang/compiler/runs", "dest": "compiler-resources"},
        ],
        "test_results": True,
        "steps": [
            {
                "name": "Run compiler tests",
                "command": "bin/ci_compiler_tests.sh",
                "buildkite_command": (
                    "bin/ci_compiler_tests.sh --junit-dir test-results"
                ),
                "no_output_timeout": "30m",
            },
        ],
    },
    # Sharded backend regression suite balanced by EXPECTED_SECONDS in
    # skiplang/compiler/tools/run_backend_tests.py.
    "backend-regressions": {
        "label": ":microscope: backend-regressions (%n/%t)",
        "image": "skiplabs/ci:latest",
        "size": "xlarge",
        "submodules": True,
        "env": {"SKIP_CAPACITY": "12G"},
        "requires": ["compiler"],
        "consumes_workspace": True,
        "shards": 2,
        "shards_description": (
            "Containers to split the test modules across, balanced by "
            "EXPECTED_SECONDS in skiplang/compiler/tools/run_backend_tests.py."
        ),
        "timeout_minutes": 45,
        "artifacts": [
            {
                "path": "/tmp/skc-backend-checks/runs",
                "dest": "backend-regressions",
            },
        ],
        "steps": [
            {
                "name": "Run backend regressions",
                "command": "bin/ci_backend_regressions.sh",
                "no_output_timeout": "30m",
            },
        ],
    },
    "skdb": {
        "label": ":database: skdb",
        "image": "skiplabs/ci:latest",
        # xlarge.gen2 (8 vCPU / 16 GB) rather than large.gen2 (4 vCPU / 8 GB):
        # the SQL and diff suites scale with core count.
        "size": "xlarge",
        "submodules": True,
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKARGO_ONE_SHOT": "1",
            "SKARGO_JOBS": "8",
        },
        "candidate_toolchain": True,
        "caches": ["skdb-bin"],
        "timeout_minutes": 30,
        "steps": [
            {
                "name": "Run native skdb tests",
                "command": "make test-native",
                # Native suite streams output continuously; silence indicates a
                # hang (e.g. privacy-layer wait loop, #1638).
                "no_output_timeout": "5m",
            },
        ],
    },
    "skdb-wasm": {
        "label": ":globe_with_meridians: skdb-wasm",
        "image": "skiplabs/ci:latest",
        # xlarge.gen2 (8 vCPU / 16 GB) so playwright runs 8 workers instead of 4.
        # Keeps sql/Makefile's default SKARGO_JOBS=4 because `make test-wasm`
        # runs wasm32 and native skargo builds concurrently (`make -j4`) alongside
        # the Java server build.
        "size": "xlarge",
        "submodules": True,
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKARGO_ONE_SHOT": "1",
        },
        "candidate_toolchain": True,
        "caches": ["skdb-bin", "npm", "playwright"],
        "timeout_minutes": 30,
        "test_results": True,
        "buildkite_junit_env": {
            "PLAYWRIGHT_JUNIT_OUTPUT_NAME": "skdb-wasm.xml",
        },
        "steps": [
            {
                "name": "Run wasm skdb tests",
                "command": "make test-wasm",
                "no_output_timeout": "15m",
            },
        ],
    },
    "skipruntime": {
        "label": ":zap: skipruntime",
        "image": "skiplabs/ci:latest",
        "size": "large",
        "submodules": True,
        "services": ["postgres", "kafka"],
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKIP_NATIVE_BUILDS_IF_PRESENT": "1",
            "SKARGO_ONE_SHOT": "1",
        },
        "candidate_toolchain": True,
        "caches": ["npm", "native"],
        "timeout_minutes": 30,
        "test_results": True,
        "buildkite_junit_env": {
            "MOCHA_FILE": "skipruntime.xml",
        },
        "steps": [
            {
                "name": "Run wasm skip runtime tests",
                "command": "mkdir -p ~/test-results\nmake test-skipruntime-ts",
                "no_output_timeout": "10m",
            },
        ],
    },
    # Release-fidelity rehearsal for the native addon, split out of skipruntime
    # so it runs in parallel. Builds its own toolchain inside Docker, so it
    # never waits for `compiler`.
    "native-addon-unreleased": {
        "label": ":package: native-addon-unreleased",
        "image": "skiplabs/ci:latest",
        "size": "large",
        "submodules": True,
        "remote_docker": True,
        "buildkite_sidecars": ["dockerd"],
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKIP_NATIVE_BUILDS_IF_PRESENT": "1",
            "SKARGO_ONE_SHOT": "1",
        },
        "caches": ["npm", "docker-so"],
        "timeout_minutes": 30,
        "steps": [
            {
                "name": "Run native addon unreleased test",
                "command": (
                    "cd skipruntime-ts/tests/native_addon_unreleased\n./run.sh"
                ),
                "no_output_timeout": "10m",
            },
        ],
    },
    "skipruntime-bun": {
        "label": ":dumpling: skipruntime-bun",
        "image": "skiplabs/ci:latest",
        "size": "large",
        "submodules": True,
        "services": ["postgres", "kafka"],
        "env": {
            "SKIP_CAPACITY": "6G",
            "SKIP_NATIVE_BUILDS_IF_PRESENT": "1",
            "SKARGO_ONE_SHOT": "1",
        },
        "candidate_toolchain": True,
        "caches": ["npm", "native"],
        "timeout_minutes": 30,
        "steps": [
            {"name": "Install Bun", "command": "npm install -g bun@1.3.14"},
            {
                "name": "Run skip runtime tests under Bun",
                "command": "make test-skipruntime-ts-bun",
                "no_output_timeout": "10m",
            },
        ],
    },
    "check-examples": {
        "label": ":whale: check-examples",
        "image": "skiplabs/ci:latest",
        "size": "large",
        "submodules": True,
        "remote_docker": True,
        "buildkite_sidecars": ["dockerd"],
        "buildkite_image_env": {"CURL_IMAGE": "skiplabs/ci:latest"},
        "timeout_minutes": 30,
        "steps": [
            {
                "name": "Build, start, and health-check examples",
                "command": "bin/ci_check_examples.sh",
            },
        ],
    },
}

# Templates for `PKG <dir> <name> <mode>` entries emitted by the selector.
# Rendered as parameterized CircleCI jobs and concrete per-package Buildkite
# steps.
PACKAGE_MODES = {
    "build": {
        "job": "skip-package-build",
        "image": "skiplabs/ci:latest",
        "size": "medium",
        "submodules": True,
        "env": {"SKIP_CAPACITY": "3G"},
        "candidate_toolchain": True,
        "timeout_minutes": 20,
        "label_template": ":package: {name} (build)",
        "circleci_step_name": "Build << parameters.dir >>",
        "circleci_command": "bin/ci_package.sh build '<< parameters.dir >>'",
        "buildkite_command": "bin/ci_package.sh build {dir_q}",
    },
    "tests": {
        "job": "skip-package-tests",
        "image": "skiplabs/ci:latest",
        "size": "medium",
        "submodules": True,
        "env": {"SKIP_CAPACITY": "3G"},
        "candidate_toolchain": True,
        "supports_candidate_compiler": True,
        "supports_test_jobs": True,
        "test_jobs_description": (
            "Test suites to run concurrently (sktest --jobs)."
        ),
        "supports_shards": True,
        "shards_description": (
            "Containers to split the package tests across (CircleCI parallelism)."
        ),
        "test_results": True,
        "default_test_jobs": 2,
        "timeout_minutes": 20,
        "label_template": ":package: {name}",
        "circleci_step_name": "Run << parameters.dir >> tests",
        "circleci_command": (
            "args=(--jobs << parameters.test_jobs >>)\n"
            "if << parameters.candidate_compiler >>; then\n"
            "  args+=(--candidate-compiler)\n"
            "fi\n"
            "bin/ci_package.sh test '<< parameters.dir >>' \"${args[@]}\"\n"
        ),
        "buildkite_command": (
            "bin/ci_package.sh test {dir_q} "
            "--jobs {test_jobs}{candidate_compiler_flag} "
            "--junit-dir {junit_dir}"
        ),
        "candidate_compiler_flag": " --candidate-compiler",
        # skargo's integration tests compile sample packages with the
        # candidate compiler and sit on the Wave-2 critical path behind
        # `compiler` (#1955). Split across 2 xlarge.gen2 containers (8 vCPU /
        # 16 GB each) with 8 workers per shard to eliminate CPU oversubscription
        # and finish alongside compiler-tests.
        "overrides": {
            "skiplang/skargo": {
                "size": "xlarge",
                "env": {"SKIP_CAPACITY": "12G"},
                "shards": 2,
                "test_jobs": 8,
                "candidate_compiler": True,
                "timeout_minutes": 30,
            },
        },
    },
}

# Extra jobs rendered on Buildkite (on upstream these either run in GitHub
# Actions or are triggered via named pipelines / post-merge main builds).
EXTRA_JOBS = {
    "tree-sitter-skip": {
        "label": ":evergreen_tree: tree-sitter-skip",
        "image": "skiplabs/ci:latest",
        "size": "medium",
        "submodules": False,
        "timeout_minutes": 20,
        "steps": [
            {
                "name": "Test tree-sitter-skip",
                "command": "bin/ci_tree_sitter.sh",
            },
        ],
    },
    "check-ci-images": {
        "label": ":mag: check-ci-images",
        "image": "skiplabs/ci:latest",
        "size": "small",
        "submodules": False,
        "timeout_minutes": 10,
        "steps": [
            {"name": "Check CI images", "command": "./bin/check_ci_images.sh"},
        ],
    },
}

# Named Buildkite pipelines invoked via `_PIPELINE_RUNTYPE=<name>` or triggered
# on `main` pushes via `PIPELINE["main_push"]["extra_pipelines"]`.
NAMED_PIPELINES = {
    "docker-publish": {
        "diff_extra_jobs": ["check-ci-images", "docker-publish"],
        "steps": [
            {
                "key": "check-ci-images",
                "label": ":mag: Check CI Docker images",
                "image": "skiplabs/ci:latest",
                "size": "small",
                "timeout_minutes": 10,
                "retry": True,
                "command": "./bin/check_ci_images.sh",
            },
            {
                "key": "docker-publish-check-access",
                "label": ":key: Check Docker Hub push access",
                "image": "skiplabs/ci:latest",
                "size": "small",
                "timeout_minutes": 10,
                "secrets": ["DOCKERHUB_USERNAME", "DOCKERHUB_TOKEN"],
                "command": "./bin/check_push_access.sh",
            },
            {
                "key": "docker-publish-amd64",
                "label": ":docker: Build & push CI images (amd64)",
                "depends_on": [
                    "check-ci-images",
                    "docker-publish-check-access",
                ],
                "image": "skiplabs/ci:latest",
                "size": "large",
                "buildkite_sidecars": ["buildkitd"],
                "submodules": [
                    "skiplang/compiler/bootstrap",
                    "skiplang/prelude/libbacktrace",
                ],
                "timeout_minutes": 60,
                "concurrency": 1,
                "concurrency_group": "skip/docker-publish-amd64",
                "secrets": ["DOCKERHUB_USERNAME", "DOCKERHUB_TOKEN"],
                "artifact_paths": [
                    ".buildkite-artifacts/docker-meta/amd64.json"
                ],
                "command": (
                    "DOCKER_CONFIG=$(mktemp -d)\n"
                    "export DOCKER_CONFIG\n"
                    "trap 'docker logout >/dev/null 2>&1 || true; rm -rf \"$DOCKER_CONFIG\"' EXIT\n"
                    'printf \'%s\' "$DOCKERHUB_TOKEN" | docker login -u "$DOCKERHUB_USERNAME" --password-stdin\n'
                    'docker buildx create --name ci-buildkit --driver remote "$BUILDKIT_HOST" --use\n'
                    "./bin/ci_docker_publish.sh build-arch amd64 linux/amd64 "
                    ".buildkite-artifacts/docker-meta/amd64.json"
                ),
            },
            {
                "key": "docker-publish-arm64",
                "label": ":docker: Build & push CI images (arm64)",
                "depends_on": [
                    "check-ci-images",
                    "docker-publish-check-access",
                ],
                "image": "skiplabs/ci:latest",
                "size": "arm64",
                "buildkite_sidecars": ["buildkitd"],
                "submodules": [
                    "skiplang/compiler/bootstrap",
                    "skiplang/prelude/libbacktrace",
                ],
                "timeout_minutes": 60,
                "concurrency": 1,
                "concurrency_group": "skip/docker-publish-arm64",
                "secrets": ["DOCKERHUB_USERNAME", "DOCKERHUB_TOKEN"],
                "artifact_paths": [
                    ".buildkite-artifacts/docker-meta/arm64.json"
                ],
                "command": (
                    "DOCKER_CONFIG=$(mktemp -d)\n"
                    "export DOCKER_CONFIG\n"
                    "trap 'docker logout >/dev/null 2>&1 || true; rm -rf \"$DOCKER_CONFIG\"' EXIT\n"
                    'printf \'%s\' "$DOCKERHUB_TOKEN" | docker login -u "$DOCKERHUB_USERNAME" --password-stdin\n'
                    'docker buildx create --name ci-buildkit --driver remote "$BUILDKIT_HOST" --use\n'
                    "./bin/ci_docker_publish.sh build-arch arm64 linux/arm64 "
                    ".buildkite-artifacts/docker-meta/arm64.json"
                ),
            },
            {
                "key": "docker-publish-merge",
                "label": (
                    ":docker: Merge multi-arch CI images & verify attestations"
                ),
                "depends_on": [
                    "docker-publish-amd64",
                    "docker-publish-arm64",
                ],
                "image": "skiplabs/ci:latest",
                "size": "small",
                "timeout_minutes": 15,
                "concurrency": 1,
                "concurrency_group": "skip/docker-publish-merge",
                "secrets": ["DOCKERHUB_USERNAME", "DOCKERHUB_TOKEN"],
                "command": (
                    "meta_root=$(mktemp -d)\n"
                    "DOCKER_CONFIG=$(mktemp -d)\n"
                    "export DOCKER_CONFIG\n"
                    'trap \'docker logout >/dev/null 2>&1 || true; rm -rf "$DOCKER_CONFIG" "$meta_root"\' EXIT\n'
                    'buildkite-agent artifact download ".buildkite-artifacts/docker-meta/*.json" '
                    '"$meta_root/"\n'
                    'printf \'%s\' "$DOCKERHUB_TOKEN" | docker login -u "$DOCKERHUB_USERNAME" --password-stdin\n'
                    "./bin/ci_docker_publish.sh merge --expected-platforms 2 "
                    '"$meta_root/.buildkite-artifacts/docker-meta"'
                ),
            },
        ],
    },
}
