#!/usr/bin/env bash
#
# ci_stage1_bin_cache.sh — cache keys, staging, restore application, and
# completeness probes for stage1 compiler binaries (`skc` + sysroot in
# `compiler`, `skfmt` + `skargo` in `compiler-aux`).
#
# When a PR or `main` commit does not modify any compiler/prelude/bootstrap
# inputs (or skargo/semver inputs for `compiler-aux`), Buildkite's `compiler`
# and `compiler-aux` jobs restore the exact previously built stage1 binaries
# from Azure Blob cache instead of spending ~165s / ~49s rebuilding identical
# outputs. Any change to compiler, prelude, runtime, bootstrap, Makefile, or
# transitive dependency sources changes the key and triggers a full rebuild
# (still accelerated by `stage0` and `stage1-deps`).
#
# Usage:
#   bin/ci_stage1_bin_cache.sh key-skc
#   bin/ci_stage1_bin_cache.sh key-aux
#   bin/ci_stage1_bin_cache.sh stage-skc <out_dir>
#   bin/ci_stage1_bin_cache.sh apply-skc <src_dir>
#   bin/ci_stage1_bin_cache.sh has-skc
#   bin/ci_stage1_bin_cache.sh has-aux
#   bin/ci_stage1_bin_cache.sh --selftest

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)

cmd_key_skc() {
  {
    "$SCRIPT_DIR/ci_stage1_deps_cache.sh" key
    printf '%s\n%s\n%s\n' \
      "${SKARGO_PROFILE:-release}" \
      "${SKC_ARGS:---canonize-paths}" \
      "${SKARGO_ONE_SHOT:-1}"
    git ls-files -s \
      skiplang/compiler/.skargoconfig \
      skiplang/compiler/Skargo.toml \
      skiplang/compiler/Skargo.lock \
      skiplang/compiler/Makefile \
      skiplang/compiler/src \
      skiplang/compiler/tools/compiler_inputs.sh \
      skiplang/prelude/Skargo.toml \
      skiplang/prelude/Skargo.lock \
      skiplang/prelude/profiles.toml \
      skiplang/prelude/Makefile \
      skiplang/prelude/src \
      skiplang/prelude/preamble \
      skiplang/prelude/runtime ':!skiplang/prelude/runtime/tests'
  } | sha256sum | cut -d' ' -f1
}

cmd_key_aux() {
  {
    cmd_key_skc
    git ls-files -s \
      skiplang/skargo ':!skiplang/skargo/tests' \
      skiplang/semver ':!skiplang/semver/tests'
  } | sha256sum | cut -d' ' -f1
}

cmd_has_skc() {
  [ -x skiplang/compiler/stage1/bin/skc ] || return 1
  [ -f skiplang/compiler/stage1/lib/libstd.sklib ] || return 1
  [ -f skiplang/prelude/build/libbacktrace.a ] || return 1
  # Declarative `--plan` skargo compiles `--bin skc` directly without emitting
  # `libskc-*.sklib`; only `libstd-*.sklib` (produced by `stage1/lib/libstd.sklib`)
  # is required in `deps/` for `--sysroot`.
  local deps_dir="skiplang/compiler/stage1/target/host/release/deps"
  local has_std=0 f
  for f in "$deps_dir"/libstd-*.sklib; do
    [ -f "$f" ] && has_std=1 && break
  done
  [ "$has_std" -eq 1 ]
}

cmd_has_aux() {
  [ -x skiplang/compiler/stage1/bin/skfmt ] &&
    [ -x skiplang/compiler/stage1/bin/skargo ]
}

