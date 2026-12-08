#!/bin/bash
#
# ci_tree_sitter.sh — generate and test the tree-sitter-skip grammar, parse all
# valid .sk files in the repository, and verify the Rust crate.
# Shared by GitHub Actions (.github/workflows/tree-sitter-skip.yml) and Buildkite.
#
# Usage: bin/ci_tree_sitter.sh [--require-cargo]

set -euo pipefail

require_cargo=false
while [ "$#" -gt 0 ]; do
  case "$1" in
    --require-cargo)
      require_cargo=true
      shift
      ;;
    *)
      echo "usage: $0 [--require-cargo]" >&2
      exit 2
      ;;
  esac
done

cd skiplang/tree-sitter-skip
npm install --no-audit --no-fund
npx tree-sitter init --update
npx tree-sitter generate
npx tree-sitter test
git ls-files '../../*.sk' | grep -v 'invalid_tests/' | xargs npx tree-sitter parse --quiet --stat

if command -v cargo >/dev/null 2>&1; then
  cargo test
  cargo package --list --allow-dirty
  cargo publish --dry-run --allow-dirty
elif $require_cargo; then
  echo "error: cargo not found (--require-cargo was set)" >&2
  exit 1
fi
