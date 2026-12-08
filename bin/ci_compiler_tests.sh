#!/bin/bash
#
# ci_compiler_tests.sh — run the compiler language suite on stage1/bin/skc
# under incremental_profile.py. Shared by CircleCI and Buildkite.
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
# The dev profile merges skc, skfmt and every test into one binary;
# incremental specialization of that combined graph exceeds this job's memory
# budget. Release builds the same tests separately.
python3 tools/incremental_profile.py run \
  --root "$PWD" --label ci-compiler-tests \
  --disk-gib 20 --reserve-gib 8 --rss-gib 14 --timeout 5400 \
  -- env PATH="$(realpath ./stage1/bin):$PATH" \
  GIT_COMMIT_HASH="$(git rev-parse --short HEAD)" SKTEST_PROFILE=release \
  SKTEST_ONE_SHOT=1 SKTEST_JOBS=12 SKTEST_JUNIT="$JUNIT_DIR/skc.xml" \
  "$root/bin/run-sktest.sh" || {
  tail -n 100 runs/ci-compiler-tests/command.log
  exit 1
}
