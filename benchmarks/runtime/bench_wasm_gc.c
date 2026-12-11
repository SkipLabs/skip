// Copyright (c) SkipLabs, Inc. and its affiliates. All rights reserved.
// Licensed under the MIT License.
//
// Wasm32 (SKIP32) microbenchmarks for the hybrid generational Immix GC
// (skiplang/prelude/runtime/gc_heap.c + memory.c):
//   - wasm-minor-evac: nursery allocation churn + minor GC DAG evacuation
//   - wasm-major-mark: serial Major GC mark/sweep on binary tree & shared DAG
//   - wasm-region-evac: @gc region enter/exit & multi-block survivor evacuation
//   - wasm-linear-pressure: tight linear-memory ceiling triggering
//     sk32_gc_oom_hook reclaim & 64 KiB segment reuse
// Covers PRs #2035, #2036, #2052, #2057, #2066, #2070, #2081, #2092.

#define SKIP32 1
#include "copy.c"
#include "free.c"
#include "gc_heap.c"
#include "hashtable.c"
#include "intern.c"
#include "memory.c"
#include "obstack.c"
#include "runtime.c"
#include "stack.c"
#include "string.c"

extern void js_abort(int32_t code);

void* memset(void* dst, int c, size_t n) {
  unsigned char* p = (unsigned char*)dst;
  unsigned char b = (unsigned char)c;
  if (n >= 16 && (((uintptr_t)p & 7) == 0)) {
    uint64_t w = (uint64_t)b;
    w |= w << 8;
    w |= w << 16;
    w |= w << 32;
    uint64_t* pw = (uint64_t*)p;
    size_t words = n >> 3;
    for (size_t i = 0; i < words; i++) pw[i] = w;
    p += words << 3;
    n &= 7;
  }
  for (size_t i = 0; i < n; i++) p[i] = b;
  return dst;
}

void* memcpy(void* dst, const void* src, size_t n) {
  unsigned char* d = (unsigned char*)dst;
  const unsigned char* s = (const unsigned char*)src;
  if (n >= 16 && (((uintptr_t)d & 7) == 0) && (((uintptr_t)s & 7) == 0)) {
    uint64_t* dw = (uint64_t*)d;
    const uint64_t* sw = (const uint64_t*)s;
    size_t words = n >> 3;
    for (size_t i = 0; i < words; i++) dw[i] = sw[i];
    d += words << 3;
    s += words << 3;
    n &= 7;
  }
  for (size_t i = 0; i < n; i++) d[i] = s[i];
  return dst;
}

void js_replace_exn(void* old_e, void* new_e) {
  (void)old_e;
  (void)new_e;
}
char* sk_get_external_pointer(void) {
  return NULL;
}
void SKIP_throw_cruntime(int32_t code) {
  js_abort(code);
  __builtin_trap();
}
void SKIP_invalid_utf8(void) {
  __builtin_trap();
}
Context SKIP_get_fork_context(Contexts c, Fork f) {
  (void)c;
  (void)f;
  return NULL;
}
Context SKIP_resolve_context(uint64_t t, Context r, Context d, char* s,
                             char* l) {
  (void)t;
  (void)r;
  (void)d;
  (void)s;
  (void)l;
  return NULL;
}
uint32_t SKIP_has_fork_context(Contexts c, Fork f) {
  (void)c;
  (void)f;
  return 0;
}
void SKIP_free_external_pointer(uint32_t p) {
  (void)p;
}
uint32_t SKIP_js_get_entropy(void) {
  return 0x12345678u;
}
void SKIP_print_char(uint32_t c) {
  (void)c;
}
void SKIP_exit(SkipInt code) {
  js_abort((int32_t)code);
  __builtin_trap();
}
void SKIP_call_finalize(char* a, char* b) {
  (void)a;
  (void)b;
}
char* sk_get_external_pointer_destructor(char* o) {
  (void)o;
  return NULL;
}
uint32_t sk_get_external_pointer_value(char* o) {
  (void)o;
  return 0;
}
uint32_t sk_get_magic_number(char* o) {
  (void)o;
  return 0;
}
void sk_call_external_pointer_destructor(char* d, uint32_t v) {
  (void)d;
  (void)v;
}
double SKIP_js_parse_float(char* s) {
  (void)s;
  return 0.0;
}

char* end_of_static = NULL;
unsigned char* real_heap_end = NULL;
unsigned char* heap_end = NULL;

