// Thread-local hybrid generational Immix mark-region garbage collector.
//
// Design:
// - 100% thread-local (Skip guarantees no cross-thread sharing of mutable
//   objects; shared frozen data lives in the persistent heap).
// - Unified across `SKIP64` (native stack scanning with `alloc_bits` + spilled
//   callee-saved registers) and `SKIP32` (exact shadow-stack frames
//   `sk_gc_frame_t`, no LLVM stackmaps needed).
// - Separate 64 KiB aligned blocks for pointer-bearing (`SCAN`) objects and
//   pointerless binary (`NOSCAN`) objects (strings, Bytes, scalar arrays).
// - Generational copying nursery (Bartlett / Immix-MC): any young block
//   directly referenced by a root is pinned in place; all other surviving young
//   objects are evacuated into dense `OLD` blocks and their nursery blocks are
//   reclaimed immediately in O(1), avoiding 128-byte line fragmentation and
//   keeping nursery bump allocation on fresh 64 KiB blocks.
// - Hybrid region-scoped O(1) reclamation: top-level `SKIP_new_Obstack()` /
//   `SKIP_destroy_Obstack*()` / `SKIP_collect_Obstack_with_value()` scopes and
//   nestable `@gc` function region scopes (`SKIP_gc_region_{enter,exit_*,
//   unwind}`) evacuate surviving roots into the parent region and reclaim dead
//   blocks in O(1), with write-barrier escape detection falling back to a safe
//   O(1) merge into the parent.
// - Space-aware write barrier (`SKIP_gc_write_barrier(owner, val)`) with
//   debug verifier (`SK_GC_VERIFY_WB=1`) that scans all live OLD objects before
//   every minor GC and aborts immediately on any unrecorded `OLD -> YOUNG`
//   edge.

#include "runtime.h"

#ifdef SKIP64
#include <inttypes.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#ifdef __linux__
extern int pthread_getattr_np(pthread_t thread, pthread_attr_t* attr);
#endif
#endif

#ifdef SKIP32
#define __thread
#endif

/*****************************************************************************/
/* Shadow stack & fast-path TLS globals (inlined by preamble64/32.ll). */
/*****************************************************************************/

__thread sk_gc_frame_t* sk_gc_stack_top = NULL;
__thread char* sk_gc_scan_ptr = NULL;
__thread char* sk_gc_scan_end = NULL;
__thread char* sk_gc_noscan_ptr = NULL;
__thread char* sk_gc_noscan_end = NULL;
__thread uintptr_t sk_gc_young_scan_blk = 0;

static __thread void* sk_gc_exn_root = NULL;
extern void* SKIP_getExn(void);
static __thread int sk_gc_enabled = 0;
static __thread int sk_gc_in_collect = 0;

void SKIP_gc_push_frame(sk_gc_frame_t* frame, uint32_t count) {
  frame->prev = sk_gc_stack_top;
  frame->count = count;
  frame->reserved = 0;
  sk_gc_stack_top = frame;
}

void SKIP_gc_pop_frame(sk_gc_frame_t* frame) {
  sk_gc_stack_top = frame->prev;
}

sk_gc_frame_t* SKIP_gc_get_frame(void) {
  return sk_gc_stack_top;
}

void SKIP_gc_set_exn_root(void* exn) {
  sk_gc_exn_root = exn;
}

static inline int sk_gc_is_active(void) {
  return sk_gc_enabled && !sk_gc_in_collect;
}

/*****************************************************************************/
/* 64 KiB aligned Immix-style blocks + large objects. */
/*****************************************************************************/

#define SK_GC_BLOCK_SIZE ((size_t)65536)
#define SK_GC_BLOCK_MASK (SK_GC_BLOCK_SIZE - 1)
#define SK_GC_LINE_SIZE ((size_t)128)
#define SK_GC_LINE_SHIFT 7
#define SK_GC_LINES_PER_BLOCK 512
#define SK_GC_LINE_WORDS 8
#define SK_GC_FIRST_DATA_LINE 18
#define SK_GC_DATA_START (SK_GC_FIRST_DATA_LINE * SK_GC_LINE_SIZE)  // 2304 B
#define SK_GC_DATA_LINES (SK_GC_LINES_PER_BLOCK - SK_GC_FIRST_DATA_LINE)
#define SK_GC_HEADER_LINES_MASK ((uint64_t)0x3FFFFULL)  // lines 0..17 reserved

#define SK_GC_MIN_ALLOC ((size_t)24)
#define SK_GC_SMALL_MAX ((size_t)8192)
#define SK_GC_RECYCLE_MIN_LINES 128  // >= 16 KiB free lines to recycle block

#define SK_GC_KIND_SCAN 0
#define SK_GC_KIND_NOSCAN 1

#define SK_GC_GEN_YOUNG 0
#define SK_GC_GEN_OLD 1

#ifdef SKIP64
_Static_assert(offsetof(sk_class_inst_t, data) % 8 == 0,
               "sk_class_inst_t.data must be 8-byte aligned on SKIP64");
_Static_assert(offsetof(sk_array_t, data) % 8 == 0,
               "sk_array_t.data must be 8-byte aligned on SKIP64");
_Static_assert(sizeof(sk_string_t) % 8 == 0,
               "sk_string_t header must be 8-byte aligned on SKIP64");
#endif

typedef struct sk_gc_block {
  // 64-byte header (offset 0..63).
  uint8_t kind;
  uint8_t has_young;
  uint8_t in_recyclable;
  uint8_t pinned;
  uint32_t live_count;
  uint32_t next_scan_line;
  uint32_t region_id;
  struct sk_gc_block* prev;
  struct sk_gc_block* next;
  struct sk_gc_block* all_prev;
  struct sk_gc_block* all_next;
  struct sk_gc_block* young_next;
#ifdef SKIP32
  uint32_t pad[7];
#else
  uint64_t pad[1];
#endif
  // Offset 64..127: lines occupied by OLD survivors (lines 0..17 always 1).
  uint64_t old_line_bits[SK_GC_LINE_WORDS];
  // Offset 128..191: lines occupied by YOUNG survivors in current minor GC.
  uint64_t young_line_bits[SK_GC_LINE_WORDS];
  // Offset 192..1215: 1 bit per 8-byte granule (8192 granules per 64 KiB).
  // On SKIP64, bit g marks `obj = blk + (g << 3)`.
  // On SKIP32, bit g marks `mem = blk + (g << 3)`.
  uint64_t mark_bits[128];
  // Offset 1216..2239: exact allocation-start bitmap (`mem = blk + (g << 3)`)
  // used by native 64-bit conservative stack scanning to reject non-pointers
  // and interior pointers with zero false dereferences.
  uint64_t alloc_bits[128];
  // Offset 2240..2303: region & young doubly-linked pointers + pad to 2304 B.
  struct sk_gc_block* reg_prev;
  struct sk_gc_block* reg_next;
  struct sk_gc_block* young_prev;
#ifdef SKIP32
  uint32_t tail_pad[13];
#else
  uint32_t young_idx;
  uint32_t tail_pad32;
  uint64_t tail_pad[4];
#endif
} sk_gc_block_t;

_Static_assert(offsetof(sk_gc_block_t, old_line_bits) == 64,
               "sk_gc_block_t header must be 64 bytes");
_Static_assert(offsetof(sk_gc_block_t, alloc_bits) == 1216,
               "sk_gc_block_t.alloc_bits offset must match preamble64.ll");
_Static_assert(sizeof(sk_gc_block_t) == SK_GC_DATA_START,
               "sk_gc_block_t metadata must equal SK_GC_DATA_START");

typedef struct sk_gc_large {
  uint8_t kind;
  uint8_t gen;
  uint8_t marked;
  uint8_t in_remset;
  uint32_t region_id;
  size_t payload_size;
  void* obj_ptr;  // recorded on mark for SK_GC_VERIFY_WB
  struct sk_gc_large* prev;
  struct sk_gc_large* next;
  struct sk_gc_large* young_next;
#ifdef SKIP64
  uint64_t align_pad[2];
#else
  uint32_t align_pad[1];
#endif
} sk_gc_large_t;

_Static_assert(sizeof(sk_gc_large_t) % 16 == 0,
               "sk_gc_large_t must be 16-byte aligned");

#ifdef SKIP64
#define SK_GC_VT4G_MAX 16
#endif
#define SK_GC_PIN_INLINE_CAP 64
#define SK_GC_MAX_REGIONS 64
#define SK_GC_REGION_EVAC_MIN_BLOCKS 32

typedef struct {
  uint32_t id;
  uint8_t escaped;
  uint8_t is_obstack_region;
  uint8_t pad[2];
  size_t block_count;
  size_t large_count;
  size_t old_bytes;
  uintptr_t min_addr;
  uintptr_t max_addr;
  sk_gc_block_t* blocks;
  sk_gc_block_t* recyclable[2];
  sk_gc_block_t* evac_blk[2];
  char* evac_ptr[2];
  char* evac_end[2];
  // Saved bump cursors while a nested/top-level region is active.
  sk_gc_block_t* saved_cur_blk[2];
  char* saved_scan_ptr;
  char* saved_scan_end;
  char* saved_noscan_ptr;
  char* saved_noscan_end;
  uintptr_t saved_young_scan_blk;
} sk_gc_region_t;

typedef struct {
  void** data;
  size_t head;
  size_t cap;
} sk_gc_mark_stack_t;

typedef struct {
  // Active block handles for [SCAN, NOSCAN] (cursors live in exported TLS
  // globals `sk_gc_{scan,noscan}_{ptr,end}`).
  sk_gc_block_t* cur_blk[2];
  uint32_t pin_all_depth;
  uint32_t oom_pause_depth;
  // Region stack: slot 0 = root heap, slots 1..SK_GC_MAX_REGIONS-1 = active
  // top-level `SKIP_new_Obstack()` and explicit `@gc` function regions
  // (reclaimed in O(1) on exit when no write barrier recorded an escape to an
  // ancestor region).
  sk_gc_region_t region_stack[SK_GC_MAX_REGIONS];
  uint32_t region_depth;
  uint32_t next_region_id;
  uintptr_t last_young_large_mem;
  // Thread-local cache of empty 64 KiB blocks (avoids syscall thrashing).
  sk_gc_block_t* empty_blocks;
  size_t empty_block_count;
  size_t empty_block_limit;
  // All active 64 KiB blocks and large objects.
  sk_gc_block_t* all_blocks;
  sk_gc_block_t* young_blocks;
  sk_gc_large_t* large_list;
  sk_gc_large_t* young_large;
  // Open-addressed hash set of live 64 KiB block base addresses.
  uintptr_t* block_set;
  size_t block_set_cap;
  size_t block_set_len;
  uintptr_t block_min_addr;
  uintptr_t block_max_addr;
#ifdef SKIP64
  // Flat array of active young 64 KiB blocks for cache-friendly minor GC
  // build and sweep (O(1) swap-remove via `blk->young_idx`).
  sk_gc_block_t** young_vec;
  size_t young_vec_len;
  size_t young_vec_cap;
  // Reusable 2-bit-per-block young bitmap for O(1) minor GC lookup
  // (0 = non-young, 1 = unpinned young, 3 = pinned young).
  uint64_t* young_bitmap;
  size_t young_bitmap_cap;
  // Reusable 1-bit-per-block major bitmap for O(1) major GC block lookup.
  uint64_t* major_bitmap;
  size_t major_bitmap_cap;
  // Reusable compact open-addressed set of active young 64 KiB blocks for
  // minor GC when `young_bitmap` cannot cover a sparse VA span.
  uintptr_t* young_set;
  size_t young_set_cap;
#endif
  // Open-addressed hash table of live large allocations: key = mem base.
  sk_gc_large_t** large_set;
  size_t large_set_cap;
  size_t large_set_len;
  uintptr_t large_min_addr;
  uintptr_t large_max_addr;
  size_t cur_large_bytes;
#ifdef SKIP64
  // Exact 4 GiB-aligned class vtables observed (in practice almost always 0).
  uintptr_t vt_4g[SK_GC_VT4G_MAX];
  uint32_t vt_4g_count;
  // Open-addressed set of observed array vtables (used to disambiguate an
  // Array of length `vt >> 32` if a real class vtable ever sits at an exact
  // 4 GiB boundary).
  uintptr_t* arr_vt_set;
  size_t arr_vt_cap;
  size_t arr_vt_len;
  uintptr_t last_arr_vt;
#endif
  // Deduplicated remembered set of OLD objects mutated to hold YOUNG pointers.
  uintptr_t* remset_set;
  size_t remset_set_cap;
  void** remset_list;
  size_t remset_list_len;
  size_t remset_list_cap;
  int remset_overflow;  // set on remset alloc OOM -> escalate next minor GC to
                        // major
  // Precomputed conservative bounds for active young blocks & young large
  // objects (used by the write barrier to reject non-young values in O(1)).
  uintptr_t young_min_addr;
  uintptr_t young_max_addr;
  uintptr_t young_span;
  uintptr_t ylg_min_addr;
  uintptr_t ylg_max_addr;
  uintptr_t ylg_span;
  // 256-entry L1 direct-mapped cache of owners already in `remset_set`.
  uintptr_t wb_remset_owner[256];
  // Reusable mark stack (avoids leaking stack.data on recoverable SKIP32 OOM).
  sk_gc_mark_stack_t mark_stack;
  // Bounded ring of JS/host-exported objects kept rooted across multi-arg
  // Wasm calls (e.g. `fn(exportString(a), exportString(b))`).
  void* pin_inline[SK_GC_PIN_INLINE_CAP];
  void** pin_extra;
  size_t pin_count;
  size_t pin_extra_cap;
  // Accounting & thresholds.
  size_t young_bytes;
  size_t min_nursery_budget;
  size_t max_nursery_budget;
  size_t nursery_budget;
  int fixed_nursery;
  size_t old_bytes_since_major;
  size_t old_live_bytes;
  size_t major_min_threshold;
  size_t major_max_gap;
  size_t major_threshold;
  uint32_t
      major_ratio_num;  // next_major = live * num / 2 (1=+0.5x, 2=+1x, 4=+2x)
  uint32_t gc_threads;  // worker threads for parallel major GC (1..4)
  uint32_t region_evac_min_blocks;  // min blocks for `@gc` region evacuation
  uintptr_t stack_high;  // top of current thread's native C stack (SKIP64)
  uint64_t minor_collections;
  uint64_t major_collections;
  uint64_t freed_blocks;
  uint64_t freed_large;
  size_t peak_blocks;
  size_t peak_large_bytes;
  size_t peak_live_bytes;
  size_t peak_remset;
  uint64_t total_promoted_bytes;
  uint64_t total_alloc_bytes;
  uint64_t total_evac_objs;
  uint64_t total_pinned_blocks;
  uint64_t total_nursery_blocks;
  uint64_t minor_ns;
  uint64_t major_ns;
  uint64_t alloc_slow_calls;
  uint64_t region_destroy_freed_blocks;
  uint64_t region_evac_calls;
  uint64_t region_merge_calls;
  uint64_t region_collect_calls;
  uint64_t region_evac_ns;
  int stats_enabled;
  int stress_mode;
  int verify_wb;
  int initialized;
} sk_gc_heap_t;

static __thread sk_gc_heap_t g_gc_heap = {0};

void SKIP_gc_pin_all_push(void) {
  g_gc_heap.pin_all_depth++;
}

void SKIP_gc_pin_all_pop(void) {
  if (g_gc_heap.pin_all_depth > 0) g_gc_heap.pin_all_depth--;
}

void SKIP_gc_restore_frame(sk_gc_frame_t* frame) {
  sk_gc_stack_top = frame;
#ifdef SKIP32
  // If a recoverable Wasm32 OOM unwound out of SKIP_intern_shared(), restore
  // all in-place forwarding headers and free its traversal stacks BEFORE
  // re-enabling OOM-triggered GC.
  sk_intern_abort_cleanup();
#endif
  // Reset any transient C-helper pin / OOM-pause scopes unwound by an
  // exception/OOM throw so copying nursery evacuation, O(1) region reclaim,
  // and OOM fallback collection stay active.
  g_gc_heap.pin_all_depth = 0;
  g_gc_heap.oom_pause_depth = 0;
  // Only clear transient minor-GC flag; if a destructive major GC aborted
  // mid-collection (sk_gc_in_collect == 2), keep the heap poisoned so
  // subsequent calls cannot silently corrupt wiped line/mark bitmaps.
  if (sk_gc_in_collect == 1) {
    sk_gc_in_collect = 0;
  }
}

#ifdef SKIP32
static void sk_gc_oom_pause(void) {
  g_gc_heap.oom_pause_depth++;
}

static void sk_gc_oom_resume(void) {
  if (g_gc_heap.oom_pause_depth > 0) g_gc_heap.oom_pause_depth--;
}

static void sk_gc_oom_collect(void) {
  if (g_gc_heap.oom_pause_depth > 0) return;
  SKIP_gc_collect();
}
#endif

static size_t sk_gc_allocated_bytes(void) {
  return g_gc_heap.block_set_len * SK_GC_BLOCK_SIZE + g_gc_heap.cur_large_bytes;
}

#ifdef SKIP64
static inline uint64_t sk_gc_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#else
static inline uint64_t sk_gc_now_ns(void) {
  return 0;
}
#endif

#ifdef SKIP64
static void sk_gc_print_stats_atexit(void) {
  if (!g_gc_heap.stats_enabled) return;
  fprintf(stderr,
          "##GC_STATS## minor=%" PRIu64 " (%.1fms) major=%" PRIu64
          " (%.1fms) blocks=%zu (peak=%zu, %.1fMB) large=%.1fMB (peak=%.1fMB) "
          "live=%.1fMB (peak=%.1fMB) promoted=%.1fMB evac_objs=%" PRIu64
          " pinned_blks=%" PRIu64 "/%" PRIu64 " alloc_slow=%" PRIu64
          " remset_peak=%zu reg_freed=%" PRIu64 " reg_evac=%" PRIu64
          " reg_merge=%" PRIu64 " reg_coll=%" PRIu64 " (%.1fms)\n",
          g_gc_heap.minor_collections, (double)g_gc_heap.minor_ns / 1e6,
          g_gc_heap.major_collections, (double)g_gc_heap.major_ns / 1e6,
          g_gc_heap.block_set_len, g_gc_heap.peak_blocks,
          (double)(g_gc_heap.peak_blocks * 65536ULL) / (1024.0 * 1024.0),
          (double)g_gc_heap.cur_large_bytes / (1024.0 * 1024.0),
          (double)g_gc_heap.peak_large_bytes / (1024.0 * 1024.0),
          (double)g_gc_heap.old_live_bytes / (1024.0 * 1024.0),
          (double)g_gc_heap.peak_live_bytes / (1024.0 * 1024.0),
          (double)g_gc_heap.total_promoted_bytes / (1024.0 * 1024.0),
          g_gc_heap.total_evac_objs, g_gc_heap.total_pinned_blocks,
          g_gc_heap.total_nursery_blocks, g_gc_heap.alloc_slow_calls,
          g_gc_heap.peak_remset, g_gc_heap.region_destroy_freed_blocks,
          g_gc_heap.region_evac_calls, g_gc_heap.region_merge_calls,
          g_gc_heap.region_collect_calls,
          (double)g_gc_heap.region_evac_ns / 1e6);
}
#endif

static inline void** sk_gc_pin_slot(size_t i) {
  return (i < SK_GC_PIN_INLINE_CAP)
             ? &g_gc_heap.pin_inline[i]
             : &g_gc_heap.pin_extra[i - SK_GC_PIN_INLINE_CAP];
}

static inline int sk_bit_test(const uint64_t* bits, size_t idx) {
  return (bits[idx >> 6] & ((uint64_t)1 << (idx & 63))) != 0;
}

static inline void sk_bit_set(uint64_t* bits, size_t idx) {
  bits[idx >> 6] |= ((uint64_t)1 << (idx & 63));
}

