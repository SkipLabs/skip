// Copyright (c) SkipLabs, Inc. and its affiliates. All rights reserved.
// Licensed under the MIT License.
//
// Fine-grained C microbenchmarks for the hybrid generational Immix GC
// (skiplang/prelude/runtime/gc_heap.c).
// Covers PRs #2035, #2036, #2045, #2057, #2066, #2070, #2081, #2089, #2092,
// #2093.
//
// Compiled as a separate translation unit and linked against separately
// compiled runtime .o files (matching libskip_runtime64.a).

#include <pthread.h>

#include "bench_common.h"

BENCH_DEFINE_RUNTIME_STUBS()
BENCH_DEFINE_MALLOC_STUBS()

// Obstack declarations from obstack.c (not exposed in runtime.h).
typedef struct sk_saved_obstack sk_saved_obstack_t;
extern sk_saved_obstack_t* SKIP_new_Obstack(void);
extern void SKIP_destroy_Obstack(sk_saved_obstack_t* saved);

// Synthetic Skip object layouts matching compiler-emitted SKIP_gc_type_t.
typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} gctype1_t;

typedef struct {
  void* a;
  void* b;
  int64_t val;
} node_t;

static gctype1_t node_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(node_t),
            .m_typeIdentity = 10},
    .mask = {0x3},
};
static void* node_vtable[2] = {NULL, &node_ty.hdr};

typedef struct {
  int64_t x;
  int64_t y;
  int64_t z;
  int64_t w;
} blob32_t;

static gctype1_t blob32_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(blob32_t),
            .m_typeIdentity = 11},
    .mask = {0x0},
};
static void* blob32_vtable[2] = {NULL, &blob32_ty.hdr};

static gctype1_t ptr_arr_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 12},
    .mask = {0x1},
};
static void* ptr_arr_vtable[2] = {NULL, &ptr_arr_ty.hdr};

static gctype1_t u8_arr_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = 1,
            .m_typeIdentity = 13},
    .mask = {0x0},
};
static void* u8_arr_vtable[2] = {NULL, &u8_arr_ty.hdr};

static inline node_t* alloc_node(void* a, void* b, int64_t val) {
  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(node_t));
  *(void**)mem = node_vtable;
  node_t* n = (node_t*)(mem + sizeof(void*));
  n->a = a;
  n->b = b;
  n->val = val;
  return n;
}

static inline blob32_t* alloc_blob32(int64_t v) {
  char* mem = SKIP_gc_alloc_noscan(sizeof(void*) + sizeof(blob32_t));
  *(void**)mem = blob32_vtable;
  blob32_t* b = (blob32_t*)(mem + sizeof(void*));
  b->x = v;
  b->y = v + 1;
  b->z = v + 2;
  b->w = v + 3;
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
  return arr->data;
}

// Fixed-size shadow-stack frame matching sk_gc_frame_t layout without
// -Wgnu-variable-sized-type-not-at-end warnings.
#define GC_FRAME_DECL(name, N) \
  struct {                     \
    sk_gc_frame_t* prev;       \
    uint32_t count;            \
    uint32_t reserved;         \
    void* roots[(N)];          \
  } name
#define GC_FRAME_PTR(name) ((sk_gc_frame_t*)&(name))

// 1. minor-alloc-churn: 5M nursery allocations with short-lived churn (#2066,
// #2081, #2092).
static void bench_minor_alloc_churn(int quick) {
  const uint64_t n = quick ? 2000000ULL : 5000000ULL;
  uint64_t minor0 = SKIP_gc_minor_collections();
  uint64_t t0 = bench_now_ns();
  node_t* last = NULL;
  for (uint64_t i = 0; i < n; i++) {
    node_t* cur = alloc_node((i & 15) ? last : NULL, NULL, (int64_t)i);
    last = cur;
  }
  uint64_t t1 = bench_now_ns();
  uint64_t minor1 = SKIP_gc_minor_collections();
  bench_sink_ptr = last;
  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ns_per_alloc", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
  bench_emit_metric("minor_gcs", (double)(minor1 - minor0), "count", "info",
                    0.0);
  bench_emit_metric("peak_rss_mb", bench_peak_rss_mb(), "MB", "lower", 5.0);
}

