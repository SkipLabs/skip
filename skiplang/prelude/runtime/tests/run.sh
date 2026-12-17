#!/usr/bin/env bash
set -euo pipefail

runtime_test_sources=$(cd "$(dirname "$0")" && pwd)
NODE_TS=(node --experimental-strip-types --disable-warning=ExperimentalWarning)
runtime_test_dir=$(mktemp -d "${TMPDIR:-/tmp}/skip-runtime-tests.XXXXXXXX")
trap 'rm -rf "$runtime_test_dir"' EXIT

# Portable native checks: run on every platform.
clang -std=c2x -O2 -g -Wall -Wextra -Werror \
  -I"$runtime_test_sources/.." \
  -fsanitize=undefined -fsanitize-trap=all \
  "$runtime_test_sources/to_float_raw_native.c" -o "$runtime_test_dir/to-float-raw-native"
"$runtime_test_dir/to-float-raw-native"

for runtime_test_opt in -O0 -O2; do
  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/hash.c" -o "$runtime_test_dir/hash"
  "$runtime_test_dir/hash"

  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/native_eq.c" -o "$runtime_test_dir/native-eq"
  "$runtime_test_dir/native-eq"

  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/string_hash.c" -o "$runtime_test_dir/string-hash"
  "$runtime_test_dir/string-hash"
done

clang -std=c2x -O2 -g -Wall -Wextra -Werror \
  -I"$runtime_test_sources/.." \
  -fsanitize=undefined -fsanitize-trap=all \
  "$runtime_test_sources/xxhash64_native.c" -o "$runtime_test_dir/xxhash64-native"
"$runtime_test_dir/xxhash64-native"

clang -std=c2x -O2 -g -Wall -Wextra -Werror \
  -I"$runtime_test_sources/.." \
  -fsanitize=undefined -fsanitize-trap=all \
  "$runtime_test_sources/xxh3_native.c" -o "$runtime_test_dir/xxh3-native"
"$runtime_test_dir/xxh3-native"

clang -std=c2x -O2 -g -Wall -Wextra -Werror \
  -I"$runtime_test_sources/.." \
  -fsanitize=undefined -fsanitize-trap=all \
  "$runtime_test_sources/blake3_native.c" -o "$runtime_test_dir/blake3-native"
"$runtime_test_dir/blake3-native"

if [ "$(uname -s)" = Darwin ]; then
  gensym_gc_flag="-Wl,-dead_strip"
else
  gensym_gc_flag="-Wl,--gc-sections"
fi
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  "$gensym_gc_flag" -pthread \
  "$runtime_test_sources/gensym.c" -o "$runtime_test_dir/gensym"
"$runtime_test_dir/gensym"

clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  "$gensym_gc_flag" -pthread \
  "$runtime_test_sources/gc_edge_cases_native.c" \
  -o "$runtime_test_dir/gc-edge-cases-native"
"$runtime_test_dir/gc-edge-cases-native"

cat "$runtime_test_sources/../../preamble/preamble64.ll" > "$runtime_test_dir/preamble64-inline-test.ll"
cat >> "$runtime_test_dir/preamble64-inline-test.ll" <<'EOF'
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
  -c "$runtime_test_dir/preamble64-inline-test.ll" \
  -o "$runtime_test_dir/preamble64-inline-test.o"
clang -std=c2x -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  "$gensym_gc_flag" -fsanitize=undefined -fsanitize-trap=all -pthread \
  "$runtime_test_sources/gc_inline_alloc_header.c" \
  "$runtime_test_dir/preamble64-inline-test.o" \
  -o "$runtime_test_dir/gc-inline-alloc-header"
"$runtime_test_dir/gc-inline-alloc-header"

for runtime_test_opt in -O0 -O2; do
  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$gensym_gc_flag" -pthread \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/obstack_copy.c" -o "$runtime_test_dir/obstack-copy"
  "$runtime_test_dir/obstack-copy"