static void* sk_gc_sys_alloc(size_t bytes) {
#ifdef SKIP64
  void* p = malloc(bytes);
  if (p == NULL) {
    fprintf(stderr, "Error: out of memory in GC metadata\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  return p;
#else
  return sk_malloc(bytes);
#endif
}

static void* sk_gc_sys_calloc(size_t bytes) {
#ifdef SKIP64
  void* p = calloc(1, bytes);
  if (p == NULL) {
    fprintf(stderr, "Error: out of memory in GC metadata\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  return p;
#else
  void* p = sk_malloc(bytes);
  memset(p, 0, bytes);
  return p;
#endif
}

static void* sk_gc_sys_alloc_no_oom_gc(size_t bytes) {
#ifdef SKIP32
  sk_gc_oom_pause();
  void* p = sk_gc_sys_alloc(bytes);
  sk_gc_oom_resume();
  return p;
#else
  return sk_gc_sys_alloc(bytes);
#endif
}

static void sk_gc_sys_free(void* p, size_t bytes) {
#ifdef SKIP64
  (void)bytes;
  free(p);
#else
  sk_free_size(p, bytes);
#endif
}

void SKIP_gc_pin(void* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) return;
  if (g_gc_heap.pin_count < SK_GC_PIN_INLINE_CAP) {
    g_gc_heap.pin_inline[g_gc_heap.pin_count++] = obj;
    return;
  }
  size_t extra_idx = g_gc_heap.pin_count - SK_GC_PIN_INLINE_CAP;
  if (extra_idx >= g_gc_heap.pin_extra_cap) {
    size_t new_cap =
        g_gc_heap.pin_extra_cap > 0 ? g_gc_heap.pin_extra_cap * 2 : 64;
    if (new_cap > SIZE_MAX / sizeof(void*)) {
      SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
    }
    // `obj` is not yet stored in the pin table, so pause OOM-triggered GC
    // while growing the overflow table.
    void** next = (void**)sk_gc_sys_alloc_no_oom_gc(new_cap * sizeof(void*));
    if (g_gc_heap.pin_extra != NULL) {
      memcpy(next, g_gc_heap.pin_extra, extra_idx * sizeof(void*));
      sk_gc_sys_free(g_gc_heap.pin_extra,
                     g_gc_heap.pin_extra_cap * sizeof(void*));
    }
    g_gc_heap.pin_extra = next;
    g_gc_heap.pin_extra_cap = new_cap;
  }
  g_gc_heap.pin_extra[extra_idx] = obj;
  g_gc_heap.pin_count++;
}

void SKIP_gc_clear_pins(void) {
  if (__builtin_expect(g_gc_heap.pin_extra != NULL, 0)) {
    sk_gc_sys_free(g_gc_heap.pin_extra,
                   g_gc_heap.pin_extra_cap * sizeof(void*));
    g_gc_heap.pin_extra = NULL;
    g_gc_heap.pin_extra_cap = 0;
  }
  g_gc_heap.pin_count = 0;
}

static void sk_gc_mark_stack_init(sk_gc_mark_stack_t* st, size_t cap) {
  if (st->data != NULL && st->cap >= cap) {
    st->head = 0;
    return;
  }
  if (st->data != NULL) {
    sk_gc_sys_free(st->data, st->cap * sizeof(void*));
    st->data = NULL;
    st->cap = 0;
  }
  st->data = (void**)sk_gc_sys_alloc(cap * sizeof(void*));
  st->head = 0;
  st->cap = cap;
}

__attribute__((noinline)) static void sk_gc_mark_stack_grow(
    sk_gc_mark_stack_t* st) {
  size_t ncap = st->cap * 2;
  void** nd = (void**)sk_gc_sys_alloc(ncap * sizeof(void*));
  memcpy(nd, st->data, st->head * sizeof(void*));
  sk_gc_sys_free(st->data, st->cap * sizeof(void*));
  st->data = nd;
  st->cap = ncap;
}

static inline void sk_gc_mark_stack_push(sk_gc_mark_stack_t* st, void* obj) {
  if (__builtin_expect(st->head == st->cap, 0)) {
    sk_gc_mark_stack_grow(st);
  }
  st->data[st->head++] = obj;
}

static inline void* sk_gc_mark_stack_pop(sk_gc_mark_stack_t* st) {
  return st->data[--st->head];
}

#ifdef SKIP64
static void sk_gc_mark_stack_free(sk_gc_mark_stack_t* st) {
  if (st->data != NULL) {
    sk_gc_sys_free(st->data, st->cap * sizeof(void*));
    st->data = NULL;
    st->head = 0;
    st->cap = 0;
  }
}
#endif

#ifdef SKIP64
// Bounded process-wide warm pool of 64 KiB GC blocks so repeated GC cycles and
// `parallel_map` worker batches reuse already-faulted blocks without
// `madvise(MADV_DONTNEED)` / `posix_memalign` / `free` churn.
#define SK_GC_BLOCK_POOL_DEFAULT_MAX 4096U

static pthread_mutex_t g_gc_block_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static sk_gc_block_t* g_gc_block_pool_head = NULL;
static size_t g_gc_block_pool_count = 0;
static size_t g_gc_block_pool_limit = SK_GC_BLOCK_POOL_DEFAULT_MAX;
static pthread_once_t g_gc_sync_once = PTHREAD_ONCE_INIT;

static void sk_gc_pool_atfork_prepare(void);
static void sk_gc_pool_atfork_parent(void);
static void sk_gc_pool_atfork_child(void);
static void sk_gc_pool_shutdown(void);

static void sk_gc_atfork_prepare(void) {
  sk_gc_pool_atfork_prepare();
  pthread_mutex_lock(&g_gc_block_pool_mu);
}

static void sk_gc_atfork_parent(void) {
  pthread_mutex_unlock(&g_gc_block_pool_mu);
  sk_gc_pool_atfork_parent();
}

static void sk_gc_atfork_child(void) {
  (void)pthread_mutex_init(&g_gc_block_pool_mu, NULL);
  sk_gc_pool_atfork_child();
}

static void sk_gc_sync_init(void) {
  (void)pthread_atfork(sk_gc_atfork_prepare, sk_gc_atfork_parent,
                       sk_gc_atfork_child);
  (void)atexit(sk_gc_pool_shutdown);
}

static inline void sk_gc_block_pool_clear_header(sk_gc_block_t* blk) {
  memset(blk, 0, offsetof(sk_gc_block_t, old_line_bits));
  blk->reg_prev = NULL;
  blk->reg_next = NULL;
  blk->young_prev = NULL;
}

static void sk_gc_free_block_os_raw(sk_gc_block_t* blk) {
  (void)madvise(blk, SK_GC_BLOCK_SIZE, MADV_DONTNEED);
  free(blk);
}

static void sk_gc_block_pool_set_limit(size_t new_limit) {
  pthread_once(&g_gc_sync_once, sk_gc_sync_init);
  sk_gc_block_t* evict = NULL;
  pthread_mutex_lock(&g_gc_block_pool_mu);
  g_gc_block_pool_limit = new_limit;
  while (g_gc_block_pool_count > new_limit && g_gc_block_pool_head != NULL) {
    sk_gc_block_t* blk = g_gc_block_pool_head;
    g_gc_block_pool_head = blk->next;
    g_gc_block_pool_count--;
    blk->next = evict;
    evict = blk;
  }
  pthread_mutex_unlock(&g_gc_block_pool_mu);
  while (evict != NULL) {
    sk_gc_block_t* next = evict->next;
    sk_gc_free_block_os_raw(evict);
    evict = next;
  }
}

static void sk_gc_free_block_chain_os(sk_gc_block_t* head, int by_all_next) {
  if (head == NULL) return;
  pthread_once(&g_gc_sync_once, sk_gc_sync_init);
  sk_gc_block_t* list_head = NULL;
  sk_gc_block_t* list_tail = NULL;
  size_t count = 0;
  for (sk_gc_block_t* blk = head; blk != NULL;) {
    sk_gc_block_t* next = by_all_next ? blk->all_next : blk->next;
    sk_gc_block_pool_clear_header(blk);
    blk->next = list_head;
    if (list_tail == NULL) list_tail = blk;
    list_head = blk;
    count++;
    blk = next;
  }

  sk_gc_block_t* overflow = NULL;
  pthread_mutex_lock(&g_gc_block_pool_mu);
  size_t room = (g_gc_block_pool_count < g_gc_block_pool_limit)
                    ? (g_gc_block_pool_limit - g_gc_block_pool_count)
                    : 0;
  if (room >= count) {
    list_tail->next = g_gc_block_pool_head;
    g_gc_block_pool_head = list_head;
    g_gc_block_pool_count += count;
  } else {
    while (room > 0 && list_head != NULL) {
      sk_gc_block_t* blk = list_head;
      list_head = blk->next;
      blk->next = g_gc_block_pool_head;
      g_gc_block_pool_head = blk;
      g_gc_block_pool_count++;
      room--;
    }
    overflow = list_head;
  }
  pthread_mutex_unlock(&g_gc_block_pool_mu);

  while (overflow != NULL) {
    sk_gc_block_t* next = overflow->next;
    sk_gc_free_block_os_raw(overflow);
    overflow = next;
  }
}
#endif

static sk_gc_block_t* sk_gc_alloc_block_os(void) {
#ifdef SKIP64
  pthread_once(&g_gc_sync_once, sk_gc_sync_init);
  pthread_mutex_lock(&g_gc_block_pool_mu);
  sk_gc_block_t* blk = g_gc_block_pool_head;
  if (blk != NULL) {
    g_gc_block_pool_head = blk->next;
    g_gc_block_pool_count--;
    pthread_mutex_unlock(&g_gc_block_pool_mu);
    blk->next = NULL;
    return blk;
  }
  pthread_mutex_unlock(&g_gc_block_pool_mu);
  void* raw = NULL;
  if (posix_memalign(&raw, SK_GC_BLOCK_SIZE, SK_GC_BLOCK_SIZE) != 0 ||
      raw == NULL) {
    fprintf(stderr, "Error: out of memory allocating 64 KiB GC block\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  return (sk_gc_block_t*)raw;
#else
  return (sk_gc_block_t*)sk_malloc(SK_GC_BLOCK_SIZE);
#endif
}

static void sk_gc_free_block_os(sk_gc_block_t* blk) {
#ifdef SKIP64
  pthread_once(&g_gc_sync_once, sk_gc_sync_init);
  sk_gc_block_pool_clear_header(blk);
  pthread_mutex_lock(&g_gc_block_pool_mu);
  if (g_gc_block_pool_count < g_gc_block_pool_limit) {
    blk->next = g_gc_block_pool_head;
    g_gc_block_pool_head = blk;
    g_gc_block_pool_count++;
    pthread_mutex_unlock(&g_gc_block_pool_mu);
    return;
  }
  pthread_mutex_unlock(&g_gc_block_pool_mu);
  sk_gc_free_block_os_raw(blk);
#else
  sk_free_size(blk, SK_GC_BLOCK_SIZE);
#endif
}

static void sk_gc_init_heap_internal(int is_worker) {
  if (g_gc_heap.initialized) return;
  g_gc_heap.initialized = 1;
#ifdef SKIP64
  if (is_worker) {
    g_gc_heap.min_nursery_budget = 4 * 1024 * 1024;
    g_gc_heap.max_nursery_budget = 16 * 1024 * 1024;
    g_gc_heap.major_min_threshold = 12 * 1024 * 1024;
    g_gc_heap.major_max_gap = 256 * 1024 * 1024;
    g_gc_heap.major_ratio_num = 2;
    g_gc_heap.empty_block_limit = 64;
  } else {
    g_gc_heap.min_nursery_budget = 32 * 1024 * 1024;       // 32 MiB floor
    g_gc_heap.max_nursery_budget = 128 * 1024 * 1024;      // 128 MiB cap
    g_gc_heap.major_min_threshold = 24 * 1024 * 1024;      // 24 MiB major floor
    g_gc_heap.major_max_gap = (size_t)2048 * 1024 * 1024;  // 2 GiB cap
    g_gc_heap.major_ratio_num = 2;       // +1.0x live (2.0x total)
    g_gc_heap.empty_block_limit = 2048;  // cache up to 128 MiB
  }
#else
  (void)is_worker;
  g_gc_heap.min_nursery_budget = 2 * 1024 * 1024;   // 2 MiB floor
  g_gc_heap.max_nursery_budget = 8 * 1024 * 1024;   // 8 MiB cap
  g_gc_heap.major_min_threshold = 8 * 1024 * 1024;  // 8 MiB major floor
  g_gc_heap.major_max_gap = 64 * 1024 * 1024;       // 64 MiB cap
  g_gc_heap.major_ratio_num = 1;                    // +0.5x live (1.5x total)
  g_gc_heap.empty_block_limit = 32;                 // cache up to 2 MiB
#endif
  g_gc_heap.nursery_budget = g_gc_heap.min_nursery_budget;
  g_gc_heap.fixed_nursery = 0;
  g_gc_heap.gc_threads = 1;
  g_gc_heap.stress_mode = 0;
  g_gc_heap.verify_wb = 0;
#ifdef SKIP64
  {
    static __thread uintptr_t g_gc_cached_stack_high = 0;
    if (g_gc_cached_stack_high == 0) {
#ifdef __linux__
      pthread_attr_t attr;
      if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* saddr = NULL;
        size_t ssize = 0;
        if (pthread_attr_getstack(&attr, &saddr, &ssize) == 0 && saddr != NULL) {
          g_gc_cached_stack_high = (uintptr_t)saddr + ssize;
        }
        pthread_attr_destroy(&attr);
      }
#elif defined(__APPLE__)
      g_gc_cached_stack_high =
          (uintptr_t)pthread_get_stackaddr_np(pthread_self());
#endif
    }
    g_gc_heap.stack_high = g_gc_cached_stack_high;
  }
  if (!is_worker) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu > 1) {
      g_gc_heap.gc_threads = (uint32_t)(ncpu > 4 ? 4 : ncpu);
    }
    const char* profile = getenv("SK_GC_PROFILE");
    if (profile != NULL) {
      if (strcmp(profile, "memory") == 0) {
        g_gc_heap.min_nursery_budget = 2 * 1024 * 1024;
        g_gc_heap.max_nursery_budget = 16 * 1024 * 1024;
        g_gc_heap.nursery_budget = g_gc_heap.min_nursery_budget;
        g_gc_heap.major_min_threshold = 12 * 1024 * 1024;
        g_gc_heap.major_max_gap = 512 * 1024 * 1024;
        g_gc_heap.major_ratio_num = 1;  // +0.5x live (1.5x total)
        g_gc_heap.empty_block_limit = 256;
        sk_gc_block_pool_set_limit(256);
      } else if (strcmp(profile, "speed") == 0) {
        g_gc_heap.min_nursery_budget = 32 * 1024 * 1024;
        g_gc_heap.max_nursery_budget = 256 * 1024 * 1024;
        g_gc_heap.nursery_budget = g_gc_heap.min_nursery_budget;
        g_gc_heap.major_min_threshold = 64 * 1024 * 1024;
        g_gc_heap.major_max_gap = (size_t)4096 * 1024 * 1024;
        g_gc_heap.major_ratio_num = 4;  // +2.0x live (3.0x total)
        g_gc_heap.empty_block_limit = 4096;
        sk_gc_block_pool_set_limit(8192);
      }
    }
    const char* threads_env = getenv("SK_GC_THREADS");
    if (threads_env != NULL && threads_env[0] != '\0') {
      long t = atol(threads_env);
      if (t >= 1 && t <= 16) g_gc_heap.gc_threads = (uint32_t)t;
    }
  }
#ifdef MEMORY_CHECK
  // The diagnostic malloc registry is process-global and unsynchronized.
  g_gc_heap.gc_threads = 1;
#endif
  const char* stress = getenv("SK_GC_STRESS");
  if (stress != NULL && stress[0] != '\0' && stress[0] != '0') {
    g_gc_heap.stress_mode = 1;
    g_gc_heap.min_nursery_budget = 64 * 1024;
    g_gc_heap.max_nursery_budget = 64 * 1024;
    g_gc_heap.nursery_budget = 64 * 1024;
    g_gc_heap.fixed_nursery = 1;
    g_gc_heap.major_min_threshold = 256 * 1024;
    g_gc_heap.empty_block_limit = 4;
    g_gc_heap.gc_threads = 1;
  }
  const char* verify = getenv("SK_GC_VERIFY_WB");
  if (verify != NULL && verify[0] != '\0' && verify[0] != '0') {
    g_gc_heap.verify_wb = 1;
  }
  if (!is_worker) {
    const char* nursery_kb = getenv("SK_GC_NURSERY_KB");
    if (nursery_kb != NULL && nursery_kb[0] != '\0') {
      long kb = atol(nursery_kb);
      if (kb > 0) {
        g_gc_heap.min_nursery_budget = (size_t)kb * 1024;
        g_gc_heap.nursery_budget = (size_t)kb * 1024;
        g_gc_heap.fixed_nursery = 1;
      }
    }
    const char* thresh_kb = getenv("SK_GC_THRESHOLD_KB");
    if (thresh_kb != NULL && thresh_kb[0] != '\0') {
      long kb = atol(thresh_kb);
      if (kb > 0) {
        size_t bytes = (size_t)kb * 1024;
        g_gc_heap.major_min_threshold = bytes;
        if (bytes < g_gc_heap.nursery_budget) {
          g_gc_heap.min_nursery_budget = bytes;
          g_gc_heap.nursery_budget = bytes;
          g_gc_heap.fixed_nursery = 1;
        }
      }
    }
    const char* stats_env = getenv("SK_GC_STATS");
    if (stats_env != NULL && stats_env[0] != '\0' && stats_env[0] != '0') {
      g_gc_heap.stats_enabled = 1;
      atexit(sk_gc_print_stats_atexit);
    }
  }
  const char* min_blks_env = getenv("SK_GC_REGION_MIN_BLOCKS");
  if (min_blks_env != NULL && min_blks_env[0] != '\0') {
    long mb = atol(min_blks_env);
    if (mb >= 1) g_gc_heap.region_evac_min_blocks = (uint32_t)mb;
  }
#endif
  if (g_gc_heap.region_evac_min_blocks == 0) {
    g_gc_heap.region_evac_min_blocks = SK_GC_REGION_EVAC_MIN_BLOCKS;
  }
  g_gc_heap.major_threshold = g_gc_heap.major_min_threshold;
}

static void sk_gc_init_heap(void) {
  sk_gc_init_heap_internal(0);
}

uint32_t SKIP_gc_is_enabled(void) {
  return sk_gc_enabled ? 1u : 0u;
}

static void sk_gc_flush_cursors(void);
static void* sk_gc_region_push(void);
static int sk_gc_region_destroy(void* saved);
static int sk_gc_region_destroy_with_value(void* saved, void* toCopy,
                                           void** out);
static int sk_gc_region_collect_with_value(void* saved, void* root, void** out);
static int sk_gc_region_is_token(void* saved);

void SKIP_gc_enable(void) {
  sk_gc_init_heap();
  sk_gc_enabled = 1;
  sk_obstack_set_gc_hook(SKIP_gc_alloc_scan);
  sk_obstack_set_gc_mem_hooks(sk_gc_allocated_bytes, SKIP_gc_collect);
  sk_obstack_set_gc_region_hooks(
      sk_gc_region_push, sk_gc_region_destroy, sk_gc_region_destroy_with_value,
      sk_gc_region_collect_with_value, sk_gc_region_is_token);
  sk_copy_set_gc_wb_hook(SKIP_gc_write_barrier);
  sk_copy_set_gc_frame_hooks(SKIP_gc_get_frame, SKIP_gc_push_frame,
                             SKIP_gc_pop_frame);
  sk_runtime_set_gc_frame_hooks(SKIP_gc_push_frame, SKIP_gc_pop_frame);
  sk_copy_set_gc_pin_hooks(SKIP_gc_pin_all_push, SKIP_gc_pin_all_pop);
  sk_string_set_gc_pin_hooks(SKIP_gc_pin_all_push, SKIP_gc_pin_all_pop);
  sk_obstack_set_gc_pin_hooks(SKIP_gc_pin_all_push, SKIP_gc_pin_all_pop);
#ifdef SKIP32
  sk_memory_set_gc_oom_hook(sk_gc_oom_collect);
  sk_intern_set_gc_oom_pause_hooks(sk_gc_oom_pause, sk_gc_oom_resume);
#endif
  sk_intern_set_gc_owns_hook(sk_gc_owns_ptr);
}

void SKIP_gc_set_threshold(size_t bytes) {
  sk_gc_init_heap();
  if (bytes < 4096) bytes = 4096;
  g_gc_heap.major_min_threshold = bytes;
  g_gc_heap.major_threshold = bytes;
  if (bytes < g_gc_heap.nursery_budget) {
    g_gc_heap.min_nursery_budget = bytes;
    g_gc_heap.nursery_budget = bytes;
    g_gc_heap.fixed_nursery = 1;
  }
}

uint64_t SKIP_gc_collections(void) {
  return g_gc_heap.minor_collections + g_gc_heap.major_collections;
}

uint64_t SKIP_gc_minor_collections(void) {
  return g_gc_heap.minor_collections;
}

uint64_t SKIP_gc_total_alloc_bytes(void) {
  return g_gc_heap.total_alloc_bytes;
}

uint64_t SKIP_gc_major_collections(void) {
  return g_gc_heap.major_collections;
}

size_t SKIP_gc_live_bytes(void) {
  return g_gc_heap.old_live_bytes;
}

/*****************************************************************************/
/* Block, large-object, and remembered-set lookup tables. */
/*****************************************************************************/

static inline size_t sk_gc_ptr_hash(uintptr_t p) {
  p ^= p >> 16;
  p *= (uintptr_t)0x45d9f3bU;
  p ^= p >> 16;
  return (size_t)p;
}

static void sk_gc_block_set_rebuild(size_t new_cap) {
  uintptr_t* nt = (uintptr_t*)sk_gc_sys_alloc(new_cap * sizeof(uintptr_t));
  memset(nt, 0, new_cap * sizeof(uintptr_t));
  size_t mask = new_cap - 1;
  size_t count = 0;
  uintptr_t bmin = 0;
  uintptr_t bmax = 0;
  for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;
       blk = blk->all_next) {
    uintptr_t key = (uintptr_t)blk;
    size_t idx = sk_gc_ptr_hash(key >> 16) & mask;
    while (nt[idx] != 0) idx = (idx + 1) & mask;
    nt[idx] = key;
    count++;
    if (bmin == 0 || key < bmin) bmin = key;
    if (key + SK_GC_BLOCK_SIZE > bmax) bmax = key + SK_GC_BLOCK_SIZE;
  }
  if (g_gc_heap.block_set != NULL) {
    sk_gc_sys_free(g_gc_heap.block_set,
                   g_gc_heap.block_set_cap * sizeof(uintptr_t));
  }
  g_gc_heap.block_set = nt;
  g_gc_heap.block_set_cap = new_cap;
  g_gc_heap.block_set_len = count;
  g_gc_heap.block_min_addr = bmin;
  g_gc_heap.block_max_addr = bmax;
}

static void sk_gc_block_set_ensure_capacity(void) {
  if (g_gc_heap.block_set == NULL ||
      (g_gc_heap.block_set_len + 1) * 10 >= g_gc_heap.block_set_cap * 7) {
    size_t nc =
        g_gc_heap.block_set_cap == 0 ? 256 : g_gc_heap.block_set_cap * 2;
    sk_gc_block_set_rebuild(nc);
  }
}

static void sk_gc_block_set_insert(sk_gc_block_t* blk) {
  if (g_gc_heap.block_set == NULL ||
      (g_gc_heap.block_set_len + 1) * 10 >= g_gc_heap.block_set_cap * 7) {
    size_t nc =
        g_gc_heap.block_set_cap == 0 ? 256 : g_gc_heap.block_set_cap * 2;
#ifdef SKIP32
    sk_gc_oom_pause();
    sk_gc_block_set_rebuild(nc);
    sk_gc_oom_resume();
#else
    sk_gc_block_set_rebuild(nc);
#endif
    return;
  }
  size_t mask = g_gc_heap.block_set_cap - 1;
  uintptr_t key = (uintptr_t)blk;
  size_t idx = sk_gc_ptr_hash(key >> 16) & mask;
  while (g_gc_heap.block_set[idx] != 0) idx = (idx + 1) & mask;
  g_gc_heap.block_set[idx] = key;
  g_gc_heap.block_set_len++;
  if (g_gc_heap.block_min_addr == 0 || key < g_gc_heap.block_min_addr) {
    g_gc_heap.block_min_addr = key;
  }
  if (key + SK_GC_BLOCK_SIZE > g_gc_heap.block_max_addr) {
    g_gc_heap.block_max_addr = key + SK_GC_BLOCK_SIZE;
  }
}

static void sk_gc_block_set_remove(sk_gc_block_t* blk) {
  if (g_gc_heap.block_set == NULL) return;
  size_t mask = g_gc_heap.block_set_cap - 1;
  uintptr_t key = (uintptr_t)blk;
  size_t idx = sk_gc_ptr_hash(key >> 16) & mask;
  while (g_gc_heap.block_set[idx] != 0) {
    if (g_gc_heap.block_set[idx] == key) {
      // Backward-shift deletion preserves open-addressing probe chains in O(1).
      size_t hole = idx;
      size_t cur = (hole + 1) & mask;
      while (g_gc_heap.block_set[cur] != 0) {
        size_t natural = sk_gc_ptr_hash(g_gc_heap.block_set[cur] >> 16) & mask;
        if (((cur - natural) & mask) >= ((cur - hole) & mask)) {
          g_gc_heap.block_set[hole] = g_gc_heap.block_set[cur];
          hole = cur;
        }
        cur = (cur + 1) & mask;
      }
      g_gc_heap.block_set[hole] = 0;
      g_gc_heap.block_set_len--;
      if (g_gc_heap.block_set_len == 0) {
        g_gc_heap.block_min_addr = 0;
        g_gc_heap.block_max_addr = 0;
      }
      return;
    }
    idx = (idx + 1) & mask;
  }
}

static inline sk_gc_block_t* sk_gc_block_set_find(const uintptr_t* set,
                                                  size_t cap,
                                                  uintptr_t min_addr,
                                                  uintptr_t max_addr,
                                                  uintptr_t p) {
  if ((uintptr_t)(p - min_addr) >= (uintptr_t)(max_addr - min_addr)) {
    return NULL;
  }
  uintptr_t base = p & ~SK_GC_BLOCK_MASK;
  size_t mask = cap - 1;
  size_t idx = sk_gc_ptr_hash(base >> 16) & mask;
  while (set[idx] != 0) {
    if (set[idx] == base) {
      return (sk_gc_block_t*)base;
    }
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static inline sk_gc_block_t* sk_gc_find_block_in(const sk_gc_heap_t* h,
                                                 const void* ptr) {
  return sk_gc_block_set_find(h->block_set, h->block_set_cap, h->block_min_addr,
                              h->block_max_addr, (uintptr_t)ptr);
}

static inline sk_gc_block_t* sk_gc_find_block_cached(const sk_gc_heap_t* h,
                                                     const void* ptr,
                                                     sk_gc_block_t** last_blk) {
  uintptr_t base = (uintptr_t)ptr & ~SK_GC_BLOCK_MASK;
  sk_gc_block_t* cached = *last_blk;
  if (cached != NULL && base == (uintptr_t)cached) {
    return cached;
  }
  sk_gc_block_t* blk = sk_gc_find_block_in(h, ptr);
  if (blk != NULL) *last_blk = blk;
  return blk;
}

static inline sk_gc_block_t* sk_gc_find_block(const void* ptr) {
  return sk_gc_find_block_in(&g_gc_heap, ptr);
}

static void sk_gc_large_set_rebuild(size_t new_cap) {
  sk_gc_large_t** nt =
      (sk_gc_large_t**)sk_gc_sys_alloc(new_cap * sizeof(sk_gc_large_t*));
  memset(nt, 0, new_cap * sizeof(sk_gc_large_t*));
  size_t mask = new_cap - 1;
  size_t count = 0;
  uintptr_t lmin = 0;
  uintptr_t lmax = 0;
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
    uintptr_t mem = (uintptr_t)(lg + 1);
    size_t idx = sk_gc_ptr_hash(mem >> 4) & mask;
    while (nt[idx] != NULL) idx = (idx + 1) & mask;
    nt[idx] = lg;
    count++;
    if (lmin == 0 || mem < lmin) lmin = mem;
    if (mem + lg->payload_size > lmax) lmax = mem + lg->payload_size;
  }
  if (g_gc_heap.large_set != NULL) {
    sk_gc_sys_free(g_gc_heap.large_set,
                   g_gc_heap.large_set_cap * sizeof(sk_gc_large_t*));
  }
  g_gc_heap.large_set = nt;
  g_gc_heap.large_set_cap = new_cap;
  g_gc_heap.large_set_len = count;
  g_gc_heap.large_min_addr = lmin;
  g_gc_heap.large_max_addr = lmax;
}

static void sk_gc_large_set_ensure_capacity(void) {
  if (g_gc_heap.large_set == NULL ||
      (g_gc_heap.large_set_len + 1) * 10 >= g_gc_heap.large_set_cap * 7) {
    size_t nc = g_gc_heap.large_set_cap == 0 ? 64 : g_gc_heap.large_set_cap * 2;
    sk_gc_large_set_rebuild(nc);
  }
}

static void sk_gc_large_set_insert(sk_gc_large_t* lg) {
  if (g_gc_heap.large_set == NULL ||
      (g_gc_heap.large_set_len + 1) * 10 >= g_gc_heap.large_set_cap * 7) {
    size_t nc = g_gc_heap.large_set_cap == 0 ? 64 : g_gc_heap.large_set_cap * 2;
#ifdef SKIP32
    sk_gc_oom_pause();
    sk_gc_large_set_rebuild(nc);
    sk_gc_oom_resume();
#else
    sk_gc_large_set_rebuild(nc);
#endif
    return;
  }
  size_t mask = g_gc_heap.large_set_cap - 1;
  uintptr_t mem = (uintptr_t)(lg + 1);
  size_t idx = sk_gc_ptr_hash(mem >> 4) & mask;
  while (g_gc_heap.large_set[idx] != NULL) idx = (idx + 1) & mask;
  g_gc_heap.large_set[idx] = lg;
  g_gc_heap.large_set_len++;
  if (g_gc_heap.large_min_addr == 0 || mem < g_gc_heap.large_min_addr) {
    g_gc_heap.large_min_addr = mem;
  }
  if (mem + lg->payload_size > g_gc_heap.large_max_addr) {
    g_gc_heap.large_max_addr = mem + lg->payload_size;
  }
}

static void sk_gc_large_set_remove(sk_gc_large_t* lg) {
  if (g_gc_heap.large_set == NULL) return;
  size_t mask = g_gc_heap.large_set_cap - 1;
  uintptr_t key = (uintptr_t)(lg + 1);
  size_t idx = sk_gc_ptr_hash(key >> 4) & mask;
  while (g_gc_heap.large_set[idx] != NULL) {
    if (g_gc_heap.large_set[idx] == lg) {
      size_t hole = idx;
      size_t cur = (hole + 1) & mask;
      while (g_gc_heap.large_set[cur] != NULL) {
        uintptr_t ckey = (uintptr_t)(g_gc_heap.large_set[cur] + 1);
        size_t natural = sk_gc_ptr_hash(ckey >> 4) & mask;
        if (((cur - natural) & mask) >= ((cur - hole) & mask)) {
          g_gc_heap.large_set[hole] = g_gc_heap.large_set[cur];
          hole = cur;
        }
        cur = (cur + 1) & mask;
      }
      g_gc_heap.large_set[hole] = NULL;
      g_gc_heap.large_set_len--;
      if (g_gc_heap.large_set_len == 0) {
        g_gc_heap.large_min_addr = 0;
        g_gc_heap.large_max_addr = 0;
      }
      return;
    }
    idx = (idx + 1) & mask;
  }
}

static inline sk_gc_large_t* sk_gc_large_set_find(sk_gc_large_t* const* set,
                                                  size_t cap, uintptr_t key) {
  if (set == NULL) return NULL;
  size_t mask = cap - 1;
  size_t idx = sk_gc_ptr_hash(key >> 4) & mask;
  while (set[idx] != NULL) {
    sk_gc_large_t* lg = set[idx];
    if ((uintptr_t)(lg + 1) == key) return lg;
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static inline sk_gc_large_t* sk_gc_large_set_find_obj(sk_gc_large_t* const* set,
                                                      size_t cap, size_t len,
                                                      uintptr_t min_addr,
                                                      uintptr_t max_addr,
                                                      uintptr_t p) {
  if (len == 0 ||
      (uintptr_t)(p - min_addr) >= (uintptr_t)(max_addr - min_addr) ||
      p < sizeof(sk_array_t)) {
    return NULL;
  }
  sk_gc_large_t* lg =
      sk_gc_large_set_find(set, cap, p - offsetof(sk_class_inst_t, data));
  if (lg != NULL) return lg;
  lg = sk_gc_large_set_find(set, cap, p - offsetof(sk_array_t, data));
  if (lg != NULL) return lg;
  if (sk_string_header_size != offsetof(sk_class_inst_t, data) &&
      sk_string_header_size != offsetof(sk_array_t, data)) {
    lg = sk_gc_large_set_find(set, cap, p - sk_string_header_size);
    if (lg != NULL) return lg;
  }
  return NULL;
}

static inline sk_gc_large_t* sk_gc_find_large_obj_in(const sk_gc_heap_t* h,
                                                     const void* obj) {
  return sk_gc_large_set_find_obj(h->large_set, h->large_set_cap,
                                  h->large_set_len, h->large_min_addr,
                                  h->large_max_addr, (uintptr_t)obj);
}

static inline sk_gc_large_t* sk_gc_find_large_obj(const void* obj) {
  return sk_gc_find_large_obj_in(&g_gc_heap, obj);
}

#ifdef SKIP64
static int sk_gc_remset_contains(const void* owner) {
  if (g_gc_heap.remset_set == NULL || g_gc_heap.remset_list_len == 0) return 0;
  uintptr_t key = (uintptr_t)owner;
  size_t mask = g_gc_heap.remset_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(key >> 3) & mask;
  while (g_gc_heap.remset_set[idx] != 0) {
    if (g_gc_heap.remset_set[idx] == key) return 1;
    idx = (idx + 1) & mask;
  }
  return 0;
}
#endif

static void sk_gc_remset_rebuild(size_t new_cap) {
  uintptr_t* nt =
      (uintptr_t*)sk_gc_sys_alloc_no_oom_gc(new_cap * sizeof(uintptr_t));
  memset(nt, 0, new_cap * sizeof(uintptr_t));
  size_t mask = new_cap - 1;
  for (size_t i = 0; i < g_gc_heap.remset_list_len; i++) {
    uintptr_t key = (uintptr_t)g_gc_heap.remset_list[i];
    size_t idx = sk_gc_ptr_hash(key >> 3) & mask;
    while (nt[idx] != 0) idx = (idx + 1) & mask;
    nt[idx] = key;
  }
  if (g_gc_heap.remset_set != NULL) {
    sk_gc_sys_free(g_gc_heap.remset_set,
                   g_gc_heap.remset_set_cap * sizeof(uintptr_t));
  }
  g_gc_heap.remset_set = nt;
  g_gc_heap.remset_set_cap = new_cap;
}

static void sk_gc_remset_insert(void* owner) {
  int prev_overflow = g_gc_heap.remset_overflow;
  if (g_gc_heap.remset_set == NULL ||
      (g_gc_heap.remset_list_len + 1) * 10 >= g_gc_heap.remset_set_cap * 7) {
    size_t nc =
        g_gc_heap.remset_set_cap == 0 ? 256 : g_gc_heap.remset_set_cap * 2;
    // Mark overflow before allocating so a recoverable Wasm32 OOM forces the
    // next minor GC to escalate to major instead of dropping this OLD->YOUNG
    // edge.
    g_gc_heap.remset_overflow = 1;
    sk_gc_remset_rebuild(nc);
  }
  uintptr_t key = (uintptr_t)owner;
  size_t mask = g_gc_heap.remset_set_cap - 1;
  size_t idx = sk_gc_ptr_hash(key >> 3) & mask;
  while (g_gc_heap.remset_set[idx] != 0) {
    if (g_gc_heap.remset_set[idx] == key) {
      g_gc_heap.remset_overflow = prev_overflow;
      return;
    }
    idx = (idx + 1) & mask;
  }
  // Grow remset_list BEFORE mutating remset_set so a recoverable Wasm32 OOM
  // never leaves an entry in remset_set absent from remset_list.
  if (g_gc_heap.remset_list_len == g_gc_heap.remset_list_cap) {
    size_t ncap =
        g_gc_heap.remset_list_cap == 0 ? 128 : g_gc_heap.remset_list_cap * 2;
    g_gc_heap.remset_overflow = 1;
    void** nl = (void**)sk_gc_sys_alloc_no_oom_gc(ncap * sizeof(void*));
    if (g_gc_heap.remset_list != NULL) {
      memcpy(nl, g_gc_heap.remset_list,
             g_gc_heap.remset_list_len * sizeof(void*));
      sk_gc_sys_free(g_gc_heap.remset_list,
                     g_gc_heap.remset_list_cap * sizeof(void*));
    }
    g_gc_heap.remset_list = nl;
    g_gc_heap.remset_list_cap = ncap;
  }
  g_gc_heap.remset_set[idx] = key;
  g_gc_heap.remset_list[g_gc_heap.remset_list_len++] = owner;
  g_gc_heap.remset_overflow = prev_overflow;
  if (__builtin_expect(!prev_overflow, 1)) {
    g_gc_heap.wb_remset_owner[((key >> 3) ^ (key >> 11)) & 255u] = key;
  }
}

static void sk_gc_remset_clear(void) {
  if (g_gc_heap.remset_list_len == 0) return;
  for (size_t i = 0; i < g_gc_heap.remset_list_len; i++) {
    sk_gc_large_t* lg = sk_gc_find_large_obj(g_gc_heap.remset_list[i]);
    if (lg != NULL) lg->in_remset = 0;
  }
  if (g_gc_heap.remset_set != NULL) {
    memset(g_gc_heap.remset_set, 0,
           g_gc_heap.remset_set_cap * sizeof(uintptr_t));
  }
  memset(g_gc_heap.wb_remset_owner, 0, sizeof(g_gc_heap.wb_remset_owner));
  g_gc_heap.remset_list_len = 0;
}

/*****************************************************************************/
/* Space-aware generational write barrier. */
/*****************************************************************************/

static __thread const sk_gc_heap_t*
    g_gc_ancestor_heaps[SK_GC_MAX_ANCESTOR_HEAPS];
static __thread int g_gc_ancestor_depth = 0;

const void* sk_gc_get_current_heap(void) {
  return sk_gc_enabled ? (const void*)&g_gc_heap : NULL;
}

void sk_gc_set_parent_heap(const void* parent) {
  if (parent == NULL) {
    g_gc_ancestor_depth = 0;
  } else {
    g_gc_ancestor_heaps[0] = (const sk_gc_heap_t*)parent;
    g_gc_ancestor_depth = 1;
  }
}

void sk_gc_set_ancestor_heaps(const void* const* heaps, int count) {
  if (heaps == NULL || count <= 0) {
    g_gc_ancestor_depth = 0;
    return;
  }
  if (count > SK_GC_MAX_ANCESTOR_HEAPS) {
    SKIP_throw_cruntime(ERROR_CONTEXT_CHECK);
  }
  for (int i = 0; i < count; i++) {
    g_gc_ancestor_heaps[i] = (const sk_gc_heap_t*)heaps[i];
  }
  g_gc_ancestor_depth = count;
}

int sk_gc_get_ancestor_heaps(const void** out, int max_count) {
  int n = g_gc_ancestor_depth < max_count ? g_gc_ancestor_depth : max_count;
  for (int i = 0; i < n; i++) {
    out[i] = (const void*)g_gc_ancestor_heaps[i];
  }
  return n;
}

static int sk_gc_heap_owns_ptr(const sk_gc_heap_t* h, const void* ptr) {
  if (h == NULL || ptr == NULL || sk_is_tagged_int(ptr)) return 0;
  return sk_gc_find_block_in(h, ptr) != NULL ||
         sk_gc_find_large_obj_in(h, ptr) != NULL;
}

int sk_gc_owns_ptr(const void* ptr) {
  if (ptr == NULL || sk_is_tagged_int(ptr)) return 0;
  if (sk_gc_enabled && sk_gc_heap_owns_ptr(&g_gc_heap, ptr)) return 1;
  // Return 2 for ancestor-thread GC heap pointers: read-only shared across
  // concurrent `parallel_map` workers so `SKIP_intern_shared` must NOT mutate
  // their headers in place.
  for (int i = g_gc_ancestor_depth - 1; i >= 0; i--) {
    if (sk_gc_heap_owns_ptr(g_gc_ancestor_heaps[i], ptr)) {
      return 2;
    }
  }
  return 0;
}

#ifdef SKIP64
static int sk_gc_is_young_ptr(const void* ptr) {
  if (ptr == NULL || sk_is_tagged_int(ptr)) return 0;
  uintptr_t p = (uintptr_t)ptr;
  if (sk_gc_young_scan_blk != 0 &&
      (p & ~SK_GC_BLOCK_MASK) == sk_gc_young_scan_blk) {
    return (p - sk_gc_young_scan_blk) >= SK_GC_DATA_START;
  }
  sk_gc_block_t* blk = sk_gc_find_block(ptr);
  if (blk != NULL) {
    return blk->has_young && (p - (uintptr_t)blk) >= SK_GC_DATA_START;
  }
  sk_gc_large_t* lg = sk_gc_find_large_obj(ptr);
  if (lg != NULL) {
    return lg->gen == SK_GC_GEN_YOUNG;
  }
  return 0;
}
#endif

static void sk_gc_mark_region_escape(uint32_t owner_rid, uint32_t vrid) {
  uint32_t depth = g_gc_heap.region_depth;
  uint32_t o_depth = 0;
  uint32_t v_depth = 0;
  for (uint32_t d = 1; d <= depth; d++) {
    uint32_t rid = g_gc_heap.region_stack[d].id;
    if (rid == owner_rid) o_depth = d;
    if (rid == vrid) v_depth = d;
  }
  if (v_depth > o_depth) {
    for (uint32_t d = o_depth + 1; d <= v_depth; d++) {
      g_gc_heap.region_stack[d].escaped = 1;
    }
  }
}

__attribute__((noinline)) void SKIP_gc_write_barrier_slow(void* owner,
                                                          void* val) {
  if (__builtin_expect(!sk_gc_is_active() || owner == NULL || val == NULL ||
                           sk_is_tagged_int(owner) || sk_is_tagged_int(val),
                       0)) {
    return;
  }
  // Once remset_overflow is set, the next minor GC escalates directly to a
  // full major GC and discards the remembered set; short-circuit before
  // setting `olg->in_remset = 1` or retrying a failing remset allocation.
  if (__builtin_expect(g_gc_heap.remset_overflow, 0)) {
    for (uint32_t d = 1; d <= g_gc_heap.region_depth; d++) {
      g_gc_heap.region_stack[d].escaped = 1;
    }
    return;
  }
  uintptr_t oi = (uintptr_t)owner;
  // Fast filter #1: pure-young active SCAN block (already checked inline,
  // re-checked here for direct C callers).
  if ((oi & ~SK_GC_BLOCK_MASK) == sk_gc_young_scan_blk &&
      sk_gc_young_scan_blk != 0) {
    return;
  }
  // Fast filter #2: bounds-first reject & L1 remset cache short-circuit when
  // no unescaped region requires cross-region escape tracking.
  uint32_t depth = g_gc_heap.region_depth;
  int has_unescaped_region = 0;
  if (__builtin_expect(depth > 0, 0)) {
    for (uint32_t d = 1; d <= depth; d++) {
      if (!g_gc_heap.region_stack[d].escaped) {
        has_unescaped_region = 1;
        break;
      }
    }
  }
  uintptr_t vi = (uintptr_t)val;
  if (__builtin_expect(!has_unescaped_region, 1)) {
    if ((uintptr_t)(vi - g_gc_heap.young_min_addr) >= g_gc_heap.young_span &&
        (uintptr_t)(vi - g_gc_heap.ylg_min_addr) >= g_gc_heap.ylg_span) {
      return;
    }
    size_t rc = ((oi >> 3) ^ (oi >> 11)) & 255u;
    if (g_gc_heap.wb_remset_owner[rc] == oi) {
      return;
    }
  }
  // Fast filter #3: most recently allocated YOUNG large object (e.g.
  // Array::mfillBy filling a freshly allocated large array).
  uintptr_t lmem = g_gc_heap.last_young_large_mem;
  if (lmem != 0 && oi >= lmem && (oi - lmem) <= sizeof(sk_array_t)) {
    return;
  }

  uint32_t owner_rid = 0;
  int need_remset = 0;
  sk_gc_large_t* olg = NULL;
  sk_gc_block_t* oblk = sk_gc_find_block(owner);
  if (oblk != NULL) {
    owner_rid = oblk->region_id;
    if (!oblk->has_young) {
      if (oi - (uintptr_t)oblk < SK_GC_DATA_START) return;
      need_remset = 1;
    }
  } else {
    olg = sk_gc_find_large_obj(owner);
    if (olg == NULL) return;
    owner_rid = olg->region_id;
    need_remset = (olg->gen == SK_GC_GEN_OLD && !olg->in_remset);
  }

  int need_escape = __builtin_expect(
      has_unescaped_region && owner_rid != g_gc_heap.region_stack[depth].id, 0);
  if (!need_remset && !need_escape) return;

  // Resolve `val` once for both region-escape and OLD->YOUNG remset checks.
  uint32_t vrid = 0;
  int val_is_young = 0;
  if (sk_gc_young_scan_blk != 0 &&
      (vi & ~SK_GC_BLOCK_MASK) == sk_gc_young_scan_blk) {
    sk_gc_block_t* vblk = (sk_gc_block_t*)sk_gc_young_scan_blk;
    vrid = vblk->region_id;
    val_is_young = (vi - sk_gc_young_scan_blk) >= SK_GC_DATA_START;
  } else {
    sk_gc_block_t* vblk = sk_gc_find_block(val);
    if (vblk != NULL) {
      vrid = vblk->region_id;
      val_is_young =
          vblk->has_young && (vi - (uintptr_t)vblk) >= SK_GC_DATA_START;
    } else if (g_gc_heap.large_set_len > 0) {
      sk_gc_large_t* vlg = sk_gc_find_large_obj(val);
      if (vlg != NULL) {
        vrid = vlg->region_id;
        val_is_young = (vlg->gen == SK_GC_GEN_YOUNG);
      }
    }
  }

  if (need_escape && vrid != 0 && vrid != owner_rid) {
    sk_gc_mark_region_escape(owner_rid, vrid);
  }
  if (need_remset && val_is_young) {
    sk_gc_remset_insert(owner);
    if (olg != NULL) olg->in_remset = 1;
  }
}

void SKIP_gc_write_barrier(void* owner, void* val) {
  if (__builtin_expect(val == NULL || sk_is_tagged_int(val), 0)) {
    return;
  }
  if (((uintptr_t)owner & ~SK_GC_BLOCK_MASK) == sk_gc_young_scan_blk &&
      sk_gc_young_scan_blk != 0) {
    return;
  }
  SKIP_gc_write_barrier_slow(owner, val);
}

/*****************************************************************************/
/* Recyclable block lists & free-line hole scanning. */
/*****************************************************************************/

static void sk_gc_reg_recyclable_push(sk_gc_region_t* reg, uint8_t kind,
                                      sk_gc_block_t* blk) {
  if (blk->in_recyclable) return;
  sk_gc_block_t* head = reg->recyclable[kind];
  blk->prev = NULL;
  blk->next = head;
  if (head != NULL) head->prev = blk;
  reg->recyclable[kind] = blk;
  blk->in_recyclable = 1;
}

static sk_gc_block_t* sk_gc_reg_recyclable_pop(sk_gc_region_t* reg,
                                               uint8_t kind) {
  sk_gc_block_t* blk = reg->recyclable[kind];
  if (blk == NULL) return NULL;
  reg->recyclable[kind] = blk->next;
  if (blk->next != NULL) blk->next->prev = NULL;
  blk->prev = NULL;
  blk->next = NULL;
  blk->in_recyclable = 0;
  return blk;
}

static void sk_gc_reg_recyclable_unlink(sk_gc_region_t* reg,
                                        sk_gc_block_t* blk) {
  if (!blk->in_recyclable) return;
  if (blk->prev != NULL) {
    blk->prev->next = blk->next;
  } else {
    reg->recyclable[blk->kind] = blk->next;
  }
  if (blk->next != NULL) blk->next->prev = blk->prev;
  blk->prev = NULL;
  blk->next = NULL;
  blk->in_recyclable = 0;
}

static size_t sk_gc_count_lines(const uint64_t bits[SK_GC_LINE_WORDS]) {
  size_t sum = 0;
  for (size_t i = 0; i < SK_GC_LINE_WORDS; i++) {
    sum += (size_t)__builtin_popcountll(bits[i]);
  }
  return sum;
}

// Find the next contiguous run of `old_line_bits == 0` lines starting at or
// after `blk->next_scan_line` that fits at least `min_bytes`.
static int sk_gc_find_next_hole(sk_gc_block_t* blk, size_t min_bytes,
                                char** out_ptr, char** out_end) {
  size_t need_lines = (min_bytes + SK_GC_LINE_SIZE - 1) >> SK_GC_LINE_SHIFT;
  // Require >= 1 KiB contiguous holes during OLD evacuation so tenured objects
  // stay densely packed.
  if (need_lines < 8) need_lines = 8;
  size_t line = blk->next_scan_line;
  if (line < SK_GC_FIRST_DATA_LINE) line = SK_GC_FIRST_DATA_LINE;
  while (line < SK_GC_LINES_PER_BLOCK) {
    size_t w = line >> 6;
    unsigned b = (unsigned)(line & 63);
    uint64_t free_w = (~blk->old_line_bits[w]) >> b;
    if (free_w == 0) {
      line = (w + 1) << 6;
      while (line < SK_GC_LINES_PER_BLOCK &&
             blk->old_line_bits[line >> 6] == ~0ULL) {
        line += 64;
      }
      continue;
    }
    line += (size_t)__builtin_ctzll(free_w);
    if (line >= SK_GC_LINES_PER_BLOCK) break;
    size_t start = line;
    w = line >> 6;
    b = (unsigned)(line & 63);
    uint64_t occ_w = blk->old_line_bits[w] >> b;
    if (occ_w != 0) {
      line += (size_t)__builtin_ctzll(occ_w);
    } else {
      line = (w + 1) << 6;
      while (line < SK_GC_LINES_PER_BLOCK &&
             blk->old_line_bits[line >> 6] == 0) {
        line += 64;
      }
      if (line < SK_GC_LINES_PER_BLOCK) {
        line += (size_t)__builtin_ctzll(blk->old_line_bits[line >> 6]);
      }
    }
    if (line > SK_GC_LINES_PER_BLOCK) line = SK_GC_LINES_PER_BLOCK;
    if (line - start >= need_lines) {
      blk->next_scan_line = (uint32_t)line;
      *out_ptr = (char*)blk + (start << SK_GC_LINE_SHIFT);
      *out_end = (char*)blk + (line << SK_GC_LINE_SHIFT);
      return 1;
    }
  }
  blk->next_scan_line = SK_GC_LINES_PER_BLOCK;
  return 0;
}

/*****************************************************************************/
/* Object traversal & marking helpers. */
/*****************************************************************************/

static inline char* sk_gc_obj_mem_and_size(char* obj, int* out_is_string,
                                           SKIP_gc_type_t** out_ty,
                                           size_t* out_total_bytes) {
  if (SKIP_is_string(obj)) {
    *out_is_string = 1;
    *out_ty = NULL;
    size_t sz = get_sk_string(obj)->size;
    size_t total = sk_string_header_size + sz + 1;
    if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
    *out_total_bytes = total;
    return obj - sk_string_header_size;
  }
  *out_is_string = 0;
  SKIP_gc_type_t* ty = get_gc_type(obj);
  *out_ty = ty;
  size_t left;
  size_t total;
  if (__builtin_expect(!ty_is_array(ty), 1)) {
    left = offsetof(sk_class_inst_t, data);
    total = left + (size_t)ty->m_userByteSize;
  } else {
    left = offsetof(sk_array_t, data);
    total = left + (size_t)ty->m_userByteSize * skip_array_len(obj);
  }
  if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
  *out_total_bytes = total;
  return obj - left;
}

// Iterate every non-null/null reference slot in `owner` described by `ty`'s
// `m_refMask` bitmap, binding `void** slot_var` (plus `_sk_e` / `_sk_w` for
// diagnostics) inline with zero call overhead. Specializes pointer arrays
// (`m_userByteSize == sizeof(void*)`) and single-word ref masks (nearly all
// Skip objects) to hoist mask loads out of the element loop.
#define SK_GC_FOR_EACH_REF_SLOT(owner_expr, ty_expr, slot_var, body)           \
  do {                                                                         \
    char* _sk_owner = (owner_expr);                                            \
    SKIP_gc_type_t* _sk_ty = (ty_expr);                                        \
    const SkipInt* _sk_ref_mask = _sk_ty->m_refMask;                           \
    size_t _sk_len = skip_object_len(_sk_ty, _sk_owner);                       \
    size_t _sk_elem_sz = (size_t)_sk_ty->m_userByteSize;                       \
    size_t _sk_words = _sk_elem_sz / sizeof(void*);                            \
    const size_t _sk_mask_bits = sizeof(*_sk_ref_mask) * 8;                    \
    if (_sk_elem_sz == sizeof(void*)) {                                        \
      if ((_sk_ref_mask[0] & 1) != 0) {                                        \
        void** _sk_slots = (void**)_sk_owner;                                  \
        const size_t _sk_w = 0;                                                \
        (void)_sk_w;                                                           \
        for (size_t _sk_e = 0; _sk_e < _sk_len; _sk_e++) {                     \
          void** slot_var = _sk_slots + _sk_e;                                 \
          body                                                                 \
        }                                                                      \
      }                                                                        \
    } else if (__builtin_expect(_sk_words <= _sk_mask_bits, 1)) {              \
      uint64_t _sk_m0 = (uint64_t)_sk_ref_mask[0];                             \
      if (_sk_words < 64) {                                                    \
        _sk_m0 &= ((uint64_t)1 << _sk_words) - 1;                              \
      }                                                                        \
      if (_sk_m0 != 0) {                                                       \
        for (size_t _sk_e = 0; _sk_e < _sk_len; _sk_e++) {                     \
          char* _sk_elem = _sk_owner + _sk_e * _sk_elem_sz;                    \
          uint64_t _sk_m = _sk_m0;                                             \
          do {                                                                 \
            size_t _sk_w = (size_t)__builtin_ctzll(_sk_m);                     \
            _sk_m &= _sk_m - 1;                                                \
            void** slot_var = (void**)(_sk_elem + _sk_w * sizeof(void*));      \
            body                                                               \
          } while (_sk_m != 0);                                                \
        }                                                                      \
      }                                                                        \
    } else {                                                                   \
      size_t _sk_mask_words = (_sk_words + _sk_mask_bits - 1) / _sk_mask_bits; \
      for (size_t _sk_e = 0; _sk_e < _sk_len; _sk_e++) {                       \
        char* _sk_elem = _sk_owner + _sk_e * _sk_elem_sz;                      \
        for (size_t _sk_mi = 0; _sk_mi < _sk_mask_words; _sk_mi++) {           \
          uint64_t _sk_m = (uint64_t)_sk_ref_mask[_sk_mi];                     \
          size_t _sk_base_w = _sk_mi * _sk_mask_bits;                          \
          while (_sk_m != 0) {                                                 \
            unsigned _sk_bit = (unsigned)__builtin_ctzll(_sk_m);               \
            _sk_m &= _sk_m - 1;                                                \
            size_t _sk_w = _sk_base_w + _sk_bit;                               \
            if (_sk_w >= _sk_words) break;                                     \
            void** slot_var = (void**)(_sk_elem + _sk_w * sizeof(void*));      \
            body                                                               \
          }                                                                    \
        }                                                                      \
      }                                                                        \
    }                                                                          \
  } while (0)

#ifdef SKIP64
static __attribute__((always_inline)) inline int sk_gc_slots8_skip(
    void* const* p) {
#if defined(__SSE2__)
  __m128i v0 = _mm_loadu_si128((const __m128i*)(p + 0));
  __m128i v1 = _mm_loadu_si128((const __m128i*)(p + 2));
  __m128i v2 = _mm_loadu_si128((const __m128i*)(p + 4));
  __m128i v3 = _mm_loadu_si128((const __m128i*)(p + 6));
  __m128i all_or = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
  if (_mm_movemask_epi8(_mm_cmpeq_epi8(all_or, _mm_setzero_si128())) ==
      0xFFFF) {
    return 1;
  }
  __m128i all_and =
      _mm_and_si128(_mm_and_si128(v0, v1), _mm_and_si128(v2, v3));
  __m128i a_lo = _mm_and_si128(all_and, _mm_srli_si128(all_and, 8));
  return (_mm_cvtsi128_si32(a_lo) & 1) != 0;
#else
  uintptr_t or_acc = 0;
  uintptr_t and_acc = ~(uintptr_t)0;
  for (size_t k = 0; k < 8; k++) {
    uintptr_t u = (uintptr_t)p[k];
    or_acc |= u;
    and_acc &= u;
  }
  return (or_acc == 0) || ((and_acc & 1u) != 0);
#endif
}

#if defined(__SSE2__)
static __attribute__((always_inline)) inline int sk_gc_slots8_skip_masked(
    void* const* p, __m128i m_v, __m128i hi_v) {
  __m128i v0 = _mm_loadu_si128((const __m128i*)(p + 0));
  __m128i v1 = _mm_loadu_si128((const __m128i*)(p + 2));
  __m128i v2 = _mm_loadu_si128((const __m128i*)(p + 4));
  __m128i v3 = _mm_loadu_si128((const __m128i*)(p + 6));
  __m128i eq0 = _mm_cmpeq_epi32(_mm_and_si128(v0, m_v), hi_v);
  __m128i eq1 = _mm_cmpeq_epi32(_mm_and_si128(v1, m_v), hi_v);
  __m128i eq2 = _mm_cmpeq_epi32(_mm_and_si128(v2, m_v), hi_v);
  __m128i eq3 = _mm_cmpeq_epi32(_mm_and_si128(v3, m_v), hi_v);
  __m128i eq_any =
      _mm_or_si128(_mm_or_si128(eq0, eq1), _mm_or_si128(eq2, eq3));
  return _mm_movemask_pd(_mm_castsi128_pd(eq_any)) == 0;
}
#endif

static __attribute__((always_inline)) inline int sk_gc_slots8_skip_hi32(
    void* const* p, uint32_t hi32, int has_hi32) {
#if defined(__SSE2__)
  if (__builtin_expect(has_hi32 != 0, 1)) {
    uint32_t mask = (has_hi32 == 1) ? 0xFFFFFFFFu : 0xFFFFFF00u;
    return sk_gc_slots8_skip_masked(p, _mm_set1_epi32((int)mask),
                                    _mm_set1_epi32((int)(hi32 & mask)));
  }
  return sk_gc_slots8_skip(p);
#else
  (void)hi32;
  (void)has_hi32;
  return sk_gc_slots8_skip(p);
#endif
}
#endif

static void sk_gc_push_obj_children_ex(const sk_gc_heap_t* h,
                                       sk_gc_mark_stack_t* st, char* obj,
                                       SKIP_gc_type_t* ty, uint32_t heap_hi32,
                                       int heap_has_hi32) {
  if (ty == NULL || (ty->m_refsHintMask & 1) == 0) return;
  uintptr_t bmin = h->block_min_addr;
  uintptr_t bspan = h->block_set_len > 0 ? (h->block_max_addr - bmin) : 0;
  uintptr_t lmin = h->large_min_addr;
  uintptr_t lspan = h->large_set_len > 0 ? (h->large_max_addr - lmin) : 0;
#ifdef SKIP64
  if ((size_t)ty->m_userByteSize == sizeof(void*)) {
    const SkipInt* ref_mask = ty->m_refMask;
    if ((ref_mask[0] & 1) == 0) return;
    void** slots = (void**)obj;
    size_t len = skip_object_len(ty, obj);
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
      if (i + 32 < len) {
        __builtin_prefetch(&slots[i + 32], 0, 1);
      }
      if (sk_gc_slots8_skip_hi32(&slots[i], heap_hi32, heap_has_hi32)) continue;
      for (size_t k = 0; k < 8; k++) {
        void* child = slots[i + k];
        uintptr_t p = (uintptr_t)child;
        if ((uintptr_t)(p - bmin) < bspan || (uintptr_t)(p - lmin) < lspan) {
          sk_gc_mark_stack_push(st, child);
        }
      }
    }
    for (; i < len; i++) {
      void* child = slots[i];
      uintptr_t p = (uintptr_t)child;
      if ((uintptr_t)(p - bmin) < bspan || (uintptr_t)(p - lmin) < lspan) {
        sk_gc_mark_stack_push(st, child);
      }
    }
    return;
  }
#else
  (void)heap_hi32;
  (void)heap_has_hi32;
#endif
  SK_GC_FOR_EACH_REF_SLOT(obj, ty, slot, {
    void* child = *slot;
    uintptr_t p = (uintptr_t)child;
    if ((uintptr_t)(p - bmin) < bspan || (uintptr_t)(p - lmin) < lspan) {
      sk_gc_mark_stack_push(st, child);
    }
  });
}

static inline void sk_gc_mark_line_span(uint64_t bits[SK_GC_LINE_WORDS],
                                        uintptr_t base, uintptr_t start,
                                        size_t total_bytes) {
  size_t l0 = (start - base) >> SK_GC_LINE_SHIFT;
  size_t l1 = (start + total_bytes - 1 - base) >> SK_GC_LINE_SHIFT;
  if (__builtin_expect(l0 == l1, 1)) {
    sk_bit_set(bits, l0);
    return;
  }
  size_t w0 = l0 >> 6;
  size_t w1 = l1 >> 6;
  uint64_t m0 = ~0ULL << (l0 & 63);
  uint64_t m1 = ~0ULL >> (63 - (l1 & 63));
  if (w0 == w1) {
    bits[w0] |= (m0 & m1);
  } else {
    bits[w0] |= m0;
    for (size_t w = w0 + 1; w < w1; w++) {
      bits[w] = ~0ULL;
    }
    bits[w1] |= m1;
  }
}

#ifdef SKIP64
static inline void sk_gc_mark_line_span_atomic(uint64_t bits[SK_GC_LINE_WORDS],
                                               uintptr_t base, uintptr_t start,
                                               size_t total_bytes) {
  size_t l0 = (start - base) >> SK_GC_LINE_SHIFT;
  size_t l1 = (start + total_bytes - 1 - base) >> SK_GC_LINE_SHIFT;
  size_t w0 = l0 >> 6;
  size_t w1 = l1 >> 6;
  uint64_t m0 = ~0ULL << (l0 & 63);
  uint64_t m1 = ~0ULL >> (63 - (l1 & 63));
  if (__builtin_expect(w0 == w1, 1)) {
    uint64_t m = m0 & m1;
    if ((__atomic_load_n(&bits[w0], __ATOMIC_RELAXED) & m) != m) {
      __atomic_fetch_or(&bits[w0], m, __ATOMIC_RELAXED);
    }
  } else {
    if ((__atomic_load_n(&bits[w0], __ATOMIC_RELAXED) & m0) != m0) {
      __atomic_fetch_or(&bits[w0], m0, __ATOMIC_RELAXED);
    }
    for (size_t w = w0 + 1; w < w1; w++) {
      if (__atomic_load_n(&bits[w], __ATOMIC_RELAXED) != ~0ULL) {
        __atomic_store_n(&bits[w], ~0ULL, __ATOMIC_RELAXED);
      }
    }
    if ((__atomic_load_n(&bits[w1], __ATOMIC_RELAXED) & m1) != m1) {
      __atomic_fetch_or(&bits[w1], m1, __ATOMIC_RELAXED);
    }
  }
}
#endif

static inline void sk_gc_reset_active_cursors(void) {
  sk_gc_scan_ptr = NULL;
  sk_gc_scan_end = NULL;
  sk_gc_noscan_ptr = NULL;
  sk_gc_noscan_end = NULL;
  sk_gc_young_scan_blk = 0;
  g_gc_heap.cur_blk[0] = NULL;
  g_gc_heap.cur_blk[1] = NULL;
  g_gc_heap.last_young_large_mem = 0;
}

static inline void sk_gc_clear_saved_cursors(sk_gc_region_t* reg) {
  reg->saved_cur_blk[0] = NULL;
  reg->saved_cur_blk[1] = NULL;
  reg->saved_scan_ptr = NULL;
  reg->saved_scan_end = NULL;
  reg->saved_noscan_ptr = NULL;
  reg->saved_noscan_end = NULL;
  reg->saved_young_scan_blk = 0;
}

static void sk_gc_flush_cursors(void) {
  sk_gc_reset_active_cursors();
  for (uint32_t d = 0; d <= g_gc_heap.region_depth; d++) {
    sk_gc_clear_saved_cursors(&g_gc_heap.region_stack[d]);
  }
}

static void (*sk_gc_trace_move_hook)(void* old_obj, void* new_obj) = NULL;
static void (*sk_gc_trace_free_range_hook)(const void* start,
                                           const void* end) = NULL;
static void (*sk_gc_trace_sweep_hook)(int (*is_live)(const void*)) = NULL;

void sk_gc_set_trace_hooks(
    void (*on_move)(void* old_obj, void* new_obj),
    void (*on_free_range)(const void* start, const void* end),
    void (*on_sweep_dead)(int (*is_live)(const void*))) {
  __atomic_store_n(&sk_gc_trace_move_hook, on_move, __ATOMIC_RELAXED);
  __atomic_store_n(&sk_gc_trace_free_range_hook, on_free_range,
                   __ATOMIC_RELAXED);
  __atomic_store_n(&sk_gc_trace_sweep_hook, on_sweep_dead, __ATOMIC_RELAXED);
}

static int sk_gc_ptr_is_live(const void* ptr) {
  if (ptr == NULL || !sk_gc_enabled) return 1;
  sk_gc_block_t* blk = sk_gc_find_block_in(&g_gc_heap, ptr);
  if (blk == NULL) {
    // Non-GC pointer (static/palloc/obstack) or large object (freed large
    // objects and freed blocks are already cleared via on_free_range).
    return 1;
  }
  size_t off = (uintptr_t)ptr - (uintptr_t)blk;
  if (off < SK_GC_DATA_START || off >= SK_GC_BLOCK_SIZE) return 0;
  size_t line = off >> SK_GC_LINE_SHIFT;
  uint64_t bit = UINT64_C(1) << (line & 63);
  return ((blk->old_line_bits[line >> 6] | blk->young_line_bits[line >> 6]) &
          bit) != 0;
}

static void sk_gc_recycle_or_free_block(sk_gc_block_t* blk) {
  void (*free_hook)(const void*, const void*) =
      __atomic_load_n(&sk_gc_trace_free_range_hook, __ATOMIC_RELAXED);
  if (__builtin_expect(free_hook != NULL, 0)) {
    free_hook((const char*)blk + SK_GC_DATA_START,
              (const char*)blk + SK_GC_BLOCK_SIZE);
  }
  if (g_gc_heap.stress_mode) {
    memset((char*)blk + SK_GC_DATA_START, 0xDE,
           SK_GC_BLOCK_SIZE - SK_GC_DATA_START);
  }
  if (g_gc_heap.empty_block_count < g_gc_heap.empty_block_limit) {
    blk->next = g_gc_heap.empty_blocks;
    blk->prev = NULL;
    blk->all_next = NULL;
    g_gc_heap.empty_blocks = blk;
    g_gc_heap.empty_block_count++;
  } else {
    sk_gc_free_block_os(blk);
  }
  g_gc_heap.freed_blocks++;
}

static void sk_gc_maybe_shrink_block_set(void) {
  if (g_gc_heap.block_set_cap > 256 &&
      g_gc_heap.block_set_len * 8 < g_gc_heap.block_set_cap) {
    size_t target = 256;
    while (target * 7 < (g_gc_heap.block_set_len + 1) * 10) target *= 2;
    sk_gc_block_set_rebuild(target);
  }
}

static void sk_gc_trim_empty_blocks(void) {
#ifdef SKIP64
  size_t keep_empty = g_gc_heap.nursery_budget / SK_GC_BLOCK_SIZE;
  if (keep_empty < 64) keep_empty = 64;
  if (keep_empty > 1024) keep_empty = 1024;
  if (g_gc_heap.stress_mode) keep_empty = 4;
  sk_gc_block_t* trimmed = NULL;
  while (g_gc_heap.empty_block_count > keep_empty &&
         g_gc_heap.empty_blocks != NULL) {
    sk_gc_block_t* eb = g_gc_heap.empty_blocks;
    g_gc_heap.empty_blocks = eb->next;
    g_gc_heap.empty_block_count--;
    eb->next = trimmed;
    trimmed = eb;
  }
  sk_gc_free_block_chain_os(trimmed, 0);
#else
  size_t keep_empty = 4;
  while (g_gc_heap.empty_block_count > keep_empty &&
         g_gc_heap.empty_blocks != NULL) {
    sk_gc_block_t* eb = g_gc_heap.empty_blocks;
    g_gc_heap.empty_blocks = eb->next;
    g_gc_heap.empty_block_count--;
    sk_gc_free_block_os(eb);
  }
#endif
}

static size_t sk_gc_compute_major_threshold(size_t live_bytes) {
  size_t half_live = live_bytes / 2;
  size_t next_thresh = (g_gc_heap.major_ratio_num > 0 &&
                        half_live > SIZE_MAX / g_gc_heap.major_ratio_num)
                           ? SIZE_MAX
                           : half_live * g_gc_heap.major_ratio_num;
  if (g_gc_heap.major_max_gap > 0 && next_thresh > g_gc_heap.major_max_gap) {
    next_thresh = g_gc_heap.major_max_gap;
  }
  if (next_thresh < g_gc_heap.major_min_threshold) {
    next_thresh = g_gc_heap.major_min_threshold;
  }
  return next_thresh;
}

/*****************************************************************************/
/* Debug write-barrier verifier (`SK_GC_VERIFY_WB=1`, native 64-bit). */
/*****************************************************************************/

#ifdef SKIP64
static void sk_gc_verify_obj_edges(char* owner, int in_remset) {
  if (SKIP_is_string(owner)) return;
  SKIP_gc_type_t* ty = get_gc_type(owner);
  if (ty == NULL || (ty->m_refsHintMask & 1) == 0) return;
  SK_GC_FOR_EACH_REF_SLOT(owner, ty, slot, {
    void* child = *slot;
    if (child != NULL && !sk_is_tagged_int(child) &&
        sk_gc_is_young_ptr(child) && !in_remset) {
      fprintf(stderr,
              "FATAL [SK_GC_VERIFY_WB]: missed write barrier! "
              "OLD owner=%p (kind=%u userSize=%zu elem=%zu word=%zu) "
              "-> YOUNG child=%p\n",
              (void*)owner, (unsigned)ty->m_kind, (size_t)ty->m_userByteSize,
              _sk_e, _sk_w, child);
      abort();
    }
  });
}

static void sk_gc_verify_write_barriers(void) {
  for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;
       blk = blk->all_next) {
    if (blk->kind != SK_GC_KIND_SCAN) continue;
    for (size_t l = SK_GC_FIRST_DATA_LINE; l < SK_GC_LINES_PER_BLOCK; l++) {
      if (!sk_bit_test(blk->old_line_bits, l)) continue;
      // Line l (128 B) corresponds to 16 granules: word w = l >> 2, shift = (l
      // & 3) * 16.
      uint64_t word = blk->mark_bits[l >> 2];
      uint32_t slice = (uint32_t)((word >> ((l & 3) * 16)) & 0xFFFFU);
      while (slice != 0) {
        unsigned bit = (unsigned)__builtin_ctz(slice);
        slice &= slice - 1;
        size_t g = (l << 4) + bit;
        char* obj = (char*)blk + (g << 3);
        sk_gc_verify_obj_edges(obj, sk_gc_remset_contains(obj));
      }
    }
  }
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
    if (lg->gen != SK_GC_GEN_OLD || lg->kind != SK_GC_KIND_SCAN) continue;
    if (lg->obj_ptr == NULL) continue;
    sk_gc_verify_obj_edges((char*)lg->obj_ptr,
                           lg->in_remset || sk_gc_remset_contains(lg->obj_ptr));
  }
}
#endif

/*****************************************************************************/
/* Generational Minor GC & Full Major GC. */
/*****************************************************************************/

#ifdef SKIP64
// Cap `young_bitmap` at 32 GiB VA span (524,288 blocks * 2 bits = 128 KiB).
// Wider sparse spans fall back automatically to `young_set`.
#define SK_GC_YOUNG_BMAP_MAX_SPAN ((size_t)32ULL * 1024 * 1024 * 1024)

__attribute__((noinline)) static void sk_gc_young_vec_grow(void) {
  size_t ncap =
      g_gc_heap.young_vec_cap > 0 ? g_gc_heap.young_vec_cap * 2 : 256;
  sk_gc_block_t** nv =
      (sk_gc_block_t**)sk_gc_sys_alloc(ncap * sizeof(sk_gc_block_t*));
  if (g_gc_heap.young_vec != NULL) {
    memcpy(nv, g_gc_heap.young_vec,
           g_gc_heap.young_vec_len * sizeof(sk_gc_block_t*));
    sk_gc_sys_free(g_gc_heap.young_vec,
                   g_gc_heap.young_vec_cap * sizeof(sk_gc_block_t*));
  }
  g_gc_heap.young_vec = nv;
  g_gc_heap.young_vec_cap = ncap;
}

static uint64_t* sk_gc_young_bitmap_alloc(uintptr_t young_min,
                                          uintptr_t young_max,
                                          uint64_t stack_ymap[8]) {
  if (young_max <= young_min) return NULL;
  size_t span = (size_t)(young_max - young_min);
  if (span > SK_GC_YOUNG_BMAP_MAX_SPAN) return NULL;
  size_t n_blocks = span >> 16;
  size_t n_words = (n_blocks + 31) >> 5;
  if (n_words == 0) return NULL;
  // 1-CL stack fast path: <= 256 blocks (16 MiB span) fits in 64 bytes.
  if (n_words <= 8) {
    memset(stack_ymap, 0, n_words * sizeof(uint64_t));
    return stack_ymap;
  }
  if (n_words > g_gc_heap.young_bitmap_cap) {
    size_t cap =
        g_gc_heap.young_bitmap_cap > 0 ? g_gc_heap.young_bitmap_cap : 64;
    while (cap < n_words) cap <<= 1;
    uint64_t* nb = (uint64_t*)sk_gc_sys_alloc(cap * sizeof(uint64_t));
    if (g_gc_heap.young_bitmap != NULL) {
      sk_gc_sys_free(g_gc_heap.young_bitmap,
                     g_gc_heap.young_bitmap_cap * sizeof(uint64_t));
    }
    g_gc_heap.young_bitmap = nb;
    g_gc_heap.young_bitmap_cap = cap;
  }
  memset(g_gc_heap.young_bitmap, 0, n_words * sizeof(uint64_t));
  return g_gc_heap.young_bitmap;
}
#endif

static inline void sk_gc_mark_block_young(sk_gc_block_t* blk) {
  if (!blk->has_young) {
    blk->has_young = 1;
    uintptr_t base = (uintptr_t)blk;
    if (g_gc_heap.young_min_addr == 0 || base < g_gc_heap.young_min_addr) {
      g_gc_heap.young_min_addr = base;
    }
    if (base + SK_GC_BLOCK_SIZE > g_gc_heap.young_max_addr) {
      g_gc_heap.young_max_addr = base + SK_GC_BLOCK_SIZE;
    }
    g_gc_heap.young_span = g_gc_heap.young_max_addr - g_gc_heap.young_min_addr;
#ifdef SKIP64
    if (__builtin_expect(g_gc_heap.young_vec_len >= g_gc_heap.young_vec_cap,
                         0)) {
      sk_gc_young_vec_grow();
    }
    blk->young_idx = (uint32_t)g_gc_heap.young_vec_len;
    g_gc_heap.young_vec[g_gc_heap.young_vec_len++] = blk;
#else
    blk->young_prev = NULL;
    blk->young_next = g_gc_heap.young_blocks;
    if (g_gc_heap.young_blocks != NULL) {
      g_gc_heap.young_blocks->young_prev = blk;
    }
    g_gc_heap.young_blocks = blk;
#endif
  }
}

static inline void sk_gc_unlink_young_block(sk_gc_block_t* blk) {
  if (!blk->has_young) return;
#ifdef SKIP64
  size_t idx = blk->young_idx;
  size_t last = g_gc_heap.young_vec_len - 1;
  if (idx != last) {
    sk_gc_block_t* tail = g_gc_heap.young_vec[last];
    g_gc_heap.young_vec[idx] = tail;
    tail->young_idx = (uint32_t)idx;
  }
  g_gc_heap.young_vec_len = last;
  blk->has_young = 0;
#else
  if (blk->young_prev != NULL) {
    blk->young_prev->young_next = blk->young_next;
  } else {
    g_gc_heap.young_blocks = blk->young_next;
  }
  if (blk->young_next != NULL) {
    blk->young_next->young_prev = blk->young_prev;
  }
  blk->young_prev = NULL;
  blk->young_next = NULL;
  blk->has_young = 0;
#endif
}

static inline sk_gc_region_t* sk_gc_find_region(uint32_t rid) {
  uint32_t d = g_gc_heap.region_depth;
  if (__builtin_expect(d == 0 || rid == 0, 1)) {
    return &g_gc_heap.region_stack[0];
  }
  if (__builtin_expect(g_gc_heap.region_stack[d].id == rid, 1)) {
    return &g_gc_heap.region_stack[d];
  }
  for (uint32_t i = d; i > 0; i--) {
    if (g_gc_heap.region_stack[i - 1].id == rid) {
      return &g_gc_heap.region_stack[i - 1];
    }
  }
  return &g_gc_heap.region_stack[0];
}

static inline void sk_gc_reg_note_range(sk_gc_region_t* reg, uintptr_t start,
                                        uintptr_t end) {
  if (reg->min_addr == 0 || start < reg->min_addr) reg->min_addr = start;
  if (end > reg->max_addr) reg->max_addr = end;
}

static inline void sk_gc_reg_link_block(sk_gc_region_t* reg,
                                        sk_gc_block_t* blk) {
  blk->region_id = reg->id;
  blk->reg_prev = NULL;
  blk->reg_next = reg->blocks;
  if (reg->blocks != NULL) reg->blocks->reg_prev = blk;
  reg->blocks = blk;
  reg->block_count++;
  sk_gc_reg_note_range(reg, (uintptr_t)blk + SK_GC_DATA_START,
                       (uintptr_t)blk + SK_GC_BLOCK_SIZE);
}

static inline void sk_gc_reg_unlink_block(sk_gc_block_t* blk) {
  sk_gc_region_t* reg = sk_gc_find_region(blk->region_id);
  if (blk->reg_prev != NULL) {
    blk->reg_prev->reg_next = blk->reg_next;
  } else if (reg->blocks == blk) {
    reg->blocks = blk->reg_next;
  }
  if (blk->reg_next != NULL) {
    blk->reg_next->reg_prev = blk->reg_prev;
  }
  blk->reg_prev = NULL;
  blk->reg_next = NULL;
  if (reg->block_count > 0) reg->block_count--;
}

static inline void sk_gc_unlink_all_block(sk_gc_block_t* blk) {
  if (blk->all_prev != NULL) {
    blk->all_prev->all_next = blk->all_next;
  } else {
    g_gc_heap.all_blocks = blk->all_next;
  }
  if (blk->all_next != NULL) {
    blk->all_next->all_prev = blk->all_prev;
  }
  blk->all_prev = NULL;
  blk->all_next = NULL;
  sk_gc_reg_unlink_block(blk);
}

static inline void sk_gc_poison_dead_lines(sk_gc_block_t* blk) {
  for (size_t l = SK_GC_FIRST_DATA_LINE; l < SK_GC_LINES_PER_BLOCK; l++) {
    if (!sk_bit_test(blk->old_line_bits, l)) {
      memset((char*)blk + (l << SK_GC_LINE_SHIFT), 0xDE, SK_GC_LINE_SIZE);
    }
  }
}

static void sk_gc_unlink_and_free_large(sk_gc_large_t* lg,
                                        int remove_from_set) {
  if (lg->prev != NULL) {
    lg->prev->next = lg->next;
  } else {
    g_gc_heap.large_list = lg->next;
  }
  if (lg->next != NULL) lg->next->prev = lg->prev;
  if (remove_from_set) {
    sk_gc_large_set_remove(lg);
  }
  void (*free_hook)(const void*, const void*) =
      __atomic_load_n(&sk_gc_trace_free_range_hook, __ATOMIC_RELAXED);
  if (__builtin_expect(free_hook != NULL, 0)) {
    free_hook((const void*)(lg + 1), (const char*)(lg + 1) + lg->payload_size);
  }
  if (g_gc_heap.stress_mode) {
    memset(lg + 1, 0xDE, lg->payload_size);
  }
  if (g_gc_heap.cur_large_bytes >= lg->payload_size) {
    g_gc_heap.cur_large_bytes -= lg->payload_size;
  }
  sk_gc_region_t* lreg = sk_gc_find_region(lg->region_id);
  if (lreg->large_count > 0) lreg->large_count--;
  sk_gc_sys_free(lg, sizeof(sk_gc_large_t) + lg->payload_size);
  g_gc_heap.freed_large++;
}

static inline void sk_gc_prune_alloc_bits(sk_gc_block_t* blk) {
#ifdef SKIP64
  // On SKIP64, `mark_bits` marks `obj` (`mem + 8` for class/string, `mem + 16`
  // for array), while `alloc_bits` marks `mem`. Because `SK_GC_MIN_ALLOC == 24`
  // (3 granules), `(mark_bits >> 1) | (mark_bits >> 2)` maps each live object's
  // mark bit back to its exact `mem` granule with zero overlap between objects,
  // clearing every dead object even inside live lines.
  // Data starts at `SK_GC_DATA_START` (word 4); words 0..3 are always 0.
  const size_t w0 = (SK_GC_DATA_START >> 3) >> 6;
  for (size_t w = w0; w < 127; w++) {
    uint64_t m = blk->mark_bits[w];
    uint64_t next_m = blk->mark_bits[w + 1];
    uint64_t m_shr1 = (m >> 1) | (next_m << 63);
    uint64_t m_shr2 = (m >> 2) | (next_m << 62);
    uint64_t cur = blk->alloc_bits[w];
    uint64_t kept = cur & (m_shr1 | m_shr2);
    if (kept != cur) blk->alloc_bits[w] = kept;
  }
  uint64_t m_last = blk->mark_bits[127];
  uint64_t cur_last = blk->alloc_bits[127];
  uint64_t kept_last = cur_last & ((m_last >> 1) | (m_last >> 2));
  if (kept_last != cur_last) blk->alloc_bits[127] = kept_last;
#else
  (void)blk;
#endif
}

#ifdef SKIP64
__attribute__((noinline)) static void sk_gc_record_array_vtable_slow(
    uintptr_t vt) {
  if (g_gc_heap.arr_vt_set != NULL) {
    size_t mask = g_gc_heap.arr_vt_cap - 1;
    size_t idx = sk_gc_ptr_hash(vt >> 3) & mask;
    while (g_gc_heap.arr_vt_set[idx] != 0) {
      if (g_gc_heap.arr_vt_set[idx] == vt) {
        g_gc_heap.last_arr_vt = vt;
        return;
      }
      idx = (idx + 1) & mask;
    }
    if ((g_gc_heap.arr_vt_len + 1) * 10 < g_gc_heap.arr_vt_cap * 7) {
      g_gc_heap.arr_vt_set[idx] = vt;
      g_gc_heap.arr_vt_len++;
      g_gc_heap.last_arr_vt = vt;
      return;
    }
  }
  size_t ncap = g_gc_heap.arr_vt_cap == 0 ? 64 : g_gc_heap.arr_vt_cap * 2;
  uintptr_t* nt = (uintptr_t*)sk_gc_sys_alloc(ncap * sizeof(uintptr_t));
  memset(nt, 0, ncap * sizeof(uintptr_t));
  size_t mask = ncap - 1;
  for (size_t i = 0; i < g_gc_heap.arr_vt_cap; i++) {
    uintptr_t k = g_gc_heap.arr_vt_set[i];
    if (k != 0) {
      size_t idx = sk_gc_ptr_hash(k >> 3) & mask;
      while (nt[idx] != 0) idx = (idx + 1) & mask;
      nt[idx] = k;
    }
  }
  if (g_gc_heap.arr_vt_set != NULL) {
    sk_gc_sys_free(g_gc_heap.arr_vt_set,
                   g_gc_heap.arr_vt_cap * sizeof(uintptr_t));
  }
  g_gc_heap.arr_vt_set = nt;
  g_gc_heap.arr_vt_cap = ncap;
  size_t idx = sk_gc_ptr_hash(vt >> 3) & mask;
  while (nt[idx] != 0) idx = (idx + 1) & mask;
  nt[idx] = vt;
  g_gc_heap.arr_vt_len++;
  g_gc_heap.last_arr_vt = vt;
}

__attribute__((noinline)) static void sk_gc_record_4g_vtable_slow(
    uintptr_t vt) {
  for (uint32_t i = 0; i < g_gc_heap.vt_4g_count; i++) {
    if (g_gc_heap.vt_4g[i] == vt) return;
  }
  if (g_gc_heap.vt_4g_count < SK_GC_VT4G_MAX) {
    g_gc_heap.vt_4g[g_gc_heap.vt_4g_count++] = vt;
  }
}

static inline int sk_gc_is_known_array_vtable(uintptr_t vt) {
  if (vt == 0 || g_gc_heap.arr_vt_set == NULL) return 0;
  if (vt == g_gc_heap.last_arr_vt) return 1;
  size_t mask = g_gc_heap.arr_vt_cap - 1;
  size_t idx = sk_gc_ptr_hash(vt >> 3) & mask;
  while (g_gc_heap.arr_vt_set[idx] != 0) {
    if (g_gc_heap.arr_vt_set[idx] == vt) return 1;
    idx = (idx + 1) & mask;
  }
  return 0;
}

static inline void sk_gc_record_vtable(uintptr_t vt, int is_array) {
  if (__builtin_expect(!is_array, 1)) {
    if (__builtin_expect((uint32_t)vt != 0 || vt == 0, 1)) return;
    sk_gc_record_4g_vtable_slow(vt);
    return;
  }
  if (__builtin_expect(vt == g_gc_heap.last_arr_vt || vt == 0, 1)) return;
  sk_gc_record_array_vtable_slow(vt);
}

static inline int sk_gc_is_known_4g_class_vtable(uintptr_t addr) {
  if (__builtin_expect(g_gc_heap.vt_4g_count == 0, 1)) return 0;
  for (uint32_t i = 0; i < g_gc_heap.vt_4g_count; i++) {
    if (g_gc_heap.vt_4g[i] == addr) return 1;
  }
  return 0;
}

__attribute__((noinline)) static char* sk_gc_resolve_mem_to_obj_slow(
    char* mem, size_t max_bytes, int is_large, uint64_t w0,
    size_t* out_total) {
  if (w0 == 0) {
    // Either a 0-length array (`unused_padding == 0`, `length == 0`) or
    // uninitialized memory; verify vtable at `mem + 8`.
    void* vt;
    memcpy(&vt, mem + 8, sizeof(vt));
    if (vt == NULL || ((uintptr_t)vt & 7) != 0 || (uintptr_t)vt < 0x10000) {
      return NULL;
    }
    int known_arr = sk_gc_is_known_array_vtable((uintptr_t)vt);
    if (!known_arr && (sk_gc_find_block(vt) != NULL ||
                       sk_gc_find_large_obj(vt) != NULL)) {
      return NULL;
    }
    char* obj = mem + offsetof(sk_array_t, data);
    SKIP_gc_type_t* ty = get_gc_type(obj);
    if (!ty_is_array(ty)) return NULL;
    size_t len = skip_array_len(obj);
    size_t total =
        offsetof(sk_array_t, data) + (size_t)ty->m_userByteSize * len;
    if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
    if (total > max_bytes) return NULL;
    if (!known_arr) sk_gc_record_vtable((uintptr_t)vt, 1);
    *out_total = total;
    return obj;
  }
  // `(uint32_t)w0 == 0` with `w0 != 0`: normally a non-empty Array
  // (`unused_padding == 0`, `length` in high 32 bits, vtable at `mem + 8`).
  // Never dereference `w0` unless `w0` is an *exact* observed 4 GiB-aligned
  // class vtable (not an approximate range, which could straddle an
  // unmapped DSO gap or `.rodata` at `length << 32`). Even on an exact hit,
  // prefer the Array branch if `mem + 8` is a known array vtable.
  if ((uint32_t)w0 == 0) {
    void* vt;
    memcpy(&vt, mem + 8, sizeof(vt));
    int known_arr = sk_gc_is_known_array_vtable((uintptr_t)vt);
    int is_exact_4g_cls = sk_gc_is_known_4g_class_vtable((uintptr_t)w0);
    int prefer_array = !is_exact_4g_cls || known_arr;
    if (!prefer_array && is_large) {
      char* cls_obj = mem + offsetof(sk_class_inst_t, data);
      SKIP_gc_type_t* cls_ty = get_gc_type(cls_obj);
      if (ty_is_array(cls_ty)) {
        prefer_array = 1;
      } else {
        size_t cls_total =
            offsetof(sk_class_inst_t, data) + (size_t)cls_ty->m_userByteSize;
        if (cls_total < SK_GC_MIN_ALLOC) cls_total = SK_GC_MIN_ALLOC;
        size_t cls_aligned = (cls_total + 7) & ~(size_t)7;
        if (cls_aligned != max_bytes) {
          prefer_array = 1;
        }
      }
    }
    if (prefer_array) {
      if (vt != NULL && ((uintptr_t)vt & 7) == 0 && (uintptr_t)vt >= 0x10000 &&
          (known_arr || (sk_gc_find_block(vt) == NULL &&
                         sk_gc_find_large_obj(vt) == NULL))) {
        char* obj = mem + offsetof(sk_array_t, data);
        SKIP_gc_type_t* ty = get_gc_type(obj);
        if (ty_is_array(ty)) {
          size_t len = skip_array_len(obj);
          size_t total =
              offsetof(sk_array_t, data) + (size_t)ty->m_userByteSize * len;
          if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
          if (total <= max_bytes) {
            if (!known_arr) sk_gc_record_vtable((uintptr_t)vt, 1);
            *out_total = total;
            return obj;
          }
        }
      }
    }
    if (is_exact_4g_cls) {
      char* obj = mem + offsetof(sk_class_inst_t, data);
      SKIP_gc_type_t* ty = get_gc_type(obj);
      if (!ty_is_array(ty)) {
        size_t total =
            offsetof(sk_class_inst_t, data) + (size_t)ty->m_userByteSize;
        if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
        if (total <= max_bytes) {
          *out_total = total;
          return obj;
        }
      }
    }
  }
  return NULL;
}

static inline char* sk_gc_resolve_mem_to_obj(char* mem, size_t max_bytes,
                                             int is_large, size_t* out_total) {
  if (__builtin_expect(max_bytes < SK_GC_MIN_ALLOC, 0)) return NULL;
  uint64_t w0;
  memcpy(&w0, mem, sizeof(w0));
  // 1. Class instance (hottest case): non-null 8-aligned vtable pointer at
  //    `mem` with low 32 bits non-zero (arrays always have unused_padding == 0).
  if (__builtin_expect((w0 & 7) == 0 && (uint32_t)w0 != 0, 1)) {
    char* obj = mem + offsetof(sk_class_inst_t, data);
    SKIP_gc_type_t* ty = get_gc_type(obj);
    if (__builtin_expect(!ty_is_array(ty), 1)) {
      size_t total =
          offsetof(sk_class_inst_t, data) + (size_t)ty->m_userByteSize;
      if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
      if (__builtin_expect(total > max_bytes, 0)) return NULL;
      *out_total = total;
      return obj;
    }
  }
  // 2. String: low 32 bits = hash with bit 1 set.
  if ((w0 & 2) != 0) {
    char* obj = mem + sk_string_header_size;
    size_t sz = get_sk_string(obj)->size;
    size_t total = sk_string_header_size + sz + 1;
    if (total < SK_GC_MIN_ALLOC) total = SK_GC_MIN_ALLOC;
    if (__builtin_expect(total > max_bytes, 0)) return NULL;
    *out_total = total;
    return obj;
  }
  return sk_gc_resolve_mem_to_obj_slow(mem, max_bytes, is_large, w0, out_total);
}

// Maximum negative byte offset LLVM -O2 Loop Strength Reduction (LSR) may
// apply to an array/struct base pointer (e.g. `arr - stride` before the first
// pre-increment `add ptr, stride`). A pre-decremented induction variable for
// the first object in a 64 KiB block lands inside `[base, SK_GC_DATA_START)`,
// or for a later object lands inside a preceding object; for a large object it
// lands slightly below `lg + 1`.
#define SK_GC_LSR_LOOKAHEAD_BYTES 512U

// Resolve an exact, raw `mem`, or interior pointer `w` inside `blk` back to
// its canonical object pointer using `alloc_bits` backward scan, or NULL if
// `w` does not fall inside a live allocation in `blk`.
static inline char* sk_gc_find_obj_in_block(sk_gc_block_t* blk, uintptr_t w) {
  uintptr_t base = (uintptr_t)blk;
  uintptr_t off = w - base;
  if (off < SK_GC_DATA_START) return NULL;
  size_t gmax = off >> 3;
  size_t wi = gmax >> 6;
  unsigned bi = (unsigned)(gmax & 63);
  uint64_t mask = (bi == 63) ? ~0ULL : (((uint64_t)1 << (bi + 1)) - 1);
  uint64_t word = blk->alloc_bits[wi] & mask;
  while (word == 0 && wi > 0) {
    wi--;
    word = blk->alloc_bits[wi];
  }
  if (word == 0) return NULL;
  size_t g = (wi << 6) + (size_t)(63 - __builtin_clzll(word));
  uintptr_t mem_addr = base + (g << 3);
  if (mem_addr < base + SK_GC_DATA_START) return NULL;
  size_t max_bytes = (base + SK_GC_BLOCK_SIZE) - mem_addr;
  size_t total_bytes = 0;
  char* obj =
      sk_gc_resolve_mem_to_obj((char*)mem_addr, max_bytes, 0, &total_bytes);
  if (obj != NULL && w < mem_addr + total_bytes) {
    return obj;
  }
  return NULL;
}

static void sk_gc_try_push_stack_word(sk_gc_mark_stack_t* stack, uintptr_t w) {
  if (w < SK_GC_BLOCK_SIZE) return;
  sk_gc_block_t* blk = sk_gc_find_block((const void*)w);
  int may_precede_large = 1;
  if (blk != NULL) {
    uintptr_t base = (uintptr_t)blk;
    uintptr_t off = w - base;
    if (blk->has_young) blk->pinned = 1;
    // 1. Backward lookup: nearest live allocation start `g <= (off >> 3)` in
    //    `alloc_bits` (handles exact object pointers, raw `mem` pointers, and
    //    interior array/field/string pointers from LLVM LSR or C runtime code).
    char* obj = sk_gc_find_obj_in_block(blk, w);
    if (obj != NULL) {
      sk_gc_mark_stack_push(stack, obj);
    }
    // 2. Forward LSR lookahead: if `w` is an LLVM -O2 pre-decremented loop
    //    induction pointer (`arr - stride`), it can land in `[base,
    //    SK_GC_DATA_START)` before the block's first object or inside a
    //    preceding dead object. Mark any allocation starting within
    //    `(off, off + SK_GC_LSR_LOOKAHEAD_BYTES]` so the array and its
    //    children are retained and updated in place.
    {
      size_t g_lo = (off >> 3) + 1;
      if (g_lo < (SK_GC_DATA_START >> 3)) g_lo = SK_GC_DATA_START >> 3;
      size_t end_off = off + SK_GC_LSR_LOOKAHEAD_BYTES;
      if (end_off >= SK_GC_BLOCK_SIZE) {
        end_off = SK_GC_BLOCK_SIZE - 8;
      } else {
        may_precede_large = 0;
      }
      size_t g_hi = end_off >> 3;
      if (g_lo <= g_hi) {
        size_t wi_start = g_lo >> 6;
        size_t wi_end = g_hi >> 6;
        for (size_t wi = wi_start; wi <= wi_end; wi++) {
          uint64_t bits = blk->alloc_bits[wi];
          if (wi == wi_start) {
            bits &= (~0ULL) << (g_lo & 63);
          }
          if (wi == wi_end && (g_hi & 63) < 63) {
            bits &= ((uint64_t)1 << ((g_hi & 63) + 1)) - 1;
          }
          while (bits != 0) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            size_t g = (wi << 6) + bit;
            uintptr_t mem_addr = base + (g << 3);
            size_t max_bytes = (base + SK_GC_BLOCK_SIZE) - mem_addr;
            size_t total_bytes = 0;
            char* obj = sk_gc_resolve_mem_to_obj((char*)mem_addr, max_bytes, 0,
                                                 &total_bytes);
            if (obj != NULL) {
              sk_gc_mark_stack_push(stack, obj);
            }
          }
        }
      }
    }
    if (!may_precede_large) return;
  }
  uintptr_t w_end = (w <= UINTPTR_MAX - SK_GC_LSR_LOOKAHEAD_BYTES)
                        ? (w + SK_GC_LSR_LOOKAHEAD_BYTES)
                        : UINTPTR_MAX;
  if (g_gc_heap.large_set_len > 0 && w_end >= g_gc_heap.large_min_addr &&
      w < g_gc_heap.large_max_addr) {
    // Always resolve large-object hits through `sk_gc_resolve_mem_to_obj` so
    // an interior pointer at `mem + 8` of an array (or `mem + 16` of a class)
    // is never pushed directly as `obj`.
    sk_gc_large_t* lg = sk_gc_find_large_obj((const void*)w);
    if (lg != NULL) {
      size_t total_bytes = 0;
      char* obj = sk_gc_resolve_mem_to_obj((char*)(lg + 1), lg->payload_size, 1,
                                           &total_bytes);
      if (obj != NULL) {
        sk_gc_mark_stack_push(stack, obj);
      }
      return;
    }
    // Interior, raw `mem`, or LSR pre-decremented pointer for a large object.
    for (sk_gc_large_t* cur = g_gc_heap.large_list; cur != NULL;
         cur = cur->next) {
      uintptr_t start = (uintptr_t)(cur + 1);
      if (w_end >= start && w < start + cur->payload_size) {
        size_t total_bytes = 0;
        char* obj = sk_gc_resolve_mem_to_obj((char*)start, cur->payload_size, 1,
                                             &total_bytes);
        if (obj != NULL) {
          sk_gc_mark_stack_push(stack, obj);
        }
        return;
      }
    }
  }
}

