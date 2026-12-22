#!/usr/bin/env bash
#
# ci_compiler_tests_cache.sh — cache key, staging, restore application, and
# completeness probe for the compiled `compiler-tests` test runner binary
# (`skiplang/compiler/target/host/release/test`).
#
# When `stage1/bin/skc`, `stage1/bin/skargo`, `clang++`, and all compiler/
# prelude/sktest/dependency inputs match a previous Buildkite run, restoring
# the compiled test binary skips ~120-140s of `skc [test]` release compilation
# while still running 100% of the ~2,097 compiler tests and invalid-test
# batches under `incremental_profile.py`.
#
# Usage:
#   bin/ci_compiler_tests_cache.sh key
#   bin/ci_compiler_tests_cache.sh stage <out_dir>
#   bin/ci_compiler_tests_cache.sh apply <src_dir>
#   bin/ci_compiler_tests_cache.sh has-bin
#   bin/ci_compiler_tests_cache.sh --selftest

set -euo pipefail

BIN_REL="skiplang/compiler/target/host/release/test"

hash_stream() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum | cut -d' ' -f1
  else
    shasum -a 256 | cut -d' ' -f1
  fi
}

hash_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | cut -d' ' -f1
  else
    shasum -a 256 "$1" | cut -d' ' -f1
  fi
}

cmd_key() {
  local skc_bin="skiplang/compiler/stage1/bin/skc"
  local skargo_bin="skiplang/compiler/stage1/bin/skargo"
  if [ ! -x "$skc_bin" ] || [ ! -x "$skargo_bin" ]; then
    echo "ERROR: stage1 binaries missing ($skc_bin, $skargo_bin)" >&2
    exit 1
  fi
  {
    uname -m
    clang++ --version | head -n 1
    # Hashing the exact stage1/bin/skc bytes guarantees its embedded
    # SKC_VERSION / GIT_COMMIT_HASH matches CompilerVersionCheck at runtime.
    hash_file "$skc_bin"
    hash_file "$skargo_bin"
    printf '%s\n%s\n%s\n' \
      "${SKTEST_PROFILE:-release}" \
      "${SKTEST_SKCOPT:---no-thinlto}" \
      "${SKTEST_ONE_SHOT:-1}"
    git ls-files -s \
      skiplang/compiler/.skargoconfig \
      skiplang/compiler/Skargo.toml \
      skiplang/compiler/src \
      skiplang/compiler/tests ':!skiplang/compiler/tests/reactive' \
      skiplang/prelude/Skargo.toml \
      skiplang/prelude/profiles.toml \
      skiplang/prelude/src \
      skiplang/prelude/preamble \
      skiplang/prelude/runtime ':!skiplang/prelude/runtime/tests' \
      skiplang/prelude/libbacktrace \
      skiplang/sktest ':!skiplang/sktest/tests' \
      skiplang/cli ':!skiplang/cli/tests' \
      skiplang/skdate ':!skiplang/skdate/tests' \
      skiplang/sknet ':!skiplang/sknet/tests' \
      skiplang/skapi ':!skiplang/skapi/tests' \
      skiplang/arparser ':!skiplang/arparser/tests' \
      skiplang/toml ':!skiplang/toml/tests' \
      skiplang/filin ':!skiplang/filin/tests' \
      skiplang/skbind ':!skiplang/skbind/tests' \
      skiplang/skbind-js ':!skiplang/skbind-js/tests'
  } | hash_stream
}

cmd_has_bin() {
  [ -x "$BIN_REL" ]
}

cmd_stage() {
  if [ "$#" -ne 1 ]; then
    echo "usage: $0 stage <out_dir>" >&2
    exit 2
  fi
  local out_dir="${1%/}"
  if ! cmd_has_bin; then
    echo "ERROR: compiler-tests binary missing ($BIN_REL); refusing to stage" >&2
    exit 1
  fi
  rm -rf "$out_dir"
  mkdir -p "$out_dir/$(dirname "$BIN_REL")"
  cp -p "$BIN_REL" "$out_dir/$BIN_REL"
}