done

clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  "$gensym_gc_flag" -fsanitize=undefined -fsanitize-trap=all -pthread \
  "$runtime_test_sources/gc_heap_stress.c" -o "$runtime_test_dir/gc-heap-stress"
"$runtime_test_dir/gc-heap-stress"

clang -std=c2x -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  "$gensym_gc_flag" -fsanitize=undefined -fsanitize-trap=all -pthread \
  "$runtime_test_sources/gc_heap_stress.c" \
  -o "$runtime_test_dir/gc-heap-stress-opt"
"$runtime_test_dir/gc-heap-stress-opt"

clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -I"$runtime_test_sources/.." \
  "$gensym_gc_flag" -pthread \
  "$runtime_test_sources/tagged_int_native.c" \
  -o "$runtime_test_dir/tagged-int-native"
"$runtime_test_dir/tagged-int-native"

if [ "$(uname -s)" = Darwin ]; then
  pool_gc_sections="-Wl,-dead_strip"
else
  pool_gc_sections="-Wl,--gc-sections"
fi
for pool_opt in -O0 -O2; do
  pool_c_objs=()
  for pool_c_src in copy.c gc_heap.c obstack.c runtime.c stack.c string.c; do
    clang -std=gnu2x "$pool_opt" -g -DSKIP64 -Wall -Wextra -Werror \
      -ffunction-sections -fdata-sections \
      -fsanitize=undefined -fsanitize-trap=all -pthread \
      -I"$runtime_test_sources/.." -c "$runtime_test_sources/../$pool_c_src" \
      -o "$runtime_test_dir/pool_${pool_opt#-}_${pool_c_src%.c}.o"
    pool_c_objs+=("$runtime_test_dir/pool_${pool_opt#-}_${pool_c_src%.c}.o")
  done
  clang++ -std=c++17 "$pool_opt" -g -DSKIP64 -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$pool_gc_sections" \
    -fsanitize=undefined -fsanitize-trap=all -pthread \
    -I"$runtime_test_sources/.." \
    "$runtime_test_sources/../parallel_map.cpp" \
    "$runtime_test_sources/parallel_thread_pool.cpp" \
    "${pool_c_objs[@]}" \
    -o "$runtime_test_dir/parallel-thread-pool-${pool_opt#-}"
  "$runtime_test_dir/parallel-thread-pool-${pool_opt#-}"
  SKSTORE_WORKERS=2 "$runtime_test_dir/parallel-thread-pool-${pool_opt#-}"
done

for runtime_test_opt in -O0 -O2; do
  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$gensym_gc_flag" \
    -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/obstack_pool_native.c" \
    -o "$runtime_test_dir/obstack-pool-native"
  "$runtime_test_dir/obstack-pool-native"
done

runtime_test_opt_tool=$(command -v opt || command -v opt-20 || true)
if [ -z "$runtime_test_opt_tool" ] && [ "$(uname -s)" != Darwin ]; then
  echo "opt not found" >&2
  exit 1
fi

{
  cat "$runtime_test_sources/../../preamble/preamble64.ll"
  printf '\ndefine ptr @test_preamble_obstack_alloc(i64 %%n) {\n  %%p = call ptr @SKIP_Obstack_alloc(i64 %%n)\n  ret ptr %%p\n}\n'
} > "$runtime_test_dir/obstack_inline_caller.ll"
clang -O2 -S -emit-llvm -Wno-override-module \
  "$runtime_test_dir/obstack_inline_caller.ll" \
  -o "$runtime_test_dir/obstack_inline_caller_opt.ll"
if awk '/^define .*@test_preamble_obstack_alloc\(/ { p = 1 } p; /^}/ { p = 0 }' \
  "$runtime_test_dir/obstack_inline_caller_opt.ll" | grep -q '@SKIP_Obstack_alloc('; then
  echo "error: preamble64.ll @SKIP_Obstack_alloc was not inlined at -O2" >&2
  exit 1
fi
if [ -n "$runtime_test_opt_tool" ]; then
  "$runtime_test_opt_tool" -S -passes=internalize,globaldce \
    -internalize-public-api-list=test_preamble_obstack_alloc \
    "$runtime_test_dir/obstack_inline_caller.ll" \
    -o "$runtime_test_dir/obstack_inline_caller_link.ll"
else
  cp "$runtime_test_dir/obstack_inline_caller.ll" \
    "$runtime_test_dir/obstack_inline_caller_link.ll"
fi
for runtime_test_opt in -O0 -O2; do
  clang "$runtime_test_opt" -fPIC -ffunction-sections -fdata-sections \
    -Wno-override-module -c \
    "$runtime_test_dir/obstack_inline_caller_link.ll" \
    -o "$runtime_test_dir/obstack_inline_caller.o"
  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections "$gensym_gc_flag" \
    -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/obstack_inline_fastpath_native.c" \
    "$runtime_test_dir/obstack_inline_caller.o" \
    -o "$runtime_test_dir/obstack-inline-fastpath-native"
  "$runtime_test_dir/obstack-inline-fastpath-native"
done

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
} > "$runtime_test_dir/string_inline_caller.ll"
clang -O2 -S -emit-llvm -Wno-override-module \
  "$runtime_test_dir/string_inline_caller.ll" \
  -o "$runtime_test_dir/string_inline_caller_opt.ll"
