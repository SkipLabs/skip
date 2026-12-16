#!/bin/bash
#
# ci_select_jobs.sh — compute which CI jobs are affected by the diff between
# BASE and HEAD. Shared by both .circleci/generate_config.sh and
# .buildkite/generate_pipeline.sh so change-impact rules stay in one place.
#
# Usage:
#   bin/ci_select_jobs.sh [--base <ref>] [--ci circleci|buildkite]
#
# Output format (line-oriented, deterministic):
#   CANDIDATE=true|false
#   JOB <name>
#   PKG <dir> <name> <tests|build>
#   EXTRA_JOB <name>

set -uo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)

CI_PROVIDER=circleci
BASE=""

while [ "$#" -gt 0 ]; do
  case "$1" in
    --base)
      if [ "$#" -lt 2 ]; then
        echo "error: --base requires an argument" >&2
        exit 2
      fi
      BASE="$2"
      shift 2
      ;;
    --ci)
      if [ "$#" -lt 2 ]; then
        echo "error: --ci requires an argument" >&2
        exit 2
      fi
      CI_PROVIDER="$2"
      shift 2
      ;;
    *)
      echo "usage: $0 [--base <ref>] [--ci circleci|buildkite]" >&2
      exit 2
      ;;
  esac
done

case "$CI_PROVIDER" in
  circleci | buildkite) ;;
  *)
    echo "error: unsupported --ci value: $CI_PROVIDER (expected circleci or buildkite)" >&2
    exit 2
    ;;
esac

# Diff against main by default. Fall back to origin/main for checkouts that
# have no local main branch (e.g. a new worktree of a single-branch clone);
# fail loudly rather than diffing against an empty base, which makes every
# `git diff` below error out and every path look changed.
if [ -z "$BASE" ]; then
  BASE="$(git merge-base main HEAD 2>/dev/null || git merge-base origin/main HEAD 2>/dev/null)"
fi
if [ -z "$BASE" ]; then
  echo "error: cannot compute merge-base with main (or origin/main); fetch main first:" >&2
  echo "  git fetch origin +refs/heads/main:refs/remotes/origin/main" >&2
  exit 1
fi

# Changes that cannot affect a build or test result must not trigger tests or
# compilation, so every diff below excludes them: documentation (markdown
# anywhere in the tree) and .gitignore files (builds and Docker contexts do not
# read them; the latter use .dockerignore).
NON_BUILD_EXCLUDES=(
  ':(exclude)*.md'
  ':(glob,exclude)**/*.md'
  ':(glob,exclude)**/*.mdx'
  ':(glob,exclude)**/.gitignore'
)

# Files that no CI job reads, although they sit under a path that triggers
# jobs (bin/ or the sql package). List a path here only when nothing a job
# runs (its steps, Makefiles, scripts, npm/skargo/gradle builds) reads it;
# anything not listed keeps triggering.
NO_CI_JOB_EXCLUDES=(
  # Docker image build, publish and bootstrap-bump scripts, run by GHA /
  # Buildkite docker-publish or by hand. Regular CI jobs use the
  # already-published images and never build these (HACKING.md, "Publishing CI
  # Docker images").
  ':(exclude)bin/apt-install.sh'
  ':(exclude)bin/build_docker_images.sh'
  ':(exclude)bin/build_prod_skdb_images.sh'
  ':(exclude)bin/bump_bootstrap.sh'
  ':(exclude)bin/check_bootstrap_token.sh'
  ':(exclude)bin/check_ci_images.sh'
  ':(exclude)bin/check_push_access.sh'
  ':(exclude)bin/ci_docker_publish.sh'
  ':(exclude)bin/ci_sync_repos.sh'
  ':(glob,exclude)bin/release_docker*.sh'
  ':(exclude)sql/Dockerfile'
  ':(exclude)sql/server/core/Dockerfile'
  ':(exclude)sql/server/dev/Dockerfile'
  # npm publishing, run only by the root Makefile's publish-* targets.
  ':(exclude)bin/release_npm.sh'
  # Local developer tooling. The formatting gate (fast-checks) does not execute
  # these hooks, so they keep not triggering the test jobs below.
  ':(exclude)bin/claude_hooks/'
  ':(exclude)bin/git_hooks/'
  ':(exclude)bin/migrate-old-history-branches.sh'
  # skdb consumer smoke tests for `make check-vite` and `make test-bun`, which no
  # job runs. sql/ts's tsconfig.json and eslint.config.js exclude them, and they
  # are not npm workspaces.
  ':(exclude)sql/ts/bun/'
  ':(exclude)sql/ts/vitejs/'
)

