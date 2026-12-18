#!/bin/bash
#
# ci_compiler_aux.sh — build stage1 skfmt and skargo in parallel with the
# prelude C/Wasm runtime regression tests (decoupled from the critical-path
# stage1 skc build in compiler).

set -euo pipefail

bash skiplang/prelude/runtime/tests/run.sh > /tmp/runtime-regressions.log 2>&1 &
runtime_pid=$!

root=$(pwd)
cd skiplang/compiler
python3 tools/incremental_profile.py run \
  --root "$PWD" --label ci-compiler-aux \
  --disk-gib 20 --reserve-gib 8 --rss-gib 14 --timeout 5400 \
  -- bash -euo pipefail -c \
    "mkdir -p stage1 && make stage0 JOBS=8 && (cd '$root' && bin/ci_stage0_cache.sh refresh && bin/ci_stage1_deps_cache.sh normalize-mtimes && if [ -d skiplang/compiler/stage1/target ]; then bin/ci_stage1_deps_cache.sh seed skiplang/compiler/stage1/target skiplang/compiler/stage1/target-skfmt && bin/ci_stage1_deps_cache.sh seed skiplang/compiler/stage1/target skiplang/compiler/stage1/target-skargo; fi) && make STAGE_DEPS=0 stage1/bin/skfmt stage1/bin/skargo JOBS=8 SKARGO_JOBS=8" || {
  tail -n 100 runs/ci-compiler-aux/command.log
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
