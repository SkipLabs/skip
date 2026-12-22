#!/bin/bash
#
# check-sh.sh — run the independent read-only shell/CI verification checks in
# parallel with per-check log capture and deterministic output ordering.
# Called by `make check-sh` (and CI's `fast-checks` job).

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."
cd "$REPO"

detect_jobs() {
  local cpus=""
  if command -v nproc >/dev/null 2>&1; then
    cpus=$(nproc)
  elif command -v sysctl >/dev/null 2>&1; then
    cpus=$(sysctl -n hw.ncpu 2>/dev/null || true)
  fi
  case "$cpus" in
    '' | *[!0-9]* | 0) cpus=2 ;;
  esac
  if [ "$cpus" -gt 9 ]; then
    cpus=9
  fi
  echo "$cpus"
}

MAX_JOBS="${CHECK_SH_JOBS:-$(detect_jobs)}"
case "$MAX_JOBS" in
  '' | *[!0-9]* | 0)
    echo "check-sh.sh: invalid CHECK_SH_JOBS='$MAX_JOBS'" >&2
    exit 2
    ;;
esac

run_shellcheck() {
  find . \( -name node_modules -o -name libbacktrace -o -name tnt-tpch \) -prune -o \
    -name "*.sh" -print0 | xargs -0 -P "$MAX_JOBS" -n 8 shellcheck --exclude SC2181 --exclude SC2002
}

run_merge_bot_selftest() {
  # Run with a non-default MERGE_BOT_PATH_EST (mirroring downstream wrappers
  # like skjs) so any fixture that leaks the caller's heuristic fails in skip
  # CI instead of breaking downstream repos after merge.
  # shellcheck disable=SC2016
  MERGE_BOT_PATH_EST='if ($p | all(test("\\.md$"))) then 45 else 240 end' \
    bin/merge-bot.sh --selftest
}

run_buildkite_test_generate_py() {
  PYTHONDONTWRITEBYTECODE=1 python3 .buildkite/test_generate_pipeline.py
}

run_buildkite_test_benchmarks_py() {
  PYTHONDONTWRITEBYTECODE=1 python3 .buildkite/test_benchmarks_pipeline.py
}

run_buildkite_test_bump_bootstrap() {
  PYTHONDONTWRITEBYTECODE=1 python3 .buildkite/test_bump_bootstrap.py
}

run_buildkite_test_docker_publish() {
  PYTHONDONTWRITEBYTECODE=1 python3 .buildkite/test_docker_publish.py
}

run_ci_benchmarks_selftest() {
  PYTHONDONTWRITEBYTECODE=1 python3 bin/ci_benchmarks.py selftest
}

run_benchmarks_list() {
  PYTHONDONTWRITEBYTECODE=1 python3 benchmarks/run.py list >/dev/null
}

run_benchmarks_test_harness() {
  PYTHONDONTWRITEBYTECODE=1 python3 benchmarks/test_harness.py
}

run_buildkite_test_generate() {
  .buildkite/test_generate_pipeline.sh
}

run_ci_bk_annotate_selftest() {
  PYTHONDONTWRITEBYTECODE=1 python3 bin/ci_bk_annotate.py --selftest
}

run_bk_cache_selftest() {
  bin/ci_bk_cache.sh --selftest
}

run_stage1_deps_cache_selftest() {
  bin/ci_stage1_deps_cache.sh --selftest
}

run_stage1_bin_cache_selftest() {
  bin/ci_stage1_bin_cache.sh --selftest
}

run_compiler_tests_cache_selftest() {
  bin/ci_compiler_tests_cache.sh --selftest
}

run_dev_deps_cache_selftest() {
  bin/ci_dev_deps_cache.sh --selftest
}

run_build_ts_workspaces_selftest() {
  PYTHONDONTWRITEBYTECODE=1 python3 bin/build_ts_workspaces.py --selftest
}

run_ci_check_semi_linear_selftest() {
  bin/ci_check_semi_linear.sh --selftest
}