int sk_is_static(void* ptr) {
  return (char*)ptr < end_of_static;
}
void* SKIP_getExn(void) {
  return NULL;
}
void reset_heap_end(void) {
  heap_end = real_heap_end;
}
unsigned char* decr_heap_end(size_t size) {
  if ((uintptr_t)heap_end < size ||
      (uintptr_t)heap_end - size < (uintptr_t)bump_pointer) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  heap_end -= size;
  return heap_end;
}

int SKIP_get_version(void) {
  return 1;
}
void sk_unintern_string(char* o) {
  (void)o;
}
char* sk_intern_string_palloc(char* o) {
  return o;
}

// Deterministic SplitMix64 PRNG.
static uint64_t g_rng_state = 0xC0FFEE1234567890ULL;
static inline uint64_t rng_next(void) {
  uint64_t z = (g_rng_state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

// Synthetic Skip object layouts matching compiler-emitted SKIP_gc_type_t on
// SKIP32 (4-byte pointers; vtables must be 8-byte aligned so low 3 bits are 0).
typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} gctype1_t;

typedef struct {
  void* a;
  void* b;
  uint32_t val;
  uint32_t pad;
} wnode_t;

static gctype1_t wnode_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(wnode_t),
            .m_typeIdentity = 50},
    .mask = {0x3ULL},
};
static void* wnode_vtable[2]
    __attribute__((aligned(8))) = {NULL, &wnode_ty.hdr};

typedef struct {
  uint32_t d[8];
} wblob32_t;

static gctype1_t wblob32_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(wblob32_t),
            .m_typeIdentity = 51},
    .mask = {0x0ULL},
};
static void* wblob32_vtable[2]
    __attribute__((aligned(8))) = {NULL, &wblob32_ty.hdr};

static gctype1_t ptr_arr_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 52},
    .mask = {0x1ULL},
};
static void* ptr_arr_vtable[2]
    __attribute__((aligned(8))) = {NULL, &ptr_arr_ty.hdr};

static gctype1_t u8_arr_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = 1,
            .m_typeIdentity = 53},
    .mask = {0x0ULL},
};
static void* u8_arr_vtable[2]
    __attribute__((aligned(8))) = {NULL, &u8_arr_ty.hdr};

#define GC_FRAME_DECL(name, N) \
  struct {                     \
    sk_gc_frame_t* prev;       \
    uint32_t count;            \
    uint32_t reserved;         \
    void* roots[(N)];          \
  } name
#define GC_FRAME_PTR(name) ((sk_gc_frame_t*)&(name))

// Allocate a wnode_t and read child pointers from rooted slots *after*
// allocation so exact shadow-stack evacuation during SKIP_gc_alloc_scan cannot
// leave stale pointers.
static inline wnode_t* alloc_wnode_rooted(void** root_a, void** root_b,
                                          uint32_t val) {
  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(wnode_t));
  *(void**)mem = wnode_vtable;
  wnode_t* n = (wnode_t*)(mem + sizeof(void*));
  n->a = root_a != NULL ? *root_a : NULL;
  n->b = root_b != NULL ? *root_b : NULL;
  n->val = val;
  n->pad = 0;
  return n;
}

static inline wblob32_t* alloc_wblob32(uint32_t v) {
  char* mem = SKIP_gc_alloc_noscan(sizeof(void*) + sizeof(wblob32_t));
  *(void**)mem = wblob32_vtable;
  wblob32_t* b = (wblob32_t*)(mem + sizeof(void*));
  b->d[0] = v;
  b->d[1] = v + 1;
  b->d[2] = v + 2;
  b->d[3] = v + 3;
  b->d[4] = v + 4;
  b->d[5] = v + 5;
  b->d[6] = v + 6;
  b->d[7] = v + 7;
  return b;
}

static void** alloc_ptr_array(uint32_t len) {
  size_t sz = offsetof(sk_array_t, data) + (size_t)len * sizeof(void*);
  char* mem = SKIP_gc_calloc_scan(sz);
  sk_array_t* arr = (sk_array_t*)mem;
  arr->length = len;
  arr->vtable = ptr_arr_vtable;
  return (void**)arr->data;
}

static char* alloc_large_u8_array(uint32_t len) {
  size_t sz = offsetof(sk_array_t, data) + (size_t)len;
  char* mem = SKIP_gc_alloc_noscan(sz);
  sk_array_t* arr = (sk_array_t*)mem;
  arr->length = len;
  arr->vtable = u8_arr_vtable;
  arr->data[0] = (char)(len & 0xFFu);
  arr->data[len - 1] = (char)((len >> 8) & 0xFFu);
  return arr->data;
}

static int g_inited = 0;
static uintptr_t g_heap_start = 0;
static volatile uint32_t g_sink = 0;