for fn in \
  "test_preamble_string_eq:@SKIP_String_eq(" \
  "test_preamble_string_hash:@SKIP_String_hash(" \
  "test_preamble_string_byte_size:@SKIP_String_byteSize(" \
  "test_preamble_string_get_byte:@SKIP_String_getByte("; do
  wrapper="${fn%%:*}"
  callee="${fn#*:}"
  if awk -v w="@${wrapper}(" '$0 ~ "^define .*" && index($0, w) > 0 { p = 1 } p; /^}/ { p = 0 }' \
    "$runtime_test_dir/string_inline_caller_opt.ll" | grep -qF -- "$callee"; then
    echo "error: preamble64.ll $callee was not inlined into $wrapper at -O2" >&2
    exit 1
  fi
done
if [ -n "$runtime_test_opt_tool" ]; then
  "$runtime_test_opt_tool" -S -passes=internalize,globaldce \
    -internalize-public-api-list=test_preamble_string_eq,test_preamble_string_hash,test_preamble_string_byte_size,test_preamble_string_get_byte \
    "$runtime_test_dir/string_inline_caller.ll" \
    -o "$runtime_test_dir/string_inline_caller_link.ll"
else
  cp "$runtime_test_dir/string_inline_caller.ll" \
    "$runtime_test_dir/string_inline_caller_link.ll"
fi
for runtime_test_opt in -O0 -O2; do
  clang "$runtime_test_opt" -fPIC -ffunction-sections -fdata-sections \
    -Wno-override-module -c \
    "$runtime_test_dir/string_inline_caller_link.ll" \
    -o "$runtime_test_dir/string_inline_caller.o"
  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -I"$runtime_test_sources/.." \
    -ffunction-sections -fdata-sections "$gensym_gc_flag" \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/string_fastpath_native.c" \
    "$runtime_test_dir/string_inline_caller.o" \
    -o "$runtime_test_dir/string-fastpath-native"
  "$runtime_test_dir/string-fastpath-native"
done

if [ "$(uname -s)" = Darwin ]; then
  lbt_cfg_dir="$runtime_test_sources/../libbacktrace_config/darwin"
  lbt_fmt_src="$runtime_test_sources/../../libbacktrace/macho.c"
else
  lbt_cfg_dir="$runtime_test_sources/../libbacktrace_config/linux"
  lbt_fmt_src="$runtime_test_sources/../../libbacktrace/elf.c"