// Spill all callee-saved general-purpose registers explicitly in unmangled
// form onto the current stack frame and bind `lo_var` to the start of the
// spill buffer. Avoid relying on glibc `setjmp(regs)` on x86_64 and aarch64
// where `PTR_MANGLE` scrambles `%rbp`/`x29` and hides live GC roots.
#if defined(__x86_64__)
#define SK_GC_SPILL_CALLEE_SAVED_REGS(lo_var)                    \
  uintptr_t _sk_regs[6];                                         \
  __asm__ volatile(                                              \
      "movq %%rbx, %0\n\t"                                       \
      "movq %%rbp, %1\n\t"                                       \
      "movq %%r12, %2\n\t"                                       \
      "movq %%r13, %3\n\t"                                       \
      "movq %%r14, %4\n\t"                                       \
      "movq %%r15, %5\n\t"                                       \
      : "=m"(_sk_regs[0]), "=m"(_sk_regs[1]), "=m"(_sk_regs[2]), \
        "=m"(_sk_regs[3]), "=m"(_sk_regs[4]), "=m"(_sk_regs[5])  \
      :                                                          \
      : "memory");                                               \
  volatile uintptr_t lo_var = (uintptr_t)_sk_regs
#elif defined(__aarch64__)
#define SK_GC_SPILL_CALLEE_SAVED_REGS(lo_var) \
  uintptr_t _sk_regs[11];                     \
  __asm__ volatile(                           \
      "stp x19, x20, [%0, #0]\n\t"            \
      "stp x21, x22, [%0, #16]\n\t"           \
      "stp x23, x24, [%0, #32]\n\t"           \
      "stp x25, x26, [%0, #48]\n\t"           \
      "stp x27, x28, [%0, #64]\n\t"           \
      "str x29, [%0, #80]\n\t"                \
      :                                       \
      : "r"(_sk_regs)                         \
      : "memory");                            \
  volatile uintptr_t lo_var = (uintptr_t)_sk_regs
