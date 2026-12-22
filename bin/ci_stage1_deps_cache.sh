#!/usr/bin/env bash
#
# ci_stage1_deps_cache.sh — cache key, deterministic mtime normalization,
# staging, and target-dir seeding for stage1's pre-`skc` dependency units
# (`cc`, `std`, `cli`, `arparser`, `toml`) built by `stage0/bin/skc`.
#
# Allows Buildkite's `compiler` (Wave-1 critical path) and `compiler-aux` jobs
# to hit `Fresh` on all pre-`skc` dependencies whenever a PR does not edit
# bootstrap/prelude/cc/cli/arparser/toml, while still compiling `skc`, `skfmt`,
# and `skargo` fresh from current sources.
#
# Usage:
#   bin/ci_stage1_deps_cache.sh key
#   bin/ci_stage1_deps_cache.sh normalize-mtimes
#   bin/ci_stage1_deps_cache.sh stage <target_dir> <out_dir>
#   bin/ci_stage1_deps_cache.sh seed <src_target_dir> <dst_target_dir>
#   bin/ci_stage1_deps_cache.sh --selftest

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
TS_SRC="202501010000.00"

# Dependency packages compiled into stage1/target before `skc` itself.
DEP_PKGS=(cc std cli skdate sknet skapi arparser toml filin skbind skbind-js)

cmd_key() {
  {
    "$SCRIPT_DIR/ci_stage0_cache.sh" key
    uname -m
    # Build-script stdout embeds the absolute target_dir path and skargo's
    # compute_skc_identity hashes the realpath of stage0/bin/skc.
    pwd -P
    git ls-files -s \
      skiplang/cc ':!skiplang/cc/tests' \
      skiplang/cli ':!skiplang/cli/tests' \
      skiplang/skdate ':!skiplang/skdate/tests' \
      skiplang/sknet ':!skiplang/sknet/tests' \
      skiplang/skapi ':!skiplang/skapi/tests' \
      skiplang/arparser ':!skiplang/arparser/tests' \
      skiplang/toml ':!skiplang/toml/tests' \
      skiplang/filin ':!skiplang/filin/tests' \
      skiplang/skbind ':!skiplang/skbind/tests' \
      skiplang/skbind-js ':!skiplang/skbind-js/tests' \
      skiplang/prelude/Skargo.toml \
      skiplang/prelude/Skargo.lock
  } | sha256sum | cut -d' ' -f1
}

cmd_normalize_mtimes() {
  # Normalize mtimes of the cached dependency package sources (and prelude
  # manifests) to match `ci_stage0_cache.sh`'s fixed TS_SRC so `skargo`'s
  # mtime-based fingerprints match across CI pods.
  local d
  for d in skiplang/cc skiplang/cli skiplang/skdate skiplang/sknet skiplang/skapi skiplang/arparser skiplang/toml skiplang/filin skiplang/skbind skiplang/skbind-js; do
    if [ -d "$d" ]; then
      find "$d" \( -name target -o -name build \) -prune -o \
        -type f -exec env TZ=UTC touch -t "$TS_SRC" {} +
    fi
  done
  for f in skiplang/prelude/Skargo.toml skiplang/prelude/Skargo.lock; do
    if [ -f "$f" ]; then
      TZ=UTC touch -t "$TS_SRC" "$f"
    fi
  done
}

is_dep_fingerprint() {
  local name="$1" pkg
  for pkg in "${DEP_PKGS[@]}"; do
    case "$name" in
      "${pkg}"-* | "build-script-${pkg}"-*) return 0 ;;
    esac
  done
  return 1
}

is_dep_artifact() {
  local name="$1" pkg
  case "$name" in
    *.objs | *.ll | *.o | *.d) return 1 ;;
  esac
  for pkg in "${DEP_PKGS[@]}"; do
    case "$name" in
      "lib${pkg}"-*.sklib | "build-script-${pkg}"-*) return 0 ;;
    esac
  done
  return 1
}

