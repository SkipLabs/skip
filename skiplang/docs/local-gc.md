# Skiplang Hybrid Generational Local GC (`--gc`)

This document describes the architecture, moving/pinning semantics, compiler lowering, runtime invariants, and tuning controls of Skiplang's thread-local hybrid generational Immix garbage collector (`skiplang/prelude/runtime/gc_heap.c`), enabled by default in `skc`'s reactive incremental backend on both native 64-bit (`SKIP64`) and WebAssembly 32-bit (`SKIP32`).

---

## 1. Is the GC Moving or Non-Moving?

**It is a mostly-copying (Immix-MC / Bartlett) collector — not purely non-moving.**

Objects *do* move in two situations, while remaining pinned or stationary in all others:

| Object / Phase | Moves? | Mechanism |
| --- | --- | --- |
| **Young small object (`<= 8 KiB`) in a non-pinned nursery block during Minor GC** | **Yes** (~99%+ of survivors) | Evacuated into a dense `OLD` block; pointers in heap fields are rewritten in place; the nursery block is reclaimed in O(1). |
| **Young small object in a root-referenced (pinned) nursery block during Minor GC** | **No** (~0.6–1% of blocks) | Promoted in place via `young_line_bits -> old_line_bits`; registers, stack slots, Wasm locals, and JS pins never need pointer rewriting. |
| **Object inside an exiting `@gc` region or top-level `SKIP_new_Obstack` scope (when non-escaping)** | **Yes** (return roots & thrown exception only) | Live return values (and directly thrown exceptions) are evacuated into the parent region; dead region blocks are freed in O(1). |
| **Object inside an unwinding or escaped region** | **No** | O(1) region merge into the parent region (zero object relocation; in-flight exceptions remain at their original address). |
| **`OLD` small object during Major GC** | **No** | Non-moving mark-sweep with 128-byte line reclamation and free-line hole recycling. |
| **Large object (`> 8 KiB`)** | **No** | Promoted / reassigned across regions by metadata (`gen`, `region_id`) without copying bytes. |
| **Persistent / interned object (`SKStore`, `const`)** | **No** | Lives in the separate refcounted persistent heap (`palloc.c` / `memory.c`); traced only as a boundary. |

**Why this hybrid design?**
- **No LLVM stackmaps or pointer-rewriting reloads**: Because every block directly referenced by a stack root (native stack/registers on `SKIP64`, shadow stack on `SKIP32`) is **pinned** before evacuation starts, mutator locals never relocate across allocations.
- **No nursery fragmentation**: Over 99% of nursery blocks are not directly referenced by stack roots at collection time; their few surviving objects are compacted tightly into dense `OLD` blocks and the entire 64 KiB nursery block is recycled immediately in O(1).
- **Deterministic O(1) scratch reclamation**: Top-level `SKStore` transactions and `@gc`-annotated functions reclaim dead scratch blocks immediately on exit without waiting for a GC cycle.

---

## 2. Two-Heap Architecture

Skip separates ephemeral computation from shared immutable state:

