#!/bin/bash

# Run TScert over skipruntime-ts/typesafety/ probes.
#
# Uses a commit-pinned prebuilt `@cristianoc/tscert` CLI package (installed
# into an isolated cache directory outside the repo so it never touches the
# root package-lock.json or its locked TypeScript version). Override with
# TSCERT_BIN=/path/to/tscert to test against a local TScert checkout.

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."

TSCERT_COMMIT="${TSCERT_COMMIT:-baee7c32b705f0440eeed66c7ffde6693534be2d}"
TSCERT_PACKAGE="${TSCERT_PACKAGE:-https://pkg.pr.new/cristianoc/TScert/@cristianoc/tscert@${TSCERT_COMMIT}}"
TSCERT_CACHE_DIR="${TSCERT_CACHE_DIR:-$HOME/.cache/skip-tscert}"

cd "$REPO"

# Build the minimal workspace .d.ts declarations that skipruntime-ts/typesafety
# imports (no native libskipruntime or Wasm binary build needed).
if [ -z "${SKIP_TS_BUILD:-}" ]; then
  for dir in \
    skiplang/prelude/ts/binding \
    skiplang/prelude/ts/wasm \
    skiplang/prelude/ts/worker \
    skiplang/skjson/ts/binding \
    skiplang/skjson/ts/wasm \
    skipruntime-ts/core \
    skipruntime-ts/helpers \
    skipruntime-ts/addon; do
    "$SCRIPT_DIR/cd_sh" "$dir" "npm run build"
  done
  "$SCRIPT_DIR/cd_sh" "skipruntime-ts/wasm" "npm run typecheck"
  "$SCRIPT_DIR/cd_sh" "skipruntime-ts/server" "npm run build"
fi

if [ -n "${TSCERT_BIN:-}" ]; then
  tscert_bin="$TSCERT_BIN"
else
  install_dir="$TSCERT_CACHE_DIR/$TSCERT_COMMIT"
  tscert_bin="$install_dir/node_modules/.bin/tscert"
  if [ ! -x "$tscert_bin" ]; then
    mkdir -p "$TSCERT_CACHE_DIR"
    staging=$(mktemp -d "$TSCERT_CACHE_DIR/staging.XXXXXX")
    cleanup_staging() {
      rm -rf "$staging"
    }
    trap cleanup_staging EXIT
    printf '{"private":true}\n' > "$staging/package.json"
    (
      cd "$staging"
      npm install --ignore-scripts --no-audit --no-fund "$TSCERT_PACKAGE"
    )
    # Atomic swap so a concurrent or interrupted install never leaves a
    # half-populated directory at $install_dir.
    if ! mv "$staging" "$install_dir" 2>/dev/null; then
      rm -rf "$staging"
    fi
    trap - EXIT
  fi
fi

TSCERT_BIN="$tscert_bin" "$SCRIPT_DIR/cd_sh" "skipruntime-ts/typesafety" "npm run typecheck:tscert"
