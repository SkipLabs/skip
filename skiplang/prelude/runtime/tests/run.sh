#!/usr/bin/env bash
set -euo pipefail

runtime_test_sources=$(cd "$(dirname "$0")" && pwd)
NODE_TS=(node --experimental-strip-types --disable-warning=ExperimentalWarning)
runtime_test_dir=$(mktemp -d "${TMPDIR:-/tmp}/skip-runtime-tests.XXXXXXXX")
pids=()
cleanup() {
  local p
  for p in ${pids[@]+"${pids[@]}"}; do
    kill "$p" 2>/dev/null || true
  done
  rm -rf "$runtime_test_dir"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

is_darwin=0
if [ "$(uname -s)" = Darwin ]; then
  is_darwin=1
  gc_sections_flag="-Wl,-dead_strip"
else
  gc_sections_flag="-Wl,--gc-sections"
fi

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

MAX_JOBS="${RUNTIME_TEST_JOBS:-$(detect_jobs)}"
case "$MAX_JOBS" in
  '' | *[!0-9]* | 0)
    echo "run.sh: invalid RUNTIME_TEST_JOBS='$MAX_JOBS'" >&2
    exit 2
    ;;
esac

runtime_test_opt_tool=$(command -v opt || command -v opt-20 || true)
if [ -z "$runtime_test_opt_tool" ] && [ "$is_darwin" -eq 0 ]; then
  echo "opt not found" >&2
  exit 1
fi

runtime_test_linker=$(command -v wasm-ld || command -v wasm-ld-20 || true)
has_wasm=0
runtime_test_llc=""
if [ -n "$runtime_test_linker" ]; then
  runtime_test_llc=$(command -v llc || command -v llc-20 || true)
  if [ -z "$runtime_test_llc" ]; then
    echo "llc not found" >&2
    exit 1
  fi
  has_wasm=1
elif [ "$is_darwin" -eq 0 ]; then
  echo "wasm-ld not found" >&2
  exit 1
fi

# --- Portable native checks (run on every platform) ---

run_to_float_raw_native() {
  local d="$1"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/to_float_raw_native.c" -o "$d/to-float-raw-native"
  "$d/to-float-raw-native"
}

run_hash_native() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/hash.c" -o "$d/hash"
  "$d/hash"
}

run_native_eq() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/native_eq.c" -o "$d/native-eq"
  "$d/native-eq"
}

run_string_hash_native() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/string_hash.c" -o "$d/string-hash"
  "$d/string-hash"
}

run_xxhash64_native() {
  local d="$1"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/xxhash64_native.c" -o "$d/xxhash64-native"
  "$d/xxhash64-native"
}

run_xxh3_native() {
  local d="$1"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/xxh3_native.c" -o "$d/xxh3-native"
  "$d/xxh3-native"
}

run_telemetry_native() {
  local d="$1"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror -pthread \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/telemetry_native.c" -o "$d/telemetry-native"
  "$d/telemetry-native"
}

run_blake3_native() {
  local d="$1"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/blake3_native.c" -o "$d/blake3-native"
  "$d/blake3-native"
}

run_gensym_native() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    "$gc_sections_flag" -pthread \
    "$runtime_test_sources/gensym.c" -o "$d/gensym"
  "$d/gensym"
}

run_gc_edge_cases_native() {
  local d="$1"
  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    "$gc_sections_flag" -pthread \
    "$runtime_test_sources/gc_edge_cases_native.c" \
    -o "$d/gc-edge-cases-native"
  "$d/gc-edge-cases-native"
}

run_gc_inline_alloc_header() {
  local d="$1"
  cat "$runtime_test_sources/../../preamble/preamble64.ll" > "$d/preamble64-inline-test.ll"
  cat >> "$d/preamble64-inline-test.ll" <<'EOF'
define ptr @test_gc_alloc_scan_inl(i64 %size) noinline {
  %p = call ptr @SKIP_gc_alloc_scan_inl(i64 %size)
  ret ptr %p
}
define ptr @test_gc_alloc_noscan_inl(i64 %size) noinline {
  %p = call ptr @SKIP_gc_alloc_noscan_inl(i64 %size)
  ret ptr %p
}
define void @test_gc_set_alloc_bit_scan_inl(ptr %p) noinline {
  call void @SKIP_gc_set_alloc_bit_scan_inl(ptr %p)
  ret void
}
define void @test_gc_set_alloc_bit_noscan_inl(ptr %p) noinline {
  call void @SKIP_gc_set_alloc_bit_noscan_inl(ptr %p)
  ret void
}
define void @test_gc_set_alloc_bits_mask_scan_inl(ptr %base, i64 %rel_mask) noinline {
  call void @SKIP_gc_set_alloc_bits_mask_scan_inl(ptr %base, i64 %rel_mask)
  ret void
}
define void @test_gc_set_alloc_bits_mask_noscan_inl(ptr %base, i64 %rel_mask) noinline {
  call void @SKIP_gc_set_alloc_bits_mask_noscan_inl(ptr %base, i64 %rel_mask)
  ret void
}
EOF
  clang -O2 -Wno-override-module -ffunction-sections -fdata-sections \
    -c "$d/preamble64-inline-test.ll" \
    -o "$d/preamble64-inline-test.o"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    "$gc_sections_flag" -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/gc_inline_alloc_header.c" \
    "$d/preamble64-inline-test.o" \
    -o "$d/gc-inline-alloc-header"
  "$d/gc-inline-alloc-header"
}

run_obstack_copy() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$gc_sections_flag" -pthread \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/obstack_copy.c" -o "$d/obstack-copy"
  "$d/obstack-copy"
}

