#!/bin/bash
#
# ci_skdb_server_cache.sh — Buildkite cache key helper for the SKDB Kotlin/JVM
# dev server fat jar (`sql/server/dev/build/libs/dev.jar`), used by `skdb-wasm`:
#
#   bin/ci_skdb_server_cache.sh key   print a fingerprint of sql/server inputs
#                                     plus JDK / Gradle versions
#
# Covers everything `cd sql/server && gradle :dev:jar` reads: every tracked file
# under `sql/server/` (excluding `sql/server/test/` and `sql/server/deploy/`),
# `java -version`, and `gradle --version`.

set -euo pipefail

key() {
  {
    git ls-files -s sql/server ':!sql/server/test' ':!sql/server/deploy'
    java -version 2>&1 | head -n 2 || true
    gradle --version 2>&1 | grep -E '^Gradle ' || true
  } | sha256sum | cut -d' ' -f1
}

case "${1:-}" in
  key) key ;;
  *)
    echo "usage: $0 key" >&2
    exit 2
    ;;
esac