# The bin/ scripts that CI jobs execute, grouped by the job set that reads
# them. A change to any other bin/ file (merge-bot.sh, release tooling, image
# build scripts, hooks) triggers no job beyond fast-checks, whose `make
# check-sh` lints and selftests every *.sh. List a script here only when a
# job's steps, the Makefiles those steps run, or the Dockerfiles those jobs
# build actually execute it.
BIN_TS_JOB_SCRIPTS=(
  bin/cd_sh
  bin/check-ts.sh
  bin/build_runtime.sh
  bin/install_runtime.sh
  bin/native_artifacts_cache_key.sh
  # Only the npm-cache mark/prune steps; their failures just warn.
  bin/ci_npm_cache.sh
)
# Wraps `skargo test` for the compiler-tests job and every skip-package-tests
# job.
BIN_PACKAGE_TEST_SCRIPTS=(
  bin/run-sktest.sh
)
# Runs in the skdb job's cache steps, where a failure fails the step.
BIN_SKDB_SCRIPTS=(
  bin/ci_skdb_bin_cache.sh
)
# Shared CI step helpers called by both CircleCI and Buildkite jobs.
BIN_COMPILER_SCRIPTS=(
  bin/ci_compiler_build.sh
  bin/ci_stage0_cache.sh
)
BIN_COMPILER_TEST_SCRIPTS=(
  bin/ci_compiler_tests.sh
)
BIN_BACKEND_REGRESSION_SCRIPTS=(
  bin/ci_backend_regressions.sh
)
BIN_PACKAGE_HELPER_SCRIPTS=(
  bin/ci_package.sh
)
BIN_CHECK_TS_SCRIPTS=(
  bin/check-tscert.sh
  bin/ci_check_ts_matrix.sh
)
BIN_EXAMPLES_SCRIPTS=(
  bin/ci_check_examples.sh
)

# Exit 0 when the diff restricted to the given paths has no build-relevant change.
changed() {
  git diff --quiet HEAD "$BASE" -- "$@" "${NON_BUILD_EXCLUDES[@]}" \
    "${NO_CI_JOB_EXCLUDES[@]}"
}

# Like changed(), without NO_CI_JOB_EXCLUDES (for publish / GHA-migrated jobs
# that specifically watch excluded paths like Dockerfiles or bin/check_ci_images.sh).
raw_changed() {
  git diff --quiet HEAD "$BASE" -- "$@" "${NON_BUILD_EXCLUDES[@]}"
}

changed examples/
examples=$?

shopt -s globstar nullglob

# Test-only paths are read only by the jobs that run them and are not part of
# what any package's dependents compile against, so a change confined to them
# schedules just those jobs: no reverse dependencies, no TS jobs, and no other
# test job of the same package. Each package's own tests/ is one: skargo
# compiles tests/*.sk only into the test target of the package it builds
# (manifest_targets in skiplang/skargo/src/manifest.sk), never into the library
# a dependent links, and no package, Makefile or script reads another package's
# tests/. A `tests = [...]` key in any Skargo.toml could point a test target
# elsewhere, so that disables the rule. TEST_ONLY_PATHS adds other such paths
# and overrides the tests/ default, each mapped to the jobs that read it: a
# Skargo package directory stands for that package's job, and the compiler
# package's three jobs (COMPILER_JOBS below) are named individually.
declare -A TEST_ONLY_PATHS=(
  # C regression tests run by the compiler job's "Run runtime regressions"
  # step only; prelude's build.sk and runtime/Makefile do not compile them.
  [skiplang/prelude/runtime/tests]=compiler
  # The language suite: tests/tests.sk also reads invalid_tests/, and only the
  # compiler-tests job runs it. `make STAGE=1` builds the binaries alone.
  # Reactive backend codegen/DWARF tests under tests/reactive/ are run by
  # backend-regressions instead.
  [skiplang/compiler/tests]=compiler-tests
  [skiplang/compiler/tests/reactive]=backend-regressions
  [skiplang/compiler/invalid_tests]=compiler-tests
  # The backend regression runner, its test modules and the helpers they
  # import or compile, run only by backend-regressions -- except
  # incremental_profile.py, which wraps the build, language-suite and backend
  # steps of all three compiler jobs (and is self-contained).
  [skiplang/compiler/tools]=backend-regressions
  [skiplang/compiler/tools/incremental_profile.py]="compiler compiler-tests backend-regressions"
  # skdb's native test driver and data, read only by the skdb job's
  # `make test-native` (test_sql.sh and the scripts/SQL it runs) and by the
  # local-only `make test-replication`/`test-tpc` targets. The skdb binary
  # builds from sql/src, and the skdb-wasm job exercises sql/src through the
  # wasm library plus the TS client in sql/ts, the Java server in sql/server
  # and privacy/init.sql -- none of these paths reaches it, so a change
  # confined to them schedules the skdb job alone (#1639).
  [sql/test]=sql
  [sql/tpch]=sql
  [sql/test_*.sh]=sql
  [sql/test_*.sql]=sql
  [sql/unit.sql]=sql
  [sql/unit_tests.sh]=sql
  [sql/init_test_privacy.sql]=sql
)
narrow_tests=true
grep -qE '^tests *=' -- **/Skargo.toml && narrow_tests=false