void bench_init_heap(uint32_t cap_mb) {
  if (g_inited) return;
  uintptr_t cur = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)cur;
  g_heap_start = cur;
  real_heap_end = (unsigned char*)(cur + (size_t)cap_mb * 1024u * 1024u);
  heap_end = real_heap_end;
  end_of_static = (char*)&__heap_base;
  SKIP_gc_enable();
  g_inited = 1;
}

// 1a. Nursery allocation churn with short-lived chains rooted on shadow stack.
uint32_t bench_minor_alloc_churn(uint32_t allocs) {
  bench_init_heap(112);
  GC_FRAME_DECL(frame, 1);
  frame.roots[0] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(frame), 1);

  for (uint32_t i = 0; i < allocs; i++) {
    if ((i & 15u) == 0u) {
      frame.roots[0] = NULL;
    }
    wnode_t* cur = alloc_wnode_rooted(&frame.roots[0], NULL, i);
    frame.roots[0] = cur;
  }

  wnode_t* last = (wnode_t*)frame.roots[0];
  uint32_t acc = last != NULL ? last->val : 0u;
  SKIP_gc_pop_frame(GC_FRAME_PTR(frame));
  g_sink ^= acc;
  return acc;
}

// 1b. Minor GC DAG evacuation with OLD->YOUNG edges & exact shadow frames.
uint32_t bench_minor_evac_dag(uint32_t rounds, uint32_t nodes_per_round) {
  bench_init_heap(112);
  GC_FRAME_DECL(frame, 4);
  frame.roots[0] = NULL;  // old_anchors
  frame.roots[1] = NULL;  // prev
  frame.roots[2] = NULL;  // prev2
  frame.roots[3] = NULL;  // scratch left
  SKIP_gc_push_frame(GC_FRAME_PTR(frame), 4);

  void** old_anchors = alloc_ptr_array(512);
  frame.roots[0] = old_anchors;
  for (uint32_t i = 0; i < 512; i++) {
    wnode_t* nd = alloc_wnode_rooted(NULL, NULL, i);
    old_anchors = (void**)frame.roots[0];
    SKIP_gc_write_barrier(old_anchors, nd);
    old_anchors[i] = nd;
  }
  SKIP_gc_collect();  // promote anchors to OLD

  uint32_t acc = 0;
  for (uint32_t r = 0; r < rounds; r++) {
    frame.roots[1] = NULL;
    frame.roots[2] = NULL;
    for (uint32_t i = 0; i < nodes_per_round; i++) {
      old_anchors = (void**)frame.roots[0];
      frame.roots[3] = (i & 7u) == 0u ? old_anchors[i & 511u] : frame.roots[1];
      wnode_t* cur = alloc_wnode_rooted(&frame.roots[3], &frame.roots[2],
                                        r * nodes_per_round + i);
      frame.roots[2] = frame.roots[1];
      frame.roots[1] = cur;
    }
    old_anchors = (void**)frame.roots[0];
    SKIP_gc_write_barrier(old_anchors, frame.roots[1]);
    old_anchors[r & 511u] = frame.roots[1];
    SKIP_gc_collect_minor();
    wnode_t* root = (wnode_t*)frame.roots[1];
    if (root != NULL) acc += root->val;
  }

  SKIP_gc_pop_frame(GC_FRAME_PTR(frame));
  g_sink ^= acc;
  return acc;
}

// 2. Major GC mark/sweep on binary tree & shared DAG.
static GC_FRAME_DECL(g_major_frame, 1);
static int g_major_frame_active = 0;

static wnode_t* build_tree(uint32_t depth, uint32_t tag) {
  if (depth == 0) return alloc_wnode_rooted(NULL, NULL, tag);
  GC_FRAME_DECL(f, 2);
  f.roots[0] = NULL;
  f.roots[1] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 2);
  f.roots[0] = build_tree(depth - 1, tag * 2u + 1u);
  f.roots[1] = build_tree(depth - 1, tag * 2u + 2u);
  wnode_t* n = alloc_wnode_rooted(&f.roots[0], &f.roots[1], tag);
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));
  return n;
}

