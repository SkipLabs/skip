#!/bin/bash
#
# ci_package.sh — build or test a single Skargo package directory.
#
# Usage:
#   bin/ci_package.sh build <dir>
#   bin/ci_package.sh test <dir> [--jobs N] [--candidate-compiler] [--junit-dir DIR]

set -euo pipefail

if [ "$#" -lt 2 ]; then
  echo "usage: $0 <build|test> <dir> [options...]" >&2
  exit 2
fi

mode="$1"
dir="$2"
shift 2

case "$mode" in
  build)
    if [ "$#" -ne 0 ]; then
      echo "usage: $0 build <dir>" >&2
      exit 2
    fi
    cd "$dir"
    build_args=()
    # Capture --help instead of piping to `grep -q` under `set -o pipefail`:
    # an early reader close can SIGPIPE skargo (exit 141) and silently drop
    # --one-shot.
    help_out=$(skargo build --help 2>&1 || true)
    case "$help_out" in
      *--one-shot*) build_args+=(--one-shot) ;;
    esac
    skargo build ${build_args[@]+"${build_args[@]}"} --all-targets
    ;;

  test)
    test_jobs=2
    candidate_compiler=false
    junit_dir="${HOME}/test-results"
    while [ "$#" -gt 0 ]; do
      case "$1" in
        --jobs)
          test_jobs="$2"
          shift 2
          ;;
        --candidate-compiler)
          candidate_compiler=true
          shift
          ;;
        --junit-dir)
          junit_dir="$2"
          shift 2
          ;;
        *)
          echo "error: unknown option: $1" >&2
          exit 2
          ;;
      esac
    done
    mkdir -p "$junit_dir"
    junit_dir=$(cd "$junit_dir" && pwd)
    root=$(pwd)
    if $candidate_compiler; then
      export PATH="$root/skiplang/compiler/stage1/bin:$PATH"
      # Compile the merged test driver sequentially; its fixtures still
      # exercise development builds through the candidate compiler.
      export SKTEST_SKCOPT=--release
    fi
    junit_name=$(tr / - <<< "$dir")
    if [ "${BUILDKITE_PARALLEL_JOB_COUNT:-1}" -gt 1 ]; then
      junit_name="${junit_name}-shard${BUILDKITE_PARALLEL_JOB:-0}"
    fi
    junit_file="$junit_dir/${junit_name}.xml"
    cd "$dir"
    SKTEST_ONE_SHOT=1 SKTEST_JOBS="$test_jobs" \
      SKTEST_BUILD_JOBS="${SKTEST_BUILD_JOBS:-$test_jobs}" \
      SKTEST_JUNIT="$junit_file" \
      "$root/bin/run-sktest.sh"
    ;;

  *)
    echo "error: unknown mode '$mode' (expected build or test)" >&2
    exit 2
    ;;
esac