# SK_LIB_CHANGED: the package's library or binaries changed, which its
# dependents and the TS jobs see. SK_CHANGED: the package's own job must run;
# for skiplang/compiler, all three of its jobs.
declare -A SK_CHANGED SK_LIB_CHANGED
# The compiler package is the one package with several jobs: `compiler` builds
# stage0/stage1 (and runs the runtime regressions), and compiler-tests and
# backend-regressions test that build. Every job that needs the build (those
# two, skargo's, and candidate-toolchain jobs) requires `compiler`, so a job
# that only consumes the build schedules `compiler` alone, not the compiler's
# own test jobs.
declare -A COMPILER_JOBS=([compiler]=false [compiler-tests]=false [backend-regressions]=false)
# Schedule the jobs named by a TEST_ONLY_PATHS value.
schedule() {
  local job
  for job in "$@"; do
    if [ -n "${COMPILER_JOBS[$job]+set}" ]; then
      COMPILER_JOBS["$job"]=true
    else
      SK_CHANGED["$job"]=true
    fi
  done
}
for skargo_toml in **/Skargo.toml; do
  dir=$(dirname "$skargo_toml")
  test_only=()
  if $narrow_tests; then
    test_only=(":^$dir/tests")
    for path in "${!TEST_ONLY_PATHS[@]}"; do test_only+=(":^$path"); done
  fi
  changed "$dir" :^"$dir/ts" "${test_only[@]}" \
    && SK_LIB_CHANGED["$dir"]=false || SK_LIB_CHANGED["$dir"]=true
  SK_CHANGED["$dir"]=${SK_LIB_CHANGED["$dir"]}
  if $narrow_tests && [ -z "${TEST_ONLY_PATHS[$dir/tests]+set}" ] \
     && ! changed "$dir/tests"; then
    SK_CHANGED["$dir"]=true
  fi
