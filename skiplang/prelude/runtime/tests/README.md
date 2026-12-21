# Allocator size-class checks

Run every standalone native and Wasm check on Linux with
`bash skiplang/prelude/runtime/tests/run.sh`. It requires Clang, a Wasm linker,
and Node, and removes its temporary outputs on exit. Individual commands follow.

Run from the repository root. These checks cover every byte size through 1 MiB,
all representable class boundaries, and Wasm allocation/free reuse and accounting.
The Wasm overflow check must trap rather than wrap to an undersized allocation.

```sh
clang -Wall -Wextra -Werror skiplang/prelude/runtime/tests/alloc_size_classes.c -o /tmp/size-classes
/tmp/size-classes
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -c \
  skiplang/prelude/runtime/tests/alloc_size_classes.c -o /tmp/size-classes.o
wasm-ld --no-entry --initial-memory=16777216 \
  --export=check_size_classes --export=check_overflow \
  /tmp/size-classes.o -o /tmp/size-classes.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/alloc_size_classes.mts /tmp/size-classes.wasm
```

The standalone Wasm check compiles the real `memory.c` allocator. Its 16 MiB
linear memory holds one reusable block for each class exercised by the test.

Use a versioned linker name such as `wasm-ld-20` if that is how LLVM is installed.
`skargo test --target wasm32-unknown-unknown` builds the suite but does not execute
it, so Wasm execution above refers to the standalone allocator regression checks.

# Persistent mutex recovery

On Linux, the first process reopening a persistent mapping resets its shared
mutex under an exclusive file lock. Later concurrent processes hold shared file
locks and use the same mutex. This test poisons the persisted owner field,
checks that reopening recovers, and checks that a second live process waits for
the first to release the mutex.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread \
  skiplang/prelude/runtime/tests/persistent_mutex_recovery.c \
  -o /tmp/test-persistent-mutex-recovery
/tmp/test-persistent-mutex-recovery
```

# Sparse heap without a persistent file

Without a persistent file, the runtime's anonymous heap (mapped at the full
capacity bound, 64 GiB by default) must be mapped with
`MAP_NORESERVE`: without the flag, heuristic overcommit refuses such a
private writable mapping on hosts with less RAM plus swap (#1589). This test
checks the kernel's `nr` flag on the mapping, which does not depend on the
host's overcommit policy.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread \
  skiplang/prelude/runtime/tests/no_file_mapping_noreserve.c \
  -o /tmp/test-no-file-mapping-noreserve
/tmp/test-no-file-mapping-noreserve
```

# On-demand file growth and the capacity bound

A persistent file is truncated to 64 MiB (`INITIAL_CAPACITY`, or the requested
capacity when smaller) while its virtual mapping spans the full capacity bound
(64 GiB by default) up front with `MAP_SHARED | MAP_FIXED`. On demand, the
runtime doubles the file size with `ftruncate` alone (up to the capacity
bound); because POSIX `MAP_SHARED` allows mapping past EOF, newly backed pages
become accessible in all processes immediately with no remap or per-lock sync.
The anonymous heap has no file, so it is mapped at the full bound up front
(sparse, `MAP_NORESERVE`). `SKIP_CAPACITY` adjusts the bound per workload, with
`--capacity` winning over the environment. This test pins the default bound and
both override paths, checks that the file grows without losing contents, that
reloading preserves the grown size and bound, that a peer process reads newly
grown pages directly without syncing, and that hitting the bound exits with
`ERROR_OUT_OF_MEMORY`.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread \
  skiplang/prelude/runtime/tests/mapping_growth.c \
  -o /tmp/test-mapping-growth
/tmp/test-mapping-growth
```

# Persistent file lock under signals

A process opening a mapping while another holds its exclusive file lock blocks
in `flock(LOCK_SH)`. A signal handler installed without `SA_RESTART` makes that
call fail with `EINTR`; the runtime must retry rather than exit with
`ERROR_LOCKING`. This test interrupts the waiting process every 5 ms until the
lock is released.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread \
  skiplang/prelude/runtime/tests/persistent_flock_eintr.c \
  -o /tmp/test-persistent-flock-eintr
/tmp/test-persistent-flock-eintr
```

# Existing persistent mapping