// 2. minor-evac-dag: 200 minor GCs evacuating shared DAGs (#2081, #2092).
static void bench_minor_evac_dag(int quick) {
  const int rounds = quick ? 40 : 200;
  const int nodes_per_round = 4096;

  // Seed some OLD objects so minor GCs exercise OLD->YOUNG & young_set misses.
  GC_FRAME_DECL(frame, 2);
  frame.roots[0] = NULL;
  frame.roots[1] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(frame), 2);

  void** old_anchors = alloc_ptr_array(512);
  frame.roots[0] = old_anchors;
  for (uint32_t i = 0; i < 512; i++) {
    old_anchors[i] = alloc_node(NULL, NULL, (int64_t)i);
  }
  SKIP_gc_collect();

  uint64_t t0 = bench_now_ns();
  for (int r = 0; r < rounds; r++) {
    node_t* prev = NULL;
    node_t* prev2 = NULL;
    for (int i = 0; i < nodes_per_round; i++) {
      // Mix local young edges + shared diamond edges + OLD references.
      void* left = (i & 7) == 0 ? old_anchors[i & 511] : (void*)prev;
      void* right = prev2;
      node_t* cur = alloc_node(left, right, (int64_t)(r * nodes_per_round + i));
      prev2 = prev;
      prev = cur;
    }
    frame.roots[1] = prev;
    SKIP_gc_write_barrier(old_anchors, prev);
    old_anchors[r & 511] = prev;
    SKIP_gc_collect_minor();
  }
  uint64_t t1 = bench_now_ns();
  SKIP_gc_pop_frame(GC_FRAME_PTR(frame));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("us_per_gc", (ms * 1000.0) / (double)rounds, "us/op",
                    "lower", 5.0);
}

// Helper: build balanced binary tree of depth d (2^(d+1) - 1 nodes).
static node_t* build_tree(int depth, int64_t tag) {
  if (depth <= 0) return alloc_node(NULL, NULL, tag);
  GC_FRAME_DECL(f, 2);
  f.roots[0] = NULL;
  f.roots[1] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 2);
  f.roots[0] = build_tree(depth - 1, tag * 2 + 1);
  f.roots[1] = build_tree(depth - 1, tag * 2 + 2);
  node_t* n = alloc_node(f.roots[0], f.roots[1], tag);
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));
  return n;
}

// 3. major-serial-tree: 10 serial Major GCs on 524K zero-dup tree (#2081).
static void bench_major_serial_tree(int quick) {
  const int depth = quick ? 16 : 18;  // 131K vs 524K nodes
  const int gcs = quick ? 3 : 10;

  GC_FRAME_DECL(f, 1);
  f.roots[0] = build_tree(depth, 1);
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 1);
  SKIP_gc_collect();  // promote to OLD

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < gcs; i++) {
    SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();
  size_t live = SKIP_gc_live_bytes();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_gc", ms / (double)gcs, "ms/op", "lower", 5.0);
  bench_emit_metric("live_mb", (double)live / (1024.0 * 1024.0), "MB", "info",
                    0.0);
}

// Helper: build shared DAG of n nodes (high duplicate-edge density).
static void** build_shared_dag(uint32_t n) {
  GC_FRAME_DECL(f, 1);
  void** arr = alloc_ptr_array(n);
  f.roots[0] = arr;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 1);
  bench_rng_t rng;
  bench_rng_seed(&rng, 0xC0FFEE1234567890ULL);
  for (uint32_t i = 0; i < n; i++) {
    void* a = i > 0 ? arr[bench_rng_next(&rng) % i] : NULL;
    void* b = i > 1 ? arr[bench_rng_next(&rng) % i] : NULL;
    node_t* nd = alloc_node(a, b, (int64_t)i);
    arr = (void**)f.roots[0];
    SKIP_gc_write_barrier(arr, nd);
    arr[i] = nd;
  }
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));
  return arr;
}

