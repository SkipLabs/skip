#!/bin/bash
#
# ci_check_docs.sh — build the TypeScript declarations needed by TypeDoc,
# generate API docs, and run the Docusaurus production build check in www/.
#
# Usage: bin/ci_check_docs.sh

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."
cd "$REPO"

# TypeDoc only needs the TypeScript sources and the .d.ts of their workspace
# dependencies, so skip the native libskipruntime/wasm builds
# (cf. install-all-no-native in skipruntime-ts/Makefile).
npm ci --ignore-scripts --no-audit --no-fund
for w in \
  skiplang/prelude/ts/wasm \
  skiplang/prelude/ts/worker \
  skiplang/skdate/ts \
  skiplang/skjson/ts/wasm \
  skipruntime-ts/core \
  skipruntime-ts/helpers \
  skipruntime-ts/addon; do
  npm run build -w "$w"
done
npm run typecheck -w skipruntime-ts/wasm
npm run build -w skipruntime-ts/server
npm run build -w skipruntime-ts/adapters/postgres

cd www
# Empty values fall back to the defaults in docusaurus.config.ts.
[ -n "${DOCS_URL:-}" ] || unset DOCS_URL
[ -n "${DOCS_BASE_URL:-}" ] || unset DOCS_BASE_URL
npm ci --no-audit --no-fund
rm -rf docs/api
npx docusaurus generate-typedoc
npm run build