#else
#define SK_GC_SPILL_CALLEE_SAVED_REGS(lo_var) \
  jmp_buf _sk_regs;                           \
  memset(&_sk_regs, 0, sizeof(_sk_regs));     \
  (void)setjmp(_sk_regs);                     \
  volatile uintptr_t lo_var = (uintptr_t)&_sk_regs
#endif

static inline int sk_gc_hi32_mode(uintptr_t lo, uintptr_t hi_excl,
                                  uint32_t* out_hi32);
static __attribute__((always_inline)) inline int sk_gc_slots8_skip_hi32_anybit(
    uintptr_t p, uint32_t hi32, int mode);

__attribute__((noinline)) static void sk_gc_push_native_stack_roots(
    sk_gc_mark_stack_t* stack) {
  SK_GC_SPILL_CALLEE_SAVED_REGS(lo_val);
  uintptr_t lo = lo_val;
  uintptr_t hi = g_gc_heap.stack_high;
  if (hi <= lo) return;
  lo = (lo + 7) & ~(uintptr_t)7;
  hi = hi & ~(uintptr_t)7;
  uintptr_t bmin = g_gc_heap.block_min_addr;
  uintptr_t bmax = g_gc_heap.block_max_addr;
  int has_blk = (g_gc_heap.block_set_len > 0 && bmax > bmin);
  uintptr_t lmin = g_gc_heap.large_min_addr;
  uintptr_t lmax = g_gc_heap.large_max_addr;
  int has_lg = (g_gc_heap.large_set_len > 0 && lmax > lmin);
  if (!has_blk && !has_lg) return;
  uintptr_t llo = lmin > SK_GC_LSR_LOOKAHEAD_BYTES
                      ? lmin - SK_GC_LSR_LOOKAHEAD_BYTES
                      : 0;
  uintptr_t all_lo = has_blk ? bmin : llo;
  uintptr_t all_hi = has_blk ? bmax : lmax;
  if (has_lg) {
    if (llo < all_lo) all_lo = llo;
    if (lmax > all_hi) all_hi = lmax;
  }
  uint32_t h_hi32 = 0;
  int h_has_hi32 = sk_gc_hi32_mode(all_lo, all_hi, &h_hi32);
  uintptr_t bspan = has_blk ? (bmax - bmin) : 0;
  uintptr_t lspan = has_lg ? (lmax - llo) : 0;
  uintptr_t seen_w[128];
  memset(seen_w, 0, sizeof(seen_w));
  uintptr_t p = lo;
  if (__builtin_expect(h_has_hi32 != 0, 1)) {
    for (; p + 8 * sizeof(uintptr_t) <= hi; p += 8 * sizeof(uintptr_t)) {
      if (sk_gc_slots8_skip_hi32_anybit(p, h_hi32, h_has_hi32)) continue;
      for (size_t k = 0; k < 8; k++) {
        uintptr_t w;
        memcpy(&w, (const void*)(p + k * sizeof(uintptr_t)), sizeof(w));
        if (w < SK_GC_BLOCK_SIZE) continue;
        if ((uintptr_t)(w - bmin) >= bspan && (uintptr_t)(w - llo) >= lspan) {
          continue;
        }
        size_t wh = ((w >> 3) ^ (w >> 11)) & 127u;
        if (seen_w[wh] == w) continue;
        seen_w[wh] = w;
        sk_gc_try_push_stack_word(stack, w);
      }
    }
  }
  for (; p < hi; p += sizeof(uintptr_t)) {
    uintptr_t w;
    memcpy(&w, (const void*)p, sizeof(w));
    if (w < SK_GC_BLOCK_SIZE) continue;
    if ((uintptr_t)(w - bmin) >= bspan && (uintptr_t)(w - llo) >= lspan) {
      continue;
    }
    size_t wh = ((w >> 3) ^ (w >> 11)) & 127u;
    if (seen_w[wh] == w) continue;
    seen_w[wh] = w;
    sk_gc_try_push_stack_word(stack, w);
  }
}

static inline int sk_gc_hi32_mode(uintptr_t lo, uintptr_t hi_excl,
                                  uint32_t* out_hi32) {
  if (hi_excl <= lo) {
    *out_hi32 = 0;
    return 0;
  }
  uint32_t a = (uint32_t)((uint64_t)lo >> 32);
  uint32_t b = (uint32_t)((uint64_t)(hi_excl - 1) >> 32);
  *out_hi32 = a;
  if (a == b) return 1;
  if ((a & 0xFFFFFF00u) == (b & 0xFFFFFF00u)) return 2;
  return 0;
}

// Upper-32-bit-only SSE2 8-slot skip for conservative native stack scans:
// does NOT skip odd addresses because C/LLVM stack frames can hold odd
// interior `char*` pointers into NOSCAN strings.
static __attribute__((always_inline)) inline int sk_gc_slots8_skip_hi32_anybit(
    uintptr_t p, uint32_t hi32, int mode) {
#if defined(__SSE2__)
  const __m128i* vp = (const __m128i*)p;
  if (__builtin_expect(mode == 1, 1)) {
    __m128i hi_v = _mm_set1_epi32((int)hi32);
    __m128i eq0 = _mm_cmpeq_epi32(_mm_loadu_si128(vp + 0), hi_v);
    __m128i eq1 = _mm_cmpeq_epi32(_mm_loadu_si128(vp + 1), hi_v);
    __m128i eq2 = _mm_cmpeq_epi32(_mm_loadu_si128(vp + 2), hi_v);
    __m128i eq3 = _mm_cmpeq_epi32(_mm_loadu_si128(vp + 3), hi_v);
    __m128i eq_any =
        _mm_or_si128(_mm_or_si128(eq0, eq1), _mm_or_si128(eq2, eq3));
    return _mm_movemask_pd(_mm_castsi128_pd(eq_any)) == 0;
  }
  __m128i m_v = _mm_set1_epi32((int)0xFFFFFF00u);
  __m128i hi_v = _mm_set1_epi32((int)(hi32 & 0xFFFFFF00u));
  __m128i eq0 =
      _mm_cmpeq_epi32(_mm_and_si128(_mm_loadu_si128(vp + 0), m_v), hi_v);
  __m128i eq1 =
      _mm_cmpeq_epi32(_mm_and_si128(_mm_loadu_si128(vp + 1), m_v), hi_v);
  __m128i eq2 =
      _mm_cmpeq_epi32(_mm_and_si128(_mm_loadu_si128(vp + 2), m_v), hi_v);
  __m128i eq3 =
      _mm_cmpeq_epi32(_mm_and_si128(_mm_loadu_si128(vp + 3), m_v), hi_v);
  __m128i eq_any =
      _mm_or_si128(_mm_or_si128(eq0, eq1), _mm_or_si128(eq2, eq3));
  return _mm_movemask_pd(_mm_castsi128_pd(eq_any)) == 0;
#else
  (void)p;
  (void)hi32;
  (void)mode;
  return 0;
#endif
}

static __attribute__((always_inline)) inline int sk_gc_slots8_skip_hi32_pair(
    uintptr_t p, uint32_t hi_a, int mode_a, uint32_t hi_b, int mode_b) {
#if defined(__SSE2__)
  const __m128i* vp = (const __m128i*)p;
  __m128i v0 = _mm_loadu_si128(vp + 0);
  __m128i v1 = _mm_loadu_si128(vp + 1);
  __m128i v2 = _mm_loadu_si128(vp + 2);
  __m128i v3 = _mm_loadu_si128(vp + 3);
  __m128i eq_a;
  if (__builtin_expect(mode_a == 1, 1)) {
    __m128i ha = _mm_set1_epi32((int)hi_a);
    eq_a = _mm_or_si128(
        _mm_or_si128(_mm_cmpeq_epi32(v0, ha), _mm_cmpeq_epi32(v1, ha)),
        _mm_or_si128(_mm_cmpeq_epi32(v2, ha), _mm_cmpeq_epi32(v3, ha)));
  } else {
    __m128i mv = _mm_set1_epi32((int)0xFFFFFF00u);
    __m128i ha = _mm_set1_epi32((int)(hi_a & 0xFFFFFF00u));
    eq_a = _mm_or_si128(
        _mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(v0, mv), ha),
                     _mm_cmpeq_epi32(_mm_and_si128(v1, mv), ha)),
        _mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(v2, mv), ha),
                     _mm_cmpeq_epi32(_mm_and_si128(v3, mv), ha)));
  }
  __m128i eq_b;
  if (__builtin_expect(mode_b == 1, 1)) {
    __m128i hb = _mm_set1_epi32((int)hi_b);
    eq_b = _mm_or_si128(
        _mm_or_si128(_mm_cmpeq_epi32(v0, hb), _mm_cmpeq_epi32(v1, hb)),
        _mm_or_si128(_mm_cmpeq_epi32(v2, hb), _mm_cmpeq_epi32(v3, hb)));
  } else {
    __m128i mv = _mm_set1_epi32((int)0xFFFFFF00u);
    __m128i hb = _mm_set1_epi32((int)(hi_b & 0xFFFFFF00u));
    eq_b = _mm_or_si128(
        _mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(v0, mv), hb),
                     _mm_cmpeq_epi32(_mm_and_si128(v1, mv), hb)),
        _mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(v2, mv), hb),
                     _mm_cmpeq_epi32(_mm_and_si128(v3, mv), hb)));
  }
  return _mm_movemask_pd(_mm_castsi128_pd(_mm_or_si128(eq_a, eq_b))) == 0;
#else
  (void)p;
  (void)hi_a;
  (void)mode_a;
  (void)hi_b;
  (void)mode_b;
  return 0;
#endif
}

static inline void sk_gc_pin_young_block(sk_gc_block_t* blk, uint64_t* ymap,
                                         uintptr_t young_min) {
  if (!blk->pinned) {
    blk->pinned = 1;
    memset(blk->young_line_bits, 0, sizeof(blk->young_line_bits));
    memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
    if (ymap != NULL) {
      size_t bidx = ((uintptr_t)blk - young_min) >> 16;
      ymap[bidx >> 5] |= (uint64_t)3u << ((bidx & 31) << 1);
    }
  }
}

static inline char* sk_gc_find_obj_in_block_seen(sk_gc_block_t* blk,
                                                 uintptr_t w,
                                                 uintptr_t* seen_mem) {
  uintptr_t base = (uintptr_t)blk;
  uintptr_t off = w - base;
  if (off < SK_GC_DATA_START) return NULL;
  size_t gmax = off >> 3;
  size_t wi = gmax >> 6;
  unsigned bi = (unsigned)(gmax & 63);
  uint64_t mask = (bi == 63) ? ~0ULL : (((uint64_t)1 << (bi + 1)) - 1);
  uint64_t word = blk->alloc_bits[wi] & mask;
  while (word == 0 && wi > 0) {
    wi--;
    word = blk->alloc_bits[wi];
  }
  if (word == 0) return NULL;
  size_t g = (wi << 6) + (size_t)(63 - __builtin_clzll(word));
  uintptr_t mem_addr = base + (g << 3);
  if (mem_addr < base + SK_GC_DATA_START) return NULL;
  size_t mh = ((mem_addr >> 3) ^ (mem_addr >> 11)) & 255u;
  if (seen_mem[mh] == mem_addr) return NULL;
  size_t max_bytes = (base + SK_GC_BLOCK_SIZE) - mem_addr;
  size_t total_bytes = 0;
  char* obj =
      sk_gc_resolve_mem_to_obj((char*)mem_addr, max_bytes, 0, &total_bytes);
  if (obj != NULL && w < mem_addr + total_bytes) {
    seen_mem[mh] = mem_addr;
    return obj;
  }
  return NULL;
}

static void sk_gc_try_push_stack_word_young(sk_gc_mark_stack_t* stack,
                                            uintptr_t w, int in_yblk,
                                            int in_ylg, uint64_t* ymap,
                                            uintptr_t young_min,
                                            uintptr_t* seen_mem) {
  int may_precede_large = in_ylg;
  if (in_yblk) {
    sk_gc_block_t* blk = NULL;
    if (ymap != NULL) {
      blk = (sk_gc_block_t*)(w & ~SK_GC_BLOCK_MASK);
    } else {
      blk = sk_gc_find_block((const void*)w);
      if (blk != NULL && !blk->has_young) blk = NULL;
    }
    if (blk != NULL) {
      uintptr_t base = (uintptr_t)blk;
      uintptr_t off = w - base;
      sk_gc_pin_young_block(blk, ymap, young_min);
      char* obj = sk_gc_find_obj_in_block_seen(blk, w, seen_mem);
      if (obj != NULL) {
        sk_gc_mark_stack_push(stack, obj);
      }
      {
        size_t g_lo = (off >> 3) + 1;
        if (g_lo < (SK_GC_DATA_START >> 3)) g_lo = SK_GC_DATA_START >> 3;
        size_t end_off = off + SK_GC_LSR_LOOKAHEAD_BYTES;
        if (end_off >= SK_GC_BLOCK_SIZE) {
          end_off = SK_GC_BLOCK_SIZE - 8;
        } else {
          may_precede_large = 0;
        }
        size_t g_hi = end_off >> 3;
        if (g_lo <= g_hi) {
          size_t wi_start = g_lo >> 6;
          size_t wi_end = g_hi >> 6;
          for (size_t wi = wi_start; wi <= wi_end; wi++) {
            uint64_t bits = blk->alloc_bits[wi];
            if (wi == wi_start) {
              bits &= (~0ULL) << (g_lo & 63);
            }
            if (wi == wi_end && (g_hi & 63) < 63) {
              bits &= ((uint64_t)1 << ((g_hi & 63) + 1)) - 1;
            }
            while (bits != 0) {
              unsigned bit = (unsigned)__builtin_ctzll(bits);
              bits &= bits - 1;
              size_t g = (wi << 6) + bit;
              uintptr_t mem_addr = base + (g << 3);
              size_t mh = ((mem_addr >> 3) ^ (mem_addr >> 11)) & 255u;
              if (seen_mem[mh] == mem_addr) continue;
              size_t max_bytes = (base + SK_GC_BLOCK_SIZE) - mem_addr;
              size_t total_bytes = 0;
              char* lobj = sk_gc_resolve_mem_to_obj((char*)mem_addr, max_bytes,
                                                    0, &total_bytes);
              if (lobj != NULL) {
                seen_mem[mh] = mem_addr;
                sk_gc_mark_stack_push(stack, lobj);
              }
            }
          }
        }
      }
      if (!may_precede_large) return;
    }
  }
  if (in_ylg && g_gc_heap.young_large != NULL) {
    uintptr_t w_end = (w <= UINTPTR_MAX - SK_GC_LSR_LOOKAHEAD_BYTES)
                          ? (w + SK_GC_LSR_LOOKAHEAD_BYTES)
                          : UINTPTR_MAX;
    sk_gc_large_t* lg = sk_gc_find_large_obj((const void*)w);
    if (lg != NULL && lg->gen == SK_GC_GEN_YOUNG) {
      size_t total_bytes = 0;
      char* obj = sk_gc_resolve_mem_to_obj((char*)(lg + 1), lg->payload_size, 1,
                                           &total_bytes);
      if (obj != NULL) {
        sk_gc_mark_stack_push(stack, obj);
      }
      return;
    }
    for (sk_gc_large_t* cur = g_gc_heap.young_large; cur != NULL;
         cur = cur->young_next) {
      uintptr_t start = (uintptr_t)(cur + 1);
      if (w_end >= start && w < start + cur->payload_size) {
        size_t total_bytes = 0;
        char* obj = sk_gc_resolve_mem_to_obj((char*)start, cur->payload_size, 1,
                                             &total_bytes);
        if (obj != NULL) {
          sk_gc_mark_stack_push(stack, obj);
        }
        return;
      }
    }
  }
}

__attribute__((noinline)) static void sk_gc_push_native_stack_roots_young(
    sk_gc_mark_stack_t* stack, uintptr_t young_min, uintptr_t young_max,
    uintptr_t ylg_min, uintptr_t ylg_max, uint64_t* ymap) {
  SK_GC_SPILL_CALLEE_SAVED_REGS(lo_val);
  uintptr_t lo = lo_val;
  uintptr_t hi = g_gc_heap.stack_high;
  if (hi <= lo) return;
  lo = (lo + 7) & ~(uintptr_t)7;
  hi = hi & ~(uintptr_t)7;
  uintptr_t yspan = young_max - young_min;
  int has_ylg = (ylg_max > ylg_min);
  if (yspan == 0 && !has_ylg) return;
  // Skip `&g_gc_heap` when glibc places static TLS inside the pthread stack
  // region so internal GC pointers never self-pin nursery blocks.
  uintptr_t gc_lo = (uintptr_t)&g_gc_heap & ~(uintptr_t)7;
  uintptr_t gc_hi =
      ((uintptr_t)&g_gc_heap + sizeof(g_gc_heap) + 7) & ~(uintptr_t)7;
  uintptr_t seg_lo[2] = {lo, 0};
  uintptr_t seg_hi[2] = {hi, 0};
  size_t nseg = 1;
  if (gc_hi > lo && gc_lo < hi) {
    nseg = 0;
    if (lo < gc_lo) {
      seg_lo[nseg] = lo;
      seg_hi[nseg] = gc_lo;
      nseg++;
    }
    if (gc_hi < hi) {
      seg_lo[nseg] = gc_hi;
      seg_hi[nseg] = hi;
      nseg++;
    }
  }
  uintptr_t seen_w[128];
  memset(seen_w, 0, sizeof(seen_w));
  uintptr_t seen_mem[256];
  memset(seen_mem, 0, sizeof(seen_mem));
  if (__builtin_expect(ymap != NULL && !has_ylg && yspan > 0, 1)) {
    uint32_t y_hi32 = 0;
    int y_has_hi32 = sk_gc_hi32_mode(young_min, young_min + yspan, &y_hi32);
    for (size_t s = 0; s < nseg; s++) {
      uintptr_t p = seg_lo[s];
      uintptr_t end = seg_hi[s];
      if (__builtin_expect(y_has_hi32 != 0, 1)) {
        for (; p + 8 * sizeof(uintptr_t) <= end; p += 8 * sizeof(uintptr_t)) {
          if (sk_gc_slots8_skip_hi32_anybit(p, y_hi32, y_has_hi32)) continue;
          for (size_t k = 0; k < 8; k++) {
            uintptr_t w;
            memcpy(&w, (const void*)(p + k * sizeof(uintptr_t)), sizeof(w));
            if ((uintptr_t)(w - young_min) < yspan) {
              size_t wh = ((w >> 3) ^ (w >> 11)) & 127u;
              if (seen_w[wh] == w) continue;
              seen_w[wh] = w;
              size_t bidx = (w - young_min) >> 16;
              if (((ymap[bidx >> 5] >> ((bidx & 31) << 1)) & 3u) != 0) {
                sk_gc_try_push_stack_word_young(stack, w, 1, 0, ymap, young_min,
                                                seen_mem);
              }
            }
          }
        }
      }
      for (; p < end; p += sizeof(uintptr_t)) {
        uintptr_t w;
        memcpy(&w, (const void*)p, sizeof(w));
        if ((uintptr_t)(w - young_min) < yspan) {
          size_t wh = ((w >> 3) ^ (w >> 11)) & 127u;
          if (seen_w[wh] == w) continue;
          seen_w[wh] = w;
          size_t bidx = (w - young_min) >> 16;
          if (((ymap[bidx >> 5] >> ((bidx & 31) << 1)) & 3u) != 0) {
            sk_gc_try_push_stack_word_young(stack, w, 1, 0, ymap, young_min,
                                            seen_mem);
          }
        }
      }
    }
    return;
  }
  uintptr_t ylg_lo = ylg_min > SK_GC_LSR_LOOKAHEAD_BYTES
                         ? ylg_min - SK_GC_LSR_LOOKAHEAD_BYTES
                         : 0;
  uintptr_t ylg_span = has_ylg ? (ylg_max - ylg_lo) : 0;
  uintptr_t all_lo = yspan > 0 ? young_min : ylg_lo;
  uintptr_t all_hi = yspan > 0 ? young_max : ylg_max;
  if (has_ylg) {
    if (ylg_lo < all_lo) all_lo = ylg_lo;
    if (ylg_max > all_hi) all_hi = ylg_max;
  }
  uint32_t all_hi32 = 0;
  int all_hi_mode = sk_gc_hi32_mode(all_lo, all_hi, &all_hi32);
  uint32_t y_hi32 = 0, ylg_hi32 = 0;
  int pair_hi_mode = 0;
  int y_hi_mode = 0, ylg_hi_mode = 0;
  if (all_hi_mode == 0 && yspan > 0 && has_ylg) {
    y_hi_mode = sk_gc_hi32_mode(young_min, young_max, &y_hi32);
    ylg_hi_mode = sk_gc_hi32_mode(ylg_lo, ylg_max, &ylg_hi32);
    if (y_hi_mode != 0 && ylg_hi_mode != 0) pair_hi_mode = 1;
  }
  for (size_t s = 0; s < nseg; s++) {
    uintptr_t p = seg_lo[s];
    uintptr_t end = seg_hi[s];
    if (__builtin_expect(all_hi_mode != 0 || pair_hi_mode != 0, 1)) {
      for (; p + 8 * sizeof(uintptr_t) <= end; p += 8 * sizeof(uintptr_t)) {
        if (all_hi_mode != 0) {
          if (sk_gc_slots8_skip_hi32_anybit(p, all_hi32, all_hi_mode)) continue;
        } else {
          if (sk_gc_slots8_skip_hi32_pair(p, y_hi32, y_hi_mode, ylg_hi32,
                                          ylg_hi_mode)) {
            continue;
          }
        }
        for (size_t k = 0; k < 8; k++) {
          uintptr_t w;
          memcpy(&w, (const void*)(p + k * sizeof(uintptr_t)), sizeof(w));
          if (w < SK_GC_BLOCK_SIZE) continue;
          int in_yblk = (yspan > 0) && ((uintptr_t)(w - young_min) < yspan);
          if (in_yblk && ymap != NULL) {
            size_t bidx = (w - young_min) >> 16;
            if (((ymap[bidx >> 5] >> ((bidx & 31) << 1)) & 3u) == 0) {
              in_yblk = 0;
            }
          }
          int in_ylg = has_ylg && ((uintptr_t)(w - ylg_lo) < ylg_span);
          if (!in_yblk && !in_ylg) continue;
          size_t wh = ((w >> 3) ^ (w >> 11)) & 127u;
          if (seen_w[wh] == w) continue;
          seen_w[wh] = w;
          sk_gc_try_push_stack_word_young(stack, w, in_yblk, in_ylg, ymap,
                                          young_min, seen_mem);
        }
      }
    }
    for (; p < end; p += sizeof(uintptr_t)) {
      uintptr_t w;
      memcpy(&w, (const void*)p, sizeof(w));
      if (w < SK_GC_BLOCK_SIZE) continue;
      int in_yblk = (yspan > 0) && ((uintptr_t)(w - young_min) < yspan);
      if (in_yblk && ymap != NULL) {
        size_t bidx = (w - young_min) >> 16;
        if (((ymap[bidx >> 5] >> ((bidx & 31) << 1)) & 3u) == 0) {
          in_yblk = 0;
        }
      }
      int in_ylg = has_ylg && ((uintptr_t)(w - ylg_lo) < ylg_span);
      if (!in_yblk && !in_ylg) continue;
      size_t wh = ((w >> 3) ^ (w >> 11)) & 127u;
      if (seen_w[wh] == w) continue;
      seen_w[wh] = w;
      sk_gc_try_push_stack_word_young(stack, w, in_yblk, in_ylg, ymap,
                                      young_min, seen_mem);
    }
  }
}