// 4. major-serial-dag: 10 serial Major GCs on 400K-node shared DAG (#2081).
static void bench_major_serial_dag(int quick) {
  const uint32_t n = quick ? 100000u : 400000u;
  const int gcs = quick ? 3 : 10;

  GC_FRAME_DECL(f, 1);
  f.roots[0] = build_shared_dag(n);
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 1);
  SKIP_gc_collect();

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < gcs; i++) {
    SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_gc", ms / (double)gcs, "ms/op", "lower", 5.0);
}

// 5. major-ptr-arrays: 40 serial Major GCs on 512x1000 pointer arrays (#2081).
static void bench_major_ptr_arrays(int quick) {
  const uint32_t n_arrs = quick ? 128u : 512u;
  const uint32_t arr_len = 1000u;
  const int gcs = quick ? 8 : 40;

  GC_FRAME_DECL(f, 2);
  void** outer = alloc_ptr_array(n_arrs);
  void** leaves = alloc_ptr_array(arr_len);
  f.roots[0] = outer;
  f.roots[1] = leaves;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 2);

  for (uint32_t j = 0; j < arr_len; j++) {
    blob32_t* b = alloc_blob32((int64_t)j);
    leaves = (void**)f.roots[1];
    SKIP_gc_write_barrier(leaves, b);
    leaves[j] = b;
  }
  for (uint32_t i = 0; i < n_arrs; i++) {
    void** sub = alloc_ptr_array(arr_len);
    outer = (void**)f.roots[0];
    leaves = (void**)f.roots[1];
    for (uint32_t j = 0; j < arr_len; j++) {
      void* leaf = leaves[(i * 7 + j) % arr_len];
      SKIP_gc_write_barrier(sub, leaf);
      sub[j] = leaf;
    }
    SKIP_gc_write_barrier(outer, sub);
    outer[i] = sub;
  }
  SKIP_gc_collect();

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < gcs; i++) {
    SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_gc", ms / (double)gcs, "ms/op", "lower", 5.0);
}

// 6 & 7. major-parallel-dag / major-parallel-8t: Parallel Major GC on >32 MiB
// heap (exercises parallel block clear, BFS work stealing, and thread pool)
// (#2066, #2081, #2092, #2093).
static void bench_major_parallel(int quick, int n_gcs_full, uint32_t n_nodes) {
  // Always keep live heap >= 40 MiB (~650+ blocks) so parallel Major GC
  // (>= 32 MiB threshold in gc_heap.c) actually runs even in --quick mode.
  const uint32_t n = n_nodes;
  const int gcs = quick ? 4 : n_gcs_full;

  GC_FRAME_DECL(f, 2);
  void** roots_arr = alloc_ptr_array(16);
  void** pad_arr = alloc_ptr_array(n / 2);
  f.roots[0] = roots_arr;
  f.roots[1] = pad_arr;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 2);

  uint32_t per_root = n / 16;
  for (uint32_t r = 0; r < 16; r++) {
    void** sub = build_shared_dag(per_root);
    roots_arr = (void**)f.roots[0];
    SKIP_gc_write_barrier(roots_arr, sub);
    roots_arr[r] = sub;
  }
  for (uint32_t i = 0; i < n / 2; i++) {
    blob32_t* b = alloc_blob32((int64_t)i);
    pad_arr = (void**)f.roots[1];
    SKIP_gc_write_barrier(pad_arr, b);
    pad_arr[i] = b;
  }
  SKIP_gc_collect();

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < gcs; i++) {
    SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();
  size_t live = SKIP_gc_live_bytes();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_gc", ms / (double)gcs, "ms/op", "lower", 5.0);
  bench_emit_metric("live_mb", (double)live / (1024.0 * 1024.0), "MB", "info",
                    0.0);
}

