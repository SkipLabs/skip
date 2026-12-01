#!/bin/bash

# TODO: This is flaky as it relies on coarse directory-level diffs.

# Diff against main. Fall back to origin/main for checkouts that have no
# local main branch (e.g. a new worktree of a single-branch clone); fail loudly
# rather than diffing against an empty base, which makes every `git diff` below
# error out and every path look changed.
BASE="$(git merge-base main HEAD 2>/dev/null || git merge-base origin/main HEAD 2>/dev/null)"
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

# Files that no CircleCI job reads, although they sit under a path that
# triggers jobs (bin/ or the sql package). List a path here only when nothing
# a job runs (its steps, Makefiles, scripts, npm/skargo/gradle builds) reads it;
# anything not listed keeps triggering.
NO_CI_JOB_EXCLUDES=(
  # Docker image build, publish and bootstrap-bump scripts, run by GitHub
  # Actions or by hand. CircleCI jobs use the already-published images and
  # never build these (HACKING.md, "Publishing CI Docker images").
  ':(exclude)bin/apt-install.sh'
  ':(exclude)bin/build_docker_images.sh'
  ':(exclude)bin/build_prod_skdb_images.sh'
  ':(exclude)bin/bump_bootstrap.sh'
  ':(exclude)bin/check_bootstrap_token.sh'
  ':(exclude)bin/check_ci_images.sh'
  ':(exclude)bin/check_push_access.sh'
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
# Read by check-ts, skipruntime, skipruntime-bun, skdb-wasm and
# native-addon-unreleased (directly, or via the root/skipruntime-ts/sql
# Makefiles and the native-addon run.sh / skipruntime-ts Dockerfile).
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
# Runs TScert over skipruntime-ts/typesafety/ in the check-tscert job.
BIN_TSCERT_SCRIPTS=(
  bin/check-tscert.sh
)

# Exit 0 when the diff restricted to the given paths has no build-relevant change.
changed() {
  git diff --quiet HEAD "$BASE" -- "$@" "${NON_BUILD_EXCLUDES[@]}" \
    "${NO_CI_JOB_EXCLUDES[@]}"
}

changed examples/
examples=$?

shopt -s globstar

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
  [skiplang/compiler/tests]=compiler-tests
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
    # shellcheck disable=SC2086 # a value lists one or more jobs
    changed "$path" || schedule ${TEST_ONLY_PATHS[$path]}
  done
fi

# The Docker images ship a stage0 toolchain built from the pinned bootstrap and
# the prelude runtime. When this diff changes those inputs, jobs that compile
# with the image's toolchain would still test the previously published one, so
# a broken bootstrap or runtime only shows up after the next publish (#1602).
# Instead, run every job that compiles Skip code, have each wait for `compiler`,
# and install the stage0 it built (base.yml: use-candidate-toolchain). Marking
# the prelude changed reaches all of them: every package depends on it, and it
# routes to the skdb and skipruntime job sets below. check-ts and
# check-examples don't use the Skip toolchain and are unaffected.
candidate=false
if ! changed skiplang/compiler/bootstrap skiplang/compiler/Makefile \
     skiplang/prelude/runtime ':^skiplang/prelude/runtime/tests' \
     skiplang/prelude/Makefile skiplang/prelude/libbacktrace; then
  candidate=true
  SK_CHANGED[skiplang/compiler]=true
  SK_LIB_CHANGED[skiplang/compiler]=true
  SK_CHANGED[skiplang/prelude]=true
  SK_LIB_CHANGED[skiplang/prelude]=true
fi

# Emit the parameters that make an image-toolchain job use the candidate
# toolchain, when there is one.
candidate_params() {
  if $candidate; then
    echo "          candidate_toolchain: true"
    echo "          requires:"
    echo "            - compiler"
  fi
}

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
check_tscert=false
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
# prebuild.mjs links the Skip runtime TS sources into the workspaces whose
# typecheck/build scripts run it.
if ! changed \
     Makefile package.json package-lock.json "${BIN_TS_JOB_SCRIPTS[@]}" \
     skipruntime-ts/Makefile prebuild.mjs; then
  check_ts=true
  TS_CHANGED[skipruntime-ts]=true
  TS_CHANGED[sql]=true
fi

# The other job-executed bin/ scripts, each routed to the jobs that read it:
# run-sktest.sh wraps `skargo test` for compiler-tests and every
# skip-package-tests job, and ci_skdb_bin_cache.sh runs in the skdb job's cache
# steps. Any other bin/ change (e.g. bin/merge-bot.sh, #1752) triggers no job
# beyond fast-checks.
if ! changed "${BIN_PACKAGE_TEST_SCRIPTS[@]}"; then
  for dir in "${!SK_CHANGED[@]}"; do
    [ "$dir" = skiplang/compiler ] || SK_CHANGED["$dir"]=true
  done
  COMPILER_JOBS[compiler-tests]=true
fi
if ! changed "${BIN_SKDB_SCRIPTS[@]}"; then
  SK_CHANGED[sql]=true
fi

# TScert verifies skipruntime-ts/typesafety/ against the public API declarations
# of @skipruntime/core, @skipruntime/helpers, @skipruntime/server, and
# @skipruntime/wasm. skipruntime-ts/typesafety is excluded from npm workspaces,
# so also trigger check-ts when the probes or check scripts themselves change.
if ! changed \
     skipruntime-ts/core skipruntime-ts/helpers \
     skipruntime-ts/server skipruntime-ts/wasm \
     skipruntime-ts/typesafety "${BIN_TSCERT_SCRIPTS[@]}"; then
  check_tscert=true
fi
if ! changed skipruntime-ts/typesafety; then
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
     | grep -zqE '\.(sk|sh|c|cc|cpp|h|hh|hpp|css|gyp|html|js|json|mjs|ts|tsx|py)$|(^|/)\.vscode/extensions\.json$'; then
  fast_checks=true
fi

# A PR that edits a job's definition in base.yml must run that job, or the edit
# goes untested until an unrelated PR triggers it (#1601). Split base.yml into
# sections (each job under `jobs:`, every other top-level key) and print the
# names of those that differ between BASE and HEAD, ignoring comment-only and
# blank lines (a comment above a job would otherwise count towards the previous
# one). config.yml and this script need no rule: every pipeline processes
# config.yml as its entry config and runs this script in the setup job.
changed_base_yml_sections() {
  awk '
    FNR == 1 { f = (FILENAME == ARGV[1]) ? 1 : 2; top = ""; key = "" }
    /^[ \t]*(#.*)?$/ { next }
    /^[^ ]/ { top = $1; sub(/:.*/, "", top); key = top }
    top == "jobs" && /^  [^ #]/ { key = $1; sub(/:.*/, "", key) }
    { text[f, key] = text[f, key] $0 "\n"; keys[key] }
    END { for (k in keys) if (text[1, k] != text[2, k]) print k }
  ' <(git show "$BASE:.circleci/base.yml" 2>/dev/null) \
    <(git show "HEAD:.circleci/base.yml" 2>/dev/null)
}
if ! changed .circleci/base.yml; then
  while IFS= read -r section; do
    case "$section" in
      # compiler-tests, skargo and backend-regressions run on the compiler
      # job's workspace.
      compiler)
        SK_CHANGED[skiplang/compiler]=true
        SK_CHANGED[skiplang/skargo]=true ;;
      compiler-tests | backend-regressions) COMPILER_JOBS["$section"]=true ;;
      skdb) SK_CHANGED[sql]=true ;;
      skdb-wasm) TS_CHANGED[sql]=true ;;
      check-ts) check_ts=true ;;
      check-tscert) check_tscert=true ;;
      fast-checks) fast_checks=true ;;
      skipruntime | skipruntime-bun | native-addon-unreleased) TS_CHANGED[skipruntime-ts]=true ;;
      check-examples) examples=1 ;;
      all-checks) ;;
      # Every Skargo package except these gets a skip-package-* job below.
      # skargo's job needs compiler, which the producer step below schedules.
      skip-package-build | skip-package-tests)
        for dir in "${!SK_CHANGED[@]}"; do
          case "$dir" in
            sql | skipruntime-ts/* | skiplang/compiler) ;;
            *) SK_CHANGED["$dir"]=true ;;
          esac
        done ;;
      # `commands:` (custom-checkout), `version:`, or a job this list does not
      # know: schedule everything.
      *)
        for dir in "${!SK_CHANGED[@]}"; do SK_CHANGED["$dir"]=true; done
        check_ts=true
        check_tscert=true
        fast_checks=true
        TS_CHANGED[sql]=true
        TS_CHANGED[skipruntime-ts]=true
        examples=1
        ;;
    esac
  done < <(changed_base_yml_sections)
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

cat .circleci/base.yml

JOBS=$(mktemp)
trap 'rm -f "$JOBS"' EXIT

# Names of every job scheduled below, so the `all-checks` gate can require them.
NAMES=()

# The brace group runs in the current shell (redirection does not fork it), so
# NAMES accumulates across the blocks below.
{
if $fast_checks
then
    echo "      - fast-checks"
    NAMES+=(fast-checks)
fi

if $check_ts
then
    echo "      - check-ts"
    NAMES+=(check-ts)
fi

if $check_tscert
then
    echo "      - check-tscert"
    NAMES+=(check-tscert)
fi

for dir in "${!SK_CHANGED[@]}"; do
  if ${SK_CHANGED["$dir"]}; then
    case "$dir" in
      skipruntime-ts/* )
        TS_CHANGED[skipruntime-ts]=true
        ;;
      sql)
        if $candidate; then
          echo "      - skdb:"
          candidate_params
        else
          echo "      - skdb"
        fi
        NAMES+=(skdb)
        ;;
      # Emitted from COMPILER_JOBS below.
      skiplang/compiler) ;;
      skiplang/skargo)
        echo "      - skip-package-tests:"
        echo "          dir: $dir"
        echo "          name: skargo"
        echo "          candidate_compiler: true"
        # Its suites each build sample packages with the candidate compiler
        # and take 1.5-5 min; run four at once so the job, which waits for
        # compiler, is bounded by the longest suite rather than their sum.
        echo "          resource_class: large.gen2"
        echo "          test_jobs: 4"
        echo "          requires:"
        echo "            - compiler"
        NAMES+=(skargo)
        ;;
      *)
        name=$(basename "$dir")
        if [ -d "$dir/tests" ]; then
          echo "      - skip-package-tests:"
        else
          echo "      - skip-package-build:"
        fi
        echo "          dir: $dir"
        echo "          name: $name"
        candidate_params
        NAMES+=("$name")
    esac
  fi
done

if ${COMPILER_JOBS[compiler]}
then
    echo "      - compiler"
    NAMES+=(compiler)
fi
# These run on the compiler job's stage1 build, beside the other jobs that wait
# for it, instead of extending the compiler job itself.
for job in compiler-tests backend-regressions; do
    if ${COMPILER_JOBS[$job]}; then
        echo "      - $job:"
        echo "          requires:"
        echo "            - compiler"
        NAMES+=("$job")
    fi
done

if ${TS_CHANGED[sql]}
then
    if $candidate; then
        echo "      - skdb-wasm:"
        candidate_params
    else
        echo "      - skdb-wasm"
    fi
    NAMES+=(skdb-wasm)
fi

if ${TS_CHANGED[skipruntime-ts]}
then
    for job in skipruntime skipruntime-bun; do
        if $candidate; then
            echo "      - $job:"
            candidate_params
        else
            echo "      - $job"
        fi
    done
    # The release rehearsal runs beside them, not inside `skipruntime` (see the
    # job in base.yml): it builds its own toolchain in Docker, so it never
    # waits for `compiler`.
    echo "      - native-addon-unreleased"
    NAMES+=(skipruntime skipruntime-bun native-addon-unreleased)
fi

if (( examples != 0 ))
then
    echo "      - check-examples"
    NAMES+=(check-examples)
fi
} > "$JOBS"

# Schedule every triggered job in a single `ci` workflow, gated by `all-checks`.
# The gate depends on all of them, so its status context (`ci/circleci:
# ci/all-checks` -- see the note on the job in base.yml) only turns green once
# every triggered job has passed. It is always emitted -- even when no jobs are
# triggered -- so it is a stable required check that branch protection /
# auto-merge can wait on regardless of the diff.
echo "workflows:"
echo "  ci:"
echo "    jobs:"
cat "$JOBS"
if [ "${#NAMES[@]}" -gt 0 ]; then
  echo "      - all-checks:"
  echo "          requires:"
  for name in "${NAMES[@]}"; do
    echo "            - $name"
  done
else
  echo "      - all-checks"
fi