static size_t sk_gc_push_roots_young(sk_gc_mark_stack_t* stack,
                                     uintptr_t young_min, uintptr_t young_max,
                                     uintptr_t ylg_min, uintptr_t ylg_max,
                                     uint64_t* ymap) {
  size_t pinned_prefix = 0;
  if (sk_gc_stack_top != NULL) {
    for (sk_gc_frame_t* f = sk_gc_stack_top; f != NULL; f = f->prev) {
      for (uint32_t i = 0; i < f->count; i++) {
        if (f->roots[i] != NULL && !sk_is_tagged_int(f->roots[i])) {
          sk_gc_mark_stack_push(stack, f->roots[i]);
        }
      }
    }
  } else if (g_gc_heap.stack_high != 0) {
    sk_gc_push_native_stack_roots_young(stack, young_min, young_max, ylg_min,
                                        ylg_max, ymap);
    pinned_prefix = stack->head;
  } else {
    fprintf(stderr,
            "Fatal: local GC enabled on SKIP64 without stack bounds or "
            "shadow stack\n");
    abort();
  }
  if (sk_gc_exn_root != NULL && !sk_is_tagged_int(sk_gc_exn_root)) {
    sk_gc_mark_stack_push(stack, sk_gc_exn_root);
  }
  for (size_t i = 0; i < g_gc_heap.pin_count; i++) {
    void* p = *sk_gc_pin_slot(i);
    if (p != NULL && !sk_is_tagged_int(p)) {
      sk_gc_mark_stack_push(stack, p);
    }
  }
  {
    void* active_exn = SKIP_getExn();
    if (active_exn != NULL && active_exn != sk_gc_exn_root &&
        !sk_is_tagged_int(active_exn)) {
      sk_gc_mark_stack_push(stack, active_exn);
    }
  }
  return pinned_prefix;
}
#endif

static void sk_gc_push_roots(sk_gc_mark_stack_t* stack) {
  if (sk_gc_stack_top != NULL) {
    for (sk_gc_frame_t* f = sk_gc_stack_top; f != NULL; f = f->prev) {
      for (uint32_t i = 0; i < f->count; i++) {
        if (f->roots[i] != NULL && !sk_is_tagged_int(f->roots[i])) {
          sk_gc_mark_stack_push(stack, f->roots[i]);
        }
      }
    }
  }
#ifdef SKIP64
  else if (g_gc_heap.stack_high != 0) {
    sk_gc_push_native_stack_roots(stack);
  } else {
    fprintf(stderr,
            "Fatal: local GC enabled on SKIP64 without stack bounds or "
            "shadow stack\n");
    abort();
  }
#endif
  if (sk_gc_exn_root != NULL && !sk_is_tagged_int(sk_gc_exn_root)) {
    sk_gc_mark_stack_push(stack, sk_gc_exn_root);
  }
  for (size_t i = 0; i < g_gc_heap.pin_count; i++) {
    void* p = *sk_gc_pin_slot(i);
    if (p != NULL && !sk_is_tagged_int(p)) {
      sk_gc_mark_stack_push(stack, p);
    }
  }
  {
    void* active_exn = SKIP_getExn();
    if (active_exn != NULL && active_exn != sk_gc_exn_root &&
        !sk_is_tagged_int(active_exn)) {
      sk_gc_mark_stack_push(stack, active_exn);
    }
  }
}

static void sk_gc_collect_major_internal(void);
static sk_gc_block_t* sk_gc_obtain_fresh_block_gen(uint8_t kind, int is_young,
                                                   uint32_t rid);

__attribute__((noinline)) static char* sk_gc_evac_alloc_reg_slow(
    size_t alloc_sz, uint8_t kind, sk_gc_region_t* reg,
    sk_gc_block_t** out_blk) {
  char* hole_ptr = NULL;
  char* hole_end = NULL;
  sk_gc_block_t* cur = reg->evac_blk[kind];
  if (cur != NULL &&
      sk_gc_find_next_hole(cur, alloc_sz, &hole_ptr, &hole_end)) {
    reg->evac_ptr[kind] = hole_ptr + alloc_sz;
    reg->evac_end[kind] = hole_end;
    *out_blk = cur;
    return hole_ptr;
  }
  while (reg->recyclable[kind] != NULL) {
    sk_gc_block_t* rblk = sk_gc_reg_recyclable_pop(reg, kind);
    if (sk_gc_find_next_hole(rblk, alloc_sz, &hole_ptr, &hole_end)) {
      reg->evac_blk[kind] = rblk;
      reg->evac_ptr[kind] = hole_ptr + alloc_sz;
      reg->evac_end[kind] = hole_end;
      *out_blk = rblk;
      return hole_ptr;
    }
  }
  sk_gc_block_t* blk = sk_gc_obtain_fresh_block_gen(kind, 0, reg->id);
  hole_ptr = (char*)blk + SK_GC_DATA_START;
  hole_end = (char*)blk + SK_GC_BLOCK_SIZE;
  reg->evac_blk[kind] = blk;
  reg->evac_ptr[kind] = hole_ptr + alloc_sz;
  reg->evac_end[kind] = hole_end;
  *out_blk = blk;
  return hole_ptr;
}

static inline char* sk_gc_evac_alloc_reg(size_t alloc_sz, uint8_t kind,
                                         sk_gc_region_t* reg,
                                         sk_gc_block_t** out_blk) {
  char* p = reg->evac_ptr[kind];
  char* e = reg->evac_end[kind];
  if (__builtin_expect((uintptr_t)e - (uintptr_t)p >= alloc_sz, 1)) {
    reg->evac_ptr[kind] = p + alloc_sz;
    *out_blk = reg->evac_blk[kind];
    return p;
  }
  return sk_gc_evac_alloc_reg_slow(alloc_sz, kind, reg, out_blk);
}

_Static_assert(SK_GC_MIN_ALLOC >= 24 && (SK_GC_MIN_ALLOC % 8) == 0,
               "sk_gc_copy_obj_bytes requires 8-byte-aligned alloc_sz >= 24");

// Fast inline copy for 8-byte aligned GC objects (`alloc_sz` is a multiple of
// 8, `>= 24`, and fits within both `src` and `dst` blocks). Avoids a libc
// `memcpy` call and caller-saved register spills for the ~90% of objects
// `<= 64` bytes.
static inline void sk_gc_copy_obj_bytes(char* __restrict dst,
                                        const char* __restrict src,
                                        size_t total_bytes, size_t alloc_sz) {
  if (__builtin_expect(alloc_sz <= 48, 1)) {
    memcpy(dst, src, 24);
    if (alloc_sz > 24) {
      memcpy(dst + alloc_sz - 24, src + alloc_sz - 24, 24);
    }
    return;
  }
  if (alloc_sz <= 64) {
    memcpy(dst, src, 32);
    memcpy(dst + alloc_sz - 32, src + alloc_sz - 32, 32);
    return;
  }
  memcpy(dst, src, total_bytes);
}

static inline void sk_gc_mark_evac_dest(sk_gc_block_t* dst_blk, char* new_mem,
                                        char* new_obj, size_t alloc_sz) {
#ifdef SKIP64
  uintptr_t dbase = (uintptr_t)dst_blk;
  sk_bit_set(dst_blk->alloc_bits, ((uintptr_t)new_mem - dbase) >> 3);
  // `mark_bits` and `old_line_bits` on OLD evacuation destinations are never
  // read before major GC clears and rebuilds them, except by the debug write-
  // barrier verifier (`SK_GC_VERIFY_WB=1`).
  if (__builtin_expect(g_gc_heap.verify_wb, 0)) {
    sk_bit_set(dst_blk->mark_bits, ((uintptr_t)new_obj - dbase) >> 3);
    sk_gc_mark_line_span(dst_blk->old_line_bits, dbase, (uintptr_t)new_mem,
                         alloc_sz);
  }
#else
  (void)dst_blk;
  (void)new_mem;
  (void)new_obj;
  (void)alloc_sz;
#endif
}

static __attribute__((always_inline)) inline char* sk_gc_copy_forward_obj_tag(
    sk_gc_mark_stack_t* scan_q, char* obj, uintptr_t base, uintptr_t tag,
    sk_gc_region_t* dst_reg, size_t* out_alloc_sz) {
  *out_alloc_sz = 0;
  // Forwarding tag discrimination (vtable pointers are 8-byte aligned):
  // - bit 1 set -> String (size == -1 => forwarded ptr in *(char**)obj)
  // - bit 0 set (bit 1 clear) -> already-forwarded class/array
  if ((tag & 0x2) != 0) {
    sk_string_t* s = get_sk_string(obj);
    if (s->size == (uint32_t)-1) {
      return *(char**)obj;
    }
    size_t slen = (size_t)s->size;
    if (__builtin_expect(slen > SK_GC_BLOCK_SIZE - SK_GC_DATA_START -
                                    sk_string_header_size - 1,
                         0)) {
      return obj;
    }
    size_t total_bytes = sk_string_header_size + slen + 1;
    if (total_bytes < SK_GC_MIN_ALLOC) total_bytes = SK_GC_MIN_ALLOC;
    size_t alloc_sz = (total_bytes + 7) & ~(size_t)7;
    char* mem = obj - sk_string_header_size;
    if ((uintptr_t)mem < base + SK_GC_DATA_START ||
        (uintptr_t)mem + alloc_sz > base + SK_GC_BLOCK_SIZE) {
      return obj;
    }
    sk_gc_block_t* dst_blk = NULL;
    char* new_mem =
        sk_gc_evac_alloc_reg(alloc_sz, SK_GC_KIND_NOSCAN, dst_reg, &dst_blk);
    sk_gc_copy_obj_bytes(new_mem, mem, total_bytes, alloc_sz);
    char* new_obj = new_mem + sk_string_header_size;
    sk_gc_mark_evac_dest(dst_blk, new_mem, new_obj, alloc_sz);
    s->size = (uint32_t)-1;
    *(char**)obj = new_obj;
    *out_alloc_sz = alloc_sz;
    return new_obj;
  }
  if ((tag & 0x1) != 0) {
    return (char*)(tag & ~(uintptr_t)1);
  }
  SKIP_gc_type_t* ty = get_gc_type(obj);
  int is_arr = ty_is_array(ty);
  size_t left;
  size_t total_bytes;
  if (__builtin_expect(!is_arr, 1)) {
    left = offsetof(sk_class_inst_t, data);
    if (__builtin_expect((size_t)ty->m_userByteSize >
                             SK_GC_BLOCK_SIZE - SK_GC_DATA_START - left,
                         0)) {
      return obj;
    }
    total_bytes = left + (size_t)ty->m_userByteSize;
  } else {
    left = offsetof(sk_array_t, data);
    size_t elem_sz = (size_t)ty->m_userByteSize;
    size_t len = (size_t)skip_array_len(obj);
    size_t max_payload = SK_GC_BLOCK_SIZE - SK_GC_DATA_START - left;
    if (__builtin_expect(elem_sz > 0 && len > max_payload / elem_sz, 0)) {
      return obj;
    }
    total_bytes = left + elem_sz * len;
  }
  if (total_bytes < SK_GC_MIN_ALLOC) total_bytes = SK_GC_MIN_ALLOC;
  size_t alloc_sz = (total_bytes + 7) & ~(size_t)7;
  char* mem = obj - left;
  if ((uintptr_t)mem < base + SK_GC_DATA_START ||
      (uintptr_t)mem + alloc_sz > base + SK_GC_BLOCK_SIZE) {
    return obj;
  }
#ifdef SKIP64
  sk_gc_record_vtable(tag, is_arr);
#endif
  uint8_t dst_kind =
      ((ty->m_refsHintMask & 1) != 0) ? SK_GC_KIND_SCAN : SK_GC_KIND_NOSCAN;
  sk_gc_block_t* dst_blk = NULL;
  char* new_mem = sk_gc_evac_alloc_reg(alloc_sz, dst_kind, dst_reg, &dst_blk);
  sk_gc_copy_obj_bytes(new_mem, mem, total_bytes, alloc_sz);
  char* new_obj = new_mem + left;
  sk_gc_mark_evac_dest(dst_blk, new_mem, new_obj, alloc_sz);
  container_of(obj, sk_class_inst_t, data)->vtable =
      (void*)((uintptr_t)new_obj | 1);
  void (*move_hook)(void*, void*) =
      __atomic_load_n(&sk_gc_trace_move_hook, __ATOMIC_RELAXED);
  if (__builtin_expect(move_hook != NULL, 0)) {
    move_hook(obj, new_obj);
  }
  *out_alloc_sz = alloc_sz;
  if (dst_kind == SK_GC_KIND_SCAN) {
    sk_gc_mark_stack_push(scan_q, new_obj);
  }
  return new_obj;
}

static inline char* sk_gc_copy_forward_obj(sk_gc_mark_stack_t* scan_q,
                                           char* obj, uintptr_t base,
                                           sk_gc_region_t* dst_reg,
                                           size_t* out_alloc_sz) {
  uintptr_t tag = (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable);
  return sk_gc_copy_forward_obj_tag(scan_q, obj, base, tag, dst_reg,
                                    out_alloc_sz);
}

typedef struct {
  uintptr_t young_min;
  uintptr_t young_span;
  uintptr_t ylg_min;
  uintptr_t ylg_span;
#ifdef SKIP64
  const uint64_t* young_bitmap;
  uint32_t all_hi32;
  int all_has_hi32;
#endif
  const uintptr_t* young_set;
  size_t young_mask;
  uintptr_t last_entry;
  int pin_all;
  size_t evac_bytes;
  uint64_t evac_objs;
} sk_gc_minor_ctx_t;

// Look up a 64 KiB-aligned `base` in the minor GC's 2-bit `young_bitmap`
// (O(1) fast path on SKIP64) or compact `young_set` fallback.
// Returns `base | pinned`, or 0 if not a young block.
static inline uintptr_t sk_gc_find_young_entry(sk_gc_minor_ctx_t* mctx,
                                               uintptr_t base) {
#ifdef SKIP64
  const uint64_t* ymap = mctx->young_bitmap;
  if (__builtin_expect(ymap != NULL, 1)) {
    size_t bidx = (base - mctx->young_min) >> 16;
    uint32_t code = (uint32_t)((ymap[bidx >> 5] >> ((bidx & 31) << 1)) & 3u);
    if (code == 0) return 0;
    return base | (uintptr_t)(code >> 1);
  }
#endif
  uintptr_t cached = mctx->last_entry;
  if ((cached & ~SK_GC_BLOCK_MASK) == base) {
    return cached;
  }
  const uintptr_t* ys = mctx->young_set;
#ifdef SKIP32
  if (__builtin_expect(ys == NULL, 0)) {
    sk_gc_block_t* blk = sk_gc_find_block((const void*)base);
    if (blk == NULL || !blk->has_young) return 0;
    uintptr_t e = base | (uintptr_t)(blk->pinned & 1);
    mctx->last_entry = e;
    return e;
  }
#endif
  size_t mask = mctx->young_mask;
  size_t idx = sk_gc_ptr_hash(base >> 16) & mask;
  for (;;) {
    uintptr_t e = ys[idx];
    if (e == 0) return 0;
    if ((e & ~SK_GC_BLOCK_MASK) == base) {
      mctx->last_entry = e;
      return e;
    }
    idx = (idx + 1) & mask;
  }
}

__attribute__((noinline)) static void sk_gc_mark_pinned_young_slow(
    sk_gc_mark_stack_t* scan_q, char* obj, uintptr_t base, uintptr_t off) {
  // Pinned young block (or pin_all active): promote in place without moving.
  // On SKIP64, `mark_bits` is indexed by `obj`, so check it before
  // dereferencing the object header / vtable / gctype.
  sk_gc_block_t* blk = (sk_gc_block_t*)base;
#ifdef SKIP64
  size_t g = off >> 3;
  if (sk_bit_test(blk->mark_bits, g)) return;
#else
  (void)off;
#endif
  int is_str = 0;
  SKIP_gc_type_t* ty = NULL;
  size_t total_bytes = 0;
  char* mem = sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
  if ((uintptr_t)mem < base + SK_GC_DATA_START ||
      (uintptr_t)mem + total_bytes > base + SK_GC_BLOCK_SIZE) {
    return;
  }
#ifdef SKIP64
  if (!is_str && ty != NULL) {
    sk_gc_record_vtable(
        (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable),
        ty_is_array(ty));
  }
#else
  size_t g = ((uintptr_t)mem - base) >> 3;
  if (sk_bit_test(blk->mark_bits, g)) return;
#endif
  sk_bit_set(blk->mark_bits, g);
  sk_gc_mark_line_span(blk->young_line_bits, base, (uintptr_t)mem, total_bytes);
  if (blk->kind == SK_GC_KIND_SCAN && !is_str && ty != NULL &&
      (ty->m_refsHintMask & 1) != 0) {
    sk_gc_mark_stack_push(scan_q, obj);
  }
}

__attribute__((noinline)) static void sk_gc_mark_young_large_slow(
    sk_gc_mark_stack_t* scan_q, char* obj) {
  if (sk_is_tagged_int(obj)) return;
  sk_gc_large_t* lg = sk_gc_find_large_obj(obj);
  if (lg != NULL && lg->gen == SK_GC_GEN_YOUNG && !lg->marked) {
    lg->marked = 1;
    lg->obj_ptr = obj;
    int is_str = 0;
    SKIP_gc_type_t* ty = NULL;
    size_t total_bytes = 0;
    (void)sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
#ifdef SKIP64
    if (!is_str && ty != NULL) {
      sk_gc_record_vtable(
          (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable),
          ty_is_array(ty));
    }
#endif
    if (lg->kind == SK_GC_KIND_SCAN && !is_str && ty != NULL &&
        (ty->m_refsHintMask & 1) != 0) {
      sk_gc_mark_stack_push(scan_q, obj);
    }
  }
}

static inline char* sk_gc_evacuate_or_mark_entry(sk_gc_mark_stack_t* scan_q,
                                                 char* obj, uintptr_t entry,
                                                 sk_gc_minor_ctx_t* mctx) {
  uintptr_t base = entry & ~SK_GC_BLOCK_MASK;
  uintptr_t off = (uintptr_t)obj - base;
  if (__builtin_expect((off & 1) != 0 || off < SK_GC_DATA_START + sizeof(void*),
                       0)) {
    return obj;
  }

  if (__builtin_expect(!mctx->pin_all && (entry & 1) == 0, 1)) {
    uintptr_t tag =
        (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable);
    if ((tag & 0x3) == 0x1) {
      return (char*)(tag & ~(uintptr_t)1);
    }
    sk_gc_region_t* dst_reg =
        __builtin_expect(g_gc_heap.region_depth == 0, 1)
            ? &g_gc_heap.region_stack[0]
            : sk_gc_find_region(((sk_gc_block_t*)base)->region_id);
    size_t alloc_sz = 0;
    char* new_obj =
        sk_gc_copy_forward_obj_tag(scan_q, obj, base, tag, dst_reg, &alloc_sz);
    if (alloc_sz > 0) {
      dst_reg->old_bytes += alloc_sz;
      mctx->evac_bytes += alloc_sz;
      mctx->evac_objs++;
    }
    return new_obj;
  }

  sk_gc_mark_pinned_young_slow(scan_q, obj, base, off);
  return obj;
}

static char* sk_gc_evacuate_or_mark(sk_gc_mark_stack_t* scan_q, char* obj,
                                    sk_gc_minor_ctx_t* mctx) {
  if (obj == NULL || sk_is_tagged_int(obj)) return obj;
  uintptr_t addr = (uintptr_t)obj;
  if ((uintptr_t)(addr - mctx->young_min) < mctx->young_span) {
    uintptr_t entry = sk_gc_find_young_entry(mctx, addr & ~SK_GC_BLOCK_MASK);
    if (entry != 0) {
      return sk_gc_evacuate_or_mark_entry(scan_q, obj, entry, mctx);
    }
  }
  if (__builtin_expect((uintptr_t)(addr - mctx->ylg_min) < mctx->ylg_span, 0)) {
    sk_gc_mark_young_large_slow(scan_q, obj);
  }
  return obj;
}

static void sk_gc_scan_and_update_children(sk_gc_mark_stack_t* scan_q,
                                           char* obj, sk_gc_minor_ctx_t* mctx) {
  if (obj == NULL || sk_is_tagged_int(obj) || SKIP_is_string(obj)) return;
  SKIP_gc_type_t* ty = get_gc_type(obj);
  if (ty == NULL || (ty->m_refsHintMask & 1) == 0) return;
  uintptr_t ymin = mctx->young_min;
  uintptr_t yspan = mctx->young_span;
  uintptr_t lmin = mctx->ylg_min;
  uintptr_t lspan = mctx->ylg_span;
  if ((size_t)ty->m_userByteSize == sizeof(void*)) {
    const SkipInt* ref_mask = ty->m_refMask;
    if ((ref_mask[0] & 1) == 0) return;
    void** slots = (void**)obj;
    size_t len = skip_object_len(ty, obj);
    size_t i = 0;
#ifdef SKIP64
    uint32_t hi32 = mctx->all_hi32;
    int has_hi32 = mctx->all_has_hi32;
    for (; i + 8 <= len; i += 8) {
      if (i + 32 < len) {
        __builtin_prefetch(&slots[i + 32], 0, 1);
      }
      if (sk_gc_slots8_skip_hi32(&slots[i], hi32, has_hi32)) continue;
      for (size_t k = 0; k < 8; k++) {
        void** slot = &slots[i + k];
        void* child = *slot;
        uintptr_t addr = (uintptr_t)child;
        if ((uintptr_t)(addr - ymin) < yspan) {
          uintptr_t entry =
              sk_gc_find_young_entry(mctx, addr & ~SK_GC_BLOCK_MASK);
          if (entry != 0) {
            void* updated =
                sk_gc_evacuate_or_mark_entry(scan_q, (char*)child, entry, mctx);
            if (updated != child) {
              *slot = updated;
            }
          } else if (__builtin_expect((uintptr_t)(addr - lmin) < lspan, 0)) {
            sk_gc_mark_young_large_slow(scan_q, (char*)child);
          }
        } else if (__builtin_expect((uintptr_t)(addr - lmin) < lspan, 0)) {
          sk_gc_mark_young_large_slow(scan_q, (char*)child);
        }
      }
    }
#endif
    for (; i < len; i++) {
      void** slot = &slots[i];
      void* child = *slot;
      uintptr_t addr = (uintptr_t)child;
      if ((uintptr_t)(addr - ymin) < yspan) {
        uintptr_t entry =
            sk_gc_find_young_entry(mctx, addr & ~SK_GC_BLOCK_MASK);
        if (entry != 0) {
          void* updated =
              sk_gc_evacuate_or_mark_entry(scan_q, (char*)child, entry, mctx);
          if (updated != child) {
            *slot = updated;
          }
        } else if (__builtin_expect((uintptr_t)(addr - lmin) < lspan, 0)) {
          sk_gc_mark_young_large_slow(scan_q, (char*)child);
        }
      } else if (__builtin_expect((uintptr_t)(addr - lmin) < lspan, 0)) {
        sk_gc_mark_young_large_slow(scan_q, (char*)child);
      }
    }
    return;
  }
  SK_GC_FOR_EACH_REF_SLOT(obj, ty, slot, {
    void* child = *slot;
    uintptr_t addr = (uintptr_t)child;
    if ((uintptr_t)(addr - ymin) < yspan) {
      uintptr_t entry = sk_gc_find_young_entry(mctx, addr & ~SK_GC_BLOCK_MASK);
      if (entry != 0) {
        void* updated =
            sk_gc_evacuate_or_mark_entry(scan_q, (char*)child, entry, mctx);
        if (updated != child) {
          *slot = updated;
        }
      } else if (__builtin_expect((uintptr_t)(addr - lmin) < lspan, 0)) {
        sk_gc_mark_young_large_slow(scan_q, (char*)child);
      }
    } else if (__builtin_expect((uintptr_t)(addr - lmin) < lspan, 0)) {
      sk_gc_mark_young_large_slow(scan_q, (char*)child);
    }
  });
}

