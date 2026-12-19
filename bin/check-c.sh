#!/bin/bash
#
# check-c.sh — run Clang compiler warnings and the Clang Static Analyzer
# (`clang --analyze -Xanalyzer -analyzer-werror`) across the repository's C/C++
# sources in parallel with per-target log capture and deterministic output.
# Called by `make check-c` (and CI's `fast-checks` job).

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO="$SCRIPT_DIR/.."
cd "$REPO"

CLANG="${CLANG:-clang}"
CLANGXX="${CLANGXX:-clang++}"

for tool in "$CLANG" "$CLANGXX"; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "check-c.sh: required compiler '$tool' not found in PATH" >&2
    exit 1
  fi
done

detect_jobs() {
  local cpus=""
  if command -v nproc >/dev/null 2>&1; then
    cpus=$(nproc)
  elif command -v sysctl >/dev/null 2>&1; then
    cpus=$(sysctl -n hw.ncpu 2>/dev/null || true)
  fi
  case "$cpus" in
    '' | *[!0-9]* | 0) cpus=2 ;;
  esac
  if [ "$cpus" -gt 8 ]; then
    cpus=8
  fi
  echo "$cpus"
}

MAX_JOBS="${CHECK_C_JOBS:-$(detect_jobs)}"
case "$MAX_JOBS" in
  '' | *[!0-9]* | 0)
    echo "check-c.sh: invalid CHECK_C_JOBS='$MAX_JOBS'" >&2
    exit 2
    ;;
esac

OS="$(uname -s)"
RUNTIME_DIR="skiplang/prelude/runtime"

ANALYZE_FLAGS=(
  --analyze
  -Xanalyzer -analyzer-werror
  -Xanalyzer -analyzer-output=text
  # Persistent-heap code intentionally performs file I/O under process-shared
  # mutexes, and the analyzer loses track of unlock across EINTR retry loops.
  -Xanalyzer -analyzer-disable-checker -Xanalyzer unix.BlockInCriticalSection
  -o /dev/null
)

RUNTIME_WARN_FLAGS=(
  -Wall -Wextra -Werror
  -Wno-sign-conversion
  -Wno-sometimes-uninitialized
  -Wno-c2x-extensions
  -Wsign-compare
  -Wextra-semi-stmt
  -fstrict-flex-arrays=3
)

RUNTIME_CPP_WARN_FLAGS=(
  -std=c++17
  -Wall -Wextra -Werror
  -Wno-sign-conversion
  -Wno-sometimes-uninitialized
  -Wsign-compare
  -Wextra-semi-stmt
)

STRICT_WARN_FLAGS=(
  -Wall -Wextra -Werror
)

# On macOS, a non-Apple Clang (e.g. Homebrew LLVM) may need an explicit SDK
# sysroot to locate system headers.
MACOS_SYSROOT_FLAGS=()
if [ "$OS" = Darwin ] && command -v xcrun >/dev/null 2>&1; then
  sdk_path=$(xcrun --show-sdk-path 2>/dev/null || true)
  if [ -n "$sdk_path" ]; then
    MACOS_SYSROOT_FLAGS=(-isysroot "$sdk_path")
  fi
fi

run_selftest() {
  local tmp
  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' RETURN

  cat <<'EOF' >"$tmp/clean.c"
int add_one(int x) { return x + 1; }
EOF
  if ! "$CLANG" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
    "${STRICT_WARN_FLAGS[@]}" "$tmp/clean.c" >/dev/null 2>&1; then
    echo "check-c.sh --selftest: clean C file unexpectedly failed" >&2
    return 1
  fi

  cat <<'EOF' >"$tmp/null_deref.c"
int bad_deref(int flag) {
  int* p = 0;
  if (flag) return *p;
  return 0;
}
EOF
  if "$CLANG" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
    "${STRICT_WARN_FLAGS[@]}" "$tmp/null_deref.c" >/dev/null 2>&1; then
    echo "check-c.sh --selftest: null dereference unexpectedly passed" >&2
    return 1
  fi

  echo "check-c.sh: selftest passed"
}

if [ "${1:-}" = "--selftest" ]; then
  run_selftest
  exit $?
fi
if [ "$#" -gt 0 ]; then
  echo "usage: $0 [--selftest]" >&2
  exit 2
fi

# Targets are queued longest-first (LPT) so slow path-sensitive analyses
# (palloc.c, gc_heap.c) start immediately and overlap with smaller files.
TARGET_NAMES=()
TARGET_CMDS=()