done
if $narrow_tests; then
  for path in "${!TEST_ONLY_PATHS[@]}"; do
    excludes=()
    for other in "${!TEST_ONLY_PATHS[@]}"; do
      case "$other" in "$path"/*) excludes+=(":^$other") ;; esac
    done
    # shellcheck disable=SC2086 # a value lists one or more jobs
    changed "$path" "${excludes[@]}" || schedule ${TEST_ONLY_PATHS[$path]}
  done
fi

# The Docker images ship a stage0 toolchain built from the pinned bootstrap and
# the prelude runtime. When this diff changes those inputs, jobs that compile
# with the image's toolchain would still test the previously published one, so
# a broken bootstrap or runtime only shows up after the next publish (#1602).
# Instead, run every job that compiles Skip code, have each wait for `compiler`,
# and install the stage0 it built. Marking the prelude changed reaches all of
# them: every package depends on it, and it routes to the skdb and skipruntime
# job sets below. check-ts and check-examples don't use the Skip toolchain and
# are unaffected.
candidate=false
if ! changed skiplang/compiler/bootstrap skiplang/compiler/Makefile \
     skiplang/prelude/runtime ':^skiplang/prelude/runtime/tests' \
     skiplang/prelude/Makefile skiplang/prelude/libbacktrace \
     bin/ci_install_candidate_toolchain.sh; then
  candidate=true
  SK_CHANGED[skiplang/compiler]=true
  SK_LIB_CHANGED[skiplang/compiler]=true
  SK_CHANGED[skiplang/prelude]=true
  SK_LIB_CHANGED[skiplang/prelude]=true
fi

# Retest every package that (transitively) depends on a changed one, so a change
# to a shared library reaches its dependents' jobs. The reverse dependency graph
# is derived from the `path = "..."` entries in each Skargo.toml (all dependency
# sections), rather than hand-maintained, so it stays correct as packages change.
declare -A SK_DEPS
for skargo_toml in **/Skargo.toml; do
  dir=$(dirname "$skargo_toml")
  deps=""
  while IFS= read -r dep_path; do
    [ -n "$dep_path" ] || continue
    resolved=$(realpath -m --relative-to=. "$dir/$dep_path" 2>/dev/null)
    [ -f "$resolved/Skargo.toml" ] && deps="$deps $resolved"
  done < <(awk '/^\[(dev-|build-)?dependencies\]/{d=1;next} /^\[/{d=0} d && /path"? *=/{print}' "$skargo_toml" \
           | grep -oE '"?path"? *= *"[^"]+"' | sed 's/.*"\(.*\)"/\1/')
  SK_DEPS["$dir"]="$deps"
done

declare -A SK_RDEPS
for pkg in "${!SK_DEPS[@]}"; do
  for dep in ${SK_DEPS[$pkg]}; do
    SK_RDEPS["$dep"]="${SK_RDEPS[$dep]:-} $pkg"
  done
done

# Cycle-safe BFS over the reverse graph, seeded with the packages whose library
# changed (a test-only change does not reach dependents).
queue=()
for pkg in "${!SK_LIB_CHANGED[@]}"; do ${SK_LIB_CHANGED["$pkg"]} && queue+=("$pkg"); done
while [ "${#queue[@]}" -gt 0 ]; do
  cur="${queue[0]}"; queue=("${queue[@]:1}")
  for dependent in ${SK_RDEPS["$cur"]:-}; do
    if [ "${SK_LIB_CHANGED[$dependent]:-false}" != true ]; then
      SK_LIB_CHANGED["$dependent"]=true
      SK_CHANGED["$dependent"]=true
      queue+=("$dependent")
    fi
  done
done

# Skargo's incremental integration tests exercise the compiler from this checkout.
# Schedule its producer even when only the driver changed, and rerun them when
# the compiler itself changes: skargo does not depend on the skc package, so the
# reverse-dependency walk above does not reach it (#1631). The compiler job also
# builds stage1/bin/skargo from skiplang/skargo, and compiler-tests runs
# `skargo test` with it, so a change to skargo's library or binaries reruns the
# compiler's test jobs too; a change confined to skargo's tests (#1864) needs
# only the build, which the producer step before the job list adds.
if ${SK_LIB_CHANGED[skiplang/skargo]:-false}; then
  SK_CHANGED[skiplang/compiler]=true
fi
if ${SK_LIB_CHANGED[skiplang/compiler]:-false}; then
  SK_CHANGED[skiplang/skargo]=true
fi

check_ts=false
declare -A TS_CHANGED
# shellcheck disable=SC2046 # We actually want splitting in jq command output
for dir in $(jq --raw-output ".workspaces[]" package.json); do
  # A workspace's own lockfiles (e.g. Dependabot bumps of
  # examples/blogger/reactive_service/package-lock.json) do not affect the TS
  # jobs: they install with npm from the root, which resolves every workspace
  # from the root package-lock.json and ignores lockfiles inside workspaces.
  # check-examples still sees them through the examples/ diff.
  changed "$dir" ":^$dir/package-lock.json" ":^$dir/pnpm-lock.yaml" \
          ":^$dir/pnpm-workspace.yaml" \
    && TS_CHANGED["$dir"]=false || TS_CHANGED["$dir"]=true
  ${TS_CHANGED["$dir"]} && check_ts=true
done

# The TS packages build against the Skip libraries, not their tests.
for dir in "${!SK_LIB_CHANGED[@]}"; do
  ${SK_LIB_CHANGED["$dir"]} && TS_CHANGED["$dir"]=true
