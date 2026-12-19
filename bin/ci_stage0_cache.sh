#!/bin/bash
#
# ci_stage0_cache.sh — compute the stage0 cache key and refresh restored mtimes
# so `make STAGE=1` skips rebuilding stage0 on a cache hit in Buildkite CI.
#
# Uses fixed monotonic UTC timestamps so `stage0/bin/skc` and prelude sources
# have identical mtimes across CI pods, allowing `stage1-deps` skargo
# fingerprints (`compute_skc_identity` + source mtimes) to hit `Fresh`.
#
# Usage:
#   bin/ci_stage0_cache.sh key
#   bin/ci_stage0_cache.sh refresh

set -euo pipefail

# Fixed UTC timestamps in strict `make stage0` prerequisite order:
#   sources (.00) < runtime objs (.10) < bootstrap .ll (.15) < build .o (.20)
#   < build .a & libbacktrace.a (.25) < stage0/bin/skc (.30)
#   < stage0/lib/*.a (.35) < stage0/lib/libstd.sklib (.40)
#   < stage0/bin/{skargo,skfmt} (.50)
TS_SRC="202501010000.00"
TS_RUNTIME_OBJ="202501010000.10"
TS_BUILD_LL="202501010000.15"
TS_BUILD_OBJ="202501010000.20"
TS_BUILD_ARC="202501010000.25"
TS_STAGE0_SKC="202501010000.30"
TS_STAGE0_ARC="202501010000.35"
TS_STAGE0_STD="202501010000.40"
TS_STAGE0_TOOLS="202501010000.50"

touch_utc() {
  local ts="$1"
  shift
  if [ "$#" -gt 0 ]; then
    TZ=UTC touch -t "$ts" -- "$@"
  fi
}

cmd_key() {
  # stage0 + build/ depend only on the pinned bootstrap IR, the prelude sources
  # (runtime, libbacktrace, preamble, and src/ for stage0/lib/libstd.sklib),
  # the two Makefiles and the image's clang. `git ls-files -s` covers the
  # submodule gitlinks. The runtime's own tests are not build inputs.
  {
    clang++ --version
    git ls-files -s \
      skiplang/compiler/bootstrap \
      skiplang/compiler/Makefile \
      skiplang/prelude/libbacktrace \
      skiplang/prelude/runtime ':!skiplang/prelude/runtime/tests' \
      skiplang/prelude/preamble \
      skiplang/prelude/src \
      skiplang/prelude/Makefile \
      skiplang/prelude/Skargo.toml \
      skiplang/prelude/profiles.toml
  } | sha256sum | cut -d' ' -f1
}

cmd_refresh() {
  # Normalize source and restored artifact mtimes in strict dependency order
  # with fixed UTC timestamps so `make stage0` does not rebuild on a cache hit
  # and `skargo` sees deterministic mtimes for `stage0/bin/skc` and prelude.
  local repo_root="$PWD"
  if [ -d skiplang/compiler/bootstrap ]; then
    find skiplang/compiler/bootstrap -maxdepth 2 -type f -name '*.ll.gz' \
      -exec env TZ=UTC touch -t "$TS_SRC" {} +
  fi
  for f in skiplang/compiler/Makefile skiplang/prelude/Makefile \
    skiplang/prelude/profiles.toml skiplang/prelude/Skargo.toml \
    skiplang/prelude/Skargo.lock; do
    if [ -f "$f" ]; then
      touch_utc "$TS_SRC" "$f"
    fi
  done
  for d in skiplang/prelude/src skiplang/prelude/preamble \
    skiplang/prelude/libbacktrace; do
    if [ -d "$d" ]; then
      find "$d" -type f -exec env TZ=UTC touch -t "$TS_SRC" {} +
    fi
  done

  cd "$repo_root/skiplang/prelude/runtime"
  if [ -d /tmp/stage0-runtime ]; then cp -p /tmp/stage0-runtime/* .; fi
  find . -maxdepth 1 -type f \
    \( -name '*.c' -o -name '*.h' -o -name '*.cpp' -o -name Makefile \) \
    -exec env TZ=UTC touch -t "$TS_SRC" {} +
  find . -mindepth 2 -type f \
    \( -name '*.c' -o -name '*.h' -o -name '*.cpp' \) \
    -exec env TZ=UTC touch -t "$TS_SRC" {} +
  find . -maxdepth 1 -type f \( -name '*.o' -o -name '*.a' \) \
    -exec env TZ=UTC touch -t "$TS_RUNTIME_OBJ" {} +

  cd "$repo_root/skiplang/compiler"
  if [ -d build ]; then
    find build -type f -exec env TZ=UTC touch -t "$TS_BUILD_LL" {} +
    find build -maxdepth 1 -name '*.o' -exec env TZ=UTC touch -t "$TS_BUILD_OBJ" {} +
    find build -maxdepth 1 -name '*.a' -exec env TZ=UTC touch -t "$TS_BUILD_ARC" {} +
  fi
  # On a stage0 cache hit, Makefile's build/libbacktrace.a rule does not run,
  # so re-stage it where prelude/build.sk expects it (for stage1 and for
  # downstream workspace consumers).
  if [ -f build/libbacktrace.a ]; then
    mkdir -p ../prelude/build
    cp -p build/libbacktrace.a ../prelude/build/libbacktrace.a
    touch_utc "$TS_BUILD_ARC" ../prelude/build/libbacktrace.a
  fi
  if [ -f stage0/bin/skc ]; then touch_utc "$TS_STAGE0_SKC" stage0/bin/skc; fi
  if [ -d stage0/lib ]; then
    find stage0/lib -type f -exec env TZ=UTC touch -t "$TS_STAGE0_ARC" {} +
    if [ -f stage0/lib/libstd.sklib ]; then
      touch_utc "$TS_STAGE0_STD" stage0/lib/libstd.sklib
    fi
  fi
  for b in skargo skfmt; do
    if [ -f "stage0/bin/$b" ]; then
      touch_utc "$TS_STAGE0_TOOLS" "stage0/bin/$b"
    fi
  done
}

case "${1:-}" in
  key) cmd_key ;;
  refresh) cmd_refresh ;;
  *)
    echo "usage: $0 {key|refresh}" >&2
    exit 2
    ;;
esac