run_gc_heap_stress() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    "$gc_sections_flag" -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/gc_heap_stress.c" -o "$d/gc-heap-stress"
  "$d/gc-heap-stress"
}

run_tagged_int_native() {
  local d="$1"
  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -I"$runtime_test_sources/.." \
    "$gc_sections_flag" -pthread \
    "$runtime_test_sources/tagged_int_native.c" \
    -o "$d/tagged-int-native"
  "$d/tagged-int-native"
}

run_parallel_thread_pool() {
  local d="$1" pool_opt="$2"
  local pool_c_objs=() pool_c_src
  for pool_c_src in copy.c gc_heap.c obstack.c runtime.c stack.c string.c; do
    clang -std=gnu2x "$pool_opt" -g -DSKIP64 -Wall -Wextra -Werror \
      -ffunction-sections -fdata-sections \
      -fsanitize=undefined -fsanitize-trap=all -pthread \
      -I"$runtime_test_sources/.." -c "$runtime_test_sources/../$pool_c_src" \
      -o "$d/pool_${pool_opt#-}_${pool_c_src%.c}.o"
    pool_c_objs+=("$d/pool_${pool_opt#-}_${pool_c_src%.c}.o")
  done
  clang++ -std=c++17 "$pool_opt" -g -DSKIP64 -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$gc_sections_flag" \
    -fsanitize=undefined -fsanitize-trap=all -pthread \
    -I"$runtime_test_sources/.." \
    "$runtime_test_sources/../parallel_map.cpp" \
    "$runtime_test_sources/parallel_thread_pool.cpp" \
    "${pool_c_objs[@]}" \
    -o "$d/parallel-thread-pool-${pool_opt#-}"
  "$d/parallel-thread-pool-${pool_opt#-}"
  SKSTORE_WORKERS=2 "$d/parallel-thread-pool-${pool_opt#-}"
}

run_obstack_pool_native() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$gc_sections_flag" \
    -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/obstack_pool_native.c" \
    -o "$d/obstack-pool-native"
  "$d/obstack-pool-native"
}

run_obstack_trace_hooks_native() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$gc_sections_flag" \
    -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/obstack_trace_hooks_native.c" \
    -o "$d/obstack-trace-hooks-native"
  "$d/obstack-trace-hooks-native"
}

run_obstack_inline_fastpath() {
  local d="$1" runtime_test_opt
  {
    cat "$runtime_test_sources/../../preamble/preamble64.ll"
    printf '\ndefine ptr @test_preamble_obstack_alloc(i64 %%n) {\n  %%p = call ptr @SKIP_Obstack_alloc(i64 %%n)\n  ret ptr %%p\n}\n'
  } > "$d/obstack_inline_caller.ll"
  clang -O2 -S -emit-llvm -Wno-override-module \
    "$d/obstack_inline_caller.ll" \
    -o "$d/obstack_inline_caller_opt.ll"
  if awk '/^define .*@test_preamble_obstack_alloc\(/ { p = 1 } p; /^}/ { p = 0 }' \
    "$d/obstack_inline_caller_opt.ll" | grep -q '@SKIP_Obstack_alloc('; then
    echo "error: preamble64.ll @SKIP_Obstack_alloc was not inlined at -O2" >&2
    exit 1
  fi
  if [ -n "$runtime_test_opt_tool" ]; then
    "$runtime_test_opt_tool" -S -passes=internalize,globaldce \
      -internalize-public-api-list=test_preamble_obstack_alloc \
      "$d/obstack_inline_caller.ll" \
      -o "$d/obstack_inline_caller_link.ll"
  else
    cp "$d/obstack_inline_caller.ll" "$d/obstack_inline_caller_link.ll"
  fi
  for runtime_test_opt in -O0 -O2; do
    clang "$runtime_test_opt" -fPIC -ffunction-sections -fdata-sections \
      -Wno-override-module -c \
      "$d/obstack_inline_caller_link.ll" \
      -o "$d/obstack_inline_caller.o"
    clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
      -ffunction-sections -fdata-sections "$gc_sections_flag" \
      -fsanitize=undefined -fsanitize-trap=all -pthread \
      "$runtime_test_sources/obstack_inline_fastpath_native.c" \
      "$d/obstack_inline_caller.o" \
      -o "$d/obstack-inline-fastpath-native"
    "$d/obstack-inline-fastpath-native"
  done
}