fi
lbt_objs=()
for lbt_src in \
  atomic.c backtrace.c simple.c dwarf.c fileline.c posix.c print.c sort.c \
  state.c mmap.c mmapio.c; do
  clang -O2 -g -I"$lbt_cfg_dir" -I"$runtime_test_sources/../../libbacktrace" \
    -c "$runtime_test_sources/../../libbacktrace/$lbt_src" \
    -o "$runtime_test_dir/lbt_${lbt_src%.c}.o"
  lbt_objs+=("$runtime_test_dir/lbt_${lbt_src%.c}.o")
done
clang -O2 -g -I"$lbt_cfg_dir" -I"$runtime_test_sources/../../libbacktrace" \
  -c "$lbt_fmt_src" -o "$runtime_test_dir/lbt_fmt.o"
lbt_objs+=("$runtime_test_dir/lbt_fmt.o")
clang -O2 -g -Wall -Wextra -Werror -pthread \
  -I"$lbt_cfg_dir" -I"$runtime_test_sources/../../libbacktrace" \
  "$runtime_test_sources/libbacktrace_native.c" "${lbt_objs[@]}" \
  -o "$runtime_test_dir/libbacktrace-native"
"$runtime_test_dir/libbacktrace-native"

# Guard against wasm32 struct-return (`sret`) ABI mismatches on Skip<->C FFI
# functions (#1389): `skc` lowers multi-field value classes to multi-value LLVM
# returns, while Clang on wasm32 lowers C struct returns to an `sret` parameter.
for runtime_src in \
  blake3.c context_sync.c copy.c free.c hash.c hashtable.c intern.c memory.c obstack.c \
  runtime.c stdlib.c stack.c string.c native_eq.c splitmix64.c \
  xoroshiro128plus.c xxh3.c xxhash64.c runtime32_specific.c; do
  clang -DSKIP32 --target=wasm32 -S -emit-llvm -nostdlibinc \
    -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
    -Wall -Wextra -Werror -Wno-sign-conversion -Wno-sometimes-uninitialized \
    -Wno-c2x-extensions -Wsign-compare -Wextra-semi-stmt -fstrict-flex-arrays=3 \
    -I"$runtime_test_sources/.." \
    "$runtime_test_sources/../$runtime_src" -o "$runtime_test_dir/$runtime_src.ll"
  if grep -E '^(define|declare) .*@(SKIP_|sk_get_|sk_call_|sk_create_|sk_parallel_).*sret\(' \
    "$runtime_test_dir/$runtime_src.ll"; then
    echo "error: wasm32 FFI function in $runtime_src uses sret ABI (#1389)" >&2
    exit 1
  fi
done

# The checks below are Linux-specific (glibc mutex internals, GNU ld flags).
if [ "$(uname -s)" = Darwin ]; then
  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,-dead_strip -pthread "$runtime_test_sources/macos_persistent_heap.c" \
    -o "$runtime_test_dir/macos-persistent-heap"
  "$runtime_test_dir/macos-persistent-heap"

  clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,-dead_strip -pthread "$runtime_test_sources/mapping_growth.c" \
    -o "$runtime_test_dir/mapping-growth"
  "$runtime_test_dir/mapping-growth"

  clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -Wl,-dead_strip -fsanitize=undefined -fsanitize-trap=all -pthread \
    "$runtime_test_sources/persistent_compact_and_blake3.c" \
    -o "$runtime_test_dir/persistent-compact-blake3"
  "$runtime_test_dir/persistent-compact-blake3"
fi

if [ "$(uname -s)" != Darwin ]; then
clang -Wall -Wextra -Werror "$runtime_test_sources/alloc_size_classes.c" \
  -o "$runtime_test_dir/size-classes"
"$runtime_test_dir/size-classes"

clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_mutex_recovery.c" \
  -o "$runtime_test_dir/mutex"
"$runtime_test_dir/mutex"

clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/no_file_mapping_noreserve.c" \
  -o "$runtime_test_dir/noreserve"