add_target() {
  local name="$1"
  shift
  TARGET_NAMES+=("$name")
  # Store command as a NUL-free shell-quoted string evaluated via eval-free exec
  # in a subshell; printf %q preserves arguments containing spaces safely.
  local quoted="" arg
  for arg in "$@"; do
    quoted+=" $(printf '%q' "$arg")"
  done
  TARGET_CMDS+=("${quoted# }")
}

# 1. Native 64-bit runtime C sources (longest-first).
RUNTIME64_CFILES=(
  palloc.c
  gc_heap.c
  hash.c
  runtime.c
  obstack.c
  native_eq.c
  intern.c
  copy.c
  hashtable.c
  free.c
  consts.c
  string.c
  xxh3.c
  blake3.c
  xxhash64.c
  stdlib.c
  posix.c
  stack.c
  xoroshiro128plus.c
  context_sync.c
  memory.c
  runtime_cli_default.c
  splitmix64.c
  telemetry.c
  ryu/d2s.c
  ryu/s2d.c
)
for f in "${RUNTIME64_CFILES[@]}"; do
  add_target "runtime64/$f" \
    "$CLANG" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
    -DSKIP64 -I"$RUNTIME_DIR" "${RUNTIME_WARN_FLAGS[@]}" \
    "$RUNTIME_DIR/$f"
done

# 2. Wasm32 runtime C sources (required on Linux; optional on macOS where Apple
# Clang omits the WebAssembly backend).
has_wasm32=false
if printf '\n' | "$CLANG" --target=wasm32 -fwasm-exceptions -x c -fsyntax-only - >/dev/null 2>&1; then
  has_wasm32=true
elif [ "$OS" != Darwin ]; then
  echo "check-c.sh: $CLANG does not support --target=wasm32 -fwasm-exceptions" >&2
  exit 1
fi

RUNTIME32_CFILES=(
  hash.c
  runtime.c
  obstack.c
  native_eq.c
  intern.c
  copy.c
  hashtable.c
  free.c
  string.c
  runtime32_specific.c
  gc_heap.c
  xxh3.c
  blake3.c
  xxhash64.c
  stdlib.c
  stack.c
  xoroshiro128plus.c
  context_sync.c
  memory.c
  splitmix64.c
  telemetry.c
  ryu/d2s.c
  ryu/s2d.c
)
if [ "$has_wasm32" = true ]; then
  for f in "${RUNTIME32_CFILES[@]}"; do
    add_target "runtime32/$f" \
      "$CLANG" "${ANALYZE_FLAGS[@]}" \
      -DSKIP32 --target=wasm32 -nostdlibinc -fwasm-exceptions \
      -I"$RUNTIME_DIR" "${RUNTIME_WARN_FLAGS[@]}" \
      "$RUNTIME_DIR/$f"
  done
fi

# 3. Native 64-bit runtime C++ sources.
RUNTIME64_CPPFILES=(
  runtime64_specific.cpp
  parallel_map.cpp
  stacktrace.cpp
)
for f in runtime64_specific.cpp parallel_map.cpp; do
  add_target "runtime64/$f" \
    "$CLANGXX" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
    -DSKIP64 -I"$RUNTIME_DIR" "${RUNTIME_CPP_WARN_FLAGS[@]}" \
    "$RUNTIME_DIR/$f"
done
if [ -f skiplang/prelude/libbacktrace/backtrace.h ]; then
  if [ "$OS" = Darwin ]; then
    lbt_cfg="$RUNTIME_DIR/libbacktrace_config/darwin"
  else
    lbt_cfg="$RUNTIME_DIR/libbacktrace_config/linux"
  fi
  add_target "runtime64/stacktrace.cpp" \
    "$CLANGXX" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
    -DSKIP64 -I"$RUNTIME_DIR" -I"$lbt_cfg" -isystem skiplang/prelude/libbacktrace \
    "${RUNTIME_CPP_WARN_FLAGS[@]}" \
    "$RUNTIME_DIR/stacktrace.cpp"
fi

# Verify every C/C++ source under skiplang/prelude/runtime/ (excluding generated
# magic.c and standalone tests/) is listed above so new files cannot silently
# bypass static analysis.
in_list() {
  local needle="$1" item
  shift
  for item in "$@"; do
    if [ "$item" = "$needle" ]; then
      return 0
    fi
  done
  return 1
}