done

for dir in "${!TS_CHANGED[@]}"; do
  changed=${TS_CHANGED["$dir"]}
  while [ "$dir" != "." ] && [ "$dir" != "/" ]; do
    if ${TS_CHANGED["$dir"]:-false} && ! $changed; then break; fi
    TS_CHANGED["$dir"]=$changed
    dir=$(dirname "$dir")
  done
done

if ${TS_CHANGED[skiplang/skjson]}; then
  TS_CHANGED[sql]=true
  TS_CHANGED[skipruntime-ts]=true
fi
if ${TS_CHANGED[skiplang/prelude]}; then
  TS_CHANGED[sql]=true
  TS_CHANGED[skipruntime-ts]=true
fi

# Shared build and dependency infrastructure that no single workspace or Skargo
# package owns, so the allowlists above attribute it to no job. These paths feed
# the npm install + libskipruntime build shared by the TS jobs (check-ts,
# skipruntime, skipruntime-bun, skdb-wasm): the root lockfile pins compile inputs
# such as node-addon-api (linked by skipruntime-ts/addon/binding.gyp), and the
# Makefiles and the BIN_TS_JOB_SCRIPTS above drive those builds. Without this a
# change to e.g. the lockfile or skipruntime-ts/Makefile runs no CI at all, even
# though it can break those builds -- so route it to the TS job set.
# prebuild.mts links the Skip runtime TS sources into the workspaces whose
# typecheck/build scripts run it.
if ! changed \
     Makefile package.json package-lock.json "${BIN_TS_JOB_SCRIPTS[@]}" \
     skipruntime-ts/Makefile prebuild.mts; then
  check_ts=true
  TS_CHANGED[skipruntime-ts]=true
  TS_CHANGED[sql]=true
fi

# The other job-executed bin/ scripts, each routed to the jobs that read it.
if ! changed "${BIN_PACKAGE_TEST_SCRIPTS[@]}"; then
  for dir in "${!SK_CHANGED[@]}"; do
    [ "$dir" = skiplang/compiler ] || SK_CHANGED["$dir"]=true
  done
  COMPILER_JOBS[compiler-tests]=true
fi
if ! changed "${BIN_SKDB_SCRIPTS[@]}"; then
  SK_CHANGED[sql]=true
fi
if ! changed "${BIN_COMPILER_SCRIPTS[@]}"; then
  SK_CHANGED[skiplang/compiler]=true
  SK_CHANGED[skiplang/skargo]=true
fi
if ! changed "${BIN_COMPILER_TEST_SCRIPTS[@]}"; then
  COMPILER_JOBS[compiler-tests]=true
fi
if ! changed "${BIN_BACKEND_REGRESSION_SCRIPTS[@]}"; then
  COMPILER_JOBS[backend-regressions]=true