1. **Thread-Local Ephemeral GC Heap (`gc_heap.c`)**:
   - 100% thread-local (Skip's type system forbids sharing mutable objects across threads).
   - Zero synchronization on allocation, write barriers, minor GC, or region exit.
   - Replaces bump-allocated obstacks when `--gc` is active (default in the reactive incremental backend).
   - Under `--no-gc`, `--one-shot`, or `--no-incremental-backend`, `skc` falls back to the classic obstack allocator (`obstack.c`).
2. **Persistent / Interned Heap (`palloc.c` on `SKIP64`, `memory.c` on `SKIP32`)**:
   - Holds refcounted immutable `SKStore` state and interned constants.
   - **Address isolation**:
     - On `SKIP64`, persistent mappings (`mmap` at fixed base addresses + `.blobs`) and GC blocks (`posix_memalign`) occupy disjoint virtual address spaces.
     - On `SKIP32`, both share the 1 GiB Wasm linear memory (`--initial-memory=1073741824`). To prevent a freed persistent 64 KiB segment from being immediately reused as a young GC block while a dead `OLD` GC object (or `remset` entry) still holds a stale pointer to that persistent address, `memory.c` keeps persistent (`sk32_p_graph_partial` / `sk32_noscan_partial`) and ephemeral (`sk32_m_graph_partial`) small-segment pools disjoint and quarantines segments and large blocks freed from persistent pools (`sk32_quarantine_p_segs` / `sk32_p_large_free`). Quarantined segments are immediately reusable by `sk_palloc*`, and are released to `sk_malloc` (GC blocks) via `sk_memory_release_persistent_quarantine()` only after a Major GC sweeps all dead `OLD` GC objects and clears `remset`.

---

## 3. Heap Layout

### 3.1 64 KiB Immix Blocks & 128-Byte Lines

Small objects (`alloc_sz <= 8192` bytes, 8-byte aligned, minimum `SK_GC_MIN_ALLOC = 24` bytes) live in 64 KiB-aligned blocks (`SK_GC_BLOCK_SIZE = 65536`), split into two spaces:
- **`SK_GC_KIND_SCAN` (`0`)**: pointer-bearing objects (classes/arrays whose `m_refsHintMask & 1 != 0`).
- **`SK_GC_KIND_NOSCAN` (`1`)**: pointerless objects (strings, `Bytes`, scalar arrays) — never scanned for child pointers.

Each block starts with a 2304-byte (`SK_GC_FIRST_DATA_LINE = 18` lines) metadata header (`sk_gc_block_t`), leaving 494 data lines (`63 232` bytes):

| Offset | Field | Purpose |
| --- | --- | --- |
| `0..63` | `kind`, `has_young`, `in_recyclable`, `pinned`, `live_count`, `next_scan_line`, `region_id`, list pointers | Block state and intrusive list links (`all_blocks`, `young_blocks`, `recyclable`, region list). |
| `64..127` | `old_line_bits[8]` | 512-bit bitmap of lines occupied by `OLD` survivors (lines `0..17` always `1`). |
| `128..191` | `young_line_bits[8]` | 512-bit bitmap of lines occupied by pinned `YOUNG` survivors during minor GC. |
| `192..1215` | `mark_bits[128]` | 1 bit per 8-byte granule (8192 granules/block). Marks `obj` on `SKIP64`, `mem` on `SKIP32`. |
| `1216..2239` | `alloc_bits[128]` | Exact allocation-start bitmap (`mem`) used by `SKIP64` conservative stack scanning (`offsetof == 1216` is hardcoded in `preamble64.ll`). |
| `2240..2303` | `reg_prev`, `reg_next`, `young_prev`, padding | Intrusive region and young-list back-links. |

Live block base addresses are tracked in an open-addressed hash set (`block_set`) with backward-shift O(1) deletion and a `[block_min_addr, block_max_addr)` range guard for fast rejection of non-GC pointers (static data, persistent objects, integers).

### 3.2 Large Objects (`> 8 KiB`)

Allocations exceeding `SK_GC_SMALL_MAX` (`8192` bytes) are allocated directly via `sk_gc_sys_alloc` (`malloc` on `SKIP64`, `sk_malloc` on `SKIP32`) with a `sk_gc_large_t` header, tracked in `large_list`, `young_large`, and `large_set` (open-addressed hash table with `[large_min_addr, large_max_addr)` range guard). They start in `SK_GC_GEN_YOUNG` and are promoted in place to `SK_GC_GEN_OLD` on survival.

---

## 4. Allocation Fast Paths & Write Barrier

### 4.1 Inlined Bump-Pointer Allocation

`Emit.sk` lowers heap allocations to `SKIP_gc_alloc_{scan,noscan}_inl` and zeroed array allocations (`Array::unsafe_make`) to `SKIP_gc_calloc_{scan,noscan}_inl` (defined in `preamble64.ll` and `preamble32.ll`):

- **Fast path**: aligns size to 8 bytes (minimum 24 bytes), checks `sk_gc_{scan,noscan}_end - sk_gc_{scan,noscan}_ptr >= alloc_sz`, bumps the TLS cursor, and (on `SKIP64`) sets the corresponding bit in `blk->alloc_bits` and zeroes the first 16 bytes (for `alloc_*_inl`) or the full `alloc_sz` span via `@llvm.memset` (for `calloc_*_inl`).
- **Slow path** (`SKIP_gc_alloc_{scan,noscan}_slow`, `SKIP_gc_calloc_{scan,noscan}_slow`):
  - If `!sk_gc_enabled` (e.g., during early `sk.constinit.*` before `SKIP_gc_enable()`, or on a `parallel_map` worker thread using an obstack), falls back to `SKIP_Obstack_alloc`.
  - If `young_bytes >= nursery_budget`, runs a Minor GC (`sk_gc_collect_minor_internal()`).
  - For small objects (`<= 8 KiB`), obtains a fresh (or cached empty) 64 KiB nursery block — always a clean 63.2 KiB contiguous bump window with zero hole-scanning on the mutator path — and sets `sk_gc_young_scan_blk = (uintptr_t)blk` for `SCAN` blocks.

### 4.2 Space-Aware Generational & Region Write Barrier

Every GC-pointer store (`IR.SetField` on heap objects, `Array::unsafe_set`, and `copy.c` cross-arena transfers) emits `SKIP_gc_write_barrier_inl(owner, val)`:

1. **Inline fast filter**: returns immediately if `val == NULL` or if `(owner & ~65535) == sk_gc_young_scan_blk` (the active pure-young `SCAN` nursery block of the innermost region).
2. **Slow path (`SKIP_gc_write_barrier_slow`)**:
   - Fast filter for `last_young_large_mem` (the most recently allocated young large `SCAN` object in the innermost region, e.g., `Array::mfillBy`).
   - **Region escape check**: if `region_depth > 0` and `owner` belongs to an outer region (`oblk->region_id != current_rid`), calls `sk_gc_check_region_escape(owner_rid, val)`. If `val` belongs to a deeper region `v_depth > o_depth`, marks `region_stack[d].escaped = 1` for all `d` in `o_depth + 1 .. v_depth`.
   - **Generational remembered set**: if `owner` is `OLD` (`old_line_bits` set for blocks, or `olg->gen == SK_GC_GEN_OLD` for large objects) and `val` is `YOUNG`, inserts `owner` into the deduplicated `remset_list` / `remset_set`.
   - On `remset` overflow, marks all active regions escaped and forces the next Minor GC to escalate to a Major GC.

---

## 5. Root Discovery (`SKIP64` vs. `SKIP32`)

### 5.1 Native 64-bit (`SKIP64`): Conservative Stack Scanning with Exact `alloc_bits`

On `SKIP64`, `ReactiveGC.transformLocalGCNative` emits **zero shadow-stack frames or spills**. When collecting:
1. `sk_gc_push_native_stack_roots` explicitly spills all callee-saved general-purpose registers onto the stack in unmangled form (`rbx, rbp, r12..r15` on `x86_64`; `x19..x29` on `aarch64` — avoiding glibc `setjmp`'s `PTR_MANGLE` which scrambles `rbp`/`x29`) and scans `[regs, stack_high)` word-by-word.
2. For each word `w` falling in a live GC block (`sk_gc_try_push_stack_word`):
   - Immediately pins `blk->pinned = 1` if `blk->has_young` (even when `off < SK_GC_DATA_START`, where LLVM `-O2` Loop Strength Reduction pre-decremented induction variables `arr - stride` can land for the first object in a block).
   - Uses `alloc_bits` (`__builtin_clzll`) to locate the nearest live allocation start `mem <= w` in O(1), handling exact object pointers, raw `mem` pointers, and interior pointers (LLVM LSR, string slices, C runtime locals).
   - Also performs a bounded forward lookahead (`(w, w + 512]`, `SK_GC_LSR_LOOKAHEAD_BYTES`) in `alloc_bits` (and for large objects `> 8 KiB`) so LLVM `-O2` LSR pre-decremented pointers (`arr - stride` landing in `[base, SK_GC_DATA_START)` or inside a preceding dead object) still mark the target array and update its evacuated children in place.
   - Resolves `mem` to a valid object header via `sk_gc_resolve_mem_to_obj` (discriminating strings by `(w0 & 2) != 0`, classes vs. arrays with safe 4 GiB-aligned vtable tracking `vt_4g` / `arr_vt_set`), and pushes `obj` only if `w < mem + total_bytes`.
3. Also scans `sk_gc_exn_root`, `SKIP_getExn()`, and the growable pin table (`pin_inline[64]` + `pin_extra`).

### 5.2 Wasm32 (`SKIP32`): Exact Shadow Stack + C-Helper Pinning

Wasm linear memory cannot inspect the Wasm value stack, so `SKIP32` uses an exact shadow stack:
- **`ReactiveGC.transformLocalGC`** spills every heap-derived GC pointer live across any potentially-allocating instruction into a stack-allocated `sk_gc_frame_t` (`%gcframe`), linked onto `@sk_gc_stack_top` via inlined `SKIP_gc_push_frame_inl` / `SKIP_gc_pop_frame_inl`.
- Non-overlapping live values share `%gcframe` slots via greedy interference-graph coloring.
- **Copy-nursery soundness**: every live heap-derived pointer gets its own root slot (no `DeepFrozen`-parent elision), so Phase A directly pins the young block of every pointer held in a Wasm local register.
- **Stack boxes**: `Escape.sk` (`demoteEscapingStackBoxes`) demotes escaping `onStack = true` boxes before `ReactiveAlloc` runs; non-escaping local-variable stack boxes mirror their GC-pointer fields into `%gcframe`.
- **C/IR helper pinning**: C runtime helpers and LLVM support stubs that hold raw GC pointers across an allocation (`copy.c`, `string.c`, `obstack.c:SKIP_Obstack_shallowClone`, `Link.sk:@sk_backend_array_clone`) wrap the allocation with `SKIP_gc_pin_all_push()` / `SKIP_gc_pin_all_pop()`, forcing minor GC to promote in place while those C locals are live.
- **C-to-Skip re-entry frames**: `context_sync.c` (`SKIP_context_sync_no_lock_v2`, `SKIP_context_sync_v2`), `runtime.c` (`sk_context_sync_prepare`), and `preamble32.ll` (`@SKIP_etry`, rooting `%onError.1` across `invoke`) push stack `sk_gc_frame_t` frames rooting locals across callbacks into Skip code.
- **JS/Wasm boundary (`sk_types.ts`)**: JS-allocated arguments (`exportString`, `exportBytes`, `exportUInt32s`, `exportFloats`) are pinned via `SKIP_gc_pin` into a growable pin table (`SK_GC_PIN_INLINE_CAP = 64` inline slots + dynamic `pin_extra`, cleared before `SKIP_destroy_Obstack` on outermost `runWithGc` exit). `Utils.{main,call,callWithException,etry,runWithGc,runCheckError,init}` save/restore `SKIP_gc_get_frame()` / `SKIP_gc_restore_frame()` on exception unwind, and `Utils.unwrapWasmException` / outermost `finally` blocks clear `exn`/`sk_gc_exn_root` (`SKIP_clearExn()`) and pins after decoding an uncaught `WebAssembly.Exception`.

---

## 6. Minor GC: Mostly-Copying Nursery (`sk_gc_collect_minor_internal`)

Triggered when `young_bytes >= nursery_budget` (adaptive: `old_live_bytes / 8`, clamped to `[32 MiB, 128 MiB]` on `SKIP64` and `[2 MiB, 8 MiB]` on `SKIP32`):

1. **Setup**: flush active bump cursors (including saved parent region cursors), reset `pinned = 0`, `young_line_bits = 0`, `mark_bits = 0` on `young_blocks`, and compute exact `[young_min, young_max)` and `[ylg_min, ylg_max)` address bounds.
2. **Phase A (Root Pinning)**: collect all roots (`sk_gc_push_roots`), set `blk->pinned = 1` on every young block directly referenced by a root, and mark those root objects in place (`pin_mctx.pin_all = 1`).
3. **Phase B & C (Evacuation & Scanning)**: set `sk_gc_in_collect = 2` (destructive forwarding active), scan all `remset_list` `OLD` owners, then drain the worklist (`scan_q`):
   - For each child pointer targeting a **non-pinned young block** (when `pin_all_depth == 0`):
     - Copy the object into a dense `OLD` evacuation block of the **same region** (`dst_reg = sk_gc_find_region(blk->region_id)`), reusing free-line holes in `dst_reg->recyclable[dst_kind]` before requesting a fresh block.
     - Leave a **forwarding pointer** in the old nursery slot:
       - **Class / Array**: overwrite `vtable` with `(void*)((uintptr_t)new_obj | 1)` (bit 0 set, bit 1 clear — vtables are 8-byte aligned on `SKIP64` and 4-byte aligned on `SKIP32`).
       - **String**: set `s->size = (uint32_t)-1` (preserving bit 1 of `hash` so `tag & 0x2 != 0` remains true) and store `new_obj` in `*(char**)obj` (safe since `SK_GC_MIN_ALLOC = 24` leaves `>= 16` payload bytes).
     - Rewrite the parent's field slot `*slot = new_obj` in place and push `new_obj` to `scan_q` if `SCAN`.
   - For a **pinned young block** (or `pin_all`): mark in `mark_bits` and `young_line_bits`, push to `scan_q` without moving.
   - For a **young large object**: set `lg->marked = 1`, push to `scan_q` without moving.
4. **Sweep (O(young))**:
   - **Non-pinned young blocks**: 100% of live objects were evacuated -> unlink from `all_blocks` and `block_set` and recycle into `empty_blocks` (or free to OS) in O(1).
   - **Pinned young blocks**: merge `young_line_bits` into `old_line_bits`, prune dead `alloc_bits`, push to `reg->recyclable[kind]` if `>= 128` lines (16 KiB) are free.
   - **Young large objects**: free unmarked ones; promote survivors to `SK_GC_GEN_OLD`.
5. Clear `remset`, reset `sk_gc_in_collect = 1`, update `old_bytes_since_major` / `old_live_bytes` / `nursery_budget`, and escalate to Major GC if `old_bytes_since_major >= major_threshold`.

---

## 7. Major GC: Non-Moving Mark-Sweep (`sk_gc_collect_major_internal`)

Triggered when `old_bytes_since_major >= major_threshold` (default `clamp(old_live_bytes, 24 MiB, 2 GiB)` on `SKIP64`, `clamp(0.5 * old_live_bytes, 8 MiB, 64 MiB)` on `SKIP32`), on `remset` overflow, on explicit `localGC()`, or via the `SKIP32` OOM hook:

1. Flush cursors and clear per-region `recyclable` / `evac_*` / `old_bytes`.
2. Pre-allocate `mark_stack`, then set `sk_gc_in_collect = 2` before wiping `old_line_bits` / `mark_bits` across `all_blocks` and `large_list`.
3. **Mark**: trace all roots across both generations.
   - On `SKIP64` when `gc_threads > 1` (default `min(ncpu, 4)`) and `block_set_len >= 512` (32 MiB), expand a 256-pop BFS frontier serially, then spawn Pthreads (`sk_gc_par_mark_worker`) doing lock-free atomic marking on `mark_bits`, `old_line_bits`, and `lg->marked`.
4. **Sweep** (parallelized on `SKIP64` for `>= 512` blocks via `sk_gc_par_sweep_worker`):
   - Empty blocks (`occupied <= SK_GC_FIRST_DATA_LINE`) are recycled/freed in O(1).
   - Surviving blocks prune `alloc_bits` via `(mark_bits >> 1) | (mark_bits >> 2)` (exact because `SK_GC_MIN_ALLOC == 24` = 3 granules), recompute `reg->old_bytes`, and register blocks with `>= 128` free lines into `reg->recyclable[kind]`.
   - Unmarked large objects are freed and `large_set` / `block_set` are shrunk if under-loaded.
   - Excess `empty_blocks` are trimmed back to the OS (`madvise(..., MADV_DONTNEED)` + `free` on `SKIP64`, `sk_free_size` on `SKIP32`).
5. Clear `remset`, and on `SKIP32` call `sk_memory_release_persistent_quarantine()` so freed persistent segments become reusable by GC blocks.
6. Recalibrate `major_threshold` from actual surviving `live_bytes`.

### OOM Poisoning Invariant (`sk_gc_in_collect == 2`)

On `SKIP32`, `sk_malloc` throws a recoverable Wasm exception (`ERROR_OUT_OF_MEMORY`). If an OOM happens *after* a Major GC wiped bitmaps or *after* a Minor GC / region evacuation began overwriting vtables with forwarding tags, `sk_gc_in_collect` remains `2`. `SKIP_gc_restore_frame` resets `sk_gc_stack_top`, `pin_all_depth`, and `oom_pause_depth`, and clears `sk_gc_in_collect` *only* when it was `1` — leaving `2` poisoned so subsequent code cannot silently corrupt the heap; `sk_gc_region_exit_common`, `sk_gc_region_collect_with_value`, and `SKIP_gc_region_unwind` also bail out immediately if `sk_gc_in_collect == 2`.

---

## 8. Hybrid Region-Scoped O(1) Reclamation

`gc_heap.c` maintains a region stack `region_stack[0..63]` (`SK_GC_MAX_REGIONS = 64`), where slot `0` is the root heap and slots `1..63` are active scopes. Every block and large object records its owning `region_id`, and each region owns its own `blocks`, `recyclable[2]`, and `evac_*[2]` lists.

### 8.1 Top-Level `SKIP_new_Obstack` / `SKIP_destroy_Obstack*` Scopes

- Entering at `region_depth == 0` pushes region slot `1` (`sk_gc_region_push`).
- Nested `SKIP_new_Obstack()` calls at `region_depth >= 1` stay in the active region (`sk_gc_bypass_saved`, zero cursor flush), relying on the copying nursery to avoid flushing 64 KiB bump blocks on tiny inner `SKStore` regions.
- Exiting calls `sk_gc_region_exit_common`:
  - If `reg->escaped == 0`, `pin_all_depth == 0`, no external root (`sk_gc_exn_root`, `SKIP_getExn()`, non-ignored pin entries, `sk_gc_stack_top` on `SKIP32`, or conservative native-stack roots for obstack-backed regions on `SKIP64`) points into `reg`, and (when returning a value) `reg` allocated enough blocks (`>= SK_GC_REGION_EVAC_MIN_BLOCKS = 32` or a large object): evacuates the return root into the parent region (updating any matching pin entries), frees all blocks/large objects of `reg` in O(1), and triggers a Major GC if `old_bytes_since_major >= major_threshold`.
  - Otherwise falls back to an O(1) **merge** into the parent region (`sk_gc_region_merge_into`), preserving all addresses safely.

### 8.2 Nestable `@gc` Function Region Scopes (`SKIP64` and `SKIP32`)

In `Emit.sk`, every non-intrinsic `@gc` function (without `@no_gc`) is marked `noinline` and lowered to a real nestable region scope:
- **Entry**: `%gcregion = call ptr @SKIP_gc_region_enter()` (pushes up to depth 63).
- **Normal `return`**: pops `%gcframe` first (on `SKIP32`), then calls `SKIP_gc_region_exit_void` (0 GC-pointer returns, reclaims even 1 block with zero copy), `SKIP_gc_region_exit_ptr` (1 GC-pointer return), or `SKIP_gc_region_exit_ptrs` (`N >= 2` GC-pointer returns via stack `%gcregion.roots`, preserving DAG sharing across returned pointers). Value-returning `@gc` scopes evacuate & reclaim in O(1) when the region allocated at least `SK_GC_REGION_MIN_BLOCKS` blocks (default `32` = 2 MiB) or any large object (and neither escaped nor is externally rooted), otherwise merging into the parent in O(1) with zero copying.
- **Direct `throw`**: pops `%gcframe` first (on `SKIP32`), calls `SKIP_gc_region_exit_ptr(token, exn)` to evacuate the thrown exception into the parent region, updates `SKIP_gc_set_exn_root`, and throws.
- **Caught exceptions (`vtry`)**: saves `prevExn = getExn()` before `etry` and restores it via `saveExn(prevExn)` once `onError` returns normally (clearing `exn` and `sk_gc_exn_root` to NULL at the top level while preserving any enclosing exception across nested `vtry`).
- **Transitive exception unwind**: every potentially-throwing call inside a `@gc` function uses `invoke ... unwind label %gcregion.unwind`:
  - On `SKIP64`: Itanium `landingpad { ptr, i32 } cleanup` -> `SKIP_gc_region_unwind` -> `resume`.
  - On `SKIP32`: Wasm EH `cleanuppad` -> `SKIP_gc_region_unwind` -> `cleanupret`.
  - `SKIP_gc_region_unwind` merges the region into its parent in O(1) **without moving objects**, keeping the in-flight exception pointer valid.
- **`SKStore` region wrappers**: under `SKStore.isLocalGCEnabled()` (`SKIP_gc_is_enabled()`), `withRegion`, `withRegionVoid`, `withCollectedRegion`, `withRegionLoop`, and `withForkedContext` dispatch to `@no_inline @gc` helpers (enabling nested O(1) region reclamation and automatic exception rollback without `try/catch` closures), while `withRegionValue`, `readOnlyWithRegionFold`, `withRegionFold`, and `withRegionFoldRec` run directly on the generational copying nursery without per-item parent-obstack switching.

---

## 9. Interactions with Persistent Interning, `parallel_map`, and FFI

- **Persistent Interning (`intern.c`)**:
  - `sk_intern_set_gc_owns_hook(sk_gc_owns_ptr)` classifies pointers as `0` (not GC), `1` (current thread's GC heap — may forward in place during interning), or `2` (parent thread's read-only GC heap during `parallel_map` — tracked in an out-of-line `ro_fwd` hash table so workers never mutate parent object headers).
  - On `SKIP32`, `SKIP_intern_shared` pauses the `memory.c` OOM-to-GC hook at entry (`sk_intern_set_gc_oom_pause_hooks` / `oom_pause_depth`) and keeps its restore/traversal stacks in static state so `SKIP_gc_restore_frame()` (`sk_intern_abort_cleanup()`) restores all in-place forwarding headers and frees the stacks if a recoverable Wasm OOM unwinds mid-intern.
- **`parallel_map` (`parallel_map.cpp`, `gc_heap.c`)**:
  - Uses a lazily grown persistent worker thread pool (up to 64 threads, signal-masked, `pthread_atfork`-safe, joined `atexit`).
  - When the parent runs with `--gc` (`parent_gc != NULL`), each worker thread runs its own single-threaded thread-local GC heap (`SKIP_gc_worker_enable()`, compact 4–16 MiB nursery, `sk_gc_set_parent_heap(parent_gc)`) and detaches it on exit (`SKIP_gc_worker_detach()`). When `retain_arenas` is true, `SKIP_gc_worker_adopt()` splices the worker's 64 KiB blocks and large allocations into the parent's current region as `YOUNG` in O(blocks); otherwise `SKIP_gc_worker_transfer()` copies only worker-owned reachable objects into the parent's `SCAN`/`NOSCAN` spaces with `pin_all` + write barriers, and `SKIP_gc_worker_release()` frees the remaining metadata and returns blocks to the global warm pool.
  - Under `--no-gc` / `--one-shot` (obstack mode), workers fall back to `SKIP_new_Obstack()` / `SKIP_detach_Obstack()` / `SKIP_adopt_Obstack()` / `SKIP_transfer_Obstack()`.
- **String allocation (`string.c`)**:
  - `sk_string_alloc` immediately tags `obj->hash = 2` (bit 1 set) so the object is recognizable as a `String` even before `sk_string_set_hash` computes its final hash.

---

## 10. CLI Flags, Environment Variables & Diagnostics

### Compiler Flags (`skc`)

| Flag | Behavior |
| --- | --- |
| `--gc` *(default: on)* | Enables the hybrid generational GC in the reactive incremental backend (both `SKIP64` and `SKIP32`). |
| `--no-gc` | Disables local GC and falls back to the classic obstack runtime (last of `--gc` / `--no-gc` wins). |
| `--local-gc` | Explicit alias for `--gc`; rejected when combined with `--no-gc`, `--one-shot`, or `--no-incremental-backend`. |

### Runtime Environment Variables (`SKIP64` only)

| Variable | Values / Effect |
| --- | --- |
| `SK_GC_PROFILE` | `balanced` (default: 32–128 MiB nursery, 2.0× major threshold), `memory` (2–16 MiB nursery, 1.5× threshold), `speed` (32–256 MiB nursery, 3.0× threshold). |
| `SK_GC_STATS=1` | Prints `##GC_STATS##` summary at process exit (minor/major counts & ms, peak blocks/large/live bytes, promoted bytes, evacuated object count, pinned block ratio, region O(1) reclaim counts). |
| `SK_GC_STRESS=1` | Forces 64 KiB nursery, major GC every 4 minors, single-threaded GC, and `0xDE` poisoning of all dead lines/blocks/large objects. |
| `SK_GC_VERIFY_WB=1` | Scans every live `OLD` `SCAN` object before every minor GC and aborts immediately on any unrecorded `OLD -> YOUNG` edge. |
| `SK_GC_NURSERY_KB` | Fixes the nursery budget to `<N>` KiB (disables adaptive nursery sizing). |
| `SK_GC_THRESHOLD_KB` | Sets the Major GC floor threshold to `<N>` KiB. |
| `SK_GC_THREADS` | Sets parallel Major GC clear/mark/sweep worker count (`1..16`; default `min(ncpu, 4)`). |
| `SK_GC_BLOCK_POOL_MB` | Overrides the global 64 KiB warm GC block pool cap in MiB (`0` disables pooling; default `256` MiB in `balanced`, `16` MiB in `memory`, `512` MiB in `speed`; idle surplus decays back toward a 4 MiB floor after 4 consecutive idle major GCs). |
| `SK_GC_REGION_MIN_BLOCKS` | Sets minimum 64 KiB blocks before a value-returning `@gc` region evacuates instead of merging into its parent (default `32` = 2 MiB). |
