#!/bin/bash
#
# ci_stage0_cache.sh — compute the stage0 cache key and refresh restored mtimes
# so `make STAGE=1` skips rebuilding stage0 on a cache hit.
# Shared by CircleCI and Buildkite.
#
# Usage:
#   bin/ci_stage0_cache.sh key
#   bin/ci_stage0_cache.sh refresh

set -euo pipefail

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
      skiplang/prelude/build.sk
  } | sha256sum | cut -d' ' -f1
}

cmd_refresh() {
  # Make the restored artifacts newer than the fresh checkout, in dependency
  # order (each pass runs after the previous one), so make does not rebuild
  # stage0: runtime sources, runtime build outputs, build/ (build dirs, then
  # top-level archives), then the stage0 links in dependency order. Only the
  # runtime's in-tree build outputs are cached (staged under
  # /tmp/stage0-runtime, as save_cache takes no globs); the sources come from
  # the checkout.
  cd skiplang/prelude/runtime
  if [ -d /tmp/stage0-runtime ]; then cp -p /tmp/stage0-runtime/* .; fi
  find . -maxdepth 1 -type f \( -name '*.c' -o -name '*.h' -o -name '*.cpp' -o -name Makefile \) -exec touch {} +
  find . -maxdepth 1 -type f \( -name '*.o' -o -name '*.a' \) -exec touch {} +
  cd ../../compiler
  if [ -d build ]; then
    find build -type f -exec touch {} +
    find build -maxdepth 1 -name '*.o' -exec touch {} +
    find build -maxdepth 1 -name '*.a' -exec touch {} +
  fi
  # On a stage0 cache hit, Makefile's build/libbacktrace.a rule does not run,
  # so re-stage it where prelude/build.sk expects it (for stage1 and for
  # downstream workspace consumers).
  if [ -f build/libbacktrace.a ]; then
    mkdir -p ../prelude/build
    cp -p build/libbacktrace.a ../prelude/build/libbacktrace.a
  fi
  if [ -f stage0/bin/skc ]; then touch stage0/bin/skc; fi
  if [ -d stage0/lib ]; then
    find stage0/lib -type f -exec touch {} +
    find stage0/lib -maxdepth 1 -name '*.a' -exec touch {} +
    if [ -f stage0/lib/libstd.sklib ]; then touch stage0/lib/libstd.sklib; fi
  fi
  for b in skargo skfmt; do
    if [ -f "stage0/bin/$b" ]; then touch "stage0/bin/$b"; fi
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