unlisted_runtime=()
for f in "$RUNTIME_DIR"/*.c "$RUNTIME_DIR"/*.cpp "$RUNTIME_DIR"/ryu/*.c; do
  [ -f "$f" ] || continue
  rel="${f#"$RUNTIME_DIR"/}"
  [ "$rel" = "magic.c" ] && continue
  if ! in_list "$rel" "${RUNTIME64_CFILES[@]}" "${RUNTIME32_CFILES[@]}" "${RUNTIME64_CPPFILES[@]}"; then
    unlisted_runtime+=("$rel")
  fi
done
if [ "${#unlisted_runtime[@]}" -gt 0 ]; then
  echo "check-c.sh: unlisted runtime source(s) in $RUNTIME_DIR: ${unlisted_runtime[*]}" >&2
  echo "Add each file to RUNTIME64_CFILES, RUNTIME32_CFILES, or RUNTIME64_CPPFILES in bin/check-c.sh." >&2
  exit 1
fi

# 4. First-party extern C sources and standalone C utilities.
for f in \
  skiplang/skdate/extern/src/*.c \
  skiplang/tui/extern/src/*.c \
  sql/test/unit/utf8_string/make_utf8_insert_select.c; do
  add_target "$f" \
    "$CLANG" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
    "${STRICT_WARN_FLAGS[@]}" "$f"
done

# 5. Compiler C tools.
add_target "skiplang/compiler/tools/incremental_profile_wrap.c" \
  "$CLANG" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
  "${STRICT_WARN_FLAGS[@]}" skiplang/compiler/tools/incremental_profile_wrap.c

if [ "$OS" = Linux ]; then
  add_target "skiplang/compiler/tools/persistent_census.c" \
    "$CLANG" "${ANALYZE_FLAGS[@]}" \
    -DSKIP64 -I"$RUNTIME_DIR" "${STRICT_WARN_FLAGS[@]}" \
    skiplang/compiler/tools/persistent_census.c
fi

# 6. Node native addon C++ sources (when node-addon-api and node headers exist).
napi_inc=""
for candidate in node_modules/node-addon-api skipruntime-ts/addon/node_modules/node-addon-api; do
  if [ -f "$candidate/napi.h" ]; then
    napi_inc="$candidate"
    break
  fi
done
node_inc=""
if command -v node >/dev/null 2>&1; then
  node_prefix=$(dirname -- "$(dirname -- "$(command -v node)")")
  if [ -f "$node_prefix/include/node/node_api.h" ]; then
    node_inc="$node_prefix/include/node"
  fi
fi
if [ -n "$napi_inc" ] && [ -n "$node_inc" ]; then
  for f in skipruntime-ts/addon/src/*.cc; do
    add_target "$f" \
      "$CLANGXX" "${ANALYZE_FLAGS[@]}" "${MACOS_SYSROOT_FLAGS[@]}" \
      -std=c++17 -DNAPI_VERSION=8 -DNAPI_CPP_EXCEPTIONS \
      -isystem "$napi_inc" -isystem "$node_inc" -Iskipruntime-ts/addon/src \
      "${STRICT_WARN_FLAGS[@]}" "$f"
  done
fi

logdir=$(mktemp -d)
trap 'rm -rf "$logdir"' EXIT

pids=()
active=()

wait_for_slot() {
  while [ "${#active[@]}" -ge "$MAX_JOBS" ]; do
    local next=() p
    for p in "${active[@]}"; do
      if kill -0 "$p" 2>/dev/null; then
        next+=("$p")
      fi
    done
    active=("${next[@]+"${next[@]}"}")
    if [ "${#active[@]}" -ge "$MAX_JOBS" ]; then
      sleep 0.1
    fi
  done
}

for i in "${!TARGET_CMDS[@]}"; do
  wait_for_slot
  bash -c "${TARGET_CMDS[$i]}" >"$logdir/$i.log" 2>&1 &
  pid=$!
  pids+=("$pid")
  active+=("$pid")
done

failed=()
for i in "${!TARGET_CMDS[@]}"; do
  rc=0
  wait "${pids[$i]}" || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "=== check-c: ${TARGET_NAMES[$i]} (ok) ==="
  else
    echo "=== check-c: ${TARGET_NAMES[$i]} (FAILED, exit $rc) ==="
    failed+=("${TARGET_NAMES[$i]}")
    cat "$logdir/$i.log"
  fi
done

if [ "${#failed[@]}" -gt 0 ]; then
  echo "check-c.sh: failed targets (${#failed[@]}/${#TARGET_NAMES[@]}): ${failed[*]}" >&2
  exit 1
fi
echo "check-c.sh: all ${#TARGET_NAMES[@]} targets passed"
