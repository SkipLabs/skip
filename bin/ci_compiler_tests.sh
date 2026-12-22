#!/bin/bash
#
# ci_compiler_tests.sh — run the compiler language suite on stage1/bin/skc
# under incremental_profile.py.
#
# Usage: bin/ci_compiler_tests.sh [--junit-dir <dir>]

set -euo pipefail

JUNIT_DIR="${HOME}/test-results"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --junit-dir)
      JUNIT_DIR="$2"
      shift 2
      ;;
    *)
      echo "usage: $0 [--junit-dir <dir>]" >&2
      exit 2
      ;;
  esac
done

mkdir -p "$JUNIT_DIR"
JUNIT_DIR=$(cd "$JUNIT_DIR" && pwd)
root=$(pwd)

cd skiplang/compiler
stage1_bin=$(realpath ./stage1/bin)
batch_dir=$(mktemp -d "${TMPDIR:-/tmp}/skc_test_batch.XXXXXX")
prebatch_pid=""
cleanup_prebatch() {
  if [ -n "$prebatch_pid" ] && kill -0 "$prebatch_pid" 2>/dev/null; then
    kill "$prebatch_pid" 2>/dev/null || true
    wait "$prebatch_pid" 2>/dev/null || true
  fi
  rm -rf "$batch_dir"
}
trap cleanup_prebatch EXIT

# Overlap the ~1,000 invalid_tests `skc --batch` compiles with compilation (on
# a cold build) or startup (on a cached test binary hit).
# - Cache hit: `target/host/release/test` was restored by Buildkite cache, so
#   all 16 cores are free for prebatch (~6-8s) before tests execute.
# - Cache miss: run 4 shards at nice 10 so parallel C/C++ and LLVM `clang++`
#   workers during `skc [test]` compilation keep full CPU priority while
#   prebatch still finishes ~60s+ before tests start.
if [ -x target/host/release/test ]; then
  echo "[compiler-tests-bin cache hit] executing cached target/host/release/test"
  rm -f "$JUNIT_DIR/skc.xml"
  PATH="$stage1_bin:$PATH" python3 tools/prebatch_invalid_tests.py \
    --out-dir "$batch_dir" --jobs 16 &
  prebatch_pid=$!

  python3 tools/incremental_profile.py run \
    --root "$PWD" --label ci-compiler-tests \
    --disk-gib 20 --reserve-gib 8 --rss-gib 32 --timeout 5400 \
    -- env PATH="$stage1_bin:$PATH" \
    SKC_TEST_BATCH_DIR="$batch_dir" SKC_TEST_BATCH_PREBUILT=1 \
    ./target/host/release/test \
    --junitxml="$JUNIT_DIR/skc.xml" -j16 || {
    tail -n 100 runs/ci-compiler-tests/command.log
    exit 1
  }
else
  nice -n 10 env PATH="$stage1_bin:$PATH" python3 tools/prebatch_invalid_tests.py \
    --out-dir "$batch_dir" --jobs 4 &
  prebatch_pid=$!

  # The dev profile merges skc, skfmt and every test into one binary;
  # incremental specialization of that combined graph exceeds this job's memory
  # budget. Release builds the same tests separately.
  python3 tools/incremental_profile.py run \
    --root "$PWD" --label ci-compiler-tests \
    --disk-gib 20 --reserve-gib 8 --rss-gib 32 --timeout 5400 \
    -- env PATH="$stage1_bin:$PATH" \
    SKTEST_PROFILE=release \
    SKTEST_SKCOPT=--no-thinlto \
    SKTEST_ONE_SHOT=1 SKTEST_JOBS=16 SKTEST_BUILD_JOBS=16 \
    SKC_TEST_BATCH_DIR="$batch_dir" SKC_TEST_BATCH_PREBUILT=1 \
    SKTEST_JUNIT="$JUNIT_DIR/skc.xml" \
    "$root/bin/run-sktest.sh" || {
    tail -n 100 runs/ci-compiler-tests/command.log
    exit 1
  }
fi

grep -E '(Finished:|test result:|^[[:space:]]*Total:)' \
  runs/ci-compiler-tests/command.log | tail -n 10 || true