static void** build_shared_dag(uint32_t n) {
  GC_FRAME_DECL(f, 3);
  f.roots[0] = NULL;  // arr
  f.roots[1] = NULL;  // a
  f.roots[2] = NULL;  // b
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 3);

  void** arr = alloc_ptr_array(n);
  f.roots[0] = arr;
  g_rng_state = 0xC0FFEE1234567890ULL;
  for (uint32_t i = 0; i < n; i++) {
    arr = (void**)f.roots[0];
    f.roots[1] = i > 0 ? arr[(uint32_t)(rng_next() % i)] : NULL;
    f.roots[2] = i > 1 ? arr[(uint32_t)(rng_next() % i)] : NULL;
    wnode_t* nd = alloc_wnode_rooted(&f.roots[1], &f.roots[2], i);
    arr = (void**)f.roots[0];
    SKIP_gc_write_barrier(arr, nd);
    arr[i] = nd;
  }

  void** res = (void**)f.roots[0];
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));
  return res;
}

uint32_t bench_major_tree_setup(uint32_t depth) {
  bench_init_heap(112);
  if (g_major_frame_active) {
    SKIP_gc_pop_frame(GC_FRAME_PTR(g_major_frame));
    g_major_frame_active = 0;
  }
  g_major_frame.roots[0] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(g_major_frame), 1);
  g_major_frame_active = 1;
  g_major_frame.roots[0] = build_tree(depth, 1u);
  SKIP_gc_collect();  // promote to OLD
  return (uint32_t)SKIP_gc_live_bytes();
}

uint32_t bench_major_dag_setup(uint32_t nodes) {
  bench_init_heap(112);
  if (g_major_frame_active) {
    SKIP_gc_pop_frame(GC_FRAME_PTR(g_major_frame));
    g_major_frame_active = 0;
  }
  g_major_frame.roots[0] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(g_major_frame), 1);
  g_major_frame_active = 1;
  g_major_frame.roots[0] = build_shared_dag(nodes);
  SKIP_gc_collect();  // promote to OLD
  return (uint32_t)SKIP_gc_live_bytes();
}

uint32_t bench_major_collect(uint32_t gcs) {
  for (uint32_t i = 0; i < gcs; i++) {
    SKIP_gc_collect();
  }
  return (uint32_t)SKIP_gc_live_bytes();
}

void bench_major_teardown(void) {
  if (g_major_frame_active) {
    g_major_frame.roots[0] = NULL;
    SKIP_gc_pop_frame(GC_FRAME_PTR(g_major_frame));
    g_major_frame_active = 0;
  }
}

// 3a. @gc region enter/exit_void cycles.
uint32_t bench_region_enter_exit(uint32_t iters) {
  bench_init_heap(112);
  uint32_t acc = 0;
  for (uint32_t i = 0; i < iters; i++) {
    void* tok = SKIP_gc_region_enter();
    wnode_t* tmp = alloc_wnode_rooted(NULL, NULL, i);
    acc += tmp->val;
    SKIP_gc_region_exit_void(tok);
  }
  g_sink ^= acc;
  return acc;
}

// 3b. @gc region evacuation with multi-block surviving graphs (>32 blocks).
uint32_t bench_region_evac(uint32_t rounds, uint32_t survivor_nodes,
                           uint32_t scratch_blobs) {
  bench_init_heap(112);
  GC_FRAME_DECL(frame, 2);
  frame.roots[0] = NULL;  // kept across rounds
  frame.roots[1] = NULL;  // surv chain inside region
  SKIP_gc_push_frame(GC_FRAME_PTR(frame), 2);

  uint32_t acc = 0;
  for (uint32_t r = 0; r < rounds; r++) {
    void* tok = SKIP_gc_region_enter();
    frame.roots[1] = NULL;

    // Inner frame holds temporary region-local scratch so mid-region minor GCs
    // keep >32 Immix blocks allocated in the region until exit_ptr evacuates
    // only `surv` and bulk-frees all scratch blocks.
    GC_FRAME_DECL(scratch_frame, 1);
    scratch_frame.roots[0] = NULL;
    SKIP_gc_push_frame(GC_FRAME_PTR(scratch_frame), 1);

    for (uint32_t i = 0; i < survivor_nodes; i++) {
      wnode_t* cur = alloc_wnode_rooted(&frame.roots[1], NULL, r + i);
      frame.roots[1] = cur;
    }

    void** scratch = alloc_ptr_array(scratch_blobs);
    scratch_frame.roots[0] = scratch;
    for (uint32_t i = 0; i < scratch_blobs; i++) {
      wblob32_t* b = alloc_wblob32(r + i);
      scratch = (void**)scratch_frame.roots[0];
      SKIP_gc_write_barrier(scratch, b);
      scratch[i] = b;
      acc ^= b->d[0];
    }

    // Drop scratch frame before exiting region so only `surv` escapes.
    scratch_frame.roots[0] = NULL;
    SKIP_gc_pop_frame(GC_FRAME_PTR(scratch_frame));

    void* surv = frame.roots[1];
    frame.roots[1] = NULL;
    void* kept = SKIP_gc_region_exit_ptr(tok, surv);
    frame.roots[0] = kept;
    if (kept != NULL) acc += ((wnode_t*)kept)->val;
  }

  SKIP_gc_pop_frame(GC_FRAME_PTR(frame));
  g_sink ^= acc;
  return acc;
}