run_check_c_selftest() {
  bin/check-c.sh --selftest
}

run_compiler_test_prebatch() {
  PYTHONDONTWRITEBYTECODE=1 python3 skiplang/compiler/tools/test_prebatch_invalid_tests.py
}

run_check_example_lockfiles() {
  PYTHONDONTWRITEBYTECODE=1 python3 bin/check_example_lockfiles.py --selftest
  PYTHONDONTWRITEBYTECODE=1 python3 bin/check_example_lockfiles.py
}

# Ordered longest-first (LPT) so slower selftests start immediately and overlap
# with shorter checks. All checks are read-only on the repository and isolate
# temporary files in their own temp directories.
CHECK_NAMES=(
  "merge-bot --selftest"
  ".buildkite/test_generate_pipeline.sh"
  "shellcheck"
  ".buildkite/test_generate_pipeline.py"
  ".buildkite/test_benchmarks_pipeline.py"
  "bin/ci_bk_annotate.py --selftest"
  ".buildkite/test_bump_bootstrap.py"
  ".buildkite/test_docker_publish.py"
  "bin/ci_bk_cache.sh --selftest"
  "bin/ci_stage1_deps_cache.sh --selftest"
  "bin/ci_stage1_bin_cache.sh --selftest"
  "bin/ci_compiler_tests_cache.sh --selftest"
  "bin/ci_dev_deps_cache.sh --selftest"
  "bin/build_ts_workspaces.py --selftest"
  "bin/ci_check_semi_linear.sh --selftest"
  "bin/check-c.sh --selftest"
  "skiplang/compiler/tools/test_prebatch_invalid_tests.py"
  "benchmarks/test_harness.py"
  "bin/ci_benchmarks.py selftest"
  "benchmarks/run.py list"
  "bin/check_example_lockfiles.py"
)
CHECK_FUNCS=(
  run_merge_bot_selftest
  run_buildkite_test_generate
  run_shellcheck
  run_buildkite_test_generate_py
  run_buildkite_test_benchmarks_py
  run_ci_bk_annotate_selftest
  run_buildkite_test_bump_bootstrap
  run_buildkite_test_docker_publish
  run_bk_cache_selftest
  run_stage1_deps_cache_selftest
  run_stage1_bin_cache_selftest
  run_compiler_tests_cache_selftest
  run_dev_deps_cache_selftest
  run_build_ts_workspaces_selftest
  run_ci_check_semi_linear_selftest
  run_check_c_selftest
  run_compiler_test_prebatch
  run_benchmarks_test_harness
  run_ci_benchmarks_selftest
  run_benchmarks_list
  run_check_example_lockfiles
)

logdir=$(mktemp -d)
trap 'rm -rf "$logdir"' EXIT

pids=()
active=()

wait_for_slot() {
  while [ "${#active[@]}" -ge "$MAX_JOBS" ]; do
    local next=() p
    for p in "${active[@]}"; do
      if kill -0 "$p" 2>/dev/null; then
        next+=("$p")
      fi
    done
    active=("${next[@]+"${next[@]}"}")
    if [ "${#active[@]}" -ge "$MAX_JOBS" ]; then
      sleep 0.1
    fi
  done
}

for i in "${!CHECK_FUNCS[@]}"; do
  wait_for_slot
  "${CHECK_FUNCS[$i]}" >"$logdir/$i.log" 2>&1 &
  pid=$!
  pids+=("$pid")
  active+=("$pid")
done

failed=()
for i in "${!CHECK_FUNCS[@]}"; do
  rc=0
  wait "${pids[$i]}" || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "=== check-sh: ${CHECK_NAMES[$i]} (ok) ==="
  else
    echo "=== check-sh: ${CHECK_NAMES[$i]} (FAILED, exit $rc) ==="
    failed+=("${CHECK_NAMES[$i]}")
  fi
  cat "$logdir/$i.log"
done

if [ "${#failed[@]}" -gt 0 ]; then
  echo "check-sh.sh: failed checks: ${failed[*]}" >&2
  exit 1
fi