"$runtime_test_dir/noreserve"

clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/mapping_growth.c" \
  -o "$runtime_test_dir/mapping-growth"
"$runtime_test_dir/mapping-growth"

clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_flock_eintr.c" \
  -o "$runtime_test_dir/flock-eintr"
"$runtime_test_dir/flock-eintr"

clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_mapping_exists.c" \
  -o "$runtime_test_dir/mapping-exists"
"$runtime_test_dir/mapping-exists"

clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_mapping_identity.c" \
  -o "$runtime_test_dir/mapping-identity"
"$runtime_test_dir/mapping-identity"

clang -std=gnu2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -fsanitize=undefined -fsanitize-trap=all -pthread \
  "$runtime_test_sources/deferred_persistent_heap.c" \
  -o "$runtime_test_dir/deferred-persistent-heap"
"$runtime_test_dir/deferred-persistent-heap"

clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_blobs_and_dedup.c" \
  -o "$runtime_test_dir/blobs-dedup"
"$runtime_test_dir/blobs-dedup"

clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -fsanitize=undefined -fsanitize-trap=all -pthread \
  "$runtime_test_sources/persistent_type_catalog.c" \
  -o "$runtime_test_dir/persistent-type-catalog"
"$runtime_test_dir/persistent-type-catalog"

clang -std=c2x -O2 -g -Wall -Wextra -Werror -fvisibility=hidden \
  -ffunction-sections -fdata-sections -shared -fPIC -DBUILD_SHARED_LIB \
  -Wl,--gc-sections -Wl,--build-id -pthread \
  "$runtime_test_sources/persistent_so_concurrent_aslr.c" \
  -o "$runtime_test_dir/libpersistent_so_aslr.so"
clang -std=c2x -O2 -g -Wall -Wextra -Werror -pthread \
  "$runtime_test_sources/persistent_so_concurrent_aslr.c" -ldl \
  -o "$runtime_test_dir/persistent-so-aslr"
"$runtime_test_dir/persistent-so-aslr" "$runtime_test_dir/libpersistent_so_aslr.so"

clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread "$runtime_test_sources/persistent_segments_reclaim.c" \
  -o "$runtime_test_dir/segments-reclaim"
"$runtime_test_dir/segments-reclaim"

clang -std=c2x -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -fsanitize=undefined -fsanitize-trap=all -pthread \
  "$runtime_test_sources/persistent_compact_and_blake3.c" \
  -o "$runtime_test_dir/persistent-compact-blake3"
"$runtime_test_dir/persistent-compact-blake3"

for runtime_test_opt in -O0 -O2; do
  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/region_checkpoint.c" -o "$runtime_test_dir/region-checkpoint"
  "$runtime_test_dir/region-checkpoint"
  # Keep every UBSan check, using traps so the optional diagnostic runtime is
  # not required by minimal LLVM installations such as the CI image.
  clang -std=c2x "$runtime_test_opt" -g -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -pthread \
    -fsanitize=undefined -fsanitize-trap=all \
    "$runtime_test_sources/reference_masks.c" -o "$runtime_test_dir/reference-masks"
  "$runtime_test_dir/reference-masks"
done
fi

runtime_test_linker=$(command -v wasm-ld || command -v wasm-ld-20 || true)
if [ -z "$runtime_test_linker" ]; then
  if [ "$(uname -s)" = Darwin ]; then
    exit 0
  fi
  echo "wasm-ld not found" >&2
  exit 1
fi
clang --target=wasm32 -std=c2x -O2 -nostdlib -nostdlibinc -fno-builtin \
  -Wall -Wextra -Werror -I"$runtime_test_sources/.." \
  -c "$runtime_test_sources/region_checkpoint_wasm.c" \
  -o "$runtime_test_dir/region-checkpoint.o"