// 8. write-barrier-old: 5M slow-path OLD->YOUNG writes in active region (#2081)
static void bench_write_barrier_old(int quick) {
  const uint64_t n = quick ? 1000000ULL : 5000000ULL;
  GC_FRAME_DECL(f, 2);
  void** old_objs = alloc_ptr_array(64);
  f.roots[0] = old_objs;
  f.roots[1] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 2);
  for (uint32_t i = 0; i < 64; i++) {
    old_objs[i] = alloc_node(NULL, NULL, (int64_t)i);
  }
  SKIP_gc_collect();  // promote old_objs to OLD

  void* reg = SKIP_gc_region_enter();
  node_t* young_val = alloc_node(NULL, NULL, 42);
  f.roots[1] = young_val;

  uint64_t t0 = bench_now_ns();
  for (uint64_t i = 0; i < n; i++) {
    node_t* owner = (node_t*)old_objs[i & 63];
    SKIP_gc_write_barrier_slow(owner, young_val);
    owner->a = young_val;
  }
  uint64_t t1 = bench_now_ns();

  SKIP_gc_region_exit_void(reg);
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ns_per_write", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 9. gc-region-enter-exit: 20k @gc region enter/exit cycles (#2036, #2066,
// #2070).
static void bench_gc_region_enter_exit(int quick) {
  const int n = quick ? 5000 : 20000;
  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < n; i++) {
    void* tok = SKIP_gc_region_enter();
    node_t* tmp = alloc_node(NULL, NULL, i);
    bench_sink_ptr = tmp;
    SKIP_gc_region_exit_void(tok);
  }
  uint64_t t1 = bench_now_ns();
  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ns_per_call", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 10. gc-region-evac: 40x @gc region evacuation with surviving graph (#2036,
// #2070, #2092).
static void bench_gc_region_evac(int quick) {
  const int rounds = quick ? 10 : 40;
  // Allocate >32 blocks (~2.5 MiB) inside each region so exit_ptr evacuates
  // survivors rather than O(1)-merging.
  const int garbage_blobs = 48000;
  const int survivor_nodes = 2000;

  GC_FRAME_DECL(f, 1);
  f.roots[0] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 1);

  uint64_t t0 = bench_now_ns();
  for (int r = 0; r < rounds; r++) {
    void* tok = SKIP_gc_region_enter();
    node_t* surv = NULL;
    for (int i = 0; i < survivor_nodes; i++) {
      surv = alloc_node(surv, NULL, i);
    }
    for (int i = 0; i < garbage_blobs; i++) {
      bench_sink_ptr = alloc_blob32(i);
    }
    void* kept = SKIP_gc_region_exit_ptr(tok, surv);
    f.roots[0] = kept;
  }
  uint64_t t1 = bench_now_ns();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_evac", ms / (double)rounds, "ms/op", "lower", 5.0);
}

// 11. gc-region-large: 10k @gc regions + 64 persistent large objects (#2066,
// #2070).
static void bench_gc_region_large(int quick) {
  const int n = quick ? 2500 : 10000;
  GC_FRAME_DECL(f, 1);
  void** larges = alloc_ptr_array(64);
  f.roots[0] = larges;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 1);
  for (uint32_t i = 0; i < 64; i++) {
    char* lg = alloc_large_u8_array(16384);
    larges = (void**)f.roots[0];
    SKIP_gc_write_barrier(larges, lg);
    larges[i] = lg;
  }
  SKIP_gc_collect();

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < n; i++) {
    void* tok = SKIP_gc_region_enter();
    node_t* tmp = alloc_node(NULL, NULL, i);
    void* kept = SKIP_gc_region_exit_ptr(tok, tmp);
    bench_sink_ptr = kept;
  }
  uint64_t t1 = bench_now_ns();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("us_per_region", (ms * 1000.0) / (double)n, "us/op",
                    "lower", 5.0);
}

// Helper with a realistic ~5 KiB stack frame to exercise native stack scanning
// on SKIP_destroy_Obstack under --gc (#2057, #2066).
__attribute__((noinline)) static void obstack_region_loop_deep(int depth,
                                                               int n) {
  volatile uint64_t pad[64];
  pad[0] = (uint64_t)depth;
  pad[63] = (uint64_t)n;
  if (depth > 0) {
    obstack_region_loop_deep(depth - 1, n);
    bench_sink_u64 ^= pad[0] ^ pad[63];
    return;
  }
  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < n; i++) {
    sk_saved_obstack_t* tok = SKIP_new_Obstack();
    node_t* tmp = alloc_node(NULL, NULL, i);
    bench_sink_u64 += (uint64_t)tmp->val;
    SKIP_destroy_Obstack(tok);
  }
  uint64_t t1 = bench_now_ns();
  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("us_per_call", (ms * 1000.0) / (double)n, "us/op", "lower",
                    5.0);
}

