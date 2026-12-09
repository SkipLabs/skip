#!/bin/bash
#
# ci_compiler_build.sh — build stage1 compiler while running prelude C/Wasm
# runtime regressions in parallel, and stage runtime objects for caching.
# Shared by CircleCI and Buildkite.

set -euo pipefail

# The runtime C/Wasm checks are independent of the compiler build; run them in
# the background so they overlap the build instead of serializing in front of it.
bash skiplang/prelude/runtime/tests/run.sh > /tmp/runtime-regressions.log 2>&1 &
runtime_pid=$!

cd skiplang/compiler
# `make STAGE=1` builds in parallel (JOBS defaults to min(nproc, 8)): stage0's
# links run concurrently and the stage skargo builds are prerequisite-ordered,
# so they no longer race on the per-unit state.db files (#1581).
python3 tools/incremental_profile.py run \
  --root "$PWD" --label ci-compiler-build \
  --disk-gib 20 --reserve-gib 8 --rss-gib 14 --timeout 5400 \
  -- make STAGE=1 || {
  tail -n 100 runs/ci-compiler-build/command.log
  kill "$runtime_pid" 2>/dev/null || true
  exit 1
}

wait "$runtime_pid" || {
  cat /tmp/runtime-regressions.log
  exit 1
}
cp /tmp/runtime-regressions.log runs/
mkdir -p /tmp/stage0-runtime
cd ../prelude/runtime
cp -p ./*.o ./*.a /tmp/stage0-runtime/
