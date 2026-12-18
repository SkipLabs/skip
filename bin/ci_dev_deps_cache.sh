#!/usr/bin/env bash
#
# ci_dev_deps_cache.sh — cache key, deterministic mtime normalization, staging,
# and target-dir seeding for dev-profile `--one-shot` package dependencies
# (`cc`, `std`, `cli`, `sktest`) shared across Buildkite `PACKAGE_MODES` jobs.
#
# Allows leaf package `tests` and `build` jobs to hit `Fresh` on `cc`,
# `std [build-script-std]`, `std [lib]`, `cli`, and `sktest` whenever the
# installed toolchain and those four base packages are unchanged.
#
# Usage:
#   bin/ci_dev_deps_cache.sh key
#   bin/ci_dev_deps_cache.sh normalize-mtimes
#   bin/ci_dev_deps_cache.sh stage <target_dir> <out_dir>
#   bin/ci_dev_deps_cache.sh seed <staged_dir> <dst_target_dir>
#   bin/ci_dev_deps_cache.sh --selftest

set -euo pipefail

TS_SRC="202501010000.00"
TARGET_PLACEHOLDER="__DEV_PKG_DEPS_TARGET__"

# Shared base packages built in dev --one-shot mode by package test/build pods.
DEP_PKGS=(cc std cli sktest)

