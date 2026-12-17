#!/bin/bash
#
# ci_compiler_build.sh — build stage1 skc and libstd.sklib on a dedicated
# runner (stage1 skfmt, skargo, and runtime tests run in parallel in
# compiler-aux) and stage stage0 runtime objects for caching.

set -euo pipefail

root=$(pwd)
cd skiplang/compiler
# Build stage0 first (fast no-op on stage0 cache hit), normalize stage0 + dep
# source mtimes so stage1-deps skargo fingerprints are identical across pods
# even after a cold stage0 rebuild, then build only stage1/bin/skc and
# stage1/lib/libstd.sklib so skc gets all 16 cores without contention from
# skfmt, skargo, or runtime tests.
python3 tools/incremental_profile.py run \
  --root "$PWD" --label ci-compiler-build \
  --disk-gib 20 --reserve-gib 8 --rss-gib 14 --timeout 5400 \
  -- bash -euo pipefail -c \
    "mkdir -p stage1 && make stage0 JOBS=16 && (cd '$root' && bin/ci_stage0_cache.sh refresh && bin/ci_stage1_deps_cache.sh normalize-mtimes) && make STAGE_DEPS=0 stage1/bin/skc stage1/lib/libstd.sklib JOBS=16 SKARGO_JOBS=16" || {
  tail -n 100 runs/ci-compiler-build/command.log
  exit 1
}

mkdir -p /tmp/stage0-runtime
cd ../prelude/runtime
cp -p ./*.o ./*.a /tmp/stage0-runtime/