run_string_fastpath() {
  local d="$1" fn wrapper callee runtime_test_opt
  {
    cat "$runtime_test_sources/../../preamble/preamble64.ll"
    cat << 'EOF'

define i1 @test_preamble_string_eq(ptr %a, ptr %b) {
  %r = call i1 @SKIP_String_eq(ptr %a, ptr %b)
  ret i1 %r
}
define i64 @test_preamble_string_hash(ptr %s) {
  %r = call i64 @SKIP_String_hash(ptr %s)
  ret i64 %r
}
define i32 @test_preamble_string_byte_size(ptr %s) {
  %r = call i32 @SKIP_String_byteSize(ptr %s)
  ret i32 %r
}
define zeroext i8 @test_preamble_string_get_byte(ptr %s, i64 %i) {
  %r = call zeroext i8 @SKIP_String_getByte(ptr %s, i64 %i)
  ret i8 %r
}
EOF
  } > "$d/string_inline_caller.ll"
  clang -O2 -S -emit-llvm -Wno-override-module \
    "$d/string_inline_caller.ll" \
    -o "$d/string_inline_caller_opt.ll"
  for fn in \
    "test_preamble_string_eq:@SKIP_String_eq(" \
    "test_preamble_string_hash:@SKIP_String_hash(" \
    "test_preamble_string_byte_size:@SKIP_String_byteSize(" \
    "test_preamble_string_get_byte:@SKIP_String_getByte("; do
    wrapper="${fn%%:*}"
    callee="${fn#*:}"
    if awk -v w="@${wrapper}(" '$0 ~ "^define .*" && index($0, w) > 0 { p = 1 } p; /^}/ { p = 0 }' \
      "$d/string_inline_caller_opt.ll" | grep -qF -- "$callee"; then
      echo "error: preamble64.ll $callee was not inlined into $wrapper at -O2" >&2
      exit 1
    fi
  done
  if [ -n "$runtime_test_opt_tool" ]; then
    "$runtime_test_opt_tool" -S -passes=internalize,globaldce \
      -internalize-public-api-list=test_preamble_string_eq,test_preamble_string_hash,test_preamble_string_byte_size,test_preamble_string_get_byte \
      "$d/string_inline_caller.ll" \
      -o "$d/string_inline_caller_link.ll"
  else
    cp "$d/string_inline_caller.ll" "$d/string_inline_caller_link.ll"
  fi
  for runtime_test_opt in -O0 -O2; do
    clang "$runtime_test_opt" -fPIC -ffunction-sections -fdata-sections \
      -Wno-override-module -c \
      "$d/string_inline_caller_link.ll" \
      -o "$d/string_inline_caller.o"
    clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
      -I"$runtime_test_sources/.." \
      -ffunction-sections -fdata-sections "$gc_sections_flag" \
      -fsanitize=undefined -fsanitize-trap=all \
      "$runtime_test_sources/string_fastpath_native.c" \
      "$d/string_inline_caller.o" \
      -o "$d/string-fastpath-native"
    "$d/string-fastpath-native"
  done
}

run_libbacktrace_native() {
  local d="$1" lbt_cfg_dir lbt_fmt_src lbt_src
  if [ "$is_darwin" -eq 1 ]; then
    lbt_cfg_dir="$runtime_test_sources/../libbacktrace_config/darwin"
    lbt_fmt_src="$runtime_test_sources/../../libbacktrace/macho.c"
  else
    lbt_cfg_dir="$runtime_test_sources/../libbacktrace_config/linux"
    lbt_fmt_src="$runtime_test_sources/../../libbacktrace/elf.c"
  fi
  local lbt_objs=()
  for lbt_src in \
    atomic.c backtrace.c simple.c dwarf.c fileline.c posix.c print.c sort.c \
    state.c mmap.c mmapio.c; do
    clang -O2 -g -I"$lbt_cfg_dir" -I"$runtime_test_sources/../../libbacktrace" \
      -c "$runtime_test_sources/../../libbacktrace/$lbt_src" \
      -o "$d/lbt_${lbt_src%.c}.o"
    lbt_objs+=("$d/lbt_${lbt_src%.c}.o")
  done
  clang -O2 -g -I"$lbt_cfg_dir" -I"$runtime_test_sources/../../libbacktrace" \
    -c "$lbt_fmt_src" -o "$d/lbt_fmt.o"
  lbt_objs+=("$d/lbt_fmt.o")
  clang -O2 -g -Wall -Wextra -Werror -pthread \
    -I"$lbt_cfg_dir" -I"$runtime_test_sources/../../libbacktrace" \
    "$runtime_test_sources/libbacktrace_native.c" "${lbt_objs[@]}" \
    -o "$d/libbacktrace-native"
  "$d/libbacktrace-native"
}