static void sk_gc_collect_minor_internal(void) {
  if (g_gc_heap.remset_overflow) {
    sk_gc_collect_major_internal();
    return;
  }
  uint64_t t_minor_start = g_gc_heap.stats_enabled ? sk_gc_now_ns() : 0;
  if (g_gc_heap.block_set_len > g_gc_heap.peak_blocks) {
    g_gc_heap.peak_blocks = g_gc_heap.block_set_len;
  }
  if (g_gc_heap.remset_list_len > g_gc_heap.peak_remset) {
    g_gc_heap.peak_remset = g_gc_heap.remset_list_len;
  }
  sk_gc_flush_cursors();

#ifdef SKIP64
  if (g_gc_heap.verify_wb) {
    sk_gc_verify_write_barriers();
  }
#endif

  sk_gc_minor_ctx_t mctx;
  uintptr_t young_min = 0;
  uintptr_t young_max = 0;
  uintptr_t ylg_min = 0;
  uintptr_t ylg_max = 0;
  size_t n_young = 0;
#ifdef SKIP64
  mctx.young_bitmap = NULL;
#endif
  mctx.young_set = NULL;
  mctx.young_mask = 0;
  mctx.last_entry = 0;
  mctx.pin_all = (g_gc_heap.pin_all_depth > 0);
  mctx.evac_bytes = 0;
  mctx.evac_objs = 0;

  // 1. Reset young block pin flags and compute exact [young_min, young_max)
  //    bounds. Defer zeroing `young_line_bits` and `mark_bits` until a block
  //    is actually pinned so non-pinned nursery blocks (~99%) never pay ~1 KiB
  //    of unused bitmap zeroing.
#ifdef SKIP64
  uint64_t stack_ymap[8];
  uint64_t* ymap = NULL;
  sk_gc_block_t** yvec = g_gc_heap.young_vec;
  n_young = g_gc_heap.young_vec_len;
  for (size_t i = 0; i < n_young; i++) {
    if (i + 8 < n_young) {
      __builtin_prefetch(yvec[i + 8], 1, 1);
    }
    sk_gc_block_t* blk = yvec[i];
    blk->pinned = 0;
    if (__builtin_expect(mctx.pin_all, 0)) {
      memset(blk->young_line_bits, 0, sizeof(blk->young_line_bits));
      memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
    }
    uintptr_t base = (uintptr_t)blk;
    if (young_min == 0 || base < young_min) young_min = base;
    if (base + SK_GC_BLOCK_SIZE > young_max) {
      young_max = base + SK_GC_BLOCK_SIZE;
    }
  }
  if (n_young > 0) {
    ymap = sk_gc_young_bitmap_alloc(young_min, young_max, stack_ymap);
    if (ymap != NULL) {
      uint64_t init_code = mctx.pin_all ? (uint64_t)3u : (uint64_t)1u;
      for (size_t i = 0; i < n_young; i++) {
        size_t bidx = ((uintptr_t)yvec[i] - young_min) >> 16;
        ymap[bidx >> 5] |= init_code << ((bidx & 31) << 1);
      }
      mctx.young_bitmap = ymap;
    }
  }
#else
  for (sk_gc_block_t* blk = g_gc_heap.young_blocks; blk != NULL;
       blk = blk->young_next) {
    blk->pinned = 0;
    n_young++;
    uintptr_t base = (uintptr_t)blk;
    if (young_min == 0 || base < young_min) young_min = base;
    if (base + SK_GC_BLOCK_SIZE > young_max) {
      young_max = base + SK_GC_BLOCK_SIZE;
    }
  }
#endif
  for (sk_gc_large_t* lg = g_gc_heap.young_large; lg != NULL;
       lg = lg->young_next) {
    lg->marked = 0;
    uintptr_t start = (uintptr_t)(lg + 1);
    if (ylg_min == 0 || start < ylg_min) ylg_min = start;
    if (start + lg->payload_size > ylg_max) {
      ylg_max = start + lg->payload_size;
    }
  }
  mctx.young_min = young_min;
  mctx.young_span = young_max - young_min;
  mctx.ylg_min = ylg_min;
  mctx.ylg_span = ylg_max - ylg_min;
#ifdef SKIP64
  {
    uintptr_t all_lo = mctx.young_span > 0 ? young_min : ylg_min;
    uintptr_t all_hi = mctx.young_span > 0 ? young_max : ylg_max;
    if (mctx.ylg_span > 0) {
      if (ylg_min < all_lo) all_lo = ylg_min;
      if (ylg_max > all_hi) all_hi = ylg_max;
    }
    mctx.all_has_hi32 = sk_gc_hi32_mode(all_lo, all_hi, &mctx.all_hi32);
  }
#endif

  // Choose storage for the compact `young_set` fallback (<= 50% load factor)
  // when `young_bitmap` is unavailable (SKIP32 or sparse >32 GiB span).
  uintptr_t stack_ys[256];
  uintptr_t* ys = NULL;
  size_t ycap = 0;
#ifdef SKIP64
  if (n_young > 0 && ymap == NULL) {
#else
  if (n_young > 0) {
#endif
    if (n_young <= 128) {
      ycap = 64;
      while (ycap < n_young * 2) ycap <<= 1;
      ys = stack_ys;
    }
#ifdef SKIP64
    else {
      ycap = 512;
      while (ycap < n_young * 2) ycap <<= 1;
      if (g_gc_heap.young_set_cap < ycap) {
        uintptr_t* nys = (uintptr_t*)sk_gc_sys_alloc(ycap * sizeof(uintptr_t));
        if (g_gc_heap.young_set != NULL) {
          sk_gc_sys_free(g_gc_heap.young_set,
                         g_gc_heap.young_set_cap * sizeof(uintptr_t));
        }
        g_gc_heap.young_set = nys;
        g_gc_heap.young_set_cap = ycap;
      }
      ys = g_gc_heap.young_set;
    }
#endif
  }

  // 2. Phase A: Scan ALL roots (native stack/registers, shadow stack, exn,
  //    pin_ring) and PIN every directly referenced young block before moving
  //    any object.
  sk_gc_mark_stack_t* root_stack = &g_gc_heap.mark_stack;
  sk_gc_mark_stack_init(root_stack, STACK_INIT_CAPACITY);
#ifdef SKIP64
  size_t pinned_prefix = sk_gc_push_roots_young(
      root_stack, young_min, young_max, ylg_min, ylg_max, ymap);
  size_t n_roots = root_stack->head;
  for (size_t i = pinned_prefix; i < n_roots; i++) {
    void* r = root_stack->data[i];
    uintptr_t addr = (uintptr_t)r;
    if ((uintptr_t)(addr - mctx.young_min) >= mctx.young_span) continue;
    sk_gc_block_t* blk = NULL;
    if (ymap != NULL) {
      size_t bidx = (addr - young_min) >> 16;
      if (((ymap[bidx >> 5] >> ((bidx & 31) << 1)) & 3u) != 0) {
        blk = (sk_gc_block_t*)(addr & ~SK_GC_BLOCK_MASK);
      }
    } else {
      blk = sk_gc_find_block(r);
      if (blk != NULL && !blk->has_young) blk = NULL;
    }
    if (blk != NULL) {
      sk_gc_pin_young_block(blk, ymap, young_min);
    }
  }
  if (n_young > 0 && ys != NULL) {
    size_t ymask = ycap - 1;
    memset(ys, 0, ycap * sizeof(uintptr_t));
    for (size_t i = 0; i < n_young; i++) {
      sk_gc_block_t* blk = yvec[i];
      uintptr_t base = (uintptr_t)blk;
      uintptr_t entry = base | (uintptr_t)(blk->pinned & 1);
      size_t idx = sk_gc_ptr_hash(base >> 16) & ymask;
      while (ys[idx] != 0) idx = (idx + 1) & ymask;
      ys[idx] = entry;
    }
    mctx.young_set = ys;
    mctx.young_mask = ymask;
  }
#else
  sk_gc_push_roots(root_stack);
  size_t n_roots = root_stack->head;
  for (size_t i = 0; i < n_roots; i++) {
    void* r = root_stack->data[i];
    if ((uintptr_t)((uintptr_t)r - mctx.young_min) >= mctx.young_span) continue;
    sk_gc_block_t* blk = sk_gc_find_block(r);
    if (blk != NULL && blk->has_young) {
      blk->pinned = 1;
    }
  }
  if (n_young > 0) {
    size_t ymask = ys != NULL ? (ycap - 1) : 0;
    if (ys != NULL) {
      memset(ys, 0, ycap * sizeof(uintptr_t));
    }
    for (sk_gc_block_t* blk = g_gc_heap.young_blocks; blk != NULL;
         blk = blk->young_next) {
      if (mctx.pin_all || blk->pinned) {
        memset(blk->young_line_bits, 0, sizeof(blk->young_line_bits));
        memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
      }
      if (ys != NULL) {
        uintptr_t base = (uintptr_t)blk;
        uintptr_t entry = base | (uintptr_t)(blk->pinned & 1);
        size_t idx = sk_gc_ptr_hash(base >> 16) & ymask;
        while (ys[idx] != 0) idx = (idx + 1) & ymask;
        ys[idx] = entry;
      }
    }
    mctx.young_set = ys;
    mctx.young_mask = ymask;
  }
#endif

  // Process `root_stack->data[0 .. n_roots - 1]` in place while
  // `sk_gc_evacuate_or_mark` appends surviving children starting at `n_roots`,
  // avoiding a per-minor-GC `sk_gc_sys_alloc` / `sk_gc_sys_free` round trip.
  // Re-index `root_stack->data[i]` on each iteration because pushes may grow
  // the buffer.
  sk_gc_minor_ctx_t pin_mctx = mctx;
  pin_mctx.pin_all = 1;
  for (size_t i = 0; i < n_roots; i++) {
    if (i + 4 < n_roots) {
      void* pr = root_stack->data[i + 4];
      if (pr != NULL) __builtin_prefetch((const char*)pr - 8, 0, 1);
    }
    void* r = root_stack->data[i];
    if (r != NULL) {
      (void)sk_gc_evacuate_or_mark(root_stack, (char*)r, &pin_mctx);
    }
  }
  size_t n_pushed = root_stack->head - n_roots;
  if (n_pushed > 0 && n_roots > 0) {
    for (size_t i = 0; i < n_pushed; i++) {
      root_stack->data[i] = root_stack->data[n_roots + i];
    }
  }
  root_stack->head = n_pushed;

  // 3. Phase B: Scan remembered-set OLD objects -> evacuate/mark YOUNG
  //    children and update their field slots in place. Once forwarding tags
  //    may be written into young objects, mark `sk_gc_in_collect = 2` so a
  //    mid-evacuation Wasm32 OOM cannot silently resume on half-forwarded
  //    objects via `SKIP_gc_restore_frame`.
  sk_gc_in_collect = 2;
  {
    void** rlist = g_gc_heap.remset_list;
    size_t rlen = g_gc_heap.remset_list_len;
    size_t rprime = rlen < 8 ? rlen : 8;
    for (size_t i = 0; i < rprime; i++) {
      const char* po = (const char*)rlist[i];
      __builtin_prefetch(po - 8, 0, 1);
      __builtin_prefetch(po + 24, 0, 1);
    }
    for (size_t i = 0; i < rlen; i++) {
      if (i + 8 < rlen) {
        const char* po = (const char*)rlist[i + 8];
        __builtin_prefetch(po - 8, 0, 1);
        __builtin_prefetch(po + 24, 0, 1);
      }
      char* owner = (char*)rlist[i];
      sk_gc_scan_and_update_children(root_stack, owner, &mctx);
    }
  }

  // 4. Phase C: Drain scan queue (pinned YOUNG objects, evacuated OLD objects,
  //    and surviving YOUNG large objects).
  while (root_stack->head > 0) {
    if (root_stack->head >= 4) {
      const char* po = (const char*)root_stack->data[root_stack->head - 4];
      __builtin_prefetch(po - 8, 0, 1);
      __builtin_prefetch(po + 24, 0, 1);
    }
    char* obj = (char*)sk_gc_mark_stack_pop(root_stack);
    sk_gc_scan_and_update_children(root_stack, obj, &mctx);
  }

  // 5. Sweep young blocks: non-pinned blocks were 100% evacuated -> recycle
  //    immediately in O(1); pinned blocks (~1%) promote surviving lines in
  //    place.
  size_t promoted_bytes = mctx.evac_bytes;
#ifdef SKIP64
  g_gc_heap.young_vec_len = 0;
  for (size_t yi = 0; yi < n_young; yi++) {
    if (yi + 8 < n_young) {
      __builtin_prefetch(yvec[yi + 8], 1, 1);
      __builtin_prefetch((const char*)yvec[yi + 8] +
                             offsetof(sk_gc_block_t, reg_prev),
                         1, 1);
    }
    sk_gc_block_t* blk = yvec[yi];
    blk->has_young = 0;
#else
  sk_gc_block_t* yblk = g_gc_heap.young_blocks;
  g_gc_heap.young_blocks = NULL;
  while (yblk != NULL) {
    sk_gc_block_t* blk = yblk;
    yblk = blk->young_next;
    blk->young_prev = NULL;
    blk->young_next = NULL;
    blk->has_young = 0;
#endif
    g_gc_heap.total_nursery_blocks++;
    if (!mctx.pin_all && !blk->pinned) {
      sk_gc_unlink_all_block(blk);
      sk_gc_block_set_remove(blk);
      sk_gc_recycle_or_free_block(blk);
      continue;
    }
    g_gc_heap.total_pinned_blocks++;
    size_t newly_promoted = sk_gc_count_lines(blk->young_line_bits);
    promoted_bytes += newly_promoted * SK_GC_LINE_SIZE;
    sk_gc_find_region(blk->region_id)->old_bytes +=
        newly_promoted * SK_GC_LINE_SIZE;
    for (size_t i = 0; i < SK_GC_LINE_WORDS; i++) {
      blk->old_line_bits[i] |= blk->young_line_bits[i];
    }
    blk->old_line_bits[0] |= SK_GC_HEADER_LINES_MASK;
    size_t occupied = sk_gc_count_lines(blk->old_line_bits);
    if (occupied <= SK_GC_FIRST_DATA_LINE) {
      sk_gc_unlink_all_block(blk);
      sk_gc_block_set_remove(blk);
      sk_gc_recycle_or_free_block(blk);
    } else {
      if (g_gc_heap.stress_mode) {
        sk_gc_poison_dead_lines(blk);
      }
      sk_gc_prune_alloc_bits(blk);
      size_t free_lines = SK_GC_LINES_PER_BLOCK - occupied;
      blk->next_scan_line = SK_GC_FIRST_DATA_LINE;
      if (free_lines >= SK_GC_RECYCLE_MIN_LINES) {
        sk_gc_reg_recyclable_push(sk_gc_find_region(blk->region_id), blk->kind,
                                  blk);
      }
    }
  }

  // 6. Sweep `young_large` in O(young_large) with O(1) hash removal.
  sk_gc_large_t* ylg = g_gc_heap.young_large;
  g_gc_heap.young_large = NULL;
  while (ylg != NULL) {
    sk_gc_large_t* lg = ylg;
    ylg = lg->young_next;
    lg->young_next = NULL;
    if (!lg->marked) {
      sk_gc_unlink_and_free_large(lg, 1);
    } else {
      lg->gen = SK_GC_GEN_OLD;
      promoted_bytes += lg->payload_size;
      sk_gc_find_region(lg->region_id)->old_bytes += lg->payload_size;
    }
  }

  sk_gc_remset_clear();
  g_gc_heap.young_min_addr = 0;
  g_gc_heap.young_max_addr = 0;
  g_gc_heap.young_span = 0;
  g_gc_heap.ylg_min_addr = 0;
  g_gc_heap.ylg_max_addr = 0;
  g_gc_heap.ylg_span = 0;
  void (*sweep_hook)(int (*)(const void*)) =
      __atomic_load_n(&sk_gc_trace_sweep_hook, __ATOMIC_RELAXED);
  if (__builtin_expect(sweep_hook != NULL, 0)) {
    sweep_hook(sk_gc_ptr_is_live);
  }
  sk_gc_in_collect = 1;
  g_gc_heap.young_bytes = 0;
  g_gc_heap.old_bytes_since_major += promoted_bytes;
  g_gc_heap.old_live_bytes += promoted_bytes;
  g_gc_heap.total_promoted_bytes += promoted_bytes;
  g_gc_heap.total_evac_objs += mctx.evac_objs;
  g_gc_heap.minor_collections++;
  if (g_gc_heap.stats_enabled) {
    g_gc_heap.minor_ns += sk_gc_now_ns() - t_minor_start;
  }

  if (!g_gc_heap.fixed_nursery) {
    size_t adaptive = g_gc_heap.old_live_bytes / 8;
    if (adaptive < g_gc_heap.min_nursery_budget) {
      adaptive = g_gc_heap.min_nursery_budget;
    }
    if (adaptive > g_gc_heap.max_nursery_budget) {
      adaptive = g_gc_heap.max_nursery_budget;
    }
    g_gc_heap.nursery_budget = adaptive;
  }

  if (g_gc_heap.old_bytes_since_major >= g_gc_heap.major_threshold ||
      (g_gc_heap.stress_mode && (g_gc_heap.minor_collections & 3) == 0)) {
    sk_gc_collect_major_internal();
  }
}

#ifdef SKIP64
// Cap `major_bitmap` at 32 GiB VA span (524,288 blocks * 1 bit = 64 KiB).
#define SK_GC_MAJOR_BMAP_MAX_SPAN ((size_t)32ULL * 1024 * 1024 * 1024)

static uint64_t* sk_gc_major_bitmap_alloc(uintptr_t bmin, uintptr_t bmax) {
  if (bmax <= bmin) return NULL;
  size_t span = (size_t)(bmax - bmin);
  if (span > SK_GC_MAJOR_BMAP_MAX_SPAN) return NULL;
  size_t n_blocks = span >> 16;
  size_t n_words = (n_blocks + 63) >> 6;
  if (n_words == 0) return NULL;
  if (n_words > g_gc_heap.major_bitmap_cap) {
    size_t cap =
        g_gc_heap.major_bitmap_cap > 0 ? g_gc_heap.major_bitmap_cap : 64;
    while (cap < n_words) cap <<= 1;
    uint64_t* nb = (uint64_t*)sk_gc_sys_alloc(cap * sizeof(uint64_t));
    if (g_gc_heap.major_bitmap != NULL) {
      sk_gc_sys_free(g_gc_heap.major_bitmap,
                     g_gc_heap.major_bitmap_cap * sizeof(uint64_t));
    }
    g_gc_heap.major_bitmap = nb;
    g_gc_heap.major_bitmap_cap = cap;
  }
  memset(g_gc_heap.major_bitmap, 0, n_words * sizeof(uint64_t));
  return g_gc_heap.major_bitmap;
}

static inline sk_gc_block_t* sk_gc_find_block_major(const sk_gc_heap_t* h,
                                                    const void* ptr,
                                                    const uint64_t* bmap,
                                                    uintptr_t bmin,
                                                    uintptr_t bspan,
                                                    sk_gc_block_t** last_blk) {
  if (__builtin_expect(bmap != NULL, 1)) {
    uintptr_t p = (uintptr_t)ptr;
    if ((uintptr_t)(p - bmin) >= bspan) return NULL;
    size_t bidx = (p - bmin) >> 16;
    if (((bmap[bidx >> 6] >> (bidx & 63)) & 1u) == 0) return NULL;
    return (sk_gc_block_t*)(p & ~SK_GC_BLOCK_MASK);
  }
  return sk_gc_find_block_cached(h, ptr, last_blk);
}

typedef struct {
  uint64_t* words[16];
  uint64_t masks[16];
} sk_gc_line_cache_t;

static inline void sk_gc_line_cache_mark(sk_gc_line_cache_t* lc,
                                         uint64_t bits[SK_GC_LINE_WORDS],
                                         uintptr_t base, uintptr_t start,
                                         size_t total_bytes, int is_atomic) {
  size_t l0 = (start - base) >> SK_GC_LINE_SHIFT;
  size_t l1 = (start + total_bytes - 1 - base) >> SK_GC_LINE_SHIFT;
  size_t w0 = l0 >> 6;
  size_t w1 = l1 >> 6;
  if (__builtin_expect(w0 == w1, 1)) {
    uint64_t m = (~0ULL << (l0 & 63)) & (~0ULL >> (63 - (l1 & 63)));
    uint64_t* wptr = &bits[w0];
    size_t slot = (((uintptr_t)wptr >> 3) ^ ((uintptr_t)wptr >> 16)) & 15u;
    if (lc->words[slot] == wptr) {
      lc->masks[slot] |= m;
      return;
    }
    if (lc->words[slot] != NULL) {
      if (is_atomic) {
        if ((__atomic_load_n(lc->words[slot], __ATOMIC_RELAXED) &
             lc->masks[slot]) != lc->masks[slot]) {
          __atomic_fetch_or(lc->words[slot], lc->masks[slot], __ATOMIC_RELAXED);
        }
      } else {
        *lc->words[slot] |= lc->masks[slot];
      }
    }
    lc->words[slot] = wptr;
    lc->masks[slot] = m;
    return;
  }
  if (is_atomic) {
    sk_gc_mark_line_span_atomic(bits, base, start, total_bytes);
  } else {
    sk_gc_mark_line_span(bits, base, start, total_bytes);
  }
}

static inline void sk_gc_line_cache_flush(sk_gc_line_cache_t* lc,
                                          int is_atomic) {
  for (size_t i = 0; i < 16; i++) {
    uint64_t* wptr = lc->words[i];
    if (wptr != NULL) {
      uint64_t m = lc->masks[i];
      if (is_atomic) {
        if ((__atomic_load_n(wptr, __ATOMIC_RELAXED) & m) != m) {
          __atomic_fetch_or(wptr, m, __ATOMIC_RELAXED);
        }
      } else {
        *wptr |= m;
      }
      lc->words[i] = NULL;
      lc->masks[i] = 0;
    }
  }
}

typedef struct {
  const sk_gc_heap_t* heap;
  const uint64_t* major_bitmap;
  uintptr_t block_min;
  uintptr_t block_span;
  uint32_t heap_hi32;
  int heap_has_hi32;
  void** roots;
  size_t* shared_idx;
  size_t frontier_end;
  size_t chunk_size;
  uintptr_t vt_4g[SK_GC_VT4G_MAX];
  uint32_t vt_4g_count;
  uintptr_t* arr_vts;
  size_t arr_vt_count;
  size_t arr_vt_cap;
} sk_gc_par_mark_job_t;

__attribute__((noinline)) static void sk_gc_par_record_vtable(
    sk_gc_par_mark_job_t* job, uintptr_t vt, int is_array) {
  if (vt == 0) return;
  if (is_array) {
    const sk_gc_heap_t* h = job->heap;
    if (h->arr_vt_set != NULL) {
      size_t mask = h->arr_vt_cap - 1;
      size_t idx = sk_gc_ptr_hash(vt >> 3) & mask;
      while (h->arr_vt_set[idx] != 0) {
        if (h->arr_vt_set[idx] == vt) return;
        idx = (idx + 1) & mask;
      }
    }
    for (size_t i = 0; i < job->arr_vt_count; i++) {
      if (job->arr_vts[i] == vt) return;
    }
    if (job->arr_vt_count >= job->arr_vt_cap) {
      size_t ncap = job->arr_vt_cap > 0 ? job->arr_vt_cap * 2 : 16;
      uintptr_t* next = (uintptr_t*)sk_gc_sys_alloc(ncap * sizeof(uintptr_t));
      if (job->arr_vts != NULL) {
        memcpy(next, job->arr_vts, job->arr_vt_count * sizeof(uintptr_t));
        sk_gc_sys_free(job->arr_vts, job->arr_vt_cap * sizeof(uintptr_t));
      }
      job->arr_vts = next;
      job->arr_vt_cap = ncap;
    }
    job->arr_vts[job->arr_vt_count++] = vt;
    return;
  }
  if (__builtin_expect((uint32_t)vt != 0, 1)) return;
  for (uint32_t i = 0; i < job->vt_4g_count; i++) {
    if (job->vt_4g[i] == vt) return;
  }
  if (job->vt_4g_count < SK_GC_VT4G_MAX) {
    job->vt_4g[job->vt_4g_count++] = vt;
  }
}

static void sk_gc_par_mark_run(sk_gc_par_mark_job_t* job,
                               sk_gc_mark_stack_t* persistent_stack) {
  const sk_gc_heap_t* h = job->heap;
  const uint64_t* bmap = job->major_bitmap;
  uintptr_t bmin = job->block_min;
  uintptr_t bspan = job->block_span;
  uint32_t heap_hi32 = job->heap_hi32;
  int heap_has_hi32 = job->heap_has_hi32;
  // Copy the persistent mark-stack header into a local variable so its
  // `data`/`head`/`cap` fields stay in registers and never false-share with
  // `g_gc_pool` state during parallel marking.
  sk_gc_mark_stack_t stack = *persistent_stack;
  sk_gc_mark_stack_init(&stack, STACK_INIT_CAPACITY);
  sk_gc_block_t* last_blk = NULL;
  sk_gc_line_cache_t lc;
  memset(&lc, 0, sizeof(lc));
  size_t chunk_size = job->chunk_size;
  for (;;) {
    size_t start =
        __atomic_fetch_add(job->shared_idx, chunk_size, __ATOMIC_RELAXED);
    if (start >= job->frontier_end) break;
    size_t end = start + chunk_size;
    if (end > job->frontier_end) end = job->frontier_end;
    for (size_t i = start; i < end; i++) {
      if (job->roots[i] != NULL && !sk_is_tagged_int(job->roots[i])) {
        sk_gc_mark_stack_push(&stack, job->roots[i]);
      }
    }
    while (stack.head > 0) {
      if (stack.head >= 4) {
        const char* po = (const char*)stack.data[stack.head - 4];
        __builtin_prefetch(po - 8, 0, 1);
      }
      char* obj = (char*)sk_gc_mark_stack_pop(&stack);
      if (__builtin_expect(obj == NULL || sk_is_tagged_int(obj), 0)) continue;
      sk_gc_block_t* blk =
          sk_gc_find_block_major(h, obj, bmap, bmin, bspan, &last_blk);
      if (blk != NULL) {
        uintptr_t base = (uintptr_t)blk;
        uintptr_t off = (uintptr_t)obj - base;
        if (off < SK_GC_DATA_START + sizeof(void*)) continue;
        size_t g = off >> 3;
        uint64_t gbit = (uint64_t)1 << (g & 63);
        if (__atomic_load_n(&blk->mark_bits[g >> 6], __ATOMIC_RELAXED) & gbit) {
          continue;
        }
        int is_str = 0;
        SKIP_gc_type_t* ty = NULL;
        size_t total_bytes = 0;
        char* mem = sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
        if ((uintptr_t)mem < base + SK_GC_DATA_START ||
            (uintptr_t)mem + total_bytes > base + SK_GC_BLOCK_SIZE) {
          continue;
        }
        if (__atomic_fetch_or(&blk->mark_bits[g >> 6], gbit, __ATOMIC_RELAXED) &
            gbit) {
          continue;
        }
        if (!is_str && ty != NULL) {
          uintptr_t vt =
              (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable);
          int is_arr = ty_is_array(ty);
          if (__builtin_expect(is_arr || (vt != 0 && (uint32_t)vt == 0), 0)) {
            sk_gc_par_record_vtable(job, vt, is_arr);
          }
        }
        sk_gc_line_cache_mark(&lc, blk->old_line_bits, base, (uintptr_t)mem,
                              total_bytes, 1);
        if (blk->kind == SK_GC_KIND_SCAN && !is_str) {
          sk_gc_push_obj_children_ex(h, &stack, obj, ty, heap_hi32,
                                     heap_has_hi32);
        }
        continue;
      }
      if (h->large_set_len > 0) {
        sk_gc_large_t* lg = sk_gc_find_large_obj_in(h, obj);
        if (lg != NULL && __atomic_load_n(&lg->marked, __ATOMIC_RELAXED) == 0 &&
            __atomic_exchange_n(&lg->marked, 1, __ATOMIC_RELAXED) == 0) {
          lg->obj_ptr = obj;
          int is_str = 0;
          SKIP_gc_type_t* ty = NULL;
          size_t total_bytes = 0;
          (void)sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
          if (!is_str && ty != NULL) {
            uintptr_t vt =
                (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable);
            int is_arr = ty_is_array(ty);
            if (__builtin_expect(is_arr || (vt != 0 && (uint32_t)vt == 0), 0)) {
              sk_gc_par_record_vtable(job, vt, is_arr);
            }
          }
          if (lg->kind == SK_GC_KIND_SCAN && !is_str) {
            sk_gc_push_obj_children_ex(h, &stack, obj, ty, heap_hi32,
                                       heap_has_hi32);
          }
        }
      }
    }
  }
  sk_gc_line_cache_flush(&lc, 1);
  *persistent_stack = stack;
}

typedef struct {
  sk_gc_block_t** blocks;
  size_t start;
  size_t end;
  int stress_mode;
} sk_gc_par_sweep_job_t;

static void sk_gc_par_clear_run(sk_gc_par_sweep_job_t* job) {
  sk_gc_block_t** blocks = job->blocks;
  size_t end = job->end;
  for (size_t i = job->start; i < end; i++) {
    if (i + 4 < end) {
      sk_gc_block_t* nb = blocks[i + 4];
      __builtin_prefetch(nb, 1, 1);
      __builtin_prefetch(nb->old_line_bits, 1, 1);
      __builtin_prefetch(nb->mark_bits, 1, 1);
    }
    sk_gc_block_t* blk = blocks[i];
    blk->live_count = 0;
    blk->has_young = 0;
    blk->young_prev = NULL;
    blk->young_next = NULL;
    blk->in_recyclable = 0;
    blk->prev = NULL;
    blk->next = NULL;
    blk->next_scan_line = SK_GC_FIRST_DATA_LINE;
    memset(blk->old_line_bits, 0, sizeof(blk->old_line_bits));
    blk->old_line_bits[0] = SK_GC_HEADER_LINES_MASK;
    memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
  }
}

static void sk_gc_par_sweep_run(sk_gc_par_sweep_job_t* job) {
  sk_gc_block_t** blocks = job->blocks;
  size_t end = job->end;
  for (size_t i = job->start; i < end; i++) {
    if (i + 4 < end) {
      sk_gc_block_t* nb = blocks[i + 4];
      __builtin_prefetch(nb->old_line_bits, 0, 1);
      __builtin_prefetch(nb->mark_bits, 0, 1);
      __builtin_prefetch(nb->alloc_bits, 1, 1);
    }
    sk_gc_block_t* blk = blocks[i];
    size_t occupied = sk_gc_count_lines(blk->old_line_bits);
    blk->live_count = (uint32_t)occupied;
    if (occupied > SK_GC_FIRST_DATA_LINE) {
      sk_gc_prune_alloc_bits(blk);
      if (job->stress_mode) {
        sk_gc_poison_dead_lines(blk);
      }
    }
  }
}

#define SK_GC_PAR_MAX_THREADS 16U
#define SK_GC_POOL_MAX_WORKERS (SK_GC_PAR_MAX_THREADS - 1U)
#define SK_GC_POOL_MARK_STACK_KEEP_CAP 65536U

typedef enum {
  SK_GC_POOL_TASK_NONE = 0,
  SK_GC_POOL_TASK_CLEAR = 1,
  SK_GC_POOL_TASK_MARK = 2,
  SK_GC_POOL_TASK_SWEEP = 3,
} sk_gc_pool_task_kind_t;

typedef struct {
  pthread_mutex_t dispatch_mu;
  pthread_mutex_t mu;
  pthread_cond_t work_cv;
  pthread_cond_t done_cv;
  pthread_t threads[SK_GC_POOL_MAX_WORKERS];
  uint64_t worker_init_gen[SK_GC_POOL_MAX_WORKERS];
  uint32_t worker_count;
  uint64_t generation;
  uint32_t active_workers;
  uint32_t remaining;
  sk_gc_pool_task_kind_t task_kind;
  sk_gc_par_mark_job_t* mark_jobs;
  sk_gc_par_sweep_job_t* sweep_jobs;
  sk_gc_mark_stack_t main_mark_stack;
  int shutting_down;
  int atexit_done;
} sk_gc_pool_t;

static sk_gc_pool_t g_gc_pool = {
    .dispatch_mu = PTHREAD_MUTEX_INITIALIZER,
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .work_cv = PTHREAD_COND_INITIALIZER,
    .done_cv = PTHREAD_COND_INITIALIZER,
};

static void* sk_gc_pool_worker_main(void* arg) {
  uint32_t id = (uint32_t)(uintptr_t)arg;
  sk_gc_mark_stack_t mark_stack = {NULL, 0, 0};

  pthread_mutex_lock(&g_gc_pool.mu);
  uint64_t seen_gen = g_gc_pool.worker_init_gen[id];
  for (;;) {
    while (!g_gc_pool.shutting_down && g_gc_pool.generation == seen_gen) {
      pthread_cond_wait(&g_gc_pool.work_cv, &g_gc_pool.mu);
    }
    if (g_gc_pool.shutting_down) {
      pthread_mutex_unlock(&g_gc_pool.mu);
      break;
    }
    seen_gen = g_gc_pool.generation;
    if (id >= g_gc_pool.active_workers) {
      continue;
    }
    sk_gc_pool_task_kind_t kind = g_gc_pool.task_kind;
    sk_gc_par_mark_job_t* mjob =
        (kind == SK_GC_POOL_TASK_MARK) ? &g_gc_pool.mark_jobs[id] : NULL;
    sk_gc_par_sweep_job_t* sjob =
        (kind == SK_GC_POOL_TASK_CLEAR || kind == SK_GC_POOL_TASK_SWEEP)
            ? &g_gc_pool.sweep_jobs[id]
            : NULL;
    pthread_mutex_unlock(&g_gc_pool.mu);

    if (kind == SK_GC_POOL_TASK_CLEAR) {
      sk_gc_par_clear_run(sjob);
    } else if (kind == SK_GC_POOL_TASK_MARK) {
      sk_gc_par_mark_run(mjob, &mark_stack);
      if (mark_stack.cap > SK_GC_POOL_MARK_STACK_KEEP_CAP) {
        sk_gc_mark_stack_free(&mark_stack);
      }
    } else if (kind == SK_GC_POOL_TASK_SWEEP) {
      sk_gc_par_sweep_run(sjob);
    }

    pthread_mutex_lock(&g_gc_pool.mu);
    if (--g_gc_pool.remaining == 0) {
      pthread_cond_signal(&g_gc_pool.done_cv);
    }
  }
  sk_gc_mark_stack_free(&mark_stack);
  return NULL;
}

static void sk_gc_pool_atfork_prepare(void) {
  pthread_mutex_lock(&g_gc_pool.dispatch_mu);
  pthread_mutex_lock(&g_gc_pool.mu);
}

static void sk_gc_pool_atfork_parent(void) {
  pthread_mutex_unlock(&g_gc_pool.mu);
  pthread_mutex_unlock(&g_gc_pool.dispatch_mu);
}

static void sk_gc_pool_atfork_child(void) {
  // Worker threads do not survive `fork()`; reset pool state so the child
  // lazily spawns its own workers on its next parallel major GC.
  (void)pthread_mutex_init(&g_gc_pool.mu, NULL);
  (void)pthread_cond_init(&g_gc_pool.work_cv, NULL);
  (void)pthread_cond_init(&g_gc_pool.done_cv, NULL);
  g_gc_pool.worker_count = 0;
  g_gc_pool.generation = 0;
  g_gc_pool.active_workers = 0;
  g_gc_pool.remaining = 0;
  g_gc_pool.task_kind = SK_GC_POOL_TASK_NONE;
  g_gc_pool.mark_jobs = NULL;
  g_gc_pool.sweep_jobs = NULL;
  g_gc_pool.shutting_down = 0;
  g_gc_pool.atexit_done = 0;
  (void)pthread_mutex_init(&g_gc_pool.dispatch_mu, NULL);
}

static void sk_gc_pool_shutdown(void) {
  if (pthread_mutex_trylock(&g_gc_pool.dispatch_mu) != 0) {
    // A parallel GC is active during `exit()` (e.g., OOM); skip joining to
    // avoid deadlocking and let process teardown reap worker threads.
    return;
  }
  pthread_mutex_lock(&g_gc_pool.mu);
  g_gc_pool.atexit_done = 1;
  g_gc_pool.shutting_down = 1;
  uint32_t n = g_gc_pool.worker_count;
  if (n > 0) {
    pthread_cond_broadcast(&g_gc_pool.work_cv);
  }
  pthread_mutex_unlock(&g_gc_pool.mu);

  for (uint32_t i = 0; i < n; i++) {
    (void)pthread_join(g_gc_pool.threads[i], NULL);
  }

  pthread_mutex_lock(&g_gc_pool.mu);
  g_gc_pool.worker_count = 0;
  g_gc_pool.shutting_down = 0;
  pthread_mutex_unlock(&g_gc_pool.mu);

  sk_gc_mark_stack_free(&g_gc_pool.main_mark_stack);
  pthread_mutex_unlock(&g_gc_pool.dispatch_mu);
}

// Lazily grow the persistent worker pool up to `needed` workers while holding
// `g_gc_pool.mu`. Returns the number of workers available to run (`<= needed`).
static uint32_t sk_gc_pool_ensure_workers_locked(uint32_t needed) {
  if (needed > SK_GC_POOL_MAX_WORKERS) needed = SK_GC_POOL_MAX_WORKERS;
  if (g_gc_pool.worker_count < needed) {
    // Mask asynchronous signals before spawning persistent GC workers so
    // parked pool threads never intercept process-directed signals (SIGINT,
    // SIGALRM, SIGCHLD, SIGUSR1, ...) meant for application threads.
    sigset_t block_set;
    sigset_t saved_set;
    sigfillset(&block_set);
    sigdelset(&block_set, SIGSEGV);
    sigdelset(&block_set, SIGBUS);
    sigdelset(&block_set, SIGFPE);
    sigdelset(&block_set, SIGILL);
    sigdelset(&block_set, SIGABRT);
#ifdef SIGTRAP
    sigdelset(&block_set, SIGTRAP);
#endif
#ifdef SIGSYS
    sigdelset(&block_set, SIGSYS);
#endif
    int mask_ok = (pthread_sigmask(SIG_SETMASK, &block_set, &saved_set) == 0);
    while (g_gc_pool.worker_count < needed) {
      uint32_t id = g_gc_pool.worker_count;
      g_gc_pool.worker_init_gen[id] = g_gc_pool.generation;
      if (pthread_create(&g_gc_pool.threads[id], NULL, sk_gc_pool_worker_main,
                         (void*)(uintptr_t)id) != 0) {
        break;
      }
      g_gc_pool.worker_count++;
    }
    if (mask_ok) {
      (void)pthread_sigmask(SIG_SETMASK, &saved_set, NULL);
    }
  }
  return g_gc_pool.worker_count < needed ? g_gc_pool.worker_count : needed;
}

static void sk_gc_pool_dispatch_mark(sk_gc_par_mark_job_t* jobs, uint32_t nt) {
  if (nt <= 1) {
    if (nt == 1) {
      sk_gc_mark_stack_t local = {NULL, 0, 0};
      sk_gc_par_mark_run(&jobs[0], &local);
      sk_gc_mark_stack_free(&local);
    }
    return;
  }
  pthread_once(&g_gc_sync_once, sk_gc_sync_init);
  if (pthread_mutex_trylock(&g_gc_pool.dispatch_mu) != 0) {
    sk_gc_mark_stack_t local = {NULL, 0, 0};
    sk_gc_par_mark_run(&jobs[0], &local);
    sk_gc_mark_stack_free(&local);
    return;
  }

  pthread_mutex_lock(&g_gc_pool.mu);
  if (g_gc_pool.atexit_done || g_gc_pool.shutting_down) {
    pthread_mutex_unlock(&g_gc_pool.mu);
    pthread_mutex_unlock(&g_gc_pool.dispatch_mu);
    sk_gc_mark_stack_t local = {NULL, 0, 0};
    sk_gc_par_mark_run(&jobs[0], &local);
    sk_gc_mark_stack_free(&local);
    return;
  }

  uint32_t run_workers = sk_gc_pool_ensure_workers_locked(nt - 1);
  if (run_workers > 0) {
    g_gc_pool.task_kind = SK_GC_POOL_TASK_MARK;
    g_gc_pool.mark_jobs = &jobs[1];
    g_gc_pool.sweep_jobs = NULL;
    g_gc_pool.active_workers = run_workers;
    g_gc_pool.remaining = run_workers;
    g_gc_pool.generation++;
    pthread_cond_broadcast(&g_gc_pool.work_cv);
  }
  pthread_mutex_unlock(&g_gc_pool.mu);

  sk_gc_par_mark_run(&jobs[0], &g_gc_pool.main_mark_stack);
  if (g_gc_pool.main_mark_stack.cap > SK_GC_POOL_MARK_STACK_KEEP_CAP) {
    sk_gc_mark_stack_free(&g_gc_pool.main_mark_stack);
  }

  if (run_workers > 0) {
    pthread_mutex_lock(&g_gc_pool.mu);
    while (g_gc_pool.remaining > 0) {
      pthread_cond_wait(&g_gc_pool.done_cv, &g_gc_pool.mu);
    }
    g_gc_pool.task_kind = SK_GC_POOL_TASK_NONE;
    g_gc_pool.mark_jobs = NULL;
    g_gc_pool.active_workers = 0;
    pthread_mutex_unlock(&g_gc_pool.mu);
  }
  pthread_mutex_unlock(&g_gc_pool.dispatch_mu);
}

static void sk_gc_pool_dispatch_blocks(sk_gc_par_sweep_job_t* jobs, uint32_t nt,
                                       sk_gc_pool_task_kind_t kind) {
  void (*run_fn)(sk_gc_par_sweep_job_t*) = (kind == SK_GC_POOL_TASK_CLEAR)
                                               ? sk_gc_par_clear_run
                                               : sk_gc_par_sweep_run;
  if (nt <= 1) {
    if (nt == 1) {
      run_fn(&jobs[0]);
    }
    return;
  }
  pthread_once(&g_gc_sync_once, sk_gc_sync_init);
  if (pthread_mutex_trylock(&g_gc_pool.dispatch_mu) != 0) {
    for (uint32_t t = 0; t < nt; t++) {
      run_fn(&jobs[t]);
    }
    return;
  }

  pthread_mutex_lock(&g_gc_pool.mu);
  if (g_gc_pool.atexit_done || g_gc_pool.shutting_down) {
    pthread_mutex_unlock(&g_gc_pool.mu);
    pthread_mutex_unlock(&g_gc_pool.dispatch_mu);
    for (uint32_t t = 0; t < nt; t++) {
      run_fn(&jobs[t]);
    }
    return;
  }

  uint32_t run_workers = sk_gc_pool_ensure_workers_locked(nt - 1);
  if (run_workers > 0) {
    g_gc_pool.task_kind = kind;
    g_gc_pool.mark_jobs = NULL;
    g_gc_pool.sweep_jobs = &jobs[1];
    g_gc_pool.active_workers = run_workers;
    g_gc_pool.remaining = run_workers;
    g_gc_pool.generation++;
    pthread_cond_broadcast(&g_gc_pool.work_cv);
  }
  pthread_mutex_unlock(&g_gc_pool.mu);

  run_fn(&jobs[0]);
  for (uint32_t t = run_workers + 1; t < nt; t++) {
    run_fn(&jobs[t]);
  }

  if (run_workers > 0) {
    pthread_mutex_lock(&g_gc_pool.mu);
    while (g_gc_pool.remaining > 0) {
      pthread_cond_wait(&g_gc_pool.done_cv, &g_gc_pool.mu);
    }
    g_gc_pool.task_kind = SK_GC_POOL_TASK_NONE;
    g_gc_pool.sweep_jobs = NULL;
    g_gc_pool.active_workers = 0;
    pthread_mutex_unlock(&g_gc_pool.mu);
  }
  pthread_mutex_unlock(&g_gc_pool.dispatch_mu);
}
#endif

static void sk_gc_collect_major_internal(void) {
#ifdef SKIP64
  uint64_t t_major_start = g_gc_heap.stats_enabled ? sk_gc_now_ns() : 0;
  if (g_gc_heap.block_set_len > g_gc_heap.peak_blocks) {
    g_gc_heap.peak_blocks = g_gc_heap.block_set_len;
  }
#endif
  sk_gc_flush_cursors();
  // Pre-allocate mark stack BEFORE clearing region recyclable lists,
  // `old_bytes`, or block bitmaps so an immediate OOM leaves the heap and
  // region metadata completely intact. Once Step 1 starts clearing state,
  // mark `sk_gc_in_collect = 2` so SKIP_gc_restore_frame will not silently
  // resume a corrupted Wasm32 heap if a mid-collection OOM throws.
  sk_gc_mark_stack_t* stack = &g_gc_heap.mark_stack;
  sk_gc_mark_stack_init(stack, STACK_INIT_CAPACITY);
  sk_gc_in_collect = 2;

  for (uint32_t d = 0; d <= g_gc_heap.region_depth; d++) {
    g_gc_heap.region_stack[d].recyclable[0] = NULL;
    g_gc_heap.region_stack[d].recyclable[1] = NULL;
    g_gc_heap.region_stack[d].evac_blk[0] = NULL;
    g_gc_heap.region_stack[d].evac_blk[1] = NULL;
    g_gc_heap.region_stack[d].evac_ptr[0] = NULL;
    g_gc_heap.region_stack[d].evac_ptr[1] = NULL;
    g_gc_heap.region_stack[d].evac_end[0] = NULL;
    g_gc_heap.region_stack[d].evac_end[1] = NULL;
    g_gc_heap.region_stack[d].old_bytes = 0;
  }

  g_gc_heap.young_blocks = NULL;
#ifdef SKIP64
  g_gc_heap.young_vec_len = 0;
#endif
  g_gc_heap.young_large = NULL;
  g_gc_heap.young_min_addr = 0;
  g_gc_heap.young_max_addr = 0;
  g_gc_heap.young_span = 0;
  g_gc_heap.ylg_min_addr = 0;
  g_gc_heap.ylg_max_addr = 0;
  g_gc_heap.ylg_span = 0;

  // 1. Clear all mark_bits and line_bits across the entire heap. On SKIP64
  //    with large heaps (>= 512 blocks = 32 MiB) and gc_threads > 1, build the
  //    flat block array once and reuse it for both parallel clear and parallel
  //    sweep.
#ifdef SKIP64
  uintptr_t bmin = g_gc_heap.block_min_addr;
  uintptr_t bmax = g_gc_heap.block_max_addr;
  uintptr_t bspan = g_gc_heap.block_set_len > 0 ? (bmax - bmin) : 0;
  uint64_t* major_bmap =
      g_gc_heap.block_set_len > 0 ? sk_gc_major_bitmap_alloc(bmin, bmax) : NULL;
  uint32_t heap_hi32 = 0;
  int heap_has_hi32 = 0;
  {
    int has_blk = (g_gc_heap.block_set_len > 0 && bmax > bmin);
    int has_lg = (g_gc_heap.large_set_len > 0 &&
                  g_gc_heap.large_max_addr > g_gc_heap.large_min_addr);
    uintptr_t all_lo = has_blk ? bmin : g_gc_heap.large_min_addr;
    uintptr_t all_hi = has_blk ? bmax : g_gc_heap.large_max_addr;
    if (has_lg) {
      if (g_gc_heap.large_min_addr < all_lo) all_lo = g_gc_heap.large_min_addr;
      if (g_gc_heap.large_max_addr > all_hi) all_hi = g_gc_heap.large_max_addr;
    }
    if (has_blk || has_lg) {
      heap_has_hi32 = sk_gc_hi32_mode(all_lo, all_hi, &heap_hi32);
    }
  }
  int use_parallel = g_gc_heap.gc_threads > 1 && g_gc_heap.block_set_len >= 512;
  sk_gc_block_t** par_blocks = NULL;
  size_t par_nblk = 0;
  size_t par_k = 0;
  if (use_parallel) {
    par_nblk = g_gc_heap.block_set_len;
    par_blocks =
        (sk_gc_block_t**)sk_gc_sys_alloc(par_nblk * sizeof(sk_gc_block_t*));
    for (sk_gc_block_t* blk = g_gc_heap.all_blocks;
         blk != NULL && par_k < par_nblk; blk = blk->all_next) {
      par_blocks[par_k++] = blk;
      if (major_bmap != NULL) {
        size_t bidx = ((uintptr_t)blk - bmin) >> 16;
        major_bmap[bidx >> 6] |= (uint64_t)1 << (bidx & 63);
      }
    }
    uint32_t nt = g_gc_heap.gc_threads;
    if (nt > par_k) nt = (uint32_t)par_k;
    if (nt > SK_GC_PAR_MAX_THREADS) nt = SK_GC_PAR_MAX_THREADS;
    sk_gc_par_sweep_job_t cjobs[SK_GC_PAR_MAX_THREADS];
    for (uint32_t t = 0; t < nt; t++) {
      cjobs[t].blocks = par_blocks;
      cjobs[t].start = (par_k * t) / nt;
      cjobs[t].end = (par_k * (t + 1)) / nt;
      cjobs[t].stress_mode = 0;
    }
    sk_gc_pool_dispatch_blocks(cjobs, nt, SK_GC_POOL_TASK_CLEAR);
  } else
#endif
  {
    for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;
         blk = blk->all_next) {
#ifdef SKIP64
      if (major_bmap != NULL) {
        size_t bidx = ((uintptr_t)blk - bmin) >> 16;
        major_bmap[bidx >> 6] |= (uint64_t)1 << (bidx & 63);
      }
#endif
      blk->live_count = 0;
      blk->has_young = 0;
      blk->young_prev = NULL;
      blk->young_next = NULL;
      blk->in_recyclable = 0;
      blk->prev = NULL;
      blk->next = NULL;
      blk->next_scan_line = SK_GC_FIRST_DATA_LINE;
      memset(blk->old_line_bits, 0, sizeof(blk->old_line_bits));
      blk->old_line_bits[0] = SK_GC_HEADER_LINES_MASK;
      memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
    }
  }
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
    lg->marked = 0;
    lg->young_next = NULL;
  }

  // 2. Full mark from shadow stack + in-flight exception root.
  //    On SKIP64 with large heaps (>= 512 blocks = 32 MiB) and gc_threads > 1,
  //    expand a breadth-first frontier across all roots serially, then drain
  //    it in parallel across Pthreads with dynamic atomic chunk stealing.
  sk_gc_push_roots(stack);

  sk_gc_block_t* last_blk = NULL;
#ifdef SKIP64
  sk_gc_line_cache_t serial_lc;
  memset(&serial_lc, 0, sizeof(serial_lc));
  size_t bfs_idx = 0;
  const size_t bfs_budget = 1024;
  int use_bfs = use_parallel;
  for (;;) {
    char* obj;
    if (use_bfs) {
      if (bfs_idx >= stack->head) break;
      if (bfs_idx >= bfs_budget) {
        if (stack->head - bfs_idx > 1) break;
        // Single-item frontier (e.g. linear chain): finish serially in O(1)
        // stack space without spawning a 1-thread atomic worker.
        stack->data[0] = stack->data[bfs_idx];
        stack->head = 1;
        use_bfs = 0;
        obj = (char*)sk_gc_mark_stack_pop(stack);
      } else {
        obj = (char*)stack->data[bfs_idx++];
      }
    } else {
      if (stack->head == 0) break;
      if (stack->head >= 4) {
        const char* po = (const char*)stack->data[stack->head - 4];
        __builtin_prefetch(po - 8, 0, 1);
      }
      obj = (char*)sk_gc_mark_stack_pop(stack);
    }
#else
  while (stack->head > 0) {
    char* obj = (char*)sk_gc_mark_stack_pop(stack);
#endif
    if (__builtin_expect(obj == NULL || sk_is_tagged_int(obj), 0)) continue;

#ifdef SKIP64
    sk_gc_block_t* blk = sk_gc_find_block_major(
        &g_gc_heap, obj, major_bmap, bmin, bspan, &last_blk);
#else
    sk_gc_block_t* blk = sk_gc_find_block_cached(&g_gc_heap, obj, &last_blk);
#endif
    if (blk != NULL) {
      uintptr_t base = (uintptr_t)blk;
      uintptr_t off = (uintptr_t)obj - base;
      if (off < SK_GC_DATA_START + sizeof(void*)) continue;
#ifdef SKIP64
      size_t g = off >> 3;
      if (sk_bit_test(blk->mark_bits, g)) continue;
#endif
      int is_str = 0;
      SKIP_gc_type_t* ty = NULL;
      size_t total_bytes = 0;
      char* mem = sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
      if ((uintptr_t)mem < base + SK_GC_DATA_START ||
          (uintptr_t)mem + total_bytes > base + SK_GC_BLOCK_SIZE) {
        continue;
      }
#ifdef SKIP64
      if (!is_str && ty != NULL) {
        sk_gc_record_vtable(
            (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable),
            ty_is_array(ty));
      }
#else
      size_t g = ((uintptr_t)mem - base) >> 3;
      if (sk_bit_test(blk->mark_bits, g)) continue;
#endif
      sk_bit_set(blk->mark_bits, g);
#ifdef SKIP64
      sk_gc_line_cache_mark(&serial_lc, blk->old_line_bits, base,
                            (uintptr_t)mem, total_bytes, 0);
#else
      sk_gc_mark_line_span(blk->old_line_bits, base, (uintptr_t)mem,
                           total_bytes);
#endif
      blk->live_count++;
      if (blk->kind == SK_GC_KIND_SCAN && !is_str) {
#ifdef SKIP64
        sk_gc_push_obj_children_ex(&g_gc_heap, stack, obj, ty, heap_hi32,
                                   heap_has_hi32);
#else
        sk_gc_push_obj_children_ex(&g_gc_heap, stack, obj, ty, 0, 0);
#endif
      }
      continue;
    }

    if (g_gc_heap.large_set_len > 0) {
      sk_gc_large_t* lg = sk_gc_find_large_obj(obj);
      if (lg != NULL && !lg->marked) {
        lg->marked = 1;
        lg->obj_ptr = obj;
        int is_str = 0;
        SKIP_gc_type_t* ty = NULL;
        size_t total_bytes = 0;
        (void)sk_gc_obj_mem_and_size(obj, &is_str, &ty, &total_bytes);
#ifdef SKIP64
        if (!is_str && ty != NULL) {
          sk_gc_record_vtable(
              (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable),
              ty_is_array(ty));
        }
#endif
        if (lg->kind == SK_GC_KIND_SCAN && !is_str) {
#ifdef SKIP64
          sk_gc_push_obj_children_ex(&g_gc_heap, stack, obj, ty, heap_hi32,
                                     heap_has_hi32);
#else
          sk_gc_push_obj_children_ex(&g_gc_heap, stack, obj, ty, 0, 0);
#endif
        }
      }
    }
  }

#ifdef SKIP64
  sk_gc_line_cache_flush(&serial_lc, 0);
  if (use_bfs && bfs_idx < stack->head) {
    size_t frontier_end = stack->head;
    size_t frontier_n = frontier_end - bfs_idx;
    size_t shared_idx = bfs_idx;
    uint32_t nt = g_gc_heap.gc_threads;
    if (nt > frontier_n) nt = (uint32_t)frontier_n;
    if (nt > SK_GC_PAR_MAX_THREADS) nt = SK_GC_PAR_MAX_THREADS;
    size_t chunk_size = frontier_n / ((size_t)nt * 8);
    if (chunk_size < 1) chunk_size = 1;
    if (chunk_size > 16) chunk_size = 16;
    sk_gc_par_mark_job_t jobs[SK_GC_PAR_MAX_THREADS];
    memset(jobs, 0, sizeof(jobs));
    for (uint32_t t = 0; t < nt; t++) {
      jobs[t].heap = &g_gc_heap;
      jobs[t].major_bitmap = major_bmap;
      jobs[t].block_min = bmin;
      jobs[t].block_span = bspan;
      jobs[t].heap_hi32 = heap_hi32;
      jobs[t].heap_has_hi32 = heap_has_hi32;
      jobs[t].roots = stack->data;
      jobs[t].shared_idx = &shared_idx;
      jobs[t].frontier_end = frontier_end;
      jobs[t].chunk_size = chunk_size;
    }
    sk_gc_pool_dispatch_mark(jobs, nt);
    for (uint32_t t = 0; t < nt; t++) {
      for (uint32_t i = 0; i < jobs[t].vt_4g_count; i++) {
        sk_gc_record_vtable(jobs[t].vt_4g[i], 0);
      }
      for (size_t i = 0; i < jobs[t].arr_vt_count; i++) {
        sk_gc_record_vtable(jobs[t].arr_vts[i], 1);
      }
      if (jobs[t].arr_vts != NULL) {
        sk_gc_sys_free(jobs[t].arr_vts, jobs[t].arr_vt_cap * sizeof(uintptr_t));
      }
    }
  }
#endif
  stack->head = 0;

  // 3. Sweep all blocks (parallel line-counting/poisoning on SKIP64 for large
  //    heaps, then fast O(N) list maintenance + sequential block_set rebuild).
  size_t live_bytes = 0;
#ifdef SKIP64
  if (use_parallel) {
    uint32_t nt = g_gc_heap.gc_threads;
    if (nt > par_k) nt = (uint32_t)par_k;
    if (nt > SK_GC_PAR_MAX_THREADS) nt = SK_GC_PAR_MAX_THREADS;
    sk_gc_par_sweep_job_t sjobs[SK_GC_PAR_MAX_THREADS];
    for (uint32_t t = 0; t < nt; t++) {
      sjobs[t].blocks = par_blocks;
      sjobs[t].start = (par_k * t) / nt;
      sjobs[t].end = (par_k * (t + 1)) / nt;
      sjobs[t].stress_mode = g_gc_heap.stress_mode;
    }
    sk_gc_pool_dispatch_blocks(sjobs, nt, SK_GC_POOL_TASK_SWEEP);
    size_t freed_in_sweep = 0;
    for (size_t i = 0; i < par_k; i++) {
      sk_gc_block_t* blk = par_blocks[i];
      size_t occupied = blk->live_count;
      if (occupied <= SK_GC_FIRST_DATA_LINE) {
        sk_gc_unlink_all_block(blk);
        sk_gc_recycle_or_free_block(blk);
        freed_in_sweep++;
      } else {
        size_t bbytes = (occupied - SK_GC_FIRST_DATA_LINE) * SK_GC_LINE_SIZE;
        live_bytes += bbytes;
        sk_gc_find_region(blk->region_id)->old_bytes += bbytes;
        size_t free_lines = SK_GC_LINES_PER_BLOCK - occupied;
        if (free_lines >= SK_GC_RECYCLE_MIN_LINES) {
          sk_gc_reg_recyclable_push(sk_gc_find_region(blk->region_id),
                                    blk->kind, blk);
        }
      }
    }
    if (freed_in_sweep > 0) {
      size_t live_blocks = par_k - freed_in_sweep;
      size_t cap = 256;
      while (cap * 7 <= (live_blocks + 1) * 10) cap <<= 1;
      sk_gc_block_set_rebuild(cap);
    }
    sk_gc_sys_free(par_blocks, par_nblk * sizeof(sk_gc_block_t*));
  } else
#endif
  {
    for (sk_gc_block_t* blk = g_gc_heap.all_blocks; blk != NULL;) {
      sk_gc_block_t* next_all = blk->all_next;
      size_t occupied = sk_gc_count_lines(blk->old_line_bits);
      if (occupied <= SK_GC_FIRST_DATA_LINE) {
        sk_gc_unlink_all_block(blk);
        sk_gc_block_set_remove(blk);
        sk_gc_recycle_or_free_block(blk);
      } else {
        size_t bbytes = (occupied - SK_GC_FIRST_DATA_LINE) * SK_GC_LINE_SIZE;
        live_bytes += bbytes;
        sk_gc_find_region(blk->region_id)->old_bytes += bbytes;
        sk_gc_prune_alloc_bits(blk);
        if (g_gc_heap.stress_mode) {
          sk_gc_poison_dead_lines(blk);
        }
        size_t free_lines = SK_GC_LINES_PER_BLOCK - occupied;
        if (free_lines >= SK_GC_RECYCLE_MIN_LINES) {
          sk_gc_reg_recyclable_push(sk_gc_find_region(blk->region_id),
                                    blk->kind, blk);
        }
      }
      blk = next_all;
    }
  }
  // Shrink block_set if heap shrank dramatically.
  sk_gc_maybe_shrink_block_set();

  // 4. Sweep all large objects and promote survivors to OLD.
  int large_changed = 0;
  size_t surviving_large = 0;
  for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL;) {
    sk_gc_large_t* next_lg = lg->next;
    if (!lg->marked) {
      sk_gc_unlink_and_free_large(lg, 0);
      large_changed = 1;
    } else {
      lg->gen = SK_GC_GEN_OLD;
      live_bytes += lg->payload_size;
      sk_gc_find_region(lg->region_id)->old_bytes += lg->payload_size;
      surviving_large++;
    }
    lg = next_lg;
  }
  if (large_changed) {
    size_t target = 64;
    while (target * 7 < (surviving_large + 1) * 10) target *= 2;
    sk_gc_large_set_rebuild(target);
  }

  // Trim empty block cache on major GC so RSS returns promptly after peaks
  // while keeping enough cached blocks to serve the next nursery without
  // syscall/page-fault churn.
  sk_gc_trim_empty_blocks();

  void (*sweep_hook)(int (*)(const void*)) =
      __atomic_load_n(&sk_gc_trace_sweep_hook, __ATOMIC_RELAXED);
  if (__builtin_expect(sweep_hook != NULL, 0)) {
    sweep_hook(sk_gc_ptr_is_live);
  }

  sk_gc_remset_clear();
#ifdef SKIP32
  // All dead OLD GC objects and remset entries have been swept, so previously
  // freed persistent 64 KiB segments can now be safely reused by GC blocks.
  sk_memory_release_persistent_quarantine();
#endif
  g_gc_heap.remset_overflow = 0;
  g_gc_heap.young_bytes = 0;
  g_gc_heap.old_bytes_since_major = 0;
  g_gc_heap.old_live_bytes = live_bytes;
  g_gc_heap.major_threshold = sk_gc_compute_major_threshold(live_bytes);
#ifdef SKIP64
  if (live_bytes > g_gc_heap.peak_live_bytes) {
    g_gc_heap.peak_live_bytes = live_bytes;
  }
  if (g_gc_heap.stats_enabled) {
    g_gc_heap.major_ns += sk_gc_now_ns() - t_major_start;
  }
#endif
  g_gc_heap.major_collections++;
  sk_gc_in_collect = 1;
}