Creating a mapping over an existing file must exit with `ERROR_MAPPING_EXISTS`
(40), which tells "already initialized" apart from a real I/O failure
(`ERROR_FILE_IO`, 45). The runtime reports the error with `perror`, which may
change `errno`; with glibc and stderr redirected, it sets `EINVAL`. This test
redirects stderr, creates a mapping twice, and checks the second exit code.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread \
  skiplang/prelude/runtime/tests/persistent_mapping_exists.c \
  -o /tmp/test-persistent-mapping-exists
/tmp/test-persistent-mapping-exists
```

# Persistent mapping identity

A persistent heap records the GNU build-id of the executable that created it,
and only an executable with the same build-id may reopen it (#1606). This test
checks the header, reopens with the same executable, then rejects a header with
a different build-id and one in the previous (version-stamp) format with
`ERROR_MAPPING_VERSION`.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread \
  skiplang/prelude/runtime/tests/persistent_mapping_identity.c \
  -o /tmp/test-persistent-mapping-identity
/tmp/test-persistent-mapping-identity
```

# Reference masks

The object traversals use 64-bit reference masks. This regression exercises
copying, interning, freeing, hashing and structural equality at slots 0, 31, 32,
63, 64 and 70, for a class and a two-element array. It checks the actual traversal
stacks, including scalar fields between references and mask-word boundaries.

```sh
clang -std=c2x -O2 -g -Wall -Wextra -Werror \
  -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -fsanitize=undefined -fsanitize-trap=all \
  skiplang/prelude/runtime/tests/reference_masks.c -o /tmp/reference-masks
/tmp/reference-masks
```

Repeat with `-O0` to cover the diagnostic build. The old `1 << i` expression
shifts a signed 32-bit integer and fails UBSan at bit 31. Testing the selected
bit by shifting the unsigned 64-bit mask avoids both signed overflow and
out-of-range shifts. Allocator/target-following stubs keep this test focused on
the real traversal routines; it is not an end-to-end allocator or Wasm test.