cmd_stage_skc() {
  if [ "$#" -ne 1 ]; then
    echo "usage: $0 stage-skc <out_dir>" >&2
    exit 2
  fi
  local out_dir="${1%/}"
  if ! cmd_has_skc; then
    echo "ERROR: stage1 skc outputs are incomplete; refusing to stage" >&2
    exit 1
  fi
  rm -rf "$out_dir"
  mkdir -p \
    "$out_dir/skiplang/compiler/stage1/bin" \
    "$out_dir/skiplang/compiler/stage1/target/host/release/deps" \
    "$out_dir/skiplang/prelude/build"

  cp -p skiplang/compiler/stage1/bin/skc \
    "$out_dir/skiplang/compiler/stage1/bin/skc"
  cp -a skiplang/compiler/stage1/lib \
    "$out_dir/skiplang/compiler/stage1/lib"
  local f
  for f in skiplang/compiler/stage1/target/host/release/deps/*.sklib; do
    [ -f "$f" ] || continue
    cp -p "$f" "$out_dir/skiplang/compiler/stage1/target/host/release/deps/$(basename "$f")"
  done
  cp -p skiplang/prelude/build/libbacktrace.a \
    "$out_dir/skiplang/prelude/build/libbacktrace.a"
}

cmd_apply_skc() {
  if [ "$#" -ne 1 ]; then
    echo "usage: $0 apply-skc <src_dir>" >&2
    exit 2
  fi
  local src_dir="${1%/}"
  if [ ! -d "$src_dir/skiplang" ]; then
    return 0
  fi
  mkdir -p skiplang
  cp -a "$src_dir/skiplang/." skiplang/
}

cmd_selftest() {
  local self td
  self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
  td=$(mktemp -d)
  # shellcheck disable=SC2064 # expand td now so RETURN cleans up test dir
  trap "rm -rf '$td'" RETURN

  local src="$td/src" dst="$td/dst" staged="$td/staged"
  mkdir -p \
    "$src/skiplang/compiler/stage1/bin" \
    "$src/skiplang/compiler/stage1/lib" \
    "$src/skiplang/compiler/stage1/target/host/release/deps" \
    "$src/skiplang/prelude/build"

  # 1. Incomplete tree fails has-skc and stage-skc.
  if (cd "$src" && "$self" has-skc); then
    echo "FAIL empty tree should fail has-skc" >&2
    return 1
  fi
  printf '#!/bin/sh\necho skc\n' > "$src/skiplang/compiler/stage1/bin/skc"
  chmod +x "$src/skiplang/compiler/stage1/bin/skc"
  printf 'std\n' > "$src/skiplang/compiler/stage1/lib/libstd.sklib"
  printf 'bt\n' > "$src/skiplang/prelude/build/libbacktrace.a"
  if (cd "$src" && "$self" has-skc); then
    echo "FAIL missing libstd dep should fail has-skc" >&2
    return 1
  fi
  printf 'std-dep\n' > "$src/skiplang/compiler/stage1/target/host/release/deps/libstd-111.sklib"
  printf 'junk\n' > "$src/skiplang/compiler/stage1/target/host/release/deps/skc-222"
  (cd "$src" && "$self" has-skc) || { echo "FAIL declarative tree without libskc failed has-skc" >&2; return 1; }
  echo "ok   has-skc accepts declarative stage1 skc outputs without libskc"

  # 2. stage-skc copies only required files (no raw binary/objs from deps/).
  (cd "$src" && "$self" stage-skc "$staged")
  [ -x "$staged/skiplang/compiler/stage1/bin/skc" ] || { echo "FAIL missing staged skc" >&2; return 1; }
  [ -f "$staged/skiplang/compiler/stage1/lib/libstd.sklib" ] || { echo "FAIL missing staged libstd" >&2; return 1; }
  [ -f "$staged/skiplang/compiler/stage1/target/host/release/deps/libstd-111.sklib" ] || { echo "FAIL missing staged libstd dep" >&2; return 1; }
  [ -f "$staged/skiplang/prelude/build/libbacktrace.a" ] || { echo "FAIL missing staged libbacktrace.a" >&2; return 1; }
  [ ! -e "$staged/skiplang/compiler/stage1/target/host/release/deps/skc-222" ] || { echo "FAIL non-sklib leaked into stage-skc" >&2; return 1; }
  # Legacy bootstrap trees with additional .sklib archives still stage them.
  printf 'skc-dep\n' > "$src/skiplang/compiler/stage1/target/host/release/deps/libskc-222.sklib"
  (cd "$src" && "$self" stage-skc "$staged")
  [ -f "$staged/skiplang/compiler/stage1/target/host/release/deps/libskc-222.sklib" ] || { echo "FAIL missing staged legacy libskc" >&2; return 1; }
  echo "ok   stage-skc stages exact stage1 workspace files"

  # 3. apply-skc merges staged tree cleanly into target checkout.
  mkdir -p "$dst/skiplang/compiler/stage1/target/.fingerprints/std-111"
  printf 'keep\n' > "$dst/skiplang/compiler/stage1/target/.fingerprints/std-111/fingerprint"
  (cd "$dst" && "$self" apply-skc "$staged")
  (cd "$dst" && "$self" has-skc) || { echo "FAIL applied tree failed has-skc" >&2; return 1; }
  [ -f "$dst/skiplang/compiler/stage1/target/.fingerprints/std-111/fingerprint" ] || { echo "FAIL apply-skc clobbered sibling files" >&2; return 1; }
  echo "ok   apply-skc merges cleanly without clobbering sibling files"

  # 4. apply-skc is a no-op when staged dir is missing (cache miss).
  (cd "$dst" && "$self" apply-skc "$td/nonexistent")
  echo "ok   apply-skc no-ops on cache miss"

  # 5. has-aux validates both skfmt and skargo executables.
  if (cd "$dst" && "$self" has-aux); then
    echo "FAIL empty aux should fail has-aux" >&2
    return 1
  fi
  printf '#!/bin/sh\n' > "$dst/skiplang/compiler/stage1/bin/skfmt"
  chmod +x "$dst/skiplang/compiler/stage1/bin/skfmt"
  if (cd "$dst" && "$self" has-aux); then
    echo "FAIL missing skargo should fail has-aux" >&2
    return 1
  fi
  printf '#!/bin/sh\n' > "$dst/skiplang/compiler/stage1/bin/skargo"
  chmod +x "$dst/skiplang/compiler/stage1/bin/skargo"
  (cd "$dst" && "$self" has-aux) || { echo "FAIL complete aux failed has-aux" >&2; return 1; }
  echo "ok   has-aux validates skfmt and skargo executables"

  echo "ci_stage1_bin_cache.sh --selftest: all passed"
}

case "${1:-}" in
  key-skc) cmd_key_skc ;;
  key-aux) cmd_key_aux ;;
  stage-skc)
    shift
    cmd_stage_skc "$@"
    ;;
  apply-skc)
    shift
    cmd_apply_skc "$@"
    ;;
  has-skc) cmd_has_skc ;;
  has-aux) cmd_has_aux ;;
  --selftest) cmd_selftest ;;
  *)
    echo "usage: $0 {key-skc | key-aux | stage-skc <out_dir> | apply-skc <src_dir> | has-skc | has-aux | --selftest}" >&2
    exit 2
    ;;
esac