// 4. Tight linear-memory pressure: repeatedly promote OLD objects + large
// buffers + persistent segments inside a tight Wasm32 heap cap so Major GC and
// sk32_gc_oom_hook reclaim OLD blocks, dead large objects, and persistent
// quarantine segments and reuse 64 KiB segments without hitting OOM.
uint32_t bench_linear_pressure(uint32_t heap_mb, uint32_t rounds,
                               uint32_t garbage_per_round) {
  bench_init_heap(heap_mb);
  GC_FRAME_DECL(frame, 3);
  frame.roots[0] = NULL;  // live anchor array
  frame.roots[1] = NULL;  // rotating window promoted to OLD then dropped
  frame.roots[2] = NULL;  // transient chain
  SKIP_gc_push_frame(GC_FRAME_PTR(frame), 3);

  // Seed ~1.5 MiB of persistent live GC data so every Major GC has real live
  // graph work to trace and retain.
  const uint32_t anchor_n = 30000u;
  void** anchors = alloc_ptr_array(anchor_n);
  frame.roots[0] = anchors;
  for (uint32_t i = 0; i < anchor_n; i++) {
    wnode_t* nd = alloc_wnode_rooted(NULL, NULL, i);
    anchors = (void**)frame.roots[0];
    SKIP_gc_write_barrier(anchors, nd);
    anchors[i] = nd;
  }

  void** window = alloc_ptr_array(128);
  frame.roots[1] = window;
  SKIP_gc_collect();

  uint32_t acc = 0;
  for (uint32_t r = 0; r < rounds; r++) {
    // Persistent segment churn (quarantined until major GC releases it).
    void* pchunks[64];
    for (uint32_t k = 0; k < 64; k++) {
      pchunks[k] = sk_palloc(4096);
      ((uint32_t*)pchunks[k])[0] = r + k;
    }
    for (uint32_t k = 0; k < 64; k++) {
      acc += ((uint32_t*)pchunks[k])[0];
      sk_pfree_size(pchunks[k], 4096);
    }

    // Rotate 64 large noscan arrays (1 MiB) + 64 small chains (~0.5 MiB) into
    // `window` so minor GC promotes them to OLD, then overwrite on next round.
    for (uint32_t k = 0; k < 64; k++) {
      char* lg = alloc_large_u8_array(16384);
      window = (void**)frame.roots[1];
      SKIP_gc_write_barrier(window, lg);
      window[k] = lg;
      acc += (uint32_t)(unsigned char)lg[0];
    }
    for (uint32_t k = 0; k < 64; k++) {
      frame.roots[2] = NULL;
      for (uint32_t j = 0; j < 256; j++) {
        wnode_t* nd = alloc_wnode_rooted(&frame.roots[2], NULL, r + k + j);
        frame.roots[2] = nd;
      }
      window = (void**)frame.roots[1];
      SKIP_gc_write_barrier(window, frame.roots[2]);
      window[64u + k] = frame.roots[2];
    }
    frame.roots[2] = NULL;

    // Small young churn triggers minor GC, promoting `window` into OLD.
    for (uint32_t i = 0; i < garbage_per_round; i++) {
      wblob32_t* b = alloc_wblob32(r + i);
      acc ^= b->d[0];
    }
  }

  anchors = (void**)frame.roots[0];
  acc += ((wnode_t*)anchors[anchor_n - 1])->val;
  SKIP_gc_pop_frame(GC_FRAME_PTR(frame));
  g_sink ^= acc;
  return acc;
}

uint32_t bench_get_minor_gcs(void) {
  return (uint32_t)SKIP_gc_minor_collections();
}

uint32_t bench_get_major_gcs(void) {
  return (uint32_t)SKIP_gc_major_collections();
}

uint32_t bench_get_region_evacs(void) {
  return (uint32_t)g_gc_heap.region_evac_calls;
}

uint32_t bench_get_live_bytes(void) {
  return (uint32_t)SKIP_gc_live_bytes();
}

uint32_t bench_get_linear_used_bytes(void) {
  if (!g_inited || (uintptr_t)bump_pointer < g_heap_start) return 0u;
  return (uint32_t)((uintptr_t)bump_pointer - g_heap_start);
}
