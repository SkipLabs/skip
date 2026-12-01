#!/bin/bash

# Run TScert over skipruntime-ts/typesafety/ probes and verified repository modules.
#
# Uses the isolated lockfile in skipruntime-ts/typesafety/tscert/ (kept out of
# root workspaces and out of skipruntime-ts/typesafety/node_modules so its
# typescript@7.0.2 dependency never shadows the root TypeScript matrix or
# bloats non-TScert jobs). Override with TSCERT_BIN=/path/to/tscert to test
# against a local TScert checkout.

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."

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
  "$SCRIPT_DIR/cd_sh" "skipruntime-ts/typesafety/tscert" "npm ci --ignore-scripts --no-audit --no-fund"
  tscert_bin="$REPO/skipruntime-ts/typesafety/tscert/node_modules/.bin/tscert"
fi

TSCERT_BIN="$tscert_bin" "$SCRIPT_DIR/cd_sh" "skipruntime-ts/typesafety" "npm run typecheck:tscert"