# Guard against dual-build source drift between runtime/Makefile (CFILES /
# NATIVE_FILES) and prelude/Skargo.toml (`[[build.c]]` `skip_runtime` units).
makefile_cfiles=$(awk '
  /^CFILES=/ { in_c=1; next }
  in_c {
    line=$0
    gsub(/\\/, "", line)
    gsub(/^[ \t]+|[ \t]+$/, "", line)
    if (line == "") { in_c=0; next }
    print line
  }
' "$runtime_test_sources/../Makefile" | LC_ALL=C sort)
makefile_native_cfiles=$(awk '
  /^NATIVE_FILES=/ { in_n=1; next }
  in_n {
    line=$0
    gsub(/\\/, "", line)
    gsub(/^[ \t]+|[ \t]+$/, "", line)
    if (line == "") { in_n=0; next }
    print line
  }
' "$runtime_test_sources/../Makefile")
extract_skargo_runtime_cfiles() {
  local target="$1"
  awk -v target="$target" '
    /^\[\[build\.c\]\]/ { in_block=1; is_rt=0; match_t=0; in_srcs=0; next }
    in_block && /^\[/ { in_block=0; in_srcs=0 }
    in_block && /^name = "skip_runtime"/ { is_rt=1; next }
    in_block && $0 == ("target = \"" target "\"") { match_t=1; next }
    in_block && is_rt && match_t && /^sources = \[/ { in_srcs=1; next }
    in_srcs && /^\]/ { in_srcs=0; next }
    in_srcs {
      if (match($0, /"runtime\/[^"]+"/)) {
        print substr($0, RSTART+9, RLENGTH-10)
      }
    }
  ' "$runtime_test_sources/../../Skargo.toml" | LC_ALL=C sort
}
expected_wasm_cfiles=$(printf '%s\nruntime32_specific.c\n' "$makefile_cfiles" | LC_ALL=C sort)
expected_native_cfiles=$(printf '%s\n%s\n' "$makefile_cfiles" "$makefile_native_cfiles" | LC_ALL=C sort)
for target in wasm32 linux macos; do
  skargo_cfiles=$(extract_skargo_runtime_cfiles "$target")
  if [ "$target" = "wasm32" ]; then
    expected_cfiles="$expected_wasm_cfiles"
  else
    expected_cfiles="$expected_native_cfiles"
  fi
  if [ "$expected_cfiles" != "$skargo_cfiles" ]; then
    echo "error: runtime/Makefile diverged from prelude/Skargo.toml skip_runtime ($target)" >&2
    diff -u <(printf '%s\n' "$expected_cfiles") <(printf '%s\n' "$skargo_cfiles") >&2 || true
    exit 1
  fi
done

# Guard against wasm32 struct-return (`sret`) ABI mismatches on Skip<->C FFI
# functions (#1389): `skc` lowers multi-field value classes to multi-value LLVM
# returns, while Clang on wasm32 lowers C struct returns to an `sret` parameter.
run_wasm_sret_check() {
  local d="$1"
  shift
  local runtime_src
  for runtime_src in "$@"; do
    clang -DSKIP32 --target=wasm32 -S -emit-llvm -nostdlibinc \
      -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
      -Wall -Wextra -Werror -Wno-sign-conversion -Wno-sometimes-uninitialized \
      -Wno-c2x-extensions -Wsign-compare -Wextra-semi-stmt -fstrict-flex-arrays=3 \
      -I"$runtime_test_sources/.." \
      "$runtime_test_sources/../$runtime_src" -o "$d/$runtime_src.ll"
    if grep -E '^(define|declare) .*@(SKIP_|sk_get_|sk_call_|sk_create_|sk_parallel_).*sret\(' \
      "$d/$runtime_src.ll"; then
      echo "error: wasm32 FFI function in $runtime_src uses sret ABI (#1389)" >&2
      exit 1
    fi
  done
}

# Pin the GC slow-path `noinline` invariant required for cross-language LTO
# (skip#102, native plan item 3; attributes introduced by PR #2182): the
# major/minor collector entry points, the allocation slow paths, and the
# write-barrier slow path must stay `__attribute__((noinline))` in gc_heap.c.
# Pre-LTO (`opt -O3` over libskip_runtime64.bc) and `inline-runtime-bc`
# available_externally inlining must never fold a GC safepoint slow path into
# a hot Skip caller, which would invalidate the caller's GC stack map.
run_gc_slowpath_noinline_check() {
  local gc_heap="$runtime_test_sources/../gc_heap.c"
  local fn ctx
  for fn in \
    SKIP_gc_collect \
    SKIP_gc_collect_minor \
    SKIP_gc_alloc_scan_slow \
    SKIP_gc_alloc_noscan_slow \
    SKIP_gc_write_barrier_slow; do
    # Each slow path has exactly one column-0 definition line in gc_heap.c;
    # the attribute must sit on that line or on the line directly above it.
    ctx=$(grep -B1 -E "^[A-Za-z_].*${fn}[[:space:]]*\\(" "$gc_heap" || true)
    if ! grep -qF '__attribute__((noinline))' <<< "$ctx"; then
      echo "error: ${fn} definition in gc_heap.c is missing or lost its __attribute__((noinline)) (GC safepoint invariant, skip#102)" >&2
      exit 1
    fi
  done
}

# --- Darwin-specific checks ---

run_macos_persistent_heap() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,-dead_strip -pthread "$runtime_test_sources/macos_persistent_heap.c" \
    -o "$d/macos-persistent-heap"
  "$d/macos-persistent-heap"
}

run_mapping_growth_darwin() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,-dead_strip -pthread "$runtime_test_sources/mapping_growth.c" \
    -o "$d/mapping-growth"
  "$d/mapping-growth"
}

run_persistent_compact_blake3_darwin() {
  local d="$1"
  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,-dead_strip -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/persistent_compact_and_blake3.c" \
    -o "$d/persistent-compact-blake3"
  "$d/persistent-compact-blake3"
}

# --- Linux-specific checks (glibc mutex internals, GNU ld flags) ---

run_alloc_size_classes_linux() {
  local d="$1"
  clang -Wall -Wextra -Werror "$runtime_test_sources/alloc_size_classes.c" \
    -o "$d/size-classes"
  "$d/size-classes"
}

run_persistent_mutex_recovery() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_mutex_recovery.c" \
    -o "$d/mutex"
  "$d/mutex"
}

run_no_file_mapping_noreserve() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/no_file_mapping_noreserve.c" \
    -o "$d/noreserve"
  "$d/noreserve"
}

run_mapping_growth_linux() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/mapping_growth.c" \
    -o "$d/mapping-growth"
  "$d/mapping-growth"
}

run_persistent_flock_eintr() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_flock_eintr.c" \
    -o "$d/flock-eintr"
  "$d/flock-eintr"
}

run_persistent_mapping_exists() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_mapping_exists.c" \
    -o "$d/mapping-exists"
  "$d/mapping-exists"
}

run_persistent_mapping_identity() {
  local d="$1"
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_mapping_identity.c" \
    -o "$d/mapping-identity"
  "$d/mapping-identity"
}

run_deferred_persistent_heap() {
  local d="$1"
  clang -std=gnu2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/deferred_persistent_heap.c" \
    -o "$d/deferred-persistent-heap"
  "$d/deferred-persistent-heap"
}

run_persistent_blobs_and_dedup() {
  local d="$1"
  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_blobs_and_dedup.c" \
    -o "$d/blobs-dedup"
  "$d/blobs-dedup"
}