[UBSan trap mode](https://clang.llvm.org/docs/UndefinedBehaviorSanitizer.html#usage)
keeps the enabled checks and terminates on a failure without linking the optional
compiler-rt diagnostic library. This also works in minimal LLVM installations.

# Region checkpoints

`region_checkpoint.c` exercises the real transient allocator and collector at
`-O0` and `-O2` under UBSan. It checks repeated collection, parent references,
sharing, cycles, strings, wide reference masks, dense-page retention and large
objects. A sparse twelve-page graph must compact without allocating a second
complete copy; the test bounds additional allocation to two pages. References
from retained pages into evacuated pages must be rewritten as well.

`region_checkpoint_wasm.c` runs the collector with four-byte pointers and small
pages, checking array/string alignment and reuse of evacuated pages. Both tests
run through `run.sh`; the Wasm test links without unresolved imports and runs
in Node.

# Wasm 64 KiB segments, dedup, and cycle-growth (`wasm_segments_and_dedup`)

`wasm_segments_and_dedup.c` compiles the real `memory.c` + `runtime32_specific.c`
allocator for Wasm32 and runs in Node via `run.sh`. It covers:

- Separate 64 KiB segments for graph vs `noscan` pools, with cross-size-class
  segment reuse that never advances `bump_pointer`.
- Persistent string deduplication in `noscan` segments, including hash
  collisions and backward-shift deletion.
- Persistent segment quarantine: segments freed by `sk_pfree_size` while a GC
  OOM hook is active are reusable by `sk_palloc*` but withheld from `sk_malloc`
  until `sk_memory_release_persistent_quarantine()` runs after a major GC.
- Large (> 64 KiB) block reuse on per-slot free lists, OOM slow-path draining,
  bitmap coalescing of contiguous free segments, and quarantine isolation.
- Wasm32 linear-memory growth fallback (`sk32_try_wasm_grow`): refusal when
  `heap_end` does not match the Wasm memory end, grow-hook invocation, and
  overflow-free page-ceiling arithmetic near 4 GiB.
- **Issue #89 cycle-growth regression** (test group 13b): repeated
  allocate/free cycles of a mixed working set (small graph/`noscan`/persistent
  objects plus 128–640 KiB large blocks) must not advance `bump_pointer`, must
  not grow `__builtin_wasm_memory_size(0)`, and must return live bytes
  (`total_size`) to baseline after each cycle, once past a 3-cycle warm-up.
  Sub-test (a) covers the direct-reuse path (no GC OOM hook); sub-test (b)
  covers the persistent quarantine path (GC OOM hook active, quarantine
  released between cycles to simulate a major GC). This pins the property that
  freed Wasm linear-memory pages are reused without further growth after
  warm-up — the ArrayBuffer high-water mark staying constant is expected Wasm
  semantics, not a leak.

# Wasm string-to-float

Without libc, the Wasm runtime parses all floats with Ryu's `s2d` (`ryu/s2d.c`),
which uses Ryu's 17-digit fast path with an exact arbitrary-precision decimal
fallback. This test builds `s2d` with the Wasm runtime's flags and checks
that it matches JavaScript's correctly rounded `Number()` bit for bit. It covers
fixed cases (subnormals, `DBL_MAX`, overflow, underflow, exact midpoints, and
>255-byte strings), 100,000 random decimal strings and the shortest
representations of 100,000 random doubles. The test links without
`--allow-undefined`, so the link fails if `s2d` needs compiler-rt helpers such
as `__multi3` that the Wasm module cannot import.

```sh
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Iskiplang/prelude/runtime -c skiplang/prelude/runtime/tests/string_to_float.c \
  -o /tmp/string-to-float.o
wasm-ld --no-entry --export=input_buffer --export=parse --export=result \
  /tmp/string-to-float.o -o /tmp/string-to-float.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/string_to_float.mts /tmp/string-to-float.wasm
```

# Wasm String.toFloat

`SKIP_String__toFloat_raw` parses every input in Wasm via `s2d_n_size` with no
JS host import and no 255-byte limit. This test builds the real `string.c` for
Wasm with zero undefined imports and checks short, >17-digit, and >255-byte
inputs against `Number()`.

```sh
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -Iskiplang/prelude/runtime -c skiplang/prelude/runtime/tests/to_float_raw.c \
  -o /tmp/to-float-raw.o
wasm-ld --no-entry --export-memory \
  --export=input_string --export=SKIP_String__toFloat_raw \
  /tmp/to-float-raw.o -o /tmp/to-float-raw.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/to_float_raw.mts /tmp/to-float-raw.wasm
```

# Persistent heap on macOS

A persistent heap holds absolute pointers into the executable. arm64 macOS
cannot link non-PIE executables, so the runtime re-executes itself with ASLR
disabled before mapping a heap, keys the heap on the executable's `LC_UUID`,
and, lacking robust mutexes, takes the global lock with an `flock` on
`<file>.lock`, which the kernel releases when its holder dies. This test checks
that a stored code pointer survives a later run, that a dead lock holder does
not block later users while a live one does, and that a heap from another
executable is rejected. On macOS, `run.sh` runs the portable native float check
(`to_float_raw_native.c`), this check, and `mapping_growth.c`.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,-dead_strip -pthread \
  skiplang/prelude/runtime/tests/macos_persistent_heap.c \
  -o /tmp/test-macos-persistent-heap
/tmp/test-macos-persistent-heap
```

# Native XXHash64

`XXHash64.xxHash64String` calls `SKIP_xxhash64_string` (`xxhash64.c`), a
standard 64-bit XXH64 implementation with no libc dependencies beyond `memcpy`.
`xxhash64_native.c` runs under UBSan on every platform (including macOS) to
check reference XXH64 test vectors across boundary lengths (0..100), both zero
and non-zero seeds, embedded NUL bytes, and unaligned byte offsets.

```sh
clang -std=c2x -O2 -g -Wall -Wextra -Werror \
  -Iskiplang/prelude/runtime -fsanitize=undefined -fsanitize-trap=all \
  skiplang/prelude/runtime/tests/xxhash64_native.c -o /tmp/xxhash64-native
/tmp/xxhash64-native
```

# Wasm Float.toString

`Float.toString` formats with `SKIP_Float_toStringShortest` (`string.c`), which
lays out Ryu's shortest round-trip digits in Skip's conventions: fixed notation
for 1e-4 <= value < 1e15, `.0` for integers, and exponents `e+N`, `e-0N` and
`e-NN`. This test builds it for Wasm and checks it against the digits of JS
`Number.prototype.toString` laid out the same way, for fixed edge cases
(boundaries, subnormals, `DBL_MAX`) and 200,000 random values. Each result must
also round-trip through `Number()`.

```sh
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -Iskiplang/prelude/runtime -c skiplang/prelude/runtime/tests/float_to_string.c \
  -o /tmp/float-to-string.o
wasm-ld --no-entry --export-memory --export=SKIP_Float_toStringShortest \
  /tmp/float-to-string.o -o /tmp/float-to-string.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/float_to_string.mts /tmp/float-to-string.wasm
```

# Runtime SKIP_hash (native and Wasm)

`hash.c` exercises `SKIP_hash` on both native (under
UBSan at `-O0` and `-O2`) and Wasm (`--target=wasm32 -DSKIP32 -nostdlibinc`,
checking that no `__multi3` import is emitted). It covers rapidhash across all
length branches, zero-allocation inline stack traversal and heap spill (> 64
references), `NULL` ref-slot disambiguation, array length sensitivity, and
nominal `m_typeIdentity` hashing independent of GC type pointer addresses.

```sh
clang -std=c2x -O2 -g -Wall -Wextra -Werror -Iskiplang/prelude/runtime \
  -fsanitize=undefined -fsanitize-trap=all \
  skiplang/prelude/runtime/tests/hash.c -o /tmp/hash-test
/tmp/hash-test
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -Iskiplang/prelude/runtime -c skiplang/prelude/runtime/tests/hash.c \
  -o /tmp/hash-test.o
wasm-ld --no-entry --export-memory --export=run_hash_tests \
  /tmp/hash-test.o -o /tmp/hash-test.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/hash.mts /tmp/hash-test.wasm
```

# Runtime SKIP_genSym (native and Wasm)

`gensym.c` exercises `SKIP_genSym` on both native (`palloc.c`) and Wasm
(`runtime32_specific.c`). It checks monotonic progression starting at 1,
ignoring lower bounds below the counter, jumping strictly above `largerThan`
(returning `largerThan + 1` and advancing monotonically thereafter), and
rejecting bounds above 1 GiB.

```sh
clang -O0 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,--gc-sections -pthread \
  skiplang/prelude/runtime/tests/gensym.c -o /tmp/gensym
/tmp/gensym
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -fwasm-exceptions -mllvm -wasm-use-legacy-eh=false \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -Iskiplang/prelude/runtime -c skiplang/prelude/runtime/runtime32_specific.c \
  -o /tmp/runtime32-specific.o
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -Iskiplang/prelude/runtime -c skiplang/prelude/runtime/tests/gensym.c \
  -o /tmp/gensym.o
wasm-ld --no-entry --gc-sections --export=test_gensym \
  /tmp/gensym.o /tmp/runtime32-specific.o -o /tmp/gensym.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/gensym.mts /tmp/gensym.wasm
```

# Wasm32 FFI `sret` ABI check

`run.sh` also compiles every wasm32 runtime C file to LLVM IR and checks that
no Skip FFI boundary function (`SKIP_*`, `sk_get_*`, `sk_call_*`,
`sk_create_*`, `sk_parallel_*`) uses Clang's `sret(...)` hidden out-parameter
ABI. On `wasm32-unknown-unknown`, Clang lowers multi-field C struct returns to
`sret`, whereas `skc` declares multi-field value class returns directly as
multi-value LLVM structs (`{ ptr, ptr }`), which would silently misalign
parameters and corrupt memory at runtime (#1389).

# Runtime sk_string_set_hash (native and Wasm)

`string_hash.c` exercises `sk_string_set_hash` (`string.c`) on both native
(under UBSan at `-O0` and `-O2`) and Wasm (`--target=wasm32 -DSKIP32
-nostdlibinc`). Both targets check pinned rapidhash vectors across every
length regime, multi-byte UTF-8, embedded NUL bytes, and tag bit 1.

```sh
clang -std=c2x -O2 -g -Wall -Wextra -Werror -Iskiplang/prelude/runtime \
  -fsanitize=undefined -fsanitize-trap=all \
  skiplang/prelude/runtime/tests/string_hash.c -o /tmp/string-hash
/tmp/string-hash
clang --target=wasm32 -DSKIP32 -O2 -nostdlib -nostdlibinc \
  -Wall -Wextra -Werror -Wno-c2x-extensions \
  -Iskiplang/prelude/runtime -c skiplang/prelude/runtime/tests/string_hash.c \
  -o /tmp/string-hash.o
wasm-ld --no-entry --export-memory --gc-sections --export=run_string_hash_tests \
  /tmp/string-hash.o -o /tmp/string-hash.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/string_hash.mts /tmp/string-hash.wasm
```

# Obstack warm page pool (`obstack_pool_native`)

`obstack_pool_native.c` exercises the `SKIP64` bounded warm obstack page pool
(`obstack.c`) at `-O0` and `-O2` under UBSan: page reuse across regions,
`SK_OBSTACK_POOL_CAP` (2 pages / 16 MiB) enforcement, direct freeing of
large pages (`> PAGE_SIZE`), explicit `SKIP_Obstack_trim_pool()` reclamation,
and multi-threaded contention (including `fork()` under contention).

```sh
clang -std=c2x -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,-dead_strip -fsanitize=undefined -fsanitize-trap=all -pthread \
  skiplang/prelude/runtime/tests/obstack_pool_native.c -o /tmp/obstack-pool-native
/tmp/obstack-pool-native
```

# Obstack free-page trace hooks (`obstack_trace_hooks_native`)

`obstack_trace_hooks_native.c` pins mistralai/skip#41: every `sk_free_page`
call site in `obstack.c` must notify `sk_obstack_on_free_page_hook` (installed
unconditionally at runtime init by `stacktrace.cpp` `initHooks()` as
`clearActiveTracesInRange`) so the thread-local active stack-trace ring never
keeps exception pointers into reclaimed pages. It drives
`SKIP_collect_Obstack_with_value` (dead-page pre-pass and `sk_compact_region`
evacuation frees), `SKIP_detach_Obstack` + `SKIP_release_Obstack` (parallel_map
worker arenas), and the `SKIP_destroy_Obstack` rewind path as a control,
asserting each freed page range is reported exactly once.

```sh
clang -std=c2x -O2 -g -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
  -Wl,-dead_strip -fsanitize=undefined -fsanitize-trap=all -pthread \
  skiplang/prelude/runtime/tests/obstack_trace_hooks_native.c \
  -o /tmp/obstack-trace-hooks-native
/tmp/obstack-trace-hooks-native
```

# Obstack inline fast path (`obstack_inline_fastpath_native`)

`obstack_inline_fastpath_native.c` compiles `preamble64.ll` with a thin IR
caller at `-O0` and `-O2` (asserting that `@SKIP_Obstack_alloc` inlines into
the caller at `-O2`) and links against `obstack.c`. It verifies 8-byte
alignment, zero-size non-aliasing, strict `rem > aligned` page-boundary
fallback, large-page (+8 spare prefix) and size-overflow routing to
`SKIP_Obstack_alloc_slow`, and that `sk_obstack_set_gc_hook` clears
`SKIP_obstack_head`/`SKIP_obstack_end` so GC mode routes every inline
allocation through the GC hook with the exact unaligned size.

# String fast paths (`string_fastpath_native`)

`string_fastpath_native.c` compiles `preamble64.ll` with thin IR callers at
`-O0` and `-O2` (asserting inlining of `@SKIP_String_eq`, `@SKIP_String_hash`,
`@SKIP_String_byteSize`, and `@SKIP_String_getByte` at `-O2`) and links against
`string.c`. It verifies pointer equality, 8-byte `(hash, size)` header reject,
empty-string short-circuit, synthetic hash-collision fallback to `memcmp`,
unsigned 32-to-64 zero extension of `SKIP_String_hash`, and unsigned byte reads.

# Wasm32 string equality fast path (`string_fastpath_wasm`)

`string_fastpath_wasm.c` / `string_fastpath_wasm.mts` compile `preamble32.ll`
with a thin IR caller around `@SKIP_String_eq` (at `-O0` and `-O2`) and link
the real `string.c` (SKIP32). They verify the wrapper agrees with
`SKIP_String_cmp == 0` — the pre-fast-path definition of `SKIP_String_eq` — on
pointer equality, equal-content distinct pointers, different sizes/hashes,
early- and late-different content, deliberate hash collisions (forged header
hash), empty strings, UTF-8 with embedded NUL/0xFF bytes, and string data
pointers that are 4 mod 8 (wasm32 heap strings are only 4-byte aligned, so
the 8-byte header load must use align 4). The run.sh task also asserts the
`-O2` wasm codegen of `@SKIP_String_eq`: one `i64.load` with `p2align=2`
(align 4) header read, never align 8, plus the `@SKIP_String_cmp`
fallthrough.

# Wasm standardized exception handling (`wasm_eh` and `wasm_etry_gc`)

`wasm_eh.ll` / `wasm_eh.mts` verifies LLVM's standardized Wasm EH (`try_table`)
codegen for direct throw/catch, uncaught `WebAssembly.Exception` propagation
with the exported `__cpp_exception` tag, and nested try/catch with rethrow.

`wasm_etry_gc.c` / `wasm_etry_gc.mts` links `preamble32.ll` and
`runtime32_specific.c` directly to verify that `@SKIP_etry` roots its
`onError` closure in a 1-slot `sk_gc_frame_t` across `invoke`, pops the shadow
frame on normal return, unwinds nested frames via `SKIP_gc_restore_frame` on
catch, and clears `exn` and `sk_gc_exn_root` via `SKIP_clearExn`.

```sh
llc -mtriple=wasm32-unknown-unknown \
  -wasm-enable-eh -wasm-use-legacy-eh=false \
  -exception-model=wasm -mattr=+exception-handling \
  -O2 -filetype=obj skiplang/prelude/runtime/tests/wasm_eh.ll \
  -o /tmp/wasm-eh.o
wasm-ld --no-entry --gc-sections \
  --export=wasm_eh_throw --export=wasm_eh_try_catch \
  --export=wasm_eh_nested_rethrow --export-if-defined=__cpp_exception \
  /tmp/wasm-eh.o -o /tmp/wasm-eh.wasm
node --experimental-strip-types skiplang/prelude/runtime/tests/wasm_eh.mts /tmp/wasm-eh.wasm
```

# Persistent compaction, immutable `noscan` dedup, and canonical BLAKE3

`persistent_compact_and_blake3.c` (run under UBSan on both Linux and macOS in
`run.sh`) exercises `SKIP_estimate_bytes`, `SKIP_canonical_blake3`, and
`SKIP_palloc_compact_if_needed` / `SKIP_palloc_compact_if_needed_sync`:

- Fragmented 64 KiB segment reclamation and hole punching on both file-backed
  and anonymous persistent heaps.
- Pointer-array and multi-word (`> 64` words) `m_refMask` compaction via
  `__builtin_ctzll` fast paths.
- Content-addressed deduplication of immutable `noscan` leaves (`<= 4096` B):
  class instances, non-empty and empty arrays, exact `4096`/`4097` B size
  boundary, `+0.0`/`-0.0` bitwise separation, nominal `m_typeIdentity`/vtable
  separation, dedup hash table growth (`3500` unique duplicate pairs), pinned
  `ExternalPointer`/`Mutex`/`Condition` preservation (both explicit and
  auto-registered on `SKIP_freeze_lock`/`SKIP_freeze_cond`), exact DAG
  refcounts, and leak-free `sk_free_root`.
- Interned-string isolation in `binfo->str_partial`: verifies fragmented pinned
  strings never inflate `sk_pool_reclaimable_segs(&binfo->pool)` or trigger
  compaction, ephemeral `noscan` blobs of matching size class allocate into
  disjoint 64 KiB segments and punch holes immediately on free, and strings
  survive reopen and free cleanly back into `binfo->pool.free_segs`.
- Cross-process reopen persistence of `pool.compact_unreclaimable_segs` with
  heavily fragmented pinned `Mutex` objects in `ginfo->pool`, verifying
  `sync = 0` reopen checks return immediately (`0`, `< 50 ms`) without
  fruitless re-compaction and decrement/ratchet down once pinned objects free.
- `O(1)` fill-ratio partial-bucket draining: verifies fresh allocations prefer
  fuller segments (bucket 3) over sparse segments (bucket 0) so sparse segments
  drain to `FALLOC_FL_PUNCH_HOLE` under churn with zero compaction.
- Throughput and dedup-ratio regression check over `40,000` `noscan` leaves.