cmd_apply() {
  if [ "$#" -ne 1 ]; then
    echo "usage: $0 apply <src_dir>" >&2
    exit 2
  fi
  local src_dir="${1%/}"
  if [ ! -x "$src_dir/$BIN_REL" ]; then
    return 0
  fi
  mkdir -p "$(dirname "$BIN_REL")"
  cp -p "$src_dir/$BIN_REL" "$BIN_REL"
}

cmd_selftest() {
  local self td
  self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
  td=$(mktemp -d)
  # shellcheck disable=SC2064 # expand td now so RETURN cleans up test dir
  trap "rm -rf '$td'" RETURN

  local src="$td/src" dst="$td/dst" staged="$td/staged"
  mkdir -p "$src/skiplang/compiler/target/host/release" "$dst"

  # 1. Missing binary fails has-bin and stage.
  if (cd "$src" && "$self" has-bin); then
    echo "FAIL empty tree should fail has-bin" >&2
    return 1
  fi
  if (cd "$src" && "$self" stage "$staged" 2>/dev/null); then
    echo "FAIL stage should refuse missing binary" >&2
    return 1
  fi

  # 2. Executable binary passes has-bin and stages cleanly.
  printf '#!/bin/sh\necho ok\n' > "$src/$BIN_REL"
  chmod +x "$src/$BIN_REL"
  printf 'junk\n' > "$src/skiplang/compiler/target/host/release/extra.o"
  (cd "$src" && "$self" has-bin) || { echo "FAIL has-bin rejected executable" >&2; return 1; }
  (cd "$src" && "$self" stage "$staged")
  [ -x "$staged/$BIN_REL" ] || { echo "FAIL missing staged binary" >&2; return 1; }
  [ ! -e "$staged/skiplang/compiler/target/host/release/extra.o" ] || { echo "FAIL extra file leaked" >&2; return 1; }
  echo "ok   stage copies only the compiled compiler-tests executable"

  # 3. apply restores into a clean checkout and no-ops on cache miss.
  (cd "$dst" && "$self" apply "$td/nonexistent")
  if (cd "$dst" && "$self" has-bin); then
    echo "FAIL apply on miss should be a no-op" >&2
    return 1
  fi
  (cd "$dst" && "$self" apply "$staged")
  (cd "$dst" && "$self" has-bin) || { echo "FAIL applied tree failed has-bin" >&2; return 1; }
  echo "ok   apply restores cached binary and no-ops on cache miss"

  # 4. key hashes stage1/bin/skc bytes so binary changes bust the key.
  local repo="$td/repo"
  mkdir -p "$repo/skiplang/compiler/stage1/bin"
  git -C "$repo" init -q
  printf '#!/bin/sh\necho skc-v1\n' > "$repo/skiplang/compiler/stage1/bin/skc"
  printf '#!/bin/sh\necho skargo-v1\n' > "$repo/skiplang/compiler/stage1/bin/skargo"
  chmod +x "$repo/skiplang/compiler/stage1/bin/skc" "$repo/skiplang/compiler/stage1/bin/skargo"
  local k1 k2 k3
  k1=$(cd "$repo" && "$self" key)
  k2=$(cd "$repo" && "$self" key)
  [ "$k1" = "$k2" ] || { echo "FAIL key is not deterministic ($k1 != $k2)" >&2; return 1; }
  printf '#!/bin/sh\necho skc-v2\n' > "$repo/skiplang/compiler/stage1/bin/skc"
  k3=$(cd "$repo" && "$self" key)
  [ "$k1" != "$k3" ] || { echo "FAIL key did not change when stage1/bin/skc changed" >&2; return 1; }
  echo "ok   key is deterministic and busts when stage1/bin/skc changes"

  echo "ci_compiler_tests_cache.sh --selftest: all passed"
}

case "${1:-}" in
  key) cmd_key ;;
  stage)
    shift
    cmd_stage "$@"
    ;;
  apply)
    shift
    cmd_apply "$@"
    ;;
  has-bin) cmd_has_bin ;;
  --selftest) cmd_selftest ;;
  *)
    echo "usage: $0 {key | stage <out_dir> | apply <src_dir> | has-bin | --selftest}" >&2
    exit 2
    ;;
esac