run_persistent_type_catalog() {
  local d="$1"
  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/persistent_type_catalog.c" \
    -o "$d/persistent-type-catalog"
  "$d/persistent-type-catalog"
}

run_persistent_so_aslr() {
  local d="$1"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror -fvisibility=hidden \
    -ffunction-sections -fdata-sections -shared -fPIC -DBUILD_SHARED_LIB \
    -Wl,--gc-sections -Wl,--build-id -pthread \
    "$runtime_test_sources/persistent_so_concurrent_aslr.c" \
    -o "$d/libpersistent_so_aslr.so"
  clang -std=c2x -O2 -g -Wall -Wextra -Werror -pthread \
    "$runtime_test_sources/persistent_so_concurrent_aslr.c" -ldl \
    -o "$d/persistent-so-aslr"
  "$d/persistent-so-aslr" "$d/libpersistent_so_aslr.so"
}

run_persistent_segments_reclaim() {
  local d="$1"
  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_segments_reclaim.c" \
    -o "$d/segments-reclaim"
  "$d/segments-reclaim"
}

run_persistent_compact_blake3_linux() {
  local d="$1"
  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/persistent_compact_and_blake3.c" \
    -o "$d/persistent-compact-blake3"
  "$d/persistent-compact-blake3"
}

run_region_checkpoint_linux() {
  local d="$1" opt="$2"
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/region_checkpoint.c" -o "$d/region-checkpoint"
  "$d/region-checkpoint"
}

run_reference_masks_linux() {
  local d="$1" opt="$2"
  # Keep every UBSan check, using traps so the optional diagnostic runtime is
  # not required by minimal LLVM installations such as the CI image.
  clang -std=c2x "$opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/reference_masks.c" -o "$d/reference-masks"
  "$d/reference-masks"
}

# --- Wasm checks ---

run_wasm_region_checkpoint() {
  local d="$1"
  clang --target=wasm32 -std=c2x -O2 -nostdlib -nostdlibinc -fno-builtin \
    -Wall -Wextra -Werror -I"$runtime_test_sources/.." \
    -c "$runtime_test_sources/region_checkpoint_wasm.c" \
    -o "$d/region-checkpoint.o"
  "$runtime_test_linker" --no-entry --initial-memory=16777216 \
    --export=check_regions "$d/region-checkpoint.o" \
    -o "$d/region-checkpoint.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/region_checkpoint_wasm.mts" \
    "$d/region-checkpoint.wasm"
}

run_wasm_size_classes() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -c \
    "$runtime_test_sources/alloc_size_classes.c" -o "$d/size-classes.o"
  "$runtime_test_linker" --no-entry --initial-memory=16777216 \
    --export=check_size_classes --export=check_overflow \
    "$d/size-classes.o" -o "$d/size-classes.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/alloc_size_classes.mts" "$d/size-classes.wasm"
}

run_wasm_segments_and_dedup() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -std=c2x -O2 -nostdlib -nostdlibinc -fno-builtin \
    -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
    -Wall -Wextra -Werror -Wno-c2x-extensions -I"$runtime_test_sources/.." -c \
    "$runtime_test_sources/wasm_segments_and_dedup.c" -o "$d/wasm-seg-dedup.o"
  "$runtime_test_linker" --no-entry --initial-memory=16777216 \
    --export=check_wasm_segments_and_dedup \
    "$d/wasm-seg-dedup.o" -o "$d/wasm-seg-dedup.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/wasm_segments_and_dedup.mts" "$d/wasm-seg-dedup.wasm"
}

run_wasm_gc_edge_cases() {
  local d="$1"
  printf 'js_throw_oom\n' > "$d/gc-edge-cases-wasm.imports"
  clang --target=wasm32 -DSKIP32 -std=c2x -O2 -nostdlib -nostdlibinc -fno-builtin \
    -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
    -Wall -Wextra -Werror -Wno-c2x-extensions -I"$runtime_test_sources/.." -c \
    "$runtime_test_sources/gc_edge_cases_wasm.c" \
    -o "$d/gc-edge-cases-wasm.o"
  "$runtime_test_linker" --no-entry --initial-memory=16777216 --gc-sections \
    --allow-undefined-file="$d/gc-edge-cases-wasm.imports" \
    --export=test_w1_quarantine_isolation \
    --export=test_w2_fresh_block_reentrant_oom \
    --export=test_w3_large_alloc_reentrant_oom \
    --export=test_w4_write_barrier_no_reentrant_gc \
    --export=test_w4_write_barrier_check \
    --export=test_w5_intern_oom_trigger \
    --export=test_w5_intern_oom_check \
    --export=test_w6_single_major_gc_on_oom \
    --export=test_w7_runWithGc_region_reclaim \
    --export=test_w8_void_exit_oom_trigger \
    --export=test_w8_void_exit_oom_check \
    --export=test_w9_copy_roots_inflight_obj \
    --export=test_w10_major_early_oom_trigger \
    --export=test_w10_major_early_oom_check \
    --export=test_w11_string_alloc_overflow \
    --export=test_w12_copy_forward_size_wrap \
    --export=test_w13_minor_gc_oom_safe_young_set \
    "$d/gc-edge-cases-wasm.o" "$runtime_test_dir/runtime32-specific.o" \
    -o "$d/gc-edge-cases-wasm.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/gc_edge_cases_wasm.mts" \
    "$d/gc-edge-cases-wasm.wasm"
}

run_wasm_string_to_float() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/string_to_float.c" \
    -o "$d/string-to-float.o"
  "$runtime_test_linker" --no-entry \
    --export=input_buffer --export=parse --export=result \
    "$d/string-to-float.o" -o "$d/string-to-float.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/string_to_float.mts" "$d/string-to-float.wasm"
}