// 12. obstack-region-gc: 20k SKIP_new_Obstack/SKIP_destroy_Obstack under --gc
// (#2057, #2066).
static void bench_obstack_region_gc(int quick) {
  const int n = quick ? 5000 : 20000;
  // 10 frames * ~512 bytes = ~5.2 KiB native stack depth (matches #2066).
  obstack_region_loop_deep(10, n);
}

// 13. pin-clear: 2M x 4 pins + SKIP_gc_clear_pins (#2057, #2066).
static void bench_pin_clear(int quick) {
  const uint64_t n = quick ? 400000ULL : 2000000ULL;
  node_t* a = alloc_node(NULL, NULL, 1);
  node_t* b = alloc_node(NULL, NULL, 2);
  node_t* c = alloc_node(NULL, NULL, 3);
  node_t* d = alloc_node(NULL, NULL, 4);

  uint64_t t0 = bench_now_ns();
  for (uint64_t i = 0; i < n; i++) {
    SKIP_gc_pin(a);
    SKIP_gc_pin(b);
    SKIP_gc_pin(c);
    SKIP_gc_pin(d);
    SKIP_gc_clear_pins();
  }
  uint64_t t1 = bench_now_ns();
  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ns_per_cycle", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 14. calloc-small: 4M small 40-48 B SKIP_gc_calloc_{scan,noscan} (#2093).
static void bench_calloc_small(int quick) {
  const uint64_t n = quick ? 800000ULL : 4000000ULL;
  uint64_t t0 = bench_now_ns();
  for (uint64_t i = 0; i < n; i++) {
    void* p = (i & 1) ? SKIP_gc_calloc_scan(40) : SKIP_gc_calloc_noscan(48);
    bench_sink_ptr = p;
  }
  uint64_t t1 = bench_now_ns();
  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ns_per_alloc", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 15. calloc-large: 500x 256 KiB SKIP_gc_calloc_noscan (#2093).
static void bench_calloc_large(int quick) {
  const int n = quick ? 100 : 500;
  const size_t sz = 256 * 1024;
  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < n; i++) {
    void* p = SKIP_gc_calloc_noscan(sz);
    ((volatile char*)p)[0] = (char)i;
    bench_sink_ptr = p;
    if ((i & 31) == 31) SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();
  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("us_per_alloc", (ms * 1000.0) / (double)n, "us/op", "lower",
                    5.0);
}

// 16. worker-transfer: parallel_map worker GC heaps + SKIP_gc_worker_transfer
// (#2045, #2089, #2093).
typedef struct {
  const void* parent_heap;
  uint32_t nodes;
  void* detached;
  void* root;
} worker_arg_t;

static void* worker_build_dag(void* vp) {
  worker_arg_t* arg = (worker_arg_t*)vp;
  sk_gc_set_parent_heap(arg->parent_heap);
  SKIP_gc_worker_enable();

  node_t* prev = NULL;
  node_t* prev2 = NULL;
  for (uint32_t i = 0; i < arg->nodes; i++) {
    node_t* cur = alloc_node(prev, prev2, (int64_t)i);
    prev2 = prev;
    prev = cur;
  }
  arg->root = prev;
  arg->detached = SKIP_gc_worker_detach();
  return NULL;
}

static void bench_worker_transfer(int quick) {
  const int transfer_iters = quick ? 4 : 15;
  const uint32_t transfer_nodes = quick ? 25000u : 100000u;
  const int batch_iters = quick ? 10 : 40;
  const int n_workers = 4;

  const void* parent_heap = sk_gc_get_current_heap();

  // Part A: 15x 100k-node DAG transfer.
  double transfer_ms = 0.0;
  for (int it = 0; it < transfer_iters; it++) {
    worker_arg_t arg = {parent_heap, transfer_nodes, NULL, NULL};
    pthread_t th;
    pthread_create(&th, NULL, worker_build_dag, &arg);
    pthread_join(th, NULL);

    uint64_t t0 = bench_now_ns();
    void* moved = SKIP_gc_worker_transfer(arg.detached, arg.root);
    uint64_t t1 = bench_now_ns();
    transfer_ms += bench_elapsed_ms(t0, t1);
    bench_sink_ptr = moved;
    SKIP_gc_worker_release(arg.detached);
    SKIP_gc_collect();
  }

  // Part B: 40x 4-worker parallel_map batch churn (exercises warm block pool).
  uint64_t b0 = bench_now_ns();
  for (int it = 0; it < batch_iters; it++) {
    pthread_t ths[4];
    worker_arg_t args[4];
    for (int w = 0; w < n_workers; w++) {
      args[w] = (worker_arg_t){parent_heap, 4000u, NULL, NULL};
      pthread_create(&ths[w], NULL, worker_build_dag, &args[w]);
    }
    for (int w = 0; w < n_workers; w++) {
      pthread_join(ths[w], NULL);
      void* moved = SKIP_gc_worker_transfer(args[w].detached, args[w].root);
      bench_sink_ptr = moved;
      SKIP_gc_worker_release(args[w].detached);
    }
    if ((it & 7) == 7) SKIP_gc_collect();
  }
  uint64_t b1 = bench_now_ns();
  double batch_ms = bench_elapsed_ms(b0, b1);

  bench_emit_metric("transfer_ms", transfer_ms, "ms", "lower", 5.0);
  bench_emit_metric("batch_ms", batch_ms, "ms", "lower", 5.0);
  bench_emit_metric("peak_rss_mb", bench_peak_rss_mb(), "MB", "lower", 5.0);
}

// 17-19. major-parallel-pool-{4,8,12}t: 60 parallel Major GCs on a ~550-block
// (~35 MiB) leaf-heavy forest, isolating persistent worker thread pool reuse
// across clear/mark/sweep phases (#2093).
static node_t* build_shallow_tree(int depth, int64_t id) {
  if (depth == 0) {
    char* leaf = alloc_large_u8_array(4000);
    leaf[0] = (char)id;
    return alloc_node(NULL, leaf, id);
  }
  node_t* l = build_shallow_tree(depth - 1, id * 2);
  node_t* r = build_shallow_tree(depth - 1, id * 2 + 1);
  return alloc_node(l, r, id);
}

static void bench_major_parallel_pool(int quick) {
  const uint32_t n_subtrees = 68;
  const int depth = 7;  // 128 * 4 KiB leaves = ~512 KiB/subtree -> ~35 MiB live
  const int gcs = quick ? 12 : 60;

  GC_FRAME_DECL(f, 1);
  void** roots = alloc_ptr_array(n_subtrees);
  f.roots[0] = roots;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 1);

  for (uint32_t i = 0; i < n_subtrees; i++) {
    node_t* sub = build_shallow_tree(depth, (int64_t)(i + 1));
    roots = (void**)f.roots[0];
    SKIP_gc_write_barrier(roots, sub);
    roots[i] = sub;
  }
  SKIP_gc_collect();  // promote forest to OLD and warm thread pool

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < gcs; i++) {
    SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();
  size_t live = SKIP_gc_live_bytes();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_gc", ms / (double)gcs, "ms/op", "lower", 5.0);
  bench_emit_metric("live_mb", (double)live / (1024.0 * 1024.0), "MB", "info",
                    0.0);
}

// 19b. major-parallel-skewed-8t: 30 parallel Major GCs (8 threads) on a skewed
// 1500-root array (1499 tiny leaves + 1 heavy ~43 MiB, 262K-node balanced
// binary tree placed past the 1024-object BFS budget), isolating chunked
// work-stealing + shallowest DFS donation (#2106).
static void bench_major_parallel_skewed(int quick) {
  const uint32_t n_roots = 1500;
  const uint32_t n_leaves = 131072;  // 2^17 leaves -> 262,143 nodes (~43 MiB)
  const int gcs = quick ? 8 : 30;

  GC_FRAME_DECL(f, 2);
  f.roots[0] = NULL;
  f.roots[1] = NULL;
  SKIP_gc_push_frame(GC_FRAME_PTR(f), 2);

  void** roots = alloc_ptr_array(n_roots);
  f.roots[0] = roots;
  for (uint32_t i = 0; i < n_roots - 1; i++) {
    node_t* tiny = alloc_node(NULL, NULL, (int64_t)(i + 1));
    roots = (void**)f.roots[0];
    SKIP_gc_write_barrier(roots, tiny);
    roots[i] = tiny;
  }

  // Build the 262,143-node tree bottom-up inside a rooted level array so minor
  // GCs during construction preserve every subtree safely.
  void** level = alloc_ptr_array(n_leaves);
  f.roots[1] = level;
  for (uint32_t i = 0; i < n_leaves; i++) {
    char* leaf = ((i & 15) == 0) ? alloc_large_u8_array(4000) : NULL;
    if (leaf != NULL) leaf[0] = (char)i;
    node_t* n = alloc_node(NULL, leaf, (int64_t)i);
    level = (void**)f.roots[1];
    SKIP_gc_write_barrier(level, n);
    level[i] = n;
  }
  uint32_t len = n_leaves;
  while (len > 1) {
    uint32_t next_len = len >> 1;
    for (uint32_t i = 0; i < next_len; i++) {
      level = (void**)f.roots[1];
      node_t* l = (node_t*)level[i * 2];
      node_t* r = (node_t*)level[i * 2 + 1];
      node_t* p = alloc_node(l, r, (int64_t)(next_len + i));
      level = (void**)f.roots[1];
      SKIP_gc_write_barrier(level, p);
      level[i] = p;
    }
    len = next_len;
  }
  roots = (void**)f.roots[0];
  level = (void**)f.roots[1];
  SKIP_gc_write_barrier(roots, level[0]);
  roots[n_roots - 1] = level[0];
  f.roots[1] = NULL;

  SKIP_gc_collect();  // promote to OLD and warm thread pool

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < gcs; i++) {
    SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();
  size_t live = SKIP_gc_live_bytes();
  SKIP_gc_pop_frame(GC_FRAME_PTR(f));

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_gc", ms / (double)gcs, "ms/op", "lower", 5.0);
  bench_emit_metric("live_mb", (double)live / (1024.0 * 1024.0), "MB", "info",
                    0.0);
}

// 20. block-pool-worker-batches: 40x 4-worker parallel_map batches where each
// worker allocates ~2 MiB (~32 x 64 KiB blocks) before detaching and releasing,
// exercising the global warm 64 KiB GC block pool (#2093).
typedef struct {
  const void* parent_heap;
  uint32_t n_bufs;
  void* detached;
  void* root;
} block_pool_worker_arg_t;

static void* worker_alloc_blocks(void* vp) {
  block_pool_worker_arg_t* arg = (block_pool_worker_arg_t*)vp;
  sk_gc_set_parent_heap(arg->parent_heap);
  SKIP_gc_worker_enable();

  char* last = NULL;
  for (uint32_t i = 0; i < arg->n_bufs; i++) {
    char* buf = alloc_large_u8_array(4000);
    buf[0] = (char)i;
    buf[3999] = (char)(i >> 8);
    last = buf;
  }
  arg->root = alloc_node(NULL, last, (int64_t)arg->n_bufs);
  arg->detached = SKIP_gc_worker_detach();
  return NULL;
}

static void bench_block_pool_worker_batches(int quick) {
  const int batches = quick ? 10 : 40;
  const int n_workers = 4;
  const uint32_t n_bufs = 512;  // ~2 MiB (~32 blocks) per worker

  const void* parent_heap = sk_gc_get_current_heap();
  uint64_t t0 = bench_now_ns();
  for (int it = 0; it < batches; it++) {
    pthread_t ths[4];
    block_pool_worker_arg_t args[4];
    for (int w = 0; w < n_workers; w++) {
      args[w] = (block_pool_worker_arg_t){parent_heap, n_bufs, NULL, NULL};
      pthread_create(&ths[w], NULL, worker_alloc_blocks, &args[w]);
    }
    for (int w = 0; w < n_workers; w++) {
      pthread_join(ths[w], NULL);
      void* moved = SKIP_gc_worker_transfer(args[w].detached, args[w].root);
      bench_sink_ptr = moved;
      SKIP_gc_worker_release(args[w].detached);
    }
    if ((it & 7) == 7) SKIP_gc_collect();
  }
  uint64_t t1 = bench_now_ns();

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ms_per_batch", ms / (double)batches, "ms/op", "lower",
                    5.0);
  bench_emit_metric("peak_rss_mb", bench_peak_rss_mb(), "MB", "lower", 5.0);
}

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <bench_name> [--quick]\n", argv[0]);
    return 1;
  }
  const char* name = argv[1];
  int quick = (argc >= 3 && strcmp(argv[2], "--quick") == 0);

  if (strcmp(name, "major-parallel-dag") == 0 ||
      strcmp(name, "major-parallel-pool-4t") == 0) {
    setenv("SK_GC_THREADS", "4", 0);
  } else if (strcmp(name, "major-parallel-8t") == 0 ||
             strcmp(name, "major-parallel-pool-8t") == 0 ||
             strcmp(name, "major-parallel-skewed-8t") == 0) {
    setenv("SK_GC_THREADS", "8", 0);
  } else if (strcmp(name, "major-parallel-pool-12t") == 0) {
    setenv("SK_GC_THREADS", "12", 0);
  } else if (strcmp(name, "major-serial-tree") == 0 ||
             strcmp(name, "major-serial-dag") == 0 ||
             strcmp(name, "major-ptr-arrays") == 0) {
    setenv("SK_GC_THREADS", "1", 1);
  }

  SKIP_gc_enable();

  if (strcmp(name, "minor-alloc-churn") == 0) {
    bench_minor_alloc_churn(quick);
  } else if (strcmp(name, "minor-evac-dag") == 0) {
    bench_minor_evac_dag(quick);
  } else if (strcmp(name, "major-serial-tree") == 0) {
    bench_major_serial_tree(quick);
  } else if (strcmp(name, "major-serial-dag") == 0) {
    bench_major_serial_dag(quick);
  } else if (strcmp(name, "major-ptr-arrays") == 0) {
    bench_major_ptr_arrays(quick);
  } else if (strcmp(name, "major-parallel-dag") == 0) {
    bench_major_parallel(quick, 10, 800000u);
  } else if (strcmp(name, "major-parallel-8t") == 0) {
    bench_major_parallel(quick, 30, 800000u);
  } else if (strcmp(name, "major-parallel-pool-4t") == 0 ||
             strcmp(name, "major-parallel-pool-8t") == 0 ||
             strcmp(name, "major-parallel-pool-12t") == 0) {
    bench_major_parallel_pool(quick);
  } else if (strcmp(name, "major-parallel-skewed-8t") == 0) {
    bench_major_parallel_skewed(quick);
  } else if (strcmp(name, "write-barrier-old") == 0) {
    bench_write_barrier_old(quick);
  } else if (strcmp(name, "gc-region-enter-exit") == 0) {
    bench_gc_region_enter_exit(quick);
  } else if (strcmp(name, "gc-region-evac") == 0) {
    bench_gc_region_evac(quick);
  } else if (strcmp(name, "gc-region-large") == 0) {
    bench_gc_region_large(quick);
  } else if (strcmp(name, "obstack-region-gc") == 0) {
    bench_obstack_region_gc(quick);
  } else if (strcmp(name, "pin-clear") == 0) {
    bench_pin_clear(quick);
  } else if (strcmp(name, "calloc-small") == 0) {
    bench_calloc_small(quick);
  } else if (strcmp(name, "calloc-large") == 0) {
    bench_calloc_large(quick);
  } else if (strcmp(name, "worker-transfer") == 0) {
    bench_worker_transfer(quick);
  } else if (strcmp(name, "block-pool-worker-batches") == 0) {
    bench_block_pool_worker_batches(quick);
  } else {
    fprintf(stderr, "Unknown runtime-gc benchmark: %s\n", name);
    return 1;
  }
  return 0;
}