cmd_key() {
  local skc_bin skargo_bin f
  skc_bin=$(command -v skc 2>/dev/null || true)
  skargo_bin=$(command -v skargo 2>/dev/null || true)
  {
    if [ -n "$skc_bin" ] && [ -f "$skc_bin" ]; then
      realpath "$skc_bin" 2>/dev/null || printf '%s\n' "$skc_bin"
      sha256sum "$skc_bin"
    else
      echo "missing: skc"
    fi
    if [ -n "$skargo_bin" ] && [ -f "$skargo_bin" ]; then
      sha256sum "$skargo_bin"
    else
      echo "missing: skargo"
    fi
    for f in /usr/lib/*.sklib /usr/lib/lib*.a; do
      [ -f "$f" ] || continue
      sha256sum "$f"
    done
    clang --version 2>/dev/null | head -n 1 || true
    clang++ --version 2>/dev/null | head -n 1 || true
    ld.lld --version 2>/dev/null | head -n 1 || true
    uname -m
    # skargo hashes absolute source paths in unit fingerprints.
    pwd -P
    git ls-files -s \
      skiplang/cc ':!skiplang/cc/tests' \
      skiplang/prelude ':!skiplang/prelude/tests' ':!skiplang/prelude/runtime/tests' \
      skiplang/cli ':!skiplang/cli/tests' \
      skiplang/sktest ':!skiplang/sktest/tests'
  } | sha256sum | cut -d' ' -f1
}

cmd_normalize_mtimes() {
  local d
  for d in skiplang/cc skiplang/prelude skiplang/cli skiplang/sktest; do
    if [ -d "$d" ]; then
      find "$d" \( -name target -o -name build \) -prune -o \
        -type f -exec env TZ=UTC touch -t "$TS_SRC" {} +
    fi
  done
}

is_dep_pkg_entry() {
  local name="$1" pkg
  for pkg in "${DEP_PKGS[@]}"; do
    case "$name" in
      "${pkg}"-*) return 0 ;;
    esac
  done
  return 1
}

is_dep_sklib() {
  local name="$1" pkg
  for pkg in "${DEP_PKGS[@]}"; do
    case "$name" in
      "lib${pkg}"-*.sklib) return 0 ;;
    esac
  done
  return 1
}

cmd_stage() {
  if [ "$#" -ne 2 ]; then
    echo "usage: $0 stage <target_dir> <out_dir>" >&2
    exit 2
  fi
  local target_dir="${1%/}" out_dir="${2%/}"
  if [ ! -d "$target_dir" ]; then
    echo "ERROR: target_dir '$target_dir' does not exist" >&2
    exit 1
  fi

  local target_abs dest entry base f
  target_abs=$(cd "$target_dir" && pwd -P)
  dest="${out_dir}/dev-pkg-deps"
  rm -rf "$dest"
  mkdir -p "$dest"

  # 1. Compiled dev .sklib libraries for DEP_PKGS only (no test binaries/.objs).
  if [ -d "$target_dir/host/dev/deps" ]; then
    mkdir -p "$dest/host/dev/deps"
    for entry in "$target_dir/host/dev/deps"/*; do
      [ -f "$entry" ] || continue
      base=$(basename "$entry")
      is_dep_sklib "$base" || continue
      cp -p "$entry" "$dest/host/dev/deps/$base"
    done
  fi

  # 2. Build-script binaries, stdout/stderr, and final archives/bitcode
  # (skip intermediate .o/.d and *.objs dirs), rewriting target_abs to a
  # relocatable placeholder so any package's target dir can seed from it.
  if [ -d "$target_dir/host/dev/build" ]; then
    for entry in "$target_dir/host/dev/build"/*; do
      [ -d "$entry" ] || continue
      base=$(basename "$entry")
      is_dep_pkg_entry "$base" || continue
      mkdir -p "$dest/host/dev/build/$base"
      for f in "$entry"/stdout "$entry"/stderr "$entry"/build-script-*; do
        [ -f "$f" ] || continue
        case "$(basename "$f")" in
          *.objs | *.ll | *.o | *.d) continue ;;
        esac
        cp -p "$f" "$dest/host/dev/build/$base/$(basename "$f")"
      done
      if [ -f "$dest/host/dev/build/$base/stdout" ]; then
        python3 -c 'import pathlib, sys; p = pathlib.Path(sys.argv[1]); p.write_text(p.read_text("utf-8").replace(sys.argv[2], sys.argv[3]), "utf-8")' \
          "$dest/host/dev/build/$base/stdout" "$target_abs" "$TARGET_PLACEHOLDER"
      fi
      if [ -d "$entry/out" ]; then
        mkdir -p "$dest/host/dev/build/$base/out"
        for f in "$entry/out"/*; do
          [ -f "$f" ] || continue
          case "$(basename "$f")" in
            *.o | *.d) continue ;;
          esac
          cp -p "$f" "$dest/host/dev/build/$base/out/$(basename "$f")"
        done
      fi
    done
  fi

  # 3. Fingerprints only for units whose library or build-script output was
  # actually staged (automatically excludes test targets like `sktest [test]`).
  if [ -d "$target_dir/.fingerprints" ]; then
    mkdir -p "$dest/.fingerprints"
    for entry in "$target_dir/.fingerprints"/*; do
      [ -d "$entry" ] || continue
      base=$(basename "$entry")
      is_dep_pkg_entry "$base" || continue
      if [ ! -f "$dest/host/dev/deps/lib${base}.sklib" ] && \
         [ ! -d "$dest/host/dev/build/${base}" ]; then
        continue
      fi
      mkdir -p "$dest/.fingerprints/$base"
      for f in fingerprint deps last-used; do
        if [ -f "$entry/$f" ]; then
          cp -p "$entry/$f" "$dest/.fingerprints/$base/$f"
        fi
      done
    done
  fi
}

cmd_seed() {
  if [ "$#" -ne 2 ]; then
    echo "usage: $0 seed <staged_dir> <dst_target_dir>" >&2
    exit 2
  fi
  local staged_root="${1%/}" dst="${2%/}"
  local src="${staged_root}/dev-pkg-deps"
  if [ ! -d "$src/.fingerprints" ]; then
    return 0
  fi
  mkdir -p "$dst"
  cp -a "$src/." "$dst/"

  local dst_abs stdout_file
  dst_abs=$(cd "$dst" && pwd -P)
  for stdout_file in "$dst"/host/dev/build/*/stdout; do
    [ -f "$stdout_file" ] || continue
    python3 -c 'import pathlib, sys; p = pathlib.Path(sys.argv[1]); p.write_text(p.read_text("utf-8").replace(sys.argv[2], sys.argv[3]), "utf-8")' \
      "$stdout_file" "$TARGET_PLACEHOLDER" "$dst_abs"
  done
  echo "[dev-pkg-deps] seeded $dst"
}

cmd_selftest() {
  local self td
  self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
  td=$(mktemp -d)
  # shellcheck disable=SC2064 # expand td now so RETURN cleans up test dir
  trap "rm -rf '$td'" RETURN

  # 1. Stage keeps only DEP_PKGS libs/build-scripts and strips test targets,
  #    non-dep packages, .objs, .o, and state.db.
  local tgt="$td/repo/skiplang/sktest/target"
  mkdir -p \
    "$tgt/.fingerprints/cc-111" \
    "$tgt/.fingerprints/std-222" \
    "$tgt/.fingerprints/std-333" \
    "$tgt/.fingerprints/cli-444" \
    "$tgt/.fingerprints/sktest-555" \
    "$tgt/.fingerprints/sktest-test999" \
    "$tgt/.fingerprints/skjson-777" \
    "$tgt/host/dev/deps" \
    "$tgt/host/dev/build/std-333/out" \
    "$tgt/host/dev/build/std-333/build-script-std.objs"

  printf 'fp-cc\n' > "$tgt/.fingerprints/cc-111/fingerprint"
  printf 'fp-std-lib\n' > "$tgt/.fingerprints/std-222/fingerprint"
  printf 'fp-std-bs\n' > "$tgt/.fingerprints/std-333/fingerprint"
  printf 'runtime/copy.c\n' > "$tgt/.fingerprints/std-333/deps"
  printf 'junk\n' > "$tgt/.fingerprints/std-222/state.db"
  printf 'fp-cli\n' > "$tgt/.fingerprints/cli-444/fingerprint"
  printf 'fp-sktest-lib\n' > "$tgt/.fingerprints/sktest-555/fingerprint"
  printf 'fp-sktest-test\n' > "$tgt/.fingerprints/sktest-test999/fingerprint"
  printf 'fp-skjson\n' > "$tgt/.fingerprints/skjson-777/fingerprint"

  printf 'cc\n' > "$tgt/host/dev/deps/libcc-111.sklib"
  printf 'std\n' > "$tgt/host/dev/deps/libstd-222.sklib"
  printf 'cli\n' > "$tgt/host/dev/deps/libcli-444.sklib"
  printf 'sktest\n' > "$tgt/host/dev/deps/libsktest-555.sklib"
  printf 'testbin\n' > "$tgt/host/dev/deps/sktest-test999"
  printf 'skjson\n' > "$tgt/host/dev/deps/libskjson-777.sklib"

  local tgt_abs
  tgt_abs=$(cd "$tgt" && pwd -P)
  printf 'bs-bin\n' > "$tgt/host/dev/build/std-333/build-script-std"
  chmod +x "$tgt/host/dev/build/std-333/build-script-std"
  printf 'obj\n' > "$tgt/host/dev/build/std-333/build-script-std.objs/a.o"
  printf 'skargo:skc-link-lib=%s/host/dev/build/std-333/out/libskip_runtime.a\n' "$tgt_abs" \
    > "$tgt/host/dev/build/std-333/stdout"
  : > "$tgt/host/dev/build/std-333/stderr"
  printf 'archive\n' > "$tgt/host/dev/build/std-333/out/libskip_runtime.a"
  printf 'obj\n' > "$tgt/host/dev/build/std-333/out/copy.o"

  "$self" stage "$tgt" "$td/staged"
  local st="$td/staged/dev-pkg-deps"
  [ -f "$st/.fingerprints/cc-111/fingerprint" ] || { echo "FAIL missing cc fp" >&2; return 1; }
  [ -f "$st/.fingerprints/std-222/fingerprint" ] || { echo "FAIL missing std lib fp" >&2; return 1; }
  [ -f "$st/.fingerprints/std-333/deps" ] || { echo "FAIL missing std bs deps" >&2; return 1; }
  [ -f "$st/.fingerprints/cli-444/fingerprint" ] || { echo "FAIL missing cli fp" >&2; return 1; }
  [ -f "$st/.fingerprints/sktest-555/fingerprint" ] || { echo "FAIL missing sktest lib fp" >&2; return 1; }
  [ ! -e "$st/.fingerprints/std-222/state.db" ] || { echo "FAIL state.db leaked" >&2; return 1; }
  [ ! -e "$st/.fingerprints/sktest-test999" ] || { echo "FAIL sktest test fp leaked" >&2; return 1; }
  [ ! -e "$st/.fingerprints/skjson-777" ] || { echo "FAIL skjson fp leaked" >&2; return 1; }
  [ ! -e "$st/host/dev/deps/sktest-test999" ] || { echo "FAIL test bin leaked" >&2; return 1; }
  [ ! -e "$st/host/dev/deps/libskjson-777.sklib" ] || { echo "FAIL skjson sklib leaked" >&2; return 1; }
  [ ! -e "$st/host/dev/build/std-333/build-script-std.objs" ] || { echo "FAIL .objs leaked" >&2; return 1; }
  [ ! -e "$st/host/dev/build/std-333/out/copy.o" ] || { echo "FAIL .o leaked" >&2; return 1; }
  grep -qxF "skargo:skc-link-lib=${TARGET_PLACEHOLDER}/host/dev/build/std-333/out/libskip_runtime.a" \
    "$st/host/dev/build/std-333/stdout" || { echo "FAIL stage did not placeholder stdout" >&2; return 1; }
  echo "ok   stage copies only DEP_PKGS libs/build-scripts and relocates stdout"

  # 2. Seed populates any destination package target dir and rewrites stdout.
  local dst="$td/repo/skiplang/skjson/target"
  "$self" seed "$td/staged" "$dst" >/dev/null
  local dst_abs
  dst_abs=$(cd "$dst" && pwd -P)
  grep -qxF "skargo:skc-link-lib=${dst_abs}/host/dev/build/std-333/out/libskip_runtime.a" \
    "$dst/host/dev/build/std-333/stdout" || { echo "FAIL seed did not rewrite stdout" >&2; return 1; }
  [ -f "$dst/host/dev/deps/libsktest-555.sklib" ] || { echo "FAIL seed missing libsktest" >&2; return 1; }
  echo "ok   seed relocates stdout paths into destination package target dir"

  # 3. Seed is a silent no-op when cache missed (no staged dir).
  "$self" seed "$td/missing" "$td/unused" >/dev/null
  [ ! -e "$td/unused" ] || { echo "FAIL missing seed created dst" >&2; return 1; }
  echo "ok   seed is a no-op on cache miss"

  # 4. normalize-mtimes sets fixed UTC timestamp and skips target/ and build/.
  mkdir -p "$td/mt/skiplang/prelude/src" "$td/mt/skiplang/prelude/target" "$td/mt/skiplang/sktest/src"
  printf 'a\n' > "$td/mt/skiplang/prelude/src/a.sk"
  printf 'b\n' > "$td/mt/skiplang/prelude/target/keep.o"
  printf 'c\n' > "$td/mt/skiplang/sktest/src/t.sk"
  TZ=UTC touch -t 202606010000.00 "$td/mt/skiplang/prelude/target/keep.o"
  (cd "$td/mt" && "$self" normalize-mtimes)
  local m_src m_tgt m_skt
  m_src=$(python3 -c 'import os,sys; print(int(os.path.getmtime(sys.argv[1])))' "$td/mt/skiplang/prelude/src/a.sk")
  m_tgt=$(python3 -c 'import os,sys; print(int(os.path.getmtime(sys.argv[1])))' "$td/mt/skiplang/prelude/target/keep.o")
  m_skt=$(python3 -c 'import os,sys; print(int(os.path.getmtime(sys.argv[1])))' "$td/mt/skiplang/sktest/src/t.sk")
  [ "$m_src" = "1735689600" ] || { echo "FAIL prelude src mtime=$m_src" >&2; return 1; }
  [ "$m_skt" = "1735689600" ] || { echo "FAIL sktest src mtime=$m_skt" >&2; return 1; }
  [ "$m_tgt" != "1735689600" ] || { echo "FAIL target/ was not pruned" >&2; return 1; }
  echo "ok   normalize-mtimes sets deterministic UTC mtime and skips target/"

  echo "ci_dev_deps_cache.sh --selftest: all passed"
}

case "${1:-}" in
  key) cmd_key ;;
  normalize-mtimes) cmd_normalize_mtimes ;;
  stage)
    shift
    cmd_stage "$@"
    ;;
  seed)
    shift
    cmd_seed "$@"
    ;;
  --selftest) cmd_selftest ;;
  *)
    echo "usage: $0 {key | normalize-mtimes | stage <target_dir> <out_dir> | seed <staged_dir> <dst_target_dir> | --selftest}" >&2
    exit 2
    ;;
esac