"$runtime_test_linker" --no-entry --initial-memory=16777216 \
  --export=check_regions "$runtime_test_dir/region-checkpoint.o" \
  -o "$runtime_test_dir/region-checkpoint.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/region_checkpoint_wasm.mts" \
  "$runtime_test_dir/region-checkpoint.wasm"

clang --target=wasm32 -DSKIP32 -O2 -nostdlib -c \
  "$runtime_test_sources/alloc_size_classes.c" -o "$runtime_test_dir/size-classes.o"
"$runtime_test_linker" --no-entry --initial-memory=16777216 \
  --export=check_size_classes --export=check_overflow \
  "$runtime_test_dir/size-classes.o" -o "$runtime_test_dir/size-classes.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/alloc_size_classes.mts" "$runtime_test_dir/size-classes.wasm"

clang --target=wasm32 -DSKIP32 -std=c2x -O2 -nostdlib -nostdlibinc -fno-builtin \
  -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
  -Wall -Wextra -Werror -Wno-c2x-extensions -I"$runtime_test_sources/.." -c \
  "$runtime_test_sources/wasm_segments_and_dedup.c" -o "$runtime_test_dir/wasm-seg-dedup.o"
"$runtime_test_linker" --no-entry --initial-memory=16777216 \
  --export=check_wasm_segments_and_dedup \
  "$runtime_test_dir/wasm-seg-dedup.o" -o "$runtime_test_dir/wasm-seg-dedup.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/wasm_segments_and_dedup.mts" "$runtime_test_dir/wasm-seg-dedup.wasm"

printf 'js_throw_oom\n' > "$runtime_test_dir/gc-edge-cases-wasm.imports"
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/../runtime32_specific.c" \
  -o "$runtime_test_dir/runtime32-specific.o"
clang --target=wasm32 -DSKIP32 -std=c2x -O2 -nostdlib -nostdlibinc -fno-builtin \
  -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
  -Wall -Wextra -Werror -Wno-c2x-extensions -I"$runtime_test_sources/.." -c \
  "$runtime_test_sources/gc_edge_cases_wasm.c" \
  -o "$runtime_test_dir/gc-edge-cases-wasm.o"
"$runtime_test_linker" --no-entry --initial-memory=16777216 --gc-sections \
  --allow-undefined-file="$runtime_test_dir/gc-edge-cases-wasm.imports" \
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
  "$runtime_test_dir/gc-edge-cases-wasm.o" "$runtime_test_dir/runtime32-specific.o" \
  -o "$runtime_test_dir/gc-edge-cases-wasm.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/gc_edge_cases_wasm.mts" \
  "$runtime_test_dir/gc-edge-cases-wasm.wasm"

clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/string_to_float.c" \
  -o "$runtime_test_dir/string-to-float.o"
"$runtime_test_linker" --no-entry \
  --export=input_buffer --export=parse --export=result \
  "$runtime_test_dir/string-to-float.o" -o "$runtime_test_dir/string-to-float.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/string_to_float.mts" "$runtime_test_dir/string-to-float.wasm"

printf 'SKIP_js_parse_float\n' > "$runtime_test_dir/to-float-raw.imports"
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/to_float_raw.c" \
  -o "$runtime_test_dir/to-float-raw.o"
"$runtime_test_linker" --no-entry --export-memory \
  --allow-undefined-file="$runtime_test_dir/to-float-raw.imports" \
  --export=input_string --export=SKIP_String__toFloat_raw \
  "$runtime_test_dir/to-float-raw.o" -o "$runtime_test_dir/to-float-raw.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/to_float_raw.mts" "$runtime_test_dir/to-float-raw.wasm"

clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/float_to_string.c" \
  -o "$runtime_test_dir/float-to-string.o"
"$runtime_test_linker" --no-entry --export-memory \
  --export=SKIP_Float_toStringShortest \
  "$runtime_test_dir/float-to-string.o" -o "$runtime_test_dir/float-to-string.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/float_to_string.mts" "$runtime_test_dir/float-to-string.wasm"

clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/hash.c" \
  -o "$runtime_test_dir/hash.o"
"$runtime_test_linker" --no-entry --export-memory \
  --export=run_hash_tests \
  "$runtime_test_dir/hash.o" -o "$runtime_test_dir/hash.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/hash.mts" "$runtime_test_dir/hash.wasm"

clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/string_hash.c" \
  -o "$runtime_test_dir/string-hash.o"
"$runtime_test_linker" --no-entry --export-memory --gc-sections \
  --export=run_string_hash_tests \
  "$runtime_test_dir/string-hash.o" -o "$runtime_test_dir/string-hash.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/string_hash.mts" "$runtime_test_dir/string-hash.wasm"

clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/int128_helpers.c" \
  -o "$runtime_test_dir/int128-helpers.o"
"$runtime_test_linker" --no-entry --export-memory --gc-sections \
  --export=result_buf \
  --export=test_mul --export=test_ashl --export=test_lshr --export=test_ashr \
  --export=test_udiv --export=test_umod --export=test_div --export=test_mod \
  "$runtime_test_dir/int128-helpers.o" "$runtime_test_dir/runtime32-specific.o" \
  -o "$runtime_test_dir/int128-helpers.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/int128_helpers.mts" "$runtime_test_dir/int128-helpers.wasm"

clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/gensym.c" \
  -o "$runtime_test_dir/gensym.o"
"$runtime_test_linker" --no-entry --gc-sections \
  --export=test_gensym \
  "$runtime_test_dir/gensym.o" "$runtime_test_dir/runtime32-specific.o" \
  -o "$runtime_test_dir/gensym.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/gensym.mts" "$runtime_test_dir/gensym.wasm"

runtime_test_llc=$(command -v llc || command -v llc-20 || true)
if [ -z "$runtime_test_llc" ]; then
  echo "llc not found" >&2
  exit 1
fi
"$runtime_test_llc" -mtriple=wasm32-unknown-unknown \
  -wasm-enable-eh -wasm-use-legacy-eh=false \
  -exception-model=wasm -mattr=+exception-handling \
  -O2 -filetype=obj "$runtime_test_sources/wasm_eh.ll" \
  -o "$runtime_test_dir/wasm-eh.o"
"$runtime_test_linker" --no-entry --gc-sections \
  --export=wasm_eh_throw --export=wasm_eh_try_catch \
  --export=wasm_eh_nested_rethrow --export-if-defined=__cpp_exception \
  "$runtime_test_dir/wasm-eh.o" \
  -o "$runtime_test_dir/wasm-eh.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/wasm_eh.mts" "$runtime_test_dir/wasm-eh.wasm"

"$runtime_test_llc" -mtriple=wasm32-unknown-unknown \
  -wasm-enable-eh -wasm-use-legacy-eh=false \
  -exception-model=wasm -mattr=+exception-handling \
  -O2 -filetype=obj "$runtime_test_sources/../../preamble/preamble32.ll" \
  -o "$runtime_test_dir/preamble32.o"
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -I"$runtime_test_sources/.." -c "$runtime_test_sources/wasm_etry_gc.c" \
  -o "$runtime_test_dir/wasm-etry-gc.o"
"$runtime_test_linker" --no-entry --gc-sections \
  --export=test_etry_normal --export=test_etry_throw \
  --export=test_get_exn --export=test_get_recorded_exn_root \
  --export-if-defined=__cpp_exception --export-if-defined=SKIP_clearExn \
  "$runtime_test_dir/wasm-etry-gc.o" "$runtime_test_dir/preamble32.o" \
  "$runtime_test_dir/runtime32-specific.o" \
  -o "$runtime_test_dir/wasm-etry-gc.wasm"
"${NODE_TS[@]}" "$runtime_test_sources/wasm_etry_gc.mts" "$runtime_test_dir/wasm-etry-gc.wasm"