run_wasm_to_float_raw() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/to_float_raw.c" \
    -o "$d/to-float-raw.o"
  "$runtime_test_linker" --no-entry --export-memory \
    --export=input_string --export=SKIP_String__toFloat_raw \
    "$d/to-float-raw.o" -o "$d/to-float-raw.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/to_float_raw.mts" "$d/to-float-raw.wasm"
}

run_wasm_float_to_string() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/float_to_string.c" \
    -o "$d/float-to-string.o"
  "$runtime_test_linker" --no-entry --export-memory \
    --export=SKIP_Float_toStringShortest \
    "$d/float-to-string.o" -o "$d/float-to-string.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/float_to_string.mts" "$d/float-to-string.wasm"
}

run_wasm_hash() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/hash.c" \
    -o "$d/hash.o"
  "$runtime_test_linker" --no-entry --export-memory \
    --export=run_hash_tests \
    "$d/hash.o" -o "$d/hash.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/hash.mts" "$d/hash.wasm"
}

run_wasm_string_hash() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/string_hash.c" \
    -o "$d/string-hash.o"
  "$runtime_test_linker" --no-entry --export-memory --gc-sections \
    --export=run_string_hash_tests \
    "$d/string-hash.o" -o "$d/string-hash.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/string_hash.mts" "$d/string-hash.wasm"
}

run_wasm_int128_helpers() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/int128_helpers.c" \
    -o "$d/int128-helpers.o"
  "$runtime_test_linker" --no-entry --export-memory --gc-sections \
    --export=result_buf \
    --export=test_mul --export=test_ashl --export=test_lshr --export=test_ashr \
    --export=test_udiv --export=test_umod --export=test_div --export=test_mod \
    "$d/int128-helpers.o" "$runtime_test_dir/runtime32-specific.o" \
    -o "$d/int128-helpers.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/int128_helpers.mts" "$d/int128-helpers.wasm"
}

run_wasm_gensym() {
  local d="$1"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/gensym.c" \
    -o "$d/gensym.o"
  "$runtime_test_linker" --no-entry --gc-sections \
    --export=test_gensym \
    "$d/gensym.o" "$runtime_test_dir/runtime32-specific.o" \
    -o "$d/gensym.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/gensym.mts" "$d/gensym.wasm"
}

run_wasm_eh() {
  local d="$1"
  "$runtime_test_llc" -mtriple=wasm32-unknown-unknown \
    -wasm-enable-eh -wasm-use-legacy-eh=false \
    -exception-model=wasm -mattr=+exception-handling \
    -O2 -filetype=obj "$runtime_test_sources/wasm_eh.ll" \
    -o "$d/wasm-eh.o"
  "$runtime_test_linker" --no-entry --gc-sections \
    --export=wasm_eh_throw --export=wasm_eh_try_catch \
    --export=wasm_eh_nested_rethrow --export-if-defined=__cpp_exception \
    "$d/wasm-eh.o" \
    -o "$d/wasm-eh.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/wasm_eh.mts" "$d/wasm-eh.wasm"
}

run_wasm_exn_gc() {
  local d="$1"
  "$runtime_test_llc" -mtriple=wasm32-unknown-unknown \
    -wasm-enable-eh -wasm-use-legacy-eh=false \
    -exception-model=wasm -mattr=+exception-handling \
    -O2 -filetype=obj "$runtime_test_sources/../../preamble/preamble32.ll" \
    -o "$d/preamble32.o"
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/wasm_exn_gc.c" \
    -o "$d/wasm-exn-gc.o"
  "$runtime_test_linker" --no-entry --gc-sections \
    --export=test_save_and_clear_exn --export=test_shadow_stack_restore \
    --export=test_get_exn --export=test_get_recorded_exn_root \
    --export-if-defined=__cpp_exception --export-if-defined=SKIP_clearExn \
    "$d/wasm-exn-gc.o" "$d/preamble32.o" \
    "$runtime_test_dir/runtime32-specific.o" \
    -o "$d/wasm-exn-gc.wasm"
  "${NODE_TS[@]}" "$runtime_test_sources/wasm_exn_gc.mts" "$d/wasm-exn-gc.wasm"
}

