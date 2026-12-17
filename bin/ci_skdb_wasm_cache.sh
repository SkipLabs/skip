#!/bin/bash

# Buildkite cache key helper for the skdb wasm32 release library
# (`sql/ts/dist/src/libskdb.wasm`), used by the `skdb-wasm` job:
#
#   ci_skdb_wasm_cache.sh key   print a fingerprint of the wasm library's build
#                               inputs for ci_bk_cache.sh restore/save
#
# Covers everything `cd sql/ts && skargo build -r --target
# wasm32-unknown-unknown --lib --manifest-path=../Skargo.toml ...` reads:
# sql and its transitive path dependencies (`Skargo.toml`, `build.sk`, `src/`,
# `runtime/`, `preamble/`), `sql/ts/package.json`, the installed toolchain
# (`/usr/bin/skc`, `/usr/bin/skargo`, `/usr/lib/*.sklib`, `/usr/lib/lib*.a`,
# after `use-candidate-toolchain` installs any candidate stage1), and the
# wasm32 compiler/linker versions (`clang`, `wasm-ld`).

set -euo pipefail

# Print sql and its transitive path dependencies, one per line.
dep_dirs() {
  echo sql
  local -a queue=(sql)
  local seen=" sql "
  local cur dep resolved
  while [ "${#queue[@]}" -gt 0 ]; do
    cur="${queue[0]}"
    queue=("${queue[@]:1}")
    while IFS= read -r dep; do
      [ -n "$dep" ] || continue
      resolved=$(realpath -m --relative-to=. "$cur/$dep" 2>/dev/null) || continue
      [ -f "$resolved/Skargo.toml" ] || continue
      case "$seen" in *" $resolved "*) continue ;; esac
      seen="$seen$resolved "
      echo "$resolved"
      queue+=("$resolved")
    done < <(awk '/^\[(dev-|build-)?dependencies\]/{d=1;next} /^\[/{d=0} d && /path"? *=/{print}' "$cur/Skargo.toml" \
             | grep -oE '"?path"? *= *"[^"]+"' | sed 's/.*"\(.*\)"/\1/')
  done
}

key() {
  local dir sub f
  {
    for dir in $(dep_dirs); do
      for f in "$dir/Skargo.toml" "$dir/build.sk"; do
        if [ -f "$f" ]; then sha256sum "$f"; fi
      done
      for sub in src runtime preamble; do
        if [ -d "$dir/$sub" ]; then
          find "$dir/$sub" -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum
        fi
      done
    done
    sha256sum sql/ts/package.json
    # The toolchain skc/skargo build and link with (image stage0, or the
    # candidate stage1 installed over it before this key is computed).
    for f in /usr/bin/skc /usr/bin/skargo; do
      if [ -f "$f" ]; then sha256sum "$f"; else echo "missing: $f"; fi
    done
    find /usr/lib -maxdepth 1 \( -name '*.sklib' -o -name 'lib*.a' \) -type f -print0 \
      | LC_ALL=C sort -z | xargs -0 -r sha256sum
    clang --version 2>/dev/null | head -n 1 || true
    wasm-ld --version 2>/dev/null | head -n 1 || true
  } | sha256sum | cut -d' ' -f1
}

case "${1:-}" in
  key) key ;;
  *)
    echo "usage: $0 key" >&2
    exit 2
    ;;
esac
