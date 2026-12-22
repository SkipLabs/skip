#!/bin/sh
# List or hash all files that affect the `skc` compiler binary.
# Shared by skiplang/compiler/build.sk, skiplang/compiler/tests/tests.sk, and
# skiplang/compiler/Makefile (stageD).
#
# Usage:
#   sh tools/compiler_inputs.sh --list   # sorted relative paths, one per line
#   sh tools/compiler_inputs.sh --hash   # 16-char SHA-256 digest of paths+contents

set -eu

list_files() {
  {
    printf '%s\n' \
      Skargo.toml \
      tools/compiler_inputs.sh \
      ../prelude/Skargo.toml \
      ../prelude/profiles.toml \
      ../prelude/Makefile \
      ../prelude/runtime/Makefile \
      ../cli/Skargo.toml \
      ../skdate/Skargo.toml \
      ../sknet/Skargo.toml \
      ../skapi/Skargo.toml \
      ../arparser/Skargo.toml \
      ../toml/Skargo.toml \
      ../filin/Skargo.toml \
      ../skbind/Skargo.toml \
      ../skbind-js/Skargo.toml
    find src ../prelude/src ../cli/src ../skdate/src ../sknet/src ../skapi/src ../arparser/src ../toml/src ../filin/src ../skbind/src ../skbind-js/src -type f -name '*.sk'
    find ../skdate/extern/src -type f \( -name '*.c' -o -name '*.h' \)
    find ../prelude/preamble -type f -name '*.ll'
    find ../prelude/runtime -path '../prelude/runtime/tests' -prune -o \
      -type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' \) \
      ! -name 'magic.c' -print
  } | LC_ALL=C sort
}

hash_files() {
  if command -v sha256sum >/dev/null 2>&1; then
    list_files | xargs sha256sum | sha256sum | cut -c1-16
  else
    list_files | xargs shasum -a 256 | shasum -a 256 | cut -c1-16
  fi
}

case "${1:-}" in
  --list) list_files ;;
  --hash) hash_files ;;
  *)
    echo "usage: $0 --list|--hash" >&2
    exit 2
    ;;
esac
