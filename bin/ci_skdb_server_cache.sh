#!/bin/bash
#
# ci_skdb_server_cache.sh — Buildkite cache key helper for the pure-Skip
# SKDB dev server (`sql/server-sk/target/host/release/skdb-server`), used by
# `skdb-wasm`:
#
#   bin/ci_skdb_server_cache.sh key   print a fingerprint of sql/server-sk inputs

set -euo pipefail

key() {
  local f
  {
    git ls-files -s \
      sql/server-sk ':!sql/server-sk/tests' \
      skiplang/sknet ':!skiplang/sknet/tests' \
      skiplang/prelude ':!skiplang/prelude/tests' \
      sql/Makefile
    for f in /usr/bin/skc /usr/bin/skargo; do
      if [ -f "$f" ]; then sha256sum "$f"; else echo "missing: $f"; fi
    done
    find /usr/lib -maxdepth 1 \( -name '*.sklib' -o -name 'lib*.a' \) -type f -print0 \
      | LC_ALL=C sort -z | xargs -0 -r sha256sum
    clang --version 2>/dev/null | head -n 1 || true
    ld.lld --version 2>/dev/null | head -n 1 || true
    if [ "${SKARGO_ONE_SHOT:-}" = "1" ]; then
      echo "one-shot=1"
    else
      echo "one-shot=0"
    fi
    uname -m
  } | sha256sum | cut -d' ' -f1
}

case "${1:-}" in
  key) key ;;
  *)
    echo "usage: $0 key" >&2
    exit 2
    ;;
esac