# Wasm32 string equality fast path (#309): compiles preamble32.ll with a thin
# IR caller around @SKIP_String_eq and links it against the real string.c
# (SKIP32), then checks the wrapper against SKIP_String_cmp == 0 (the
# pre-fast-path definition) on pointer equality, equal/different content,
# sizes, deliberate hash collisions, UTF-8, and 4-mod-8-aligned strings.
run_wasm_string_fastpath() {
  local d="$1" runtime_test_opt
  {
    cat "$runtime_test_sources/../../preamble/preamble32.ll"
    cat << 'EOF'

define zeroext i1 @test_preamble_string_eq(ptr %a, ptr %b) {
  %r = call i1 @SKIP_String_eq(ptr %a, ptr %b)
  ret i1 %r
}
EOF
  } > "$d/string_fastpath_wasm_caller.ll"
  # Codegen check: at -O2 the wasm body of @SKIP_String_eq must read the
  # 8-byte string header as one i64 load with align 4 (p2align=2) -- never
  # align 8, since wasm32 string data pointers are only 4-byte aligned --
  # and keep the @SKIP_String_cmp fallthrough for header-matching pairs.
  "$runtime_test_llc" -mtriple=wasm32-unknown-unknown \
    -wasm-enable-eh -wasm-use-legacy-eh=false \
    -exception-model=wasm -mattr=+exception-handling \
    -O2 -filetype=asm "$d/string_fastpath_wasm_caller.ll" \
    -o "$d/string_fastpath_wasm_caller.s"
  local eq_body
  eq_body=$(awk '/^SKIP_String_eq:/{p=1} p{print} p&&/end_function/{exit}' \
    "$d/string_fastpath_wasm_caller.s")
  if ! printf '%s' "$eq_body" | grep -q 'i64\.load.*p2align=2'; then
    echo "error: preamble32.ll @SKIP_String_eq has no align-4 i64 header load at -O2" >&2
    exit 1
  fi
  if printf '%s' "$eq_body" | grep -q 'i64\.load.*p2align=3'; then
    echo "error: preamble32.ll @SKIP_String_eq uses an align-8 i64 header load (unsafe on wasm32)" >&2
    exit 1
  fi
  if ! printf '%s' "$eq_body" | grep -q 'call.*SKIP_String_cmp'; then
    echo "error: preamble32.ll @SKIP_String_eq lost its @SKIP_String_cmp fallthrough" >&2
    exit 1
  fi
  for runtime_test_opt in -O0 -O2; do
    "$runtime_test_llc" -mtriple=wasm32-unknown-unknown \
      -wasm-enable-eh -wasm-use-legacy-eh=false \
      -exception-model=wasm -mattr=+exception-handling \
      "$runtime_test_opt" -filetype=obj "$d/string_fastpath_wasm_caller.ll" \
      -o "$d/string_fastpath_wasm_caller${runtime_test_opt}.o"
    clang --target=wasm32 -DSKIP32 -std=c2x "$runtime_test_opt" \
      -nostdlib -nostdlibinc \
      -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
      -Wall -Wextra -Werror -Wno-c2x-extensions \
      -I"$runtime_test_sources/.." -c \
      "$runtime_test_sources/string_fastpath_wasm.c" \
      -o "$d/string_fastpath_wasm${runtime_test_opt}.o"
    "$runtime_test_linker" --no-entry --gc-sections \
      --export=run_string_fastpath_wasm_tests \
      "$d/string_fastpath_wasm${runtime_test_opt}.o" \
      "$d/string_fastpath_wasm_caller${runtime_test_opt}.o" \
      -o "$d/string-fastpath-wasm${runtime_test_opt}.wasm"
    "${NODE_TS[@]}" "$runtime_test_sources/string_fastpath_wasm.mts" \
      "$d/string-fastpath-wasm${runtime_test_opt}.wasm"
  done
}

# Precompile the shared Wasm32 runtime object once before dispatching Wasm
# tasks that link against it.
if [ "$has_wasm" -eq 1 ]; then
  clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
    -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
    -Wall -Wextra -Werror -Wno-c2x-extensions \
    -I"$runtime_test_sources/.." -c "$runtime_test_sources/../runtime32_specific.c" \
    -o "$runtime_test_dir/runtime32-specific.o"
fi

# Register tasks in approximate longest-processing-time (LPT) order so heavy
# stress/compile suites start immediately and finish alongside shorter checks.
TASK_NAMES=()
TASK_FUNCS=()
TASK_ARGS=()

add_task() {
  TASK_NAMES+=("$1")
  TASK_FUNCS+=("$2")
  shift 2
  TASK_ARGS+=("$*")
}

# Heavy portable native checks first
add_task "gc_heap_stress (-O0)" run_gc_heap_stress -O0
add_task "gc_heap_stress (-O2)" run_gc_heap_stress -O2
add_task "parallel_thread_pool (-O2)" run_parallel_thread_pool -O2
add_task "parallel_thread_pool (-O0)" run_parallel_thread_pool -O0
add_task "libbacktrace_native" run_libbacktrace_native
add_task "string_fastpath" run_string_fastpath
add_task "obstack_inline_fastpath" run_obstack_inline_fastpath
add_task "wasm_sret_check (1/2)" run_wasm_sret_check blake3.c copy.c free.c hash.c hashtable.c intern.c memory.c obstack.c runtime.c
add_task "wasm_sret_check (2/2)" run_wasm_sret_check stdlib.c stack.c string.c telemetry.c native_eq.c splitmix64.c xoroshiro128plus.c xxh3.c xxhash64.c runtime32_specific.c
add_task "obstack_copy (-O0)" run_obstack_copy -O0
add_task "obstack_copy (-O2)" run_obstack_copy -O2
add_task "obstack_pool_native (-O0)" run_obstack_pool_native -O0
add_task "obstack_pool_native (-O2)" run_obstack_pool_native -O2
add_task "obstack_trace_hooks_native (-O0)" run_obstack_trace_hooks_native -O0
add_task "obstack_trace_hooks_native (-O2)" run_obstack_trace_hooks_native -O2
add_task "gc_inline_alloc_header" run_gc_inline_alloc_header
add_task "gc_edge_cases_native" run_gc_edge_cases_native
add_task "gc_slowpath_noinline_check" run_gc_slowpath_noinline_check
add_task "to_float_raw_native" run_to_float_raw_native
add_task "hash (-O0)" run_hash_native -O0
add_task "hash (-O2)" run_hash_native -O2
add_task "native_eq (-O0)" run_native_eq -O0
add_task "native_eq (-O2)" run_native_eq -O2
add_task "string_hash (-O0)" run_string_hash_native -O0
add_task "string_hash (-O2)" run_string_hash_native -O2
add_task "xxhash64_native" run_xxhash64_native
add_task "xxh3_native" run_xxh3_native
add_task "telemetry_native" run_telemetry_native
add_task "blake3_native" run_blake3_native
add_task "gensym_native" run_gensym_native
add_task "tagged_int_native" run_tagged_int_native