is_dep_build_dir() {
  local name="$1" pkg
  for pkg in "${DEP_PKGS[@]}"; do
    case "$name" in
      "${pkg}"-*) return 0 ;;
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
  case "$target_dir" in
    /*)
      echo "ERROR: stage <target_dir> must be a repo-relative path (got '$target_dir')" >&2
      exit 2
      ;;
  esac
  if [ ! -d "$target_dir" ]; then
    echo "ERROR: target_dir '$target_dir' does not exist" >&2
    exit 1
  fi

  local dest="${out_dir}/${target_dir}"
  rm -rf "$dest"
  mkdir -p "$dest"

  local entry base sub f
  # 1. Fingerprints for cached dep units only (skip state.db and parallel logs).
  if [ -d "$target_dir/.fingerprints" ]; then
    mkdir -p "$dest/.fingerprints"
    for entry in "$target_dir/.fingerprints"/*; do
      [ -d "$entry" ] || continue
      base=$(basename "$entry")
      is_dep_fingerprint "$base" || continue
      mkdir -p "$dest/.fingerprints/$base"
      for f in fingerprint deps last-used; do
        if [ -f "$entry/$f" ]; then
          cp -p "$entry/$f" "$dest/.fingerprints/$base/$f"
        fi
      done
    done
  fi

  # 2. Compiled libraries & build-script executables (no .objs/.ll/.o, no skc).
  for sub in host/dev/deps host/release/deps; do
    if [ -d "$target_dir/$sub" ]; then
      mkdir -p "$dest/$sub"
      for entry in "$target_dir/$sub"/*; do
        [ -f "$entry" ] || continue
        base=$(basename "$entry")
        is_dep_artifact "$base" || continue
        cp -p "$entry" "$dest/$sub/$base"
      done
    fi
  done

  # 3. Build-script binaries, stdout/stderr, and final archives/bitcode
  # (skip intermediate .o/.d and *.objs dirs).
  for sub in host/dev/build host/release/build; do
    if [ -d "$target_dir/$sub" ]; then
      for entry in "$target_dir/$sub"/*; do
        [ -d "$entry" ] || continue
        base=$(basename "$entry")
        is_dep_build_dir "$base" || continue
        mkdir -p "$dest/$sub/$base"
        for f in "$entry"/stdout "$entry"/stderr "$entry"/build-script-*; do
          [ -f "$f" ] || continue
          case "$(basename "$f")" in
            *.objs | *.ll | *.o | *.d) continue ;;
          esac
          cp -p "$f" "$dest/$sub/$base/$(basename "$f")"
        done
        if [ -d "$entry/out" ]; then
          mkdir -p "$dest/$sub/$base/out"
          for f in "$entry/out"/*; do
            [ -f "$f" ] || continue
            case "$(basename "$f")" in
              *.o | *.d) continue ;;
            esac
            cp -p "$f" "$dest/$sub/$base/out/$(basename "$f")"
          done
        fi
      done
    fi
  done
}

cmd_seed() {
  if [ "$#" -ne 2 ]; then
    echo "usage: $0 seed <src_target_dir> <dst_target_dir>" >&2
    exit 2
  fi
  local src="${1%/}" dst="${2%/}"
  if [ ! -d "$src" ]; then
    return 0
  fi
  mkdir -p "$dst"
  cp -a "$src/." "$dst/"

  local src_abs dst_abs stdout_file
  src_abs=$(cd "$src" && pwd -P)
  dst_abs=$(cd "$dst" && pwd -P)
  if [ "$src_abs" != "$dst_abs" ]; then
    for stdout_file in "$dst"/host/*/build/*/stdout; do
      [ -f "$stdout_file" ] || continue
      python3 -c 'import pathlib, sys; p = pathlib.Path(sys.argv[1]); t = p.read_text("utf-8"); p.write_text(t.replace(sys.argv[2], sys.argv[3]), "utf-8")' \
        "$stdout_file" "$src_abs" "$dst_abs"
    done
  fi
}

cmd_selftest() {
  local self td
  self=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")
  td=$(mktemp -d)
  # shellcheck disable=SC2064 # expand td now so RETURN cleans up test dir
  trap "rm -rf '$td'" RETURN

  # 1. Stage filters only dep packages and drops skc, .objs, state.db, and .o.
  local tgt="$td/repo/skiplang/compiler/stage1/target"
  mkdir -p \
    "$tgt/.fingerprints/std-111" \
    "$tgt/.fingerprints/build-script-std-222" \
    "$tgt/.fingerprints/cc-333" \
    "$tgt/.fingerprints/cli-444" \
    "$tgt/.fingerprints/skdate-450" \
    "$tgt/.fingerprints/sknet-451" \
    "$tgt/.fingerprints/skapi-452" \
    "$tgt/.fingerprints/arparser-555" \
    "$tgt/.fingerprints/toml-666" \
    "$tgt/.fingerprints/skbind-700" \
    "$tgt/.fingerprints/skbind-js-701" \
    "$tgt/.fingerprints/skc-999" \
    "$tgt/.fingerprints/build-script-skc-888" \
    "$tgt/host/dev/build/std-222/build-script-std.objs" \
    "$tgt/host/release/deps/skc-999.objs" \
    "$tgt/host/release/build/std-111/out" \
    "$tgt/host/release/build/skc-999/out"

  printf 'fp-std\n' > "$tgt/.fingerprints/std-111/fingerprint"
  printf 'runtime/copy.c\n' > "$tgt/.fingerprints/build-script-std-222/deps"
  printf 'fp-bs\n' > "$tgt/.fingerprints/build-script-std-222/fingerprint"
  printf 'junk\n' > "$tgt/.fingerprints/std-111/state.db"
  printf 'fp-skc\n' > "$tgt/.fingerprints/skc-999/fingerprint"
  printf 'fp-bss\n' > "$tgt/.fingerprints/build-script-skc-888/fingerprint"

  mkdir -p "$tgt/host/dev/deps"
  printf 'bs-bin\n' > "$tgt/host/dev/build/std-222/build-script-std"
  chmod +x "$tgt/host/dev/build/std-222/build-script-std"
  printf 'cc-sklib\n' > "$tgt/host/dev/deps/libcc-333.sklib"
  printf 'skc-bs\n' > "$tgt/host/dev/deps/build-script-skc-888"
  printf 'obj\n' > "$tgt/host/dev/build/std-222/build-script-std.objs/a.o"

  printf 'std-sklib\n' > "$tgt/host/release/deps/libstd-111.sklib"
  printf 'cli-sklib\n' > "$tgt/host/release/deps/libcli-444.sklib"
  printf 'skdate-sklib\n' > "$tgt/host/release/deps/libskdate-450.sklib"
  printf 'sknet-sklib\n' > "$tgt/host/release/deps/libsknet-451.sklib"
  printf 'skapi-sklib\n' > "$tgt/host/release/deps/libskapi-452.sklib"
  printf 'skbind-sklib\n' > "$tgt/host/release/deps/libskbind-700.sklib"
  printf 'skbind-js-sklib\n' > "$tgt/host/release/deps/libskbind-js-701.sklib"
  printf 'skc-sklib\n' > "$tgt/host/release/deps/libskc-999.sklib"
  printf 'skc-bin\n' > "$tgt/host/release/deps/skc-999"
  printf 'obj\n' > "$tgt/host/release/deps/skc-999.objs/main.o"

  printf 'skargo:skc-link-lib=%s/host/release/build/std-111/out/libskip_runtime.a\n' "$tgt" \
    > "$tgt/host/release/build/std-111/stdout"
  : > "$tgt/host/release/build/std-111/stderr"
  printf 'archive\n' > "$tgt/host/release/build/std-111/out/libskip_runtime.a"
  printf 'bc\n' > "$tgt/host/release/build/std-111/out/libskip_runtime64.bc"
  printf 'obj\n' > "$tgt/host/release/build/std-111/out/copy.o"
  printf 'skc-out\n' > "$tgt/host/release/build/skc-999/stdout"

  (cd "$td/repo" && "$self" stage skiplang/compiler/stage1/target "$td/staged")
  local st="$td/staged/skiplang/compiler/stage1/target"
  [ -f "$st/.fingerprints/std-111/fingerprint" ] || { echo "FAIL missing std fingerprint" >&2; return 1; }
  [ -f "$st/.fingerprints/build-script-std-222/deps" ] || { echo "FAIL missing build-script-std deps" >&2; return 1; }
  [ ! -e "$st/.fingerprints/std-111/state.db" ] || { echo "FAIL state.db leaked" >&2; return 1; }
  [ ! -e "$st/.fingerprints/skc-999" ] || { echo "FAIL skc fingerprint leaked" >&2; return 1; }
  [ ! -e "$st/.fingerprints/build-script-skc-888" ] || { echo "FAIL build-script-skc leaked" >&2; return 1; }
  [ -x "$st/host/dev/build/std-222/build-script-std" ] || { echo "FAIL missing build-script-std bin" >&2; return 1; }
  [ ! -e "$st/host/dev/build/std-222/build-script-std.objs" ] || { echo "FAIL .objs leaked" >&2; return 1; }
  [ ! -e "$st/host/dev/deps/build-script-skc-888" ] || { echo "FAIL skc build-script leaked" >&2; return 1; }
  [ -f "$st/host/release/deps/libstd-111.sklib" ] || { echo "FAIL missing libstd" >&2; return 1; }
  [ -f "$st/host/release/deps/libcli-444.sklib" ] || { echo "FAIL missing libcli" >&2; return 1; }
  [ -f "$st/host/release/deps/libskdate-450.sklib" ] || { echo "FAIL missing libskdate" >&2; return 1; }
  [ -f "$st/host/release/deps/libsknet-451.sklib" ] || { echo "FAIL missing libsknet" >&2; return 1; }
  [ -f "$st/host/release/deps/libskapi-452.sklib" ] || { echo "FAIL missing libskapi" >&2; return 1; }
  [ -f "$st/host/release/deps/libskbind-700.sklib" ] || { echo "FAIL missing libskbind" >&2; return 1; }
  [ -f "$st/host/release/deps/libskbind-js-701.sklib" ] || { echo "FAIL missing libskbind-js" >&2; return 1; }
  [ ! -e "$st/host/release/deps/libskc-999.sklib" ] || { echo "FAIL libskc leaked" >&2; return 1; }
  [ ! -e "$st/host/release/deps/skc-999" ] || { echo "FAIL skc bin leaked" >&2; return 1; }
  [ ! -e "$st/host/release/deps/skc-999.objs" ] || { echo "FAIL skc.objs leaked" >&2; return 1; }
  [ -f "$st/host/release/build/std-111/stderr" ] || { echo "FAIL missing stderr" >&2; return 1; }
  [ -f "$st/host/release/build/std-111/out/libskip_runtime.a" ] || { echo "FAIL missing libskip_runtime.a" >&2; return 1; }
  [ -f "$st/host/release/build/std-111/out/libskip_runtime64.bc" ] || { echo "FAIL missing libskip_runtime64.bc" >&2; return 1; }
  [ ! -e "$st/host/release/build/std-111/out/copy.o" ] || { echo "FAIL .o leaked" >&2; return 1; }
  [ ! -e "$st/host/release/build/skc-999" ] || { echo "FAIL skc build dir leaked" >&2; return 1; }
  echo "ok   stage copies only pre-skc dep artifacts and strips skc/.objs/.o/state.db"

  # 2. Seed rewrites target_dir absolute paths inside build-script stdout.
  local seeded="$td/repo/skiplang/compiler/stage1/target-skfmt"
  # Re-point staged stdout to the staged path to simulate a restored target_dir.
  local st_abs seeded_abs
  st_abs=$(cd "$st" && pwd -P)
  printf 'skargo:skc-link-lib=%s/host/release/build/std-111/out/libskip_runtime.a\n' "$st_abs" \
    > "$st/host/release/build/std-111/stdout"
  "$self" seed "$st" "$seeded"
  seeded_abs=$(cd "$seeded" && pwd -P)
  grep -qxF "skargo:skc-link-lib=${seeded_abs}/host/release/build/std-111/out/libskip_runtime.a" \
    "$seeded/host/release/build/std-111/stdout" || {
      echo "FAIL seed did not rewrite stdout path" >&2
      return 1
    }
  echo "ok   seed copies target_dir and rewrites build-script stdout paths"

  # 3. normalize-mtimes sets fixed UTC timestamp and skips target/ and build/.
  mkdir -p "$td/mt/skiplang/cc/src" "$td/mt/skiplang/cc/target" "$td/mt/skiplang/prelude"
  printf 'a\n' > "$td/mt/skiplang/cc/src/lib.sk"
  printf 'b\n' > "$td/mt/skiplang/cc/target/keep.o"
  printf 'c\n' > "$td/mt/skiplang/prelude/Skargo.toml"
  TZ=UTC touch -t 202606010000.00 "$td/mt/skiplang/cc/target/keep.o"
  (cd "$td/mt" && "$self" normalize-mtimes)
  local m_src m_tgt m_man
  m_src=$(python3 -c 'import os,sys; print(int(os.path.getmtime(sys.argv[1])))' "$td/mt/skiplang/cc/src/lib.sk")
  m_tgt=$(python3 -c 'import os,sys; print(int(os.path.getmtime(sys.argv[1])))' "$td/mt/skiplang/cc/target/keep.o")
  m_man=$(python3 -c 'import os,sys; print(int(os.path.getmtime(sys.argv[1])))' "$td/mt/skiplang/prelude/Skargo.toml")
  [ "$m_src" = "1735689600" ] || { echo "FAIL cc src mtime=$m_src" >&2; return 1; }
  [ "$m_man" = "1735689600" ] || { echo "FAIL prelude Skargo.toml mtime=$m_man" >&2; return 1; }
  [ "$m_tgt" != "1735689600" ] || { echo "FAIL target/ was not pruned" >&2; return 1; }
  echo "ok   normalize-mtimes sets deterministic UTC mtime and skips target/"

  echo "ci_stage1_deps_cache.sh --selftest: all passed"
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
    echo "usage: $0 {key | normalize-mtimes | stage <target_dir> <out_dir> | seed <src> <dst> | --selftest}" >&2
    exit 2
    ;;
esac