__attribute__((noinline)) void SKIP_gc_collect_minor(void) {
  if (sk_gc_in_collect || !g_gc_heap.initialized) return;
  sk_gc_in_collect = 1;
  sk_gc_collect_minor_internal();
  sk_gc_in_collect = 0;
}

__attribute__((noinline)) void SKIP_gc_collect(void) {
  if (sk_gc_in_collect || !g_gc_heap.initialized) return;
  sk_gc_in_collect = 1;
  sk_gc_collect_major_internal();
  sk_gc_in_collect = 0;
}

/*****************************************************************************/
/* Thread-local generational bump-pointer allocation (`SCAN` vs `NOSCAN`). */
/*****************************************************************************/

static sk_gc_block_t* sk_gc_obtain_fresh_block_gen(uint8_t kind, int is_young,
                                                   uint32_t rid) {
  // Ensure block_set can hold the new block BEFORE allocating or linking it so
  // any SKIP32 OOM-triggered major GC runs before `blk` exists.
  sk_gc_block_set_ensure_capacity();
  sk_gc_block_t* blk;
  if (g_gc_heap.empty_blocks != NULL) {
    blk = g_gc_heap.empty_blocks;
    g_gc_heap.empty_blocks = blk->next;
    g_gc_heap.empty_block_count--;
  } else {
    blk = sk_gc_alloc_block_os();
  }
  blk->kind = kind;
  blk->has_young = 0;
  blk->in_recyclable = 0;
  blk->pinned = 0;
  blk->live_count = 0;
  blk->next_scan_line = SK_GC_LINES_PER_BLOCK;
  blk->region_id = rid;
  blk->prev = NULL;
  blk->next = NULL;
  blk->all_prev = NULL;
  blk->all_next = g_gc_heap.all_blocks;
  if (g_gc_heap.all_blocks != NULL) g_gc_heap.all_blocks->all_prev = blk;
  g_gc_heap.all_blocks = blk;
  blk->reg_prev = NULL;
  blk->reg_next = NULL;
  blk->young_prev = NULL;
  blk->young_next = NULL;
  memset(blk->old_line_bits, 0, sizeof(blk->old_line_bits));
  blk->old_line_bits[0] = SK_GC_HEADER_LINES_MASK;
  // Nursery blocks zero `young_line_bits` and `mark_bits` lazily in minor GC
  // only when pinned (major GC clears `mark_bits` on all blocks). OLD
  // evacuation blocks only need clean `mark_bits` when `SK_GC_VERIFY_WB=1`.
  if (!is_young && g_gc_heap.verify_wb) {
    memset(blk->mark_bits, 0, sizeof(blk->mark_bits));
  }
#ifdef SKIP64
  memset(blk->alloc_bits, 0, sizeof(blk->alloc_bits));
#endif
  if (is_young) sk_gc_mark_block_young(blk);
  sk_gc_reg_link_block(sk_gc_find_region(rid), blk);
  sk_gc_block_set_insert(blk);
  return blk;
}

static sk_gc_block_t* sk_gc_obtain_fresh_block(uint8_t kind) {
  uint32_t rid = g_gc_heap.region_stack[g_gc_heap.region_depth].id;
  return sk_gc_obtain_fresh_block_gen(kind, 1, rid);
}

static inline void sk_gc_set_cursor(uint8_t kind, char* ptr, char* end) {
  if (kind == SK_GC_KIND_SCAN) {
    sk_gc_scan_ptr = ptr;
    sk_gc_scan_end = end;
  } else {
    sk_gc_noscan_ptr = ptr;
    sk_gc_noscan_end = end;
  }
}

static inline void sk_gc_record_alloc_bit(sk_gc_block_t* blk, void* ptr) {
#ifdef SKIP64
  size_t g = ((uintptr_t)ptr - (uintptr_t)blk) >> 3;
  sk_bit_set(blk->alloc_bits, g);
#else
  (void)blk;
  (void)ptr;
#endif
}

static inline void sk_gc_record_alloc(sk_gc_block_t* blk, void* ptr) {
  sk_gc_record_alloc_bit(blk, ptr);
#ifdef SKIP64
  // Zero first 16 bytes so uninitialized memory can never mimic a header.
  ((uint64_t*)ptr)[0] = 0;
  ((uint64_t*)ptr)[1] = 0;
#endif
}

static inline void sk_gc_zero_small(void* ptr, size_t size, size_t alloc_sz) {
#ifdef SKIP64
  // Keep at least the first 16 bytes zeroed so a tiny (< 16 B) allocation
  // can never leave stale header bits for native stack scanning. Zero up to a
  // full 64-byte cache line with unrolled overlapping stores so LLVM does not
  // lower a loop into a `memset`/`bzero` call on small arrays.
  // (`alloc_sz >= SK_GC_MIN_ALLOC == 24` and is 8-byte aligned.)
  if (__builtin_expect(alloc_sz <= 64, 1)) {
    uint64_t* w = (uint64_t*)ptr;
    w[0] = 0;
    w[1] = 0;
    w[2] = 0;
    if (alloc_sz == 24) return;
    if (alloc_sz == 32) {
      w[3] = 0;
      return;
    }
    uint64_t* end = (uint64_t*)((char*)ptr + alloc_sz);
    end[-2] = 0;
    end[-1] = 0;
    if (alloc_sz > 40) {
      w[3] = 0;
      w[4] = 0;
      end[-3] = 0;
    }
    return;
  }
  memset(ptr, 0, size < 16 ? 16 : size);
#else
  (void)alloc_sz;
  memset(ptr, 0, size);
#endif
}

static void* sk_gc_alloc_slow_ex(size_t alloc_sz, uint8_t kind, int zeroed) {
  if (sk_gc_in_collect) {
#ifdef SKIP64
    fprintf(stderr, "Error: GC allocation attempted during collection\n");
    exit(ERROR_OUT_OF_MEMORY);
#else
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
#endif
  }
  if (!sk_gc_is_active()) {
    char* p = SKIP_Obstack_alloc(alloc_sz);
    if (zeroed) memset(p, 0, alloc_sz);
    return p;
  }
  if (alloc_sz > SIZE_MAX - sizeof(sk_gc_large_t) - 7) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }

  // Trigger minor GC when nursery budget is exhausted.
  if (g_gc_heap.young_bytes >= g_gc_heap.nursery_budget) {
    sk_gc_in_collect = 1;
    sk_gc_collect_minor_internal();
    sk_gc_in_collect = 0;
  }

  g_gc_heap.alloc_slow_calls++;
  if (alloc_sz <= SK_GC_SMALL_MAX) {
    // The copying nursery always bump-allocates into fresh (or cached empty)
    // 64 KiB blocks: 63.2 KiB contiguous bump window, zero hole-scanning on the
    // mutator path, and `sk_gc_young_scan_blk` is always active for the inline
    // write-barrier fast path.
    sk_gc_block_t* blk = sk_gc_obtain_fresh_block(kind);
    char* hole_ptr = (char*)blk + SK_GC_DATA_START;
    char* hole_end = (char*)blk + SK_GC_BLOCK_SIZE;
    size_t hole_bytes = (size_t)(hole_end - hole_ptr);
    g_gc_heap.young_bytes += hole_bytes;
    g_gc_heap.total_alloc_bytes += hole_bytes;
    g_gc_heap.cur_blk[kind] = blk;
    if (kind == SK_GC_KIND_SCAN) sk_gc_young_scan_blk = (uintptr_t)blk;
    sk_gc_set_cursor(kind, hole_ptr + alloc_sz, hole_end);
    if (zeroed) {
      sk_gc_record_alloc_bit(blk, hole_ptr);
      sk_gc_zero_small(hole_ptr, alloc_sz, alloc_sz);
    } else {
      sk_gc_record_alloc(blk, hole_ptr);
    }
    return hole_ptr;
  }

  // Large object (> 8 KiB): allocated directly, starts in YOUNG generation.
  // Ensure large_set can hold the new entry BEFORE allocating `lg` so any
  // SKIP32 OOM-triggered major GC runs before `lg` exists, and update byte
  // counters only after allocation succeeds. When `zeroed`, `sk_gc_sys_calloc`
  // obtains OS-zeroed pages directly on SKIP64, avoiding a redundant `memset`.
  sk_gc_large_set_ensure_capacity();
  sk_gc_large_t* lg =
      (sk_gc_large_t*)(zeroed
                           ? sk_gc_sys_calloc(sizeof(sk_gc_large_t) + alloc_sz)
                           : sk_gc_sys_alloc(sizeof(sk_gc_large_t) + alloc_sz));
  g_gc_heap.young_bytes += alloc_sz;
  g_gc_heap.total_alloc_bytes += alloc_sz;
  g_gc_heap.cur_large_bytes += alloc_sz;
  if (g_gc_heap.cur_large_bytes > g_gc_heap.peak_large_bytes) {
    g_gc_heap.peak_large_bytes = g_gc_heap.cur_large_bytes;
  }
  lg->kind = kind;
  lg->gen = SK_GC_GEN_YOUNG;
  lg->marked = 0;
  lg->in_remset = 0;
  {
    sk_gc_region_t* cur_reg = &g_gc_heap.region_stack[g_gc_heap.region_depth];
    lg->region_id = cur_reg->id;
    cur_reg->large_count++;
    sk_gc_reg_note_range(cur_reg, (uintptr_t)(lg + 1),
                         (uintptr_t)(lg + 1) + alloc_sz);
  }
  lg->payload_size = alloc_sz;
  lg->obj_ptr = NULL;
  lg->prev = NULL;
  lg->next = g_gc_heap.large_list;
  if (g_gc_heap.large_list != NULL) g_gc_heap.large_list->prev = lg;
  g_gc_heap.large_list = lg;
  lg->young_next = g_gc_heap.young_large;
  g_gc_heap.young_large = lg;
  {
    uintptr_t lstart = (uintptr_t)(lg + 1);
    if (g_gc_heap.ylg_min_addr == 0 || lstart < g_gc_heap.ylg_min_addr) {
      g_gc_heap.ylg_min_addr = lstart;
    }
    if (lstart + alloc_sz > g_gc_heap.ylg_max_addr) {
      g_gc_heap.ylg_max_addr = lstart + alloc_sz;
    }
    g_gc_heap.ylg_span = g_gc_heap.ylg_max_addr - g_gc_heap.ylg_min_addr;
  }
  sk_gc_large_set_insert(lg);
#ifdef SKIP64
  if (!zeroed) {
    ((uint64_t*)(lg + 1))[0] = 0;
    ((uint64_t*)(lg + 1))[1] = 0;
  }
#endif
  if (kind == SK_GC_KIND_SCAN) {
    g_gc_heap.last_young_large_mem = (uintptr_t)(lg + 1);
  }
  return (void*)(lg + 1);
}

static void* sk_gc_alloc_slow(size_t alloc_sz, uint8_t kind) {
  return sk_gc_alloc_slow_ex(alloc_sz, kind, 0);
}

__attribute__((noinline)) char* SKIP_gc_alloc_scan_slow(size_t alloc_sz) {
  return (char*)sk_gc_alloc_slow(alloc_sz, SK_GC_KIND_SCAN);
}

__attribute__((noinline)) char* SKIP_gc_alloc_noscan_slow(size_t alloc_sz) {
  return (char*)sk_gc_alloc_slow(alloc_sz, SK_GC_KIND_NOSCAN);
}

static inline void* sk_gc_alloc_kind(size_t size, uint8_t kind) {
  if (__builtin_expect(size > SIZE_MAX - sizeof(sk_gc_large_t) - 7, 0)) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  size_t alloc_sz = (size + 7) & ~(size_t)7;
  if (alloc_sz < SK_GC_MIN_ALLOC) alloc_sz = SK_GC_MIN_ALLOC;
  char* p = (kind == SK_GC_KIND_SCAN) ? sk_gc_scan_ptr : sk_gc_noscan_ptr;
  char* e = (kind == SK_GC_KIND_SCAN) ? sk_gc_scan_end : sk_gc_noscan_end;
  if (__builtin_expect((uintptr_t)e - (uintptr_t)p >= alloc_sz, 1)) {
    if (kind == SK_GC_KIND_SCAN) {
      sk_gc_scan_ptr = p + alloc_sz;
    } else {
      sk_gc_noscan_ptr = p + alloc_sz;
    }
    sk_gc_record_alloc(g_gc_heap.cur_blk[kind], p);
    return p;
  }
  return sk_gc_alloc_slow(alloc_sz, kind);
}

static inline void* sk_gc_calloc_kind(size_t size, uint8_t kind) {
  if (__builtin_expect(size > SIZE_MAX - sizeof(sk_gc_large_t) - 7, 0)) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  size_t alloc_sz = (size + 7) & ~(size_t)7;
  if (alloc_sz < SK_GC_MIN_ALLOC) alloc_sz = SK_GC_MIN_ALLOC;
  char* p = (kind == SK_GC_KIND_SCAN) ? sk_gc_scan_ptr : sk_gc_noscan_ptr;
  char* e = (kind == SK_GC_KIND_SCAN) ? sk_gc_scan_end : sk_gc_noscan_end;
  if (__builtin_expect((uintptr_t)e - (uintptr_t)p >= alloc_sz, 1)) {
    if (kind == SK_GC_KIND_SCAN) {
      sk_gc_scan_ptr = p + alloc_sz;
    } else {
      sk_gc_noscan_ptr = p + alloc_sz;
    }
    sk_gc_record_alloc_bit(g_gc_heap.cur_blk[kind], p);
    sk_gc_zero_small(p, size, alloc_sz);
    return p;
  }
  return sk_gc_alloc_slow_ex(alloc_sz, kind, 1);
}

char* SKIP_gc_alloc_scan(size_t size) {
  return (char*)sk_gc_alloc_kind(size, SK_GC_KIND_SCAN);
}

char* SKIP_gc_alloc_noscan(size_t size) {
  return (char*)sk_gc_alloc_kind(size, SK_GC_KIND_NOSCAN);
}

void* SKIP_gc_calloc_scan(size_t size) {
  return sk_gc_calloc_kind(size, SK_GC_KIND_SCAN);
}

void* SKIP_gc_calloc_noscan(size_t size) {
  return sk_gc_calloc_kind(size, SK_GC_KIND_NOSCAN);
}

/*****************************************************************************/
/* Hybrid Region-Scoped GC (`@gc` scopes & top-level `SKIP_new_Obstack`).    */
/*****************************************************************************/

static int sk_gc_region_is_token(void* saved) {
  if (saved == NULL) return 0;
  uintptr_t p = (uintptr_t)saved;
  uintptr_t lo = (uintptr_t)&g_gc_heap.region_stack[1];
  uintptr_t hi = (uintptr_t)&g_gc_heap.region_stack[SK_GC_MAX_REGIONS];
  return p >= lo && p < hi;
}

static uint32_t sk_gc_alloc_region_id(uint32_t exclude_id) {
  for (;;) {
    g_gc_heap.next_region_id++;
    uint32_t cand = g_gc_heap.next_region_id;
    if (cand == 0 || cand == exclude_id) continue;
    int collision = 0;
    for (uint32_t d = 1; d <= g_gc_heap.region_depth; d++) {
      if (g_gc_heap.region_stack[d].id == cand) {
        collision = 1;
        break;
      }
    }
    if (!collision) return cand;
  }
}

static void* sk_gc_region_push_internal(int allow_nested) {
  if (!sk_gc_is_active()) return NULL;
  if (!allow_nested && g_gc_heap.region_depth >= 1) {
    // Nested `SKIP_new_Obstack()` calls stay in the active region and rely on
    // the copying nursery with zero cursor-flush overhead.
    return NULL;
  }
  if (g_gc_heap.region_depth + 1 >= SK_GC_MAX_REGIONS) {
    return NULL;
  }
  sk_gc_region_t* parent = &g_gc_heap.region_stack[g_gc_heap.region_depth];
  parent->saved_cur_blk[0] = g_gc_heap.cur_blk[0];
  parent->saved_cur_blk[1] = g_gc_heap.cur_blk[1];
  parent->saved_scan_ptr = sk_gc_scan_ptr;
  parent->saved_scan_end = sk_gc_scan_end;
  parent->saved_noscan_ptr = sk_gc_noscan_ptr;
  parent->saved_noscan_end = sk_gc_noscan_end;
  parent->saved_young_scan_blk = sk_gc_young_scan_blk;

  // Flush active TLS cursors while preserving parent's saved cursors.
  sk_gc_reset_active_cursors();

  g_gc_heap.region_depth++;
  sk_gc_region_t* reg = &g_gc_heap.region_stack[g_gc_heap.region_depth];
  memset(reg, 0, sizeof(*reg));
  reg->id = sk_gc_alloc_region_id(0);
  reg->is_obstack_region = (uint8_t)(!allow_nested);
  return (void*)reg;
}

static void* sk_gc_region_push(void) {
  return sk_gc_region_push_internal(0);
}

static void sk_gc_region_restore_parent_cursors(sk_gc_region_t* parent) {
  g_gc_heap.cur_blk[0] = parent->saved_cur_blk[0];
  g_gc_heap.cur_blk[1] = parent->saved_cur_blk[1];
  sk_gc_scan_ptr = parent->saved_scan_ptr;
  sk_gc_scan_end = parent->saved_scan_end;
  sk_gc_noscan_ptr = parent->saved_noscan_ptr;
  sk_gc_noscan_end = parent->saved_noscan_end;
  sk_gc_young_scan_blk = parent->saved_young_scan_blk;
  g_gc_heap.last_young_large_mem = 0;
  sk_gc_clear_saved_cursors(parent);
}

static inline int sk_gc_ptr_in_region(const void* p, uint32_t rid) {
  if (p == NULL || sk_is_tagged_int(p)) return 0;
  sk_gc_block_t* blk = sk_gc_find_block(p);
  if (blk != NULL) return blk->region_id == rid;
  if (g_gc_heap.large_set_len > 0) {
    sk_gc_large_t* lg = sk_gc_find_large_obj(p);
    if (lg != NULL && lg->region_id == rid) return 1;
  }
  return 0;
}

static inline int sk_gc_root_is_ignored(const void* p,
                                        void* const* ignore_roots,
                                        uint32_t ignore_count) {
  for (uint32_t j = 0; j < ignore_count; j++) {
    if (ignore_roots[j] == p) return 1;
  }
  return 0;
}

static void sk_gc_remset_prune_region(uint32_t rid) {
  if (g_gc_heap.remset_list_len == 0) return;
  size_t w = 0;
  int dropped = 0;
  for (size_t i = 0; i < g_gc_heap.remset_list_len; i++) {
    void* owner = g_gc_heap.remset_list[i];
    if (sk_gc_ptr_in_region(owner, rid)) {
      dropped = 1;
    } else {
      g_gc_heap.remset_list[w++] = owner;
    }
  }
  if (!dropped) return;
  g_gc_heap.remset_list_len = w;
  memset(g_gc_heap.wb_remset_owner, 0, sizeof(g_gc_heap.wb_remset_owner));
  if (g_gc_heap.remset_set != NULL) {
    memset(g_gc_heap.remset_set, 0,
           g_gc_heap.remset_set_cap * sizeof(uintptr_t));
    size_t mask = g_gc_heap.remset_set_cap - 1;
    for (size_t i = 0; i < w; i++) {
      uintptr_t key = (uintptr_t)g_gc_heap.remset_list[i];
      size_t idx = sk_gc_ptr_hash(key >> 3) & mask;
      while (g_gc_heap.remset_set[idx] != 0) idx = (idx + 1) & mask;
      g_gc_heap.remset_set[idx] = key;
    }
  }
}

#ifdef SKIP64
__attribute__((noinline)) static int sk_gc_scan_region_range(
    const sk_gc_region_t* reg, uintptr_t lo, uintptr_t hi,
    void* const* ignore_roots, uint32_t ignore_count) {
  uintptr_t rmin = reg->min_addr;
  uintptr_t rmax = reg->max_addr;
  if (rmin == 0 || rmin >= rmax || hi <= lo) return 0;
  uintptr_t rspan = rmax - rmin;
  uint32_t rid = reg->id;
  int has_large = reg->large_count > 0 && g_gc_heap.large_set_len > 0;
  lo = (lo + 7) & ~(uintptr_t)7;
  hi = hi & ~(uintptr_t)7;
  for (uintptr_t p = lo; p < hi; p += sizeof(uintptr_t)) {
    uintptr_t w;
    memcpy(&w, (const void*)p, sizeof(w));
    if (__builtin_expect((w - rmin) >= rspan, 1)) continue;
    if (sk_gc_root_is_ignored((const void*)w, ignore_roots, ignore_count)) {
      continue;
    }
    sk_gc_block_t* blk = sk_gc_find_block((const void*)w);
    if (blk != NULL) {
      if (blk->region_id != rid) continue;
      char* obj = sk_gc_find_obj_in_block(blk, w);
      if (obj != NULL &&
          !sk_gc_root_is_ignored(obj, ignore_roots, ignore_count)) {
        return 1;
      }
      continue;
    }
    if (has_large) {
      sk_gc_large_t* lg = sk_gc_find_large_obj((const void*)w);
      if (lg != NULL && lg->region_id == rid) {
        size_t total_bytes = 0;
        char* obj = sk_gc_resolve_mem_to_obj((char*)(lg + 1), lg->payload_size,
                                             1, &total_bytes);
        if (obj != NULL &&
            sk_gc_root_is_ignored(obj, ignore_roots, ignore_count)) {
          continue;
        }
        return 1;
      }
    }
  }
  return 0;
}