if [ "$is_darwin" -eq 1 ]; then
  add_task "persistent_compact_blake3 (darwin)" run_persistent_compact_blake3_darwin
  add_task "macos_persistent_heap" run_macos_persistent_heap
  add_task "mapping_growth (darwin)" run_mapping_growth_darwin
else
  add_task "persistent_compact_blake3" run_persistent_compact_blake3_linux
  add_task "persistent_so_aslr" run_persistent_so_aslr
  add_task "deferred_persistent_heap" run_deferred_persistent_heap
  add_task "persistent_type_catalog" run_persistent_type_catalog
  add_task "persistent_blobs_and_dedup" run_persistent_blobs_and_dedup
  add_task "persistent_segments_reclaim" run_persistent_segments_reclaim
  add_task "region_checkpoint (-O0)" run_region_checkpoint_linux -O0
  add_task "region_checkpoint (-O2)" run_region_checkpoint_linux -O2
  add_task "reference_masks (-O0)" run_reference_masks_linux -O0
  add_task "reference_masks (-O2)" run_reference_masks_linux -O2
  add_task "persistent_mutex_recovery" run_persistent_mutex_recovery
  add_task "persistent_flock_eintr" run_persistent_flock_eintr
  add_task "persistent_mapping_exists" run_persistent_mapping_exists
  add_task "persistent_mapping_identity" run_persistent_mapping_identity
  add_task "mapping_growth (linux)" run_mapping_growth_linux
  add_task "no_file_mapping_noreserve" run_no_file_mapping_noreserve
  add_task "alloc_size_classes (linux)" run_alloc_size_classes_linux
fi

if [ "$has_wasm" -eq 1 ]; then
  add_task "wasm: gc_edge_cases" run_wasm_gc_edge_cases
  add_task "wasm: exn_gc" run_wasm_exn_gc
  add_task "wasm: string_fastpath" run_wasm_string_fastpath
  add_task "wasm: segments_and_dedup" run_wasm_segments_and_dedup
  add_task "wasm: region_checkpoint" run_wasm_region_checkpoint
  add_task "wasm: size_classes" run_wasm_size_classes
  add_task "wasm: string_to_float" run_wasm_string_to_float
  add_task "wasm: to_float_raw" run_wasm_to_float_raw
  add_task "wasm: float_to_string" run_wasm_float_to_string
  add_task "wasm: hash" run_wasm_hash
  add_task "wasm: string_hash" run_wasm_string_hash
  add_task "wasm: int128_helpers" run_wasm_int128_helpers
  add_task "wasm: gensym" run_wasm_gensym
  add_task "wasm: eh" run_wasm_eh
fi

if [ "${1:-}" = "--list" ]; then
  for name in "${TASK_NAMES[@]}"; do
    printf '%s\n' "$name"
  done
  exit 0
fi

if [ "${1:-}" = "--task" ]; then
  want="${2:-}"
  for i in "${!TASK_NAMES[@]}"; do
    if [ "${TASK_NAMES[$i]}" = "$want" ]; then
      task_dir="$runtime_test_dir/t_single"
      mkdir -p "$task_dir"
      if [ -n "${TASK_ARGS[$i]}" ]; then
        # shellcheck disable=SC2086
        "${TASK_FUNCS[$i]}" "$task_dir" ${TASK_ARGS[$i]}
      else
        "${TASK_FUNCS[$i]}" "$task_dir"
      fi
      exit 0
    fi
  done
  echo "run.sh: unknown task '$want'" >&2
  exit 2
fi

mkdir -p "$runtime_test_dir/logs"
active=()

wait_for_slot() {
  while [ "${#active[@]}" -ge "$MAX_JOBS" ]; do
    local next=() p
    for p in ${active[@]+"${active[@]}"}; do
      if kill -0 "$p" 2>/dev/null; then
        next+=("$p")
      fi
    done
    active=(${next[@]+"${next[@]}"})
    if [ "${#active[@]}" -ge "$MAX_JOBS" ]; then
      sleep 0.05
    fi
  done
}

for i in "${!TASK_FUNCS[@]}"; do
  wait_for_slot
  task_dir="$runtime_test_dir/t_$i"
  mkdir -p "$task_dir"
  if [ -n "${TASK_ARGS[$i]}" ]; then
    # shellcheck disable=SC2086 # TASK_ARGS holds whitespace-separated flags/filenames
    "${TASK_FUNCS[$i]}" "$task_dir" ${TASK_ARGS[$i]} >"$runtime_test_dir/logs/$i.log" 2>&1 &
  else
    "${TASK_FUNCS[$i]}" "$task_dir" >"$runtime_test_dir/logs/$i.log" 2>&1 &
  fi
  pid=$!
  pids+=("$pid")
  active+=("$pid")
done

failed=()
for i in "${!TASK_FUNCS[@]}"; do
  rc=0
  wait "${pids[$i]}" || rc=$?
  if [ "$rc" -ne 0 ]; then
    echo "=== FAILED (${rc}): ${TASK_NAMES[$i]} ===" >&2
    cat "$runtime_test_dir/logs/$i.log" >&2
    failed+=("${TASK_NAMES[$i]}")
  else
    cat "$runtime_test_dir/logs/$i.log"
  fi
done

if [ "${#failed[@]}" -gt 0 ]; then
  echo "runtime tests failed: ${failed[*]}" >&2
  exit 1
fi