fi
if ! changed "${BIN_PACKAGE_HELPER_SCRIPTS[@]}"; then
  for dir in "${!SK_CHANGED[@]}"; do
    case "$dir" in
      sql | skipruntime-ts/* | skiplang/compiler) ;;
      *) SK_CHANGED["$dir"]=true ;;
    esac
  done
fi
if ! changed "${BIN_EXAMPLES_SCRIPTS[@]}"; then
  examples=1
fi

# skipruntime-ts/typesafety, prebuild configs, and standalone *.mts test scripts
# (plus their tsconfig/eslint/d.ts files) are excluded from npm workspaces, and
# bin/check-tscert.sh + bin/ci_check_ts_matrix.sh run inside check-ts only.
if ! changed \
     skipruntime-ts/typesafety tsconfig.prebuild.json eslint.prebuild.config.mjs \
     ':(glob)skiplang/prelude/runtime/tests/*.mts' \
     skiplang/prelude/runtime/tests/tsconfig.json \
     skiplang/prelude/runtime/tests/eslint.config.mjs \
     ':(glob)sql/server/test/*.mts' \
     ':(glob)sql/server/test/*.d.ts' \
     sql/server/test/tsconfig.json \
     sql/server/test/eslint.config.mjs \
     "${BIN_CHECK_TS_SCRIPTS[@]}"; then
  check_ts=true
fi

# The native-addon-unreleased job's test builds libskipruntime in Docker
# (skipruntime-ts/tests/native_addon_unreleased/run.sh -> bin/build_runtime.sh
# -> the `skipruntime` bake target), which builds skiplang/Dockerfile and
# skipruntime-ts/Dockerfile with the build contexts filtered by .dockerignore.
if ! changed \
     skiplang/Dockerfile skipruntime-ts/Dockerfile docker-bake.hcl .dockerignore
then
  TS_CHANGED[skipruntime-ts]=true
fi

# fast-checks (`make check-fmt` + `make check-sh`) is scheduled only when the
# diff touches a file those targets cover: the fmt-sk/fmt-c/fmt-js/fmt-py
# formatters' extensions (see the Makefile and .prettierignore) or a shell
# script (check-sh). NON_BUILD_EXCLUDES (docs, .gitignore) are covered by
# neither, so e.g. a doc-only change runs no job beyond setup and all-checks.
# NO_CI_JOB_EXCLUDES is deliberately not applied here: `make check-sh` lints
# every *.sh, including the excluded bin/ scripts.
fast_checks=false
if git diff --name-only -z --diff-filter=d "$BASE" HEAD -- . "${NON_BUILD_EXCLUDES[@]}" \
     | grep -zqE '\.(sk|sh|c|cc|cpp|h|hh|hpp|css|gyp|html|js|json|mjs|mts|ts|tsx|py)$|(^|/)\.vscode/extensions\.json$'; then
  fast_checks=true
fi

# Schedule every core CI job (used when shared CI plumbing or unknown spec
# sections change).
schedule_all_core() {
  for dir in "${!SK_CHANGED[@]}"; do SK_CHANGED["$dir"]=true; done
  check_ts=true
  fast_checks=true
  TS_CHANGED[sql]=true
  TS_CHANGED[skipruntime-ts]=true
  examples=1
}

# Shared CI specification changes (ci/spec.py): editing a job or service in
# ci/spec.py runs just the affected job(s) on BOTH CircleCI and Buildkite
# (#1601). Editing ci/render.py or CircleCI's ci/circleci_preamble.yml runs the
# full suite for the affected provider.
extra_spec_tree_sitter=false
extra_spec_check_ci_images=false
extra_spec_docker_publish=false

if ! changed ci/spec.py; then
  diff_out=$(python3 "$REPO_ROOT/ci/render.py" --diff-jobs "$BASE") || diff_out="*"
  while IFS= read -r section; do
    [ -n "$section" ] || continue
    case "$section" in
      compiler)
        SK_CHANGED[skiplang/compiler]=true
        SK_CHANGED[skiplang/skargo]=true ;;
      workspace:install)
        candidate=true
        SK_CHANGED[skiplang/compiler]=true
        SK_CHANGED[skiplang/skargo]=true ;;
      compiler-tests | backend-regressions) COMPILER_JOBS["$section"]=true ;;
      skargo) SK_CHANGED[skiplang/skargo]=true ;;
      skdb) SK_CHANGED[sql]=true ;;
      skdb-wasm) TS_CHANGED[sql]=true ;;
      check-ts) check_ts=true ;;
      fast-checks) fast_checks=true ;;
      skipruntime | skipruntime-bun | native-addon-unreleased)
        TS_CHANGED[skipruntime-ts]=true ;;
      check-examples) examples=1 ;;
      all-checks) ;;
      skip-package-build | skip-package-tests)
        for dir in "${!SK_CHANGED[@]}"; do
          case "$dir" in
            sql | skipruntime-ts/* | skiplang/compiler) ;;
            *) SK_CHANGED["$dir"]=true ;;
          esac
        done ;;
      extra:tree-sitter-skip) extra_spec_tree_sitter=true ;;
      extra:check-ci-images) extra_spec_check_ci_images=true ;;
      extra:docker-publish) extra_spec_docker_publish=true ;;
      extra:sync-*) ;;
      *) schedule_all_core ;;
    esac
  done <<< "$diff_out"
fi

if ! changed ci/render.py; then
  schedule_all_core
fi
if [ "$CI_PROVIDER" = circleci ] && ! changed ci/circleci_preamble.yml; then
  schedule_all_core
fi

# Resolve the compiler's jobs: a change to the package (or its library) runs all
# of them, and every job that consumes the compiler job's workspace needs that
# job: its own two test jobs, skargo's job (candidate_compiler) and, under a
# candidate toolchain, every image-toolchain job (candidate_params).
if ${SK_CHANGED[skiplang/compiler]:-false}; then
  for job in "${!COMPILER_JOBS[@]}"; do COMPILER_JOBS["$job"]=true; done
fi
if ${COMPILER_JOBS[compiler-tests]} || ${COMPILER_JOBS[backend-regressions]} \
   || ${SK_CHANGED[skiplang/skargo]:-false} || $candidate; then
  COMPILER_JOBS[compiler]=true
fi

# Extra jobs migrated from GitHub Actions for Buildkite (CircleCI ignores
# EXTRA_JOB lines because those run in GHA on SkipLabs).
extra_tree_sitter=$extra_spec_tree_sitter
if ! raw_changed \
     skiplang/tree-sitter-skip \
     skiplang/compiler/src/frontend/SkipParser.sk \
     skiplang/compiler/src/frontend/SkipLexer.sk \
     .github/workflows/tree-sitter-skip.yml \
     bin/ci_tree_sitter.sh; then
  extra_tree_sitter=true
fi

extra_check_ci_images=$extra_spec_check_ci_images
if ! raw_changed \
     ci .circleci .buildkite docker-bake.hcl bin/check_ci_images.sh \
     .github/workflows/docker-publish.yml; then
  extra_check_ci_images=true
fi

extra_docker_publish=$extra_spec_docker_publish
if ! raw_changed \
     skiplang/prelude \
     :^skiplang/prelude/tests \
     :^skiplang/prelude/runtime/tests \
     :^skiplang/prelude/ts \
     skiplang/compiler/bootstrap \
     skiplang/compiler/Makefile \
     Dockerfile \
     skiplang/Dockerfile \
     docker-bake.hcl \
     .dockerignore \
     bin/apt-install.sh \
     bin/ci_docker_publish.sh \
     bin/llvm-snapshot.gpg.key \
     requirements-dev.txt \
     sql/Dockerfile \
     sql/server/dev/Dockerfile \
     .github/workflows/docker-publish.yml; then
  extra_docker_publish=true
fi

# Emit the neutral job selection manifest.
echo "CANDIDATE=$candidate"

$fast_checks && echo "JOB fast-checks"
$check_ts && echo "JOB check-ts"

# Sort package directories so emitted output is deterministic across bash runs.
mapfile -t sorted_dirs < <(printf '%s\n' "${!SK_CHANGED[@]}" | LC_ALL=C sort)
for dir in "${sorted_dirs[@]}"; do
  if ${SK_CHANGED["$dir"]}; then
    case "$dir" in
      skipruntime-ts/*)
        TS_CHANGED[skipruntime-ts]=true
        ;;
      sql)
        echo "JOB skdb"
        ;;
      skiplang/compiler) ;;
      skiplang/skargo)
        echo "PKG $dir skargo tests"
        ;;
      *)
        if ! [[ "$dir" =~ ^[A-Za-z0-9._][A-Za-z0-9._/-]*$ ]] || [[ "/$dir/" == *"/../"* ]]; then
          echo "ci_select_jobs.sh: unsafe package directory: $dir" >&2
          exit 1
        fi
        name=$(basename "$dir")
        if [ -d "$dir/tests" ]; then
          echo "PKG $dir $name tests"
        else
          echo "PKG $dir $name build"
        fi
        ;;
    esac
  fi
done

${COMPILER_JOBS[compiler]} && echo "JOB compiler"
${COMPILER_JOBS[compiler-tests]} && echo "JOB compiler-tests"
${COMPILER_JOBS[backend-regressions]} && echo "JOB backend-regressions"
${TS_CHANGED[sql]} && echo "JOB skdb-wasm"
if ${TS_CHANGED[skipruntime-ts]}; then
  echo "JOB skipruntime"
  echo "JOB skipruntime-bun"
  echo "JOB native-addon-unreleased"
fi
(( examples != 0 )) && echo "JOB check-examples"

$extra_tree_sitter && echo "EXTRA_JOB tree-sitter-skip"
$extra_check_ci_images && echo "EXTRA_JOB check-ci-images"
$extra_docker_publish && echo "EXTRA_JOB docker-publish"

exit 0
