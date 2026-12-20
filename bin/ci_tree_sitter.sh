#!/bin/bash
#
# ci_tree_sitter.sh — generate and test the tree-sitter-skip grammar, parse all
# valid .sk files in the repository, and verify the Rust crate.
# Run by Buildkite CI (and locally).
#
# Usage: bin/ci_tree_sitter.sh [--require-cargo | --rust-only]

set -euo pipefail

require_cargo=false
rust_only=false
while [ "$#" -gt 0 ]; do
  case "$1" in
    --require-cargo)
      require_cargo=true
      shift
      ;;
    --rust-only)
      rust_only=true
      require_cargo=true
      shift
      ;;
    *)
      echo "usage: $0 [--require-cargo | --rust-only]" >&2
      exit 2
      ;;
  esac
done

cd skiplang/tree-sitter-skip

if ! $rust_only; then
  ts_cmd=(npx tree-sitter)
  req_mm=$(jq -r '.devDependencies["tree-sitter-cli"] // ""' package.json 2>/dev/null | sed -E 's/^[^0-9]*([0-9]+\.[0-9]+).*/\1/' || true)
  if [ -n "$req_mm" ] && command -v tree-sitter >/dev/null 2>&1; then
    inst_ver=$(tree-sitter --version 2>/dev/null | awk '{print $2}' || true)
    if [[ "$inst_ver" == "${req_mm}."* ]]; then
      ts_cmd=(tree-sitter)
    fi
  fi
  if [ "${ts_cmd[0]}" = "npx" ]; then
    npm install --no-audit --no-fund
  fi
  "${ts_cmd[@]}" init --update
  "${ts_cmd[@]}" generate
  "${ts_cmd[@]}" test
  git ls-files '../../*.sk' | grep -v 'invalid_tests/' | xargs "${ts_cmd[@]}" parse --quiet --stat
fi

if command -v cargo >/dev/null 2>&1; then
  if [ ! -f Cargo.toml ]; then
    echo "error: Cargo.toml not found (run tree-sitter init/generate first)" >&2
    exit 1
  fi
  cargo test
  cargo package --list --allow-dirty
  cargo publish --dry-run --allow-dirty
elif $require_cargo; then
  echo "error: cargo not found (--require-cargo/--rust-only was set)" >&2
  exit 1
fi