__attribute__((noinline)) static int sk_gc_native_stack_has_region_root(
    const sk_gc_region_t* reg, void* const* ignore_roots,
    uint32_t ignore_count) {
  SK_GC_SPILL_CALLEE_SAVED_REGS(lo_val);
  // Keep `rmin`/`rmax` in the `noinline` callee's lower stack frame so the
  // scan range `[lo_val, stack_high)` never sees its own `min_addr` bound.
  return sk_gc_scan_region_range(reg, lo_val, g_gc_heap.stack_high,
                                 ignore_roots, ignore_count);
}
#endif

static int sk_gc_region_has_external_root_multi(const sk_gc_region_t* reg,
                                                void* const* ignore_roots,
                                                uint32_t ignore_count) {
  if (reg->block_count == 0 && reg->large_count == 0) return 0;
  uint32_t rid = reg->id;
  // Never ignore `sk_gc_exn_root` or `SKIP_getExn()`: region evacuation cannot
  // rewrite the runtime's `exn` global, so if an active exception lives in
  // `rid`, fall back to a safe merge instead of leaving `SKIP_getExn()`
  // dangling.
  void* exn_checks[2] = {sk_gc_exn_root, SKIP_getExn()};
  for (size_t i = 0; i < 2; i++) {
    void* p = exn_checks[i];
    if (p != NULL && sk_gc_ptr_in_region(p, rid)) return 1;
  }
  for (size_t i = 0; i < g_gc_heap.pin_count; i++) {
    void* p = *sk_gc_pin_slot(i);
    if (p == NULL || sk_gc_root_is_ignored(p, ignore_roots, ignore_count)) {
      continue;
    }
    if (sk_gc_ptr_in_region(p, rid)) return 1;
  }
  // Check exact shadow-stack roots (used on SKIP32): never free a region's
  // blocks while any live shadow-stack slot still points into it, or recycling
  // those blocks would leave a dangling pointer in the shadow stack.
  for (sk_gc_frame_t* f = sk_gc_stack_top; f != NULL; f = f->prev) {
    for (uint32_t i = 0; i < f->count; i++) {
      void* p = f->roots[i];
      if (p != NULL && sk_gc_ptr_in_region(p, rid)) return 1;
    }
  }
#ifdef SKIP64
  // On SKIP64, obstack-backed regions (`SKIP_new_Obstack` /
  // `SKIP_collect_Obstack_with_value` / `SKIP_destroy_Obstack`) can be exited
  // while the caller still holds local pointers on the native C/Skip stack.
  // Scan the native stack conservatively when no shadow stack is active so we
  // merge instead of freeing live locals. (`@gc` regions are compiler-scoped
  // and do not scan their own dead stack spill slots.)
  if (reg->is_obstack_region && sk_gc_stack_top == NULL &&
      g_gc_heap.stack_high != 0) {
    if (sk_gc_native_stack_has_region_root(reg, ignore_roots, ignore_count)) {
      return 1;
    }
  }
#endif
  return 0;
}

static void sk_gc_region_free_detached(sk_gc_region_t* reg) {
  uint32_t rid = reg->id;
  sk_gc_remset_prune_region(rid);

  size_t freed_young_bytes = 0;
  sk_gc_block_t* blk = reg->blocks;
  while (blk != NULL) {
    sk_gc_block_t* next = blk->reg_next;
    if (blk->has_young) {
      freed_young_bytes += (SK_GC_BLOCK_SIZE - SK_GC_DATA_START);
      sk_gc_unlink_young_block(blk);
    }
    sk_gc_reg_recyclable_unlink(reg, blk);
    if (blk->all_prev != NULL) {
      blk->all_prev->all_next = blk->all_next;
    } else {
      g_gc_heap.all_blocks = blk->all_next;
    }
    if (blk->all_next != NULL) {
      blk->all_next->all_prev = blk->all_prev;
    }
    blk->all_prev = NULL;
    blk->all_next = NULL;
    blk->reg_prev = NULL;
    blk->reg_next = NULL;
    sk_gc_block_set_remove(blk);
    sk_gc_recycle_or_free_block(blk);
    g_gc_heap.region_destroy_freed_blocks++;
    blk = next;
  }
  reg->blocks = NULL;
  reg->block_count = 0;
  reg->recyclable[0] = NULL;
  reg->recyclable[1] = NULL;
  reg->evac_blk[0] = NULL;
  reg->evac_blk[1] = NULL;
  reg->evac_ptr[0] = NULL;
  reg->evac_ptr[1] = NULL;
  reg->evac_end[0] = NULL;
  reg->evac_end[1] = NULL;

  if (reg->large_count > 0) {
    sk_gc_large_t** ypp = &g_gc_heap.young_large;
    while (*ypp != NULL) {
      if ((*ypp)->region_id == rid) {
        sk_gc_large_t* rm = *ypp;
        *ypp = rm->young_next;
        rm->young_next = NULL;
      } else {
        ypp = &(*ypp)->young_next;
      }
    }
    for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL;) {
      sk_gc_large_t* next_lg = lg->next;
      if (lg->region_id == rid) {
        if (lg->gen == SK_GC_GEN_YOUNG) {
          freed_young_bytes += lg->payload_size;
        }
        // Remove in O(1) without allocating so freeing a region can never OOM
        // and leave freed pointers in `large_set` or a stuck `region_depth`.
        sk_gc_unlink_and_free_large(lg, 1);
      }
      lg = next_lg;
    }
    reg->large_count = 0;
    if (g_gc_heap.large_set_len == 0) {
      g_gc_heap.large_min_addr = 0;
      g_gc_heap.large_max_addr = 0;
    }
  }

  if (g_gc_heap.young_bytes > freed_young_bytes) {
    g_gc_heap.young_bytes -= freed_young_bytes;
  } else {
    g_gc_heap.young_bytes = 0;
  }
  size_t freed_old_bytes = reg->old_bytes;
  if (g_gc_heap.old_live_bytes > freed_old_bytes) {
    g_gc_heap.old_live_bytes -= freed_old_bytes;
  } else {
    g_gc_heap.old_live_bytes = 0;
  }
  if (g_gc_heap.old_bytes_since_major > freed_old_bytes) {
    g_gc_heap.old_bytes_since_major -= freed_old_bytes;
  } else {
    g_gc_heap.old_bytes_since_major = 0;
  }
  reg->old_bytes = 0;

  // Lower major_threshold when detached OLD bytes are freed; never raise it
  // above the threshold set by the last major GC (otherwise newly evacuated
  // bytes added to old_live_bytes would chase major_threshold upward forever).
  if (freed_old_bytes > 0) {
    size_t next_thresh =
        sk_gc_compute_major_threshold(g_gc_heap.old_live_bytes);
    if (next_thresh < g_gc_heap.major_threshold) {
      g_gc_heap.major_threshold = next_thresh;
    }
  }

  sk_gc_maybe_shrink_block_set();
  // Trim excess empty blocks back to nursery cache so OS/Wasm memory returns
  // promptly.
  sk_gc_trim_empty_blocks();
}

static void sk_gc_region_merge_into(sk_gc_region_t* src, sk_gc_region_t* dst) {
  uint32_t src_id = src->id;
  uint32_t dst_id = dst->id;
  g_gc_heap.region_merge_calls++;
  sk_gc_block_t* blk = src->blocks;
  while (blk != NULL) {
    sk_gc_block_t* next = blk->reg_next;
    blk->region_id = dst_id;
    blk->reg_prev = NULL;
    blk->reg_next = dst->blocks;
    if (dst->blocks != NULL) dst->blocks->reg_prev = blk;
    dst->blocks = blk;
    dst->block_count++;
    blk = next;
  }
  src->blocks = NULL;
  src->block_count = 0;
  if (src->large_count > 0) {
    for (sk_gc_large_t* lg = g_gc_heap.large_list; lg != NULL; lg = lg->next) {
      if (lg->region_id == src_id) lg->region_id = dst_id;
    }
    dst->large_count += src->large_count;
    src->large_count = 0;
  }
  dst->old_bytes += src->old_bytes;
  src->old_bytes = 0;
  if (src->min_addr != 0) {
    sk_gc_reg_note_range(dst, src->min_addr, src->max_addr);
    src->min_addr = 0;
    src->max_addr = 0;
  }
  for (int k = 0; k < 2; k++) {
    while (src->recyclable[k] != NULL) {
      sk_gc_block_t* rb = sk_gc_reg_recyclable_pop(src, (uint8_t)k);
      sk_gc_reg_recyclable_push(dst, (uint8_t)k, rb);
    }
  }
  src->evac_blk[0] = NULL;
  src->evac_blk[1] = NULL;
  src->evac_ptr[0] = NULL;
  src->evac_ptr[1] = NULL;
  src->evac_end[0] = NULL;
  src->evac_end[1] = NULL;
}

static char* sk_gc_region_evac_obj(sk_gc_mark_stack_t* scan_q, char* obj,
                                   uint32_t src_rid, sk_gc_region_t* src_reg,
                                   sk_gc_region_t* dst_reg,
                                   size_t* out_evac_bytes,
                                   int* out_points_to_young) {
  if (obj == NULL || sk_is_tagged_int(obj)) return obj;
  sk_gc_block_t* blk = sk_gc_find_block(obj);
  if (blk != NULL) {
    if (blk->region_id != src_rid) {
      if (blk->has_young) *out_points_to_young = 1;
      return obj;
    }
    uintptr_t base = (uintptr_t)blk;
    uintptr_t off = (uintptr_t)obj - base;
    if (off < SK_GC_DATA_START + sizeof(void*)) return obj;

    size_t alloc_sz = 0;
    char* new_obj =
        sk_gc_copy_forward_obj(scan_q, obj, base, dst_reg, &alloc_sz);
    *out_evac_bytes += alloc_sz;
    return new_obj;
  }

  if (g_gc_heap.large_set_len > 0) {
    sk_gc_large_t* lg = sk_gc_find_large_obj(obj);
    if (lg != NULL) {
      if (lg->region_id != src_rid) {
        if (lg->gen == SK_GC_GEN_YOUNG) *out_points_to_young = 1;
        return obj;
      }
      lg->region_id = dst_reg->id;
      if (src_reg->large_count > 0) src_reg->large_count--;
      dst_reg->large_count++;
      sk_gc_reg_note_range(dst_reg, (uintptr_t)(lg + 1),
                           (uintptr_t)(lg + 1) + lg->payload_size);
      if (lg->gen == SK_GC_GEN_YOUNG) {
        *out_points_to_young = 1;
      } else {
        if (src_reg->old_bytes >= lg->payload_size) {
          src_reg->old_bytes -= lg->payload_size;
        }
        dst_reg->old_bytes += lg->payload_size;
      }
      lg->obj_ptr = obj;
      if (lg->kind == SK_GC_KIND_SCAN && !SKIP_is_string(obj)) {
        sk_gc_mark_stack_push(scan_q, obj);
      }
      return obj;
    }
  }
  return obj;
}

static size_t sk_gc_region_evacuate_roots(void** roots, uint32_t count,
                                          uint32_t src_rid,
                                          sk_gc_region_t* src_reg,
                                          sk_gc_region_t* dst_reg) {
  uint64_t t0 = g_gc_heap.stats_enabled ? sk_gc_now_ns() : 0;
  sk_gc_mark_stack_t* scan_q = &g_gc_heap.mark_stack;
  sk_gc_mark_stack_init(scan_q, STACK_INIT_CAPACITY);
  size_t evac_bytes = 0;
  int dummy_young = 0;
  for (uint32_t i = 0; i < count; i++) {
    if (roots[i] != NULL && !sk_is_tagged_int(roots[i])) {
      void* orig = roots[i];
      void* moved = sk_gc_region_evac_obj(scan_q, (char*)orig, src_rid, src_reg,
                                          dst_reg, &evac_bytes, &dummy_young);
      roots[i] = moved;
      if (sk_gc_exn_root == orig) sk_gc_exn_root = moved;
      for (size_t k = 0; k < g_gc_heap.pin_count; k++) {
        void** slot = sk_gc_pin_slot(k);
        if (*slot == orig) *slot = moved;
      }
    }
  }
  while (scan_q->head > 0) {
    char* owner = (char*)sk_gc_mark_stack_pop(scan_q);
    if (owner == NULL || sk_is_tagged_int(owner) || SKIP_is_string(owner)) {
      continue;
    }
    SKIP_gc_type_t* ty = get_gc_type(owner);
    if (ty == NULL || (ty->m_refsHintMask & 1) == 0) continue;
    int has_young_child = 0;
    SK_GC_FOR_EACH_REF_SLOT(owner, ty, slot, {
      void* child = *slot;
      if (child != NULL && !sk_is_tagged_int(child)) {
        void* updated =
            sk_gc_region_evac_obj(scan_q, (char*)child, src_rid, src_reg,
                                  dst_reg, &evac_bytes, &has_young_child);
        if (updated != child) {
          *slot = updated;
        }
      }
    });
    if (has_young_child) {
      sk_gc_block_t* oblk = sk_gc_find_block(owner);
      if (oblk != NULL) {
        if (!oblk->has_young) sk_gc_remset_insert(owner);
      } else if (g_gc_heap.large_set_len > 0) {
        sk_gc_large_t* olg = sk_gc_find_large_obj(owner);
        if (olg != NULL && olg->gen == SK_GC_GEN_OLD && !olg->in_remset) {
          sk_gc_remset_insert(owner);
          olg->in_remset = 1;
        }
      }
    }
  }
  dst_reg->old_bytes += evac_bytes;
  g_gc_heap.old_live_bytes += evac_bytes;
  if (g_gc_heap.stats_enabled) {
    g_gc_heap.region_evac_ns += sk_gc_now_ns() - t0;
  }
  return evac_bytes;
}

static void sk_gc_collect_with_roots(void** roots, uint32_t count) {
#ifdef SKIP64
  if (sk_gc_stack_top == NULL) {
    SKIP_gc_collect();
    return;
  }
#endif
  if (count == 0) {
    SKIP_gc_collect();
    return;
  }
  uint32_t chunk = count > 16 ? 16 : count;
  struct {
    sk_gc_frame_t* prev;
    uint32_t count;
    uint32_t reserved;
    void* roots[16];
  } frame;
  frame.reserved = 0;
  for (uint32_t i = 0; i < chunk; i++) frame.roots[i] = roots[i];
  SKIP_gc_push_frame((sk_gc_frame_t*)&frame, chunk);
  if (count > chunk) {
    sk_gc_collect_with_roots(roots + chunk, count - chunk);
  } else {
    SKIP_gc_collect();
  }
  SKIP_gc_pop_frame((sk_gc_frame_t*)&frame);
}

static void sk_gc_region_exit_common(void* saved, void** roots, uint32_t count,
                                     size_t min_evac_blocks,
                                     int trigger_major_on_root_fallback) {
  if (sk_gc_in_collect == 2) return;
  sk_gc_region_t* target = (sk_gc_region_t*)saved;
  uint32_t target_depth = (uint32_t)(target - &g_gc_heap.region_stack[0]);
  if (target_depth == 0 || target_depth > g_gc_heap.region_depth) return;

  sk_gc_reset_active_cursors();

  sk_gc_in_collect = 1;
  // Safely merge any skipped deeper regions (e.g. from exception unwind).
  while (g_gc_heap.region_depth > target_depth) {
    sk_gc_region_t* inner = &g_gc_heap.region_stack[g_gc_heap.region_depth];
    sk_gc_region_t* below = &g_gc_heap.region_stack[g_gc_heap.region_depth - 1];
    sk_gc_region_merge_into(inner, below);
    g_gc_heap.region_depth--;
  }

  sk_gc_region_t* reg = &g_gc_heap.region_stack[target_depth];
  sk_gc_region_t* parent = &g_gc_heap.region_stack[target_depth - 1];
  int fell_back = 0;
  size_t evac_bytes = 0;
  if (reg->block_count == 0 && reg->large_count == 0) {
    // Nothing allocated inside this region: O(1) no-op.
  } else if (reg->escaped || g_gc_heap.pin_all_depth > 0 ||
             (count > 0 && reg->block_count < min_evac_blocks &&
              reg->large_count == 0) ||
             sk_gc_region_has_external_root_multi(reg, roots, count)) {
    sk_gc_region_merge_into(reg, parent);
    fell_back = 1;
  } else {
    if (count > 0) {
      // Mark destructive forwarding in progress so a mid-evacuation Wasm32 OOM
      // cannot silently resume on half-forwarded region objects.
      sk_gc_in_collect = 2;
      g_gc_heap.region_evac_calls++;
      evac_bytes =
          sk_gc_region_evacuate_roots(roots, count, reg->id, reg, parent);
    }
    sk_gc_region_free_detached(reg);
    g_gc_heap.old_bytes_since_major += evac_bytes;
  }
  g_gc_heap.region_depth = target_depth - 1;
  sk_gc_region_restore_parent_cursors(parent);
  sk_gc_in_collect = 0;
  if (evac_bytes > 0 &&
      g_gc_heap.old_bytes_since_major >= g_gc_heap.major_threshold) {
    sk_gc_collect_with_roots(roots, count);
  } else if (trigger_major_on_root_fallback && fell_back &&
             g_gc_heap.region_depth == 0 &&
             sk_gc_allocated_bytes() >= 32 * 1024 * 1024) {
    SKIP_gc_collect();
  }
}

static int sk_gc_region_destroy(void* saved) {
  if (!sk_gc_region_is_token(saved)) return 0;
  sk_gc_region_exit_common(saved, NULL, 0, 0, 1);
  return 1;
}

static int sk_gc_region_destroy_with_value(void* saved, void* toCopy,
                                           void** out) {
  if (!sk_gc_region_is_token(saved)) return 0;
  void* res = toCopy;
  sk_gc_region_exit_common(saved, &res, 1, SK_GC_REGION_EVAC_MIN_BLOCKS, 0);
  *out = res;
  return 1;
}

static int sk_gc_region_collect_with_value(void* saved, void* root_val,
                                           void** out) {
  if (!sk_gc_region_is_token(saved)) return 0;
  if (sk_gc_in_collect == 2) {
    *out = root_val;
    return 1;
  }
  sk_gc_region_t* target = (sk_gc_region_t*)saved;
  uint32_t target_depth = (uint32_t)(target - &g_gc_heap.region_stack[0]);
  if (target_depth == 0 || target_depth != g_gc_heap.region_depth) {
    *out = root_val;
    return 1;
  }

  sk_gc_region_t* reg = &g_gc_heap.region_stack[target_depth];
  if (reg->escaped || g_gc_heap.pin_all_depth > 0 ||
      (reg->block_count < SK_GC_REGION_EVAC_MIN_BLOCKS &&
       reg->large_count == 0) ||
      sk_gc_region_has_external_root_multi(reg, root_val ? &root_val : NULL,
                                           root_val ? 1 : 0)) {
    *out = root_val;
    return 1;
  }

  sk_gc_reset_active_cursors();

  sk_gc_in_collect = 2;
  g_gc_heap.region_collect_calls++;

  sk_gc_region_t old_reg = *reg;
  memset(reg, 0, sizeof(*reg));
  reg->id = sk_gc_alloc_region_id(old_reg.id);
  reg->is_obstack_region = old_reg.is_obstack_region;
  void* res = root_val;
  size_t evac_bytes = res != NULL ? sk_gc_region_evacuate_roots(
                                        &res, 1, old_reg.id, &old_reg, reg)
                                  : 0;
  sk_gc_region_free_detached(&old_reg);
  g_gc_heap.old_bytes_since_major += evac_bytes;
  sk_gc_in_collect = 0;
  if (evac_bytes > 0 &&
      g_gc_heap.old_bytes_since_major >= g_gc_heap.major_threshold) {
    sk_gc_collect_with_roots(&res, 1);
  }
  *out = res;
  return 1;
}

void* SKIP_gc_region_enter(void) {
  return sk_gc_region_push_internal(1);
}

void SKIP_gc_region_exit_void(void* token) {
  if (!sk_gc_region_is_token(token)) return;
  sk_gc_region_exit_common(token, NULL, 0, 0, 0);
}

void SKIP_gc_region_exit_ptrs(void* token, void** roots, uint32_t count) {
  if (!sk_gc_region_is_token(token)) return;
  size_t min_blocks = g_gc_heap.region_evac_min_blocks > 0
                          ? (size_t)g_gc_heap.region_evac_min_blocks
                          : SK_GC_REGION_EVAC_MIN_BLOCKS;
  sk_gc_region_exit_common(token, roots, count, min_blocks, 0);
}

void* SKIP_gc_region_exit_ptr(void* token, void* root) {
  void* res = root;
  SKIP_gc_region_exit_ptrs(token, &res, 1);
  return res;
}

void SKIP_gc_region_unwind(void* token) {
  if (!sk_gc_region_is_token(token)) return;
  if (sk_gc_in_collect == 2) return;
  sk_gc_region_t* target = (sk_gc_region_t*)token;
  uint32_t target_depth = (uint32_t)(target - &g_gc_heap.region_stack[0]);
  if (target_depth == 0 || target_depth > g_gc_heap.region_depth) return;

  sk_gc_reset_active_cursors();

  sk_gc_in_collect = 1;
  // On C++ exception unwind, `skip::SkipException` already holds the raw
  // exception pointer: merge without moving so the in-flight exception stays
  // valid.
  while (g_gc_heap.region_depth >= target_depth) {
    sk_gc_region_t* inner = &g_gc_heap.region_stack[g_gc_heap.region_depth];
    sk_gc_region_t* below = &g_gc_heap.region_stack[g_gc_heap.region_depth - 1];
    sk_gc_region_merge_into(inner, below);
    g_gc_heap.region_depth--;
  }
  sk_gc_region_restore_parent_cursors(
      &g_gc_heap.region_stack[g_gc_heap.region_depth]);
  sk_gc_in_collect = 0;
}

#ifdef SKIP64
/*****************************************************************************/
/* Thread-local GC heaps for `parallel_map` worker threads.                  */
/*****************************************************************************/

typedef struct {
  sk_gc_block_t* all_blocks;
  sk_gc_block_t* empty_blocks;
  sk_gc_large_t* large_list;
  uintptr_t* block_set;
  size_t block_set_cap;
  uintptr_t block_min_addr;
  uintptr_t block_max_addr;
  sk_gc_large_t** large_set;
  size_t large_set_cap;
  size_t large_set_len;
  uintptr_t large_min_addr;
  uintptr_t large_max_addr;
} sk_gc_detached_heap_t;

void SKIP_gc_worker_enable(void) {
  sk_gc_init_heap_internal(1);
  sk_gc_enabled = 1;
  sk_obstack_set_gc_hook(SKIP_gc_alloc_scan);
  sk_obstack_set_gc_mem_hooks(sk_gc_allocated_bytes, SKIP_gc_collect);
  sk_obstack_set_gc_region_hooks(
      sk_gc_region_push, sk_gc_region_destroy, sk_gc_region_destroy_with_value,
      sk_gc_region_collect_with_value, sk_gc_region_is_token);
  sk_obstack_set_gc_pin_hooks(SKIP_gc_pin_all_push, SKIP_gc_pin_all_pop);
}

void* SKIP_gc_worker_detach(void) {
  sk_gc_flush_cursors();
  sk_gc_enabled = 0;
  sk_gc_in_collect = 0;
  sk_gc_exn_root = NULL;
  sk_gc_stack_top = NULL;
  sk_obstack_set_gc_hook(NULL);
  sk_obstack_set_gc_mem_hooks(NULL, NULL);
  sk_obstack_set_gc_region_hooks(NULL, NULL, NULL, NULL, NULL);
  sk_obstack_set_gc_pin_hooks(NULL, NULL);

  sk_gc_detached_heap_t* det =
      (sk_gc_detached_heap_t*)calloc(1, sizeof(sk_gc_detached_heap_t));
  if (det == NULL) {
    fprintf(stderr, "Error: out of memory detaching worker GC heap\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  det->all_blocks = g_gc_heap.all_blocks;
  det->empty_blocks = g_gc_heap.empty_blocks;
  det->large_list = g_gc_heap.large_list;
  det->block_set = g_gc_heap.block_set;
  det->block_set_cap = g_gc_heap.block_set_cap;
  det->block_min_addr = g_gc_heap.block_min_addr;
  det->block_max_addr = g_gc_heap.block_max_addr;
  det->large_set = g_gc_heap.large_set;
  det->large_set_cap = g_gc_heap.large_set_cap;
  det->large_set_len = g_gc_heap.large_set_len;
  det->large_min_addr = g_gc_heap.large_min_addr;
  det->large_max_addr = g_gc_heap.large_max_addr;

  if (g_gc_heap.young_vec != NULL) {
    sk_gc_sys_free(g_gc_heap.young_vec,
                   g_gc_heap.young_vec_cap * sizeof(sk_gc_block_t*));
  }
  if (g_gc_heap.young_bitmap != NULL) {
    sk_gc_sys_free(g_gc_heap.young_bitmap,
                   g_gc_heap.young_bitmap_cap * sizeof(uint64_t));
  }
  if (g_gc_heap.major_bitmap != NULL) {
    sk_gc_sys_free(g_gc_heap.major_bitmap,
                   g_gc_heap.major_bitmap_cap * sizeof(uint64_t));
  }
  if (g_gc_heap.young_set != NULL) {
    sk_gc_sys_free(g_gc_heap.young_set,
                   g_gc_heap.young_set_cap * sizeof(uintptr_t));
  }
  if (g_gc_heap.remset_set != NULL) {
    sk_gc_sys_free(g_gc_heap.remset_set,
                   g_gc_heap.remset_set_cap * sizeof(uintptr_t));
  }
  if (g_gc_heap.remset_list != NULL) {
    sk_gc_sys_free(g_gc_heap.remset_list,
                   g_gc_heap.remset_list_cap * sizeof(void*));
  }
  if (g_gc_heap.arr_vt_set != NULL) {
    sk_gc_sys_free(g_gc_heap.arr_vt_set,
                   g_gc_heap.arr_vt_cap * sizeof(uintptr_t));
  }
  if (g_gc_heap.pin_extra != NULL) {
    sk_gc_sys_free(g_gc_heap.pin_extra,
                   g_gc_heap.pin_extra_cap * sizeof(void*));
  }
  sk_gc_mark_stack_free(&g_gc_heap.mark_stack);

  memset(&g_gc_heap, 0, sizeof(g_gc_heap));
  return det;
}

static inline int sk_gc_detached_owns_ptr(const sk_gc_detached_heap_t* det,
                                          const void* ptr,
                                          uintptr_t* last_blk) {
  if (ptr == NULL || sk_is_tagged_int(ptr)) return 0;
  uintptr_t p = (uintptr_t)ptr;
  if (p < SK_GC_BLOCK_SIZE || (p >> 63) != 0) return 0;
  if (det->all_blocks != NULL &&
      (uintptr_t)(p - det->block_min_addr) <
          (uintptr_t)(det->block_max_addr - det->block_min_addr)) {
    uintptr_t base = p & ~SK_GC_BLOCK_MASK;
    if (*last_blk != 0 && base == *last_blk) {
      return 1;
    }
    if (sk_gc_block_set_find(det->block_set, det->block_set_cap,
                             det->block_min_addr, det->block_max_addr,
                             p) != NULL) {
      *last_blk = base;
      return 1;
    }
  }
  if (det->large_set_len != 0 &&
      (uintptr_t)(p - det->large_min_addr) <
          (uintptr_t)(det->large_max_addr - det->large_min_addr)) {
    if (sk_gc_large_set_find_obj(det->large_set, det->large_set_cap,
                                 det->large_set_len, det->large_min_addr,
                                 det->large_max_addr, p) != NULL) {
      return 1;
    }
  }
  return 0;
}

static char* sk_gc_worker_transfer_obj(const sk_gc_detached_heap_t* det,
                                       sk_gc_mark_stack_t* scan_q, char* obj,
                                       uintptr_t* last_blk) {
  if (obj == NULL || sk_is_tagged_int(obj) ||
      !sk_gc_detached_owns_ptr(det, obj, last_blk)) {
    return obj;
  }
  uintptr_t tag = (uintptr_t)(container_of(obj, sk_class_inst_t, data)->vtable);
  if ((tag & 0x2) != 0) {
    sk_string_t* s = get_sk_string(obj);
    if (s->size == (uint32_t)-1) {
      return *(char**)obj;
    }
    size_t total_bytes = sk_string_header_size + (size_t)s->size + 1;
    char* new_mem = SKIP_gc_alloc_noscan(total_bytes);
    memcpy(new_mem, obj - sk_string_header_size, total_bytes);
    char* new_obj = new_mem + sk_string_header_size;
    s->size = (uint32_t)-1;
    *(char**)obj = new_obj;
    return new_obj;
  }
  if ((tag & 0x1) != 0) {
    return (char*)(tag & ~(uintptr_t)1);
  }
  SKIP_gc_type_t* ty = get_gc_type(obj);
  sk_gc_record_vtable(tag, ty_is_array(ty));
  size_t left = uninterned_metadata_byte_size(ty);
  size_t len = skip_object_len(ty, obj);
  size_t total_bytes = left + (size_t)ty->m_userByteSize * len;
  int is_scan = (ty->m_refsHintMask & 1) != 0;
  char* new_mem = is_scan ? SKIP_gc_alloc_scan(total_bytes)
                          : SKIP_gc_alloc_noscan(total_bytes);
  memcpy(new_mem, obj - left, total_bytes);
  char* new_obj = new_mem + left;
  container_of(obj, sk_class_inst_t, data)->vtable =
      (void*)((uintptr_t)new_obj | 1);
  if (is_scan) {
    sk_gc_mark_stack_push(scan_q, new_obj);
  }
  return new_obj;
}

void* SKIP_gc_worker_transfer(void* detached, void* root) {
  if (detached == NULL || root == NULL || sk_is_tagged_int(root)) return root;
  sk_gc_detached_heap_t* det = (sk_gc_detached_heap_t*)detached;
  if (det->all_blocks == NULL && det->large_list == NULL) return root;

  SKIP_gc_pin_all_push();
  sk_gc_mark_stack_t scan_q = {NULL, 0, 0};
  sk_gc_mark_stack_init(&scan_q, STACK_INIT_CAPACITY);

  // If a shadow-stack frame is active (`sk_gc_stack_top != NULL`), native C
  // stack scanning is bypassed; push a local frame so `new_root` and the
  // current `owner` stay rooted if allocation triggers a GC mid-transfer.
  int pushed_frame = 0;
  struct {
    sk_gc_frame_t* prev;
    uint32_t count;
    uint32_t reserved;
    void* roots[2];
  } frame;
  frame.roots[0] = NULL;
  frame.roots[1] = NULL;
  if (sk_gc_stack_top != NULL) {
    SKIP_gc_push_frame((sk_gc_frame_t*)&frame, 2);
    pushed_frame = 1;
  }

  uint64_t start_gc = g_gc_heap.minor_collections + g_gc_heap.major_collections;
  uintptr_t last_blk = 0;
  void* new_root =
      sk_gc_worker_transfer_obj(det, &scan_q, (char*)root, &last_blk);
  frame.roots[0] = new_root;
  while (scan_q.head > 0) {
    char* owner = (char*)sk_gc_mark_stack_pop(&scan_q);
    frame.roots[1] = owner;
    if (owner == NULL || sk_is_tagged_int(owner) || SKIP_is_string(owner)) {
      continue;
    }
    SKIP_gc_type_t* ty = get_gc_type(owner);
    if (ty == NULL || (ty->m_refsHintMask & 1) == 0) continue;
    SK_GC_FOR_EACH_REF_SLOT(owner, ty, slot, {
      void* child = *slot;
      if (child != NULL && !sk_is_tagged_int(child)) {
        void* moved =
            sk_gc_worker_transfer_obj(det, &scan_q, (char*)child, &last_blk);
        if (moved != child) {
          *slot = moved;
        }
        // Every `owner` in `scan_q` was freshly allocated as YOUNG during
        // this transfer; skip write barriers unless a GC ran mid-transfer
        // and may have promoted earlier owners to OLD.
        if (__builtin_expect((g_gc_heap.minor_collections +
                              g_gc_heap.major_collections) != start_gc,
                             0)) {
          SKIP_gc_write_barrier(owner, moved);
        }
      }
    });
  }

  if (pushed_frame) {
    SKIP_gc_pop_frame((sk_gc_frame_t*)&frame);
  }
  sk_gc_mark_stack_free(&scan_q);
  SKIP_gc_pin_all_pop();
  return new_root;
}

void SKIP_gc_worker_release(void* detached) {
  if (detached == NULL) return;
  sk_gc_detached_heap_t* det = (sk_gc_detached_heap_t*)detached;
  sk_gc_free_block_chain_os(det->all_blocks, 1);
  sk_gc_free_block_chain_os(det->empty_blocks, 0);
  for (sk_gc_large_t* lg = det->large_list; lg != NULL;) {
    sk_gc_large_t* next = lg->next;
    sk_gc_sys_free(lg, sizeof(sk_gc_large_t) + lg->payload_size);
    lg = next;
  }
  if (det->block_set != NULL) {
    sk_gc_sys_free(det->block_set, det->block_set_cap * sizeof(uintptr_t));
  }
  if (det->large_set != NULL) {
    sk_gc_sys_free(det->large_set, det->large_set_cap * sizeof(sk_gc_large_t*));
  }
  free(det);
}

typedef struct {
  sk_gc_heap_t heap;
  sk_gc_frame_t* stack_top;
  void* exn_root;
  uintptr_t young_scan_blk;
  int enabled;
  int in_collect;
} sk_gc_saved_heap_t;

void* SKIP_gc_worker_save(void) {
  if (sk_gc_in_collect != 0) {
    fprintf(stderr, "Error: cannot save GC heap during active collection\n");
    abort();
  }
  sk_gc_flush_cursors();
  sk_gc_saved_heap_t* saved =
      (sk_gc_saved_heap_t*)malloc(sizeof(sk_gc_saved_heap_t));
  if (saved == NULL) {
    fprintf(stderr, "Error: out of memory saving caller GC heap\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  saved->heap = g_gc_heap;
  saved->stack_top = sk_gc_stack_top;
  saved->exn_root = sk_gc_exn_root;
  saved->young_scan_blk = sk_gc_young_scan_blk;
  saved->enabled = sk_gc_enabled;
  saved->in_collect = sk_gc_in_collect;

  memset(&g_gc_heap, 0, sizeof(g_gc_heap));
  sk_gc_stack_top = NULL;
  sk_gc_exn_root = NULL;
  sk_gc_young_scan_blk = 0;
  sk_gc_enabled = 0;
  sk_gc_in_collect = 0;
  sk_gc_scan_ptr = NULL;
  sk_gc_scan_end = NULL;
  sk_gc_noscan_ptr = NULL;
  sk_gc_noscan_end = NULL;
  return saved;
}

const void* SKIP_gc_worker_saved_heap(const void* saved) {
  if (saved == NULL) return NULL;
  const sk_gc_saved_heap_t* s = (const sk_gc_saved_heap_t*)saved;
  return s->enabled ? (const void*)&s->heap : NULL;
}

void SKIP_gc_worker_restore(void* saved) {
  if (saved == NULL) return;
  sk_gc_saved_heap_t* s = (sk_gc_saved_heap_t*)saved;
  g_gc_heap = s->heap;
  sk_gc_stack_top = s->stack_top;
  sk_gc_exn_root = s->exn_root;
  sk_gc_young_scan_blk = s->young_scan_blk;
  sk_gc_enabled = s->enabled;
  sk_gc_in_collect = s->in_collect;
  sk_gc_scan_ptr = NULL;
  sk_gc_scan_end = NULL;
  sk_gc_noscan_ptr = NULL;
  sk_gc_noscan_end = NULL;
  if (sk_gc_enabled) {
    sk_obstack_set_gc_hook(SKIP_gc_alloc_scan);
    sk_obstack_set_gc_mem_hooks(sk_gc_allocated_bytes, SKIP_gc_collect);
    sk_obstack_set_gc_region_hooks(
        sk_gc_region_push, sk_gc_region_destroy,
        sk_gc_region_destroy_with_value, sk_gc_region_collect_with_value,
        sk_gc_region_is_token);
    sk_obstack_set_gc_pin_hooks(SKIP_gc_pin_all_push, SKIP_gc_pin_all_pop);
  }
  free(s);
}
#endif
