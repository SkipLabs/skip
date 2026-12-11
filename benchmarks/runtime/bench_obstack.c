// Copyright (c) SkipLabs, Inc. and its affiliates. All rights reserved.
// Licensed under the MIT License.
//
// Fine-grained C microbenchmarks for obstack allocation, page lookup, page
// churn, and SKIP_copy_with_pages (obstack.c, copy.c).
// Covers PRs #1684, #2091, #2096, #2099.

#include "bench_common.h"

BENCH_DEFINE_RUNTIME_STUBS()
BENCH_DEFINE_MALLOC_STUBS()

typedef struct sk_saved_obstack sk_saved_obstack_t;
extern sk_saved_obstack_t* SKIP_new_Obstack(void);
extern void SKIP_destroy_Obstack(sk_saved_obstack_t* saved);
extern void* SKIP_destroy_Obstack_with_value(sk_saved_obstack_t* saved,
                                             void* root);
extern void sk_new_page(void);
extern SkipInt SKIP_Obstack_allocated_bytes(void);

// Object types for multi-page copy benchmarks.
typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[2];
} gctype2_t;

// 4-word node: 2 refs + 2 scalars
typedef struct {
  void* a;
  void* b;
  uint64_t x;
  uint64_t y;
} node4_t;

static gctype2_t node4_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(node4_t),
            .m_typeIdentity = 20},
    .mask = {0x3ULL, 0},
};
static void* node4_vtable[2] = {NULL, &node4_ty.hdr};

// 16-word sparse node: 2 refs (words 0, 8) + 14 scalars
typedef struct {
  void* r0;
  uint64_t s1[7];
  void* r1;
  uint64_t s2[7];
} sparse16_t;

static gctype2_t sparse16_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(sparse16_t),
            .m_typeIdentity = 21},
    .mask = {(1ULL << 0) | (1ULL << 8), 0},
};
static void* sparse16_vtable[2] = {NULL, &sparse16_ty.hdr};

// Wide 72-word node: refs at words 0, 32, 65 (exercises multi-word m_refMask)
typedef struct {
  void* words[72];
} wide72_t;

static gctype2_t wide72_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(wide72_t),
            .m_typeIdentity = 22},
    .mask = {(1ULL << 0) | (1ULL << 32), (1ULL << 1)},
};
static void* wide72_vtable[2] = {NULL, &wide72_ty.hdr};

static gctype2_t ptr_arr_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 23},
    .mask = {0x1ULL, 0},
};
static void* ptr_arr_vtable[2] = {NULL, &ptr_arr_ty.hdr};

static inline node4_t* alloc_node4(void* a, void* b, uint64_t x) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(node4_t));
  *(void**)m = node4_vtable;
  node4_t* n = (node4_t*)(m + sizeof(void*));
  n->a = a;
  n->b = b;
  n->x = x;
  n->y = x ^ 0x55AA55AAULL;
  return n;
}

static inline sparse16_t* alloc_sparse16(void* r0, void* r1, uint64_t tag) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(sparse16_t));
  *(void**)m = sparse16_vtable;
  sparse16_t* n = (sparse16_t*)(m + sizeof(void*));
  n->r0 = r0;
  n->r1 = r1;
  n->s1[0] = tag;
  n->s2[0] = tag + 1;
  return n;
}

static inline wide72_t* alloc_wide72(void* a, void* b, void* c, uint64_t tag) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(wide72_t));
  *(void**)m = wide72_vtable;
  wide72_t* n = (wide72_t*)(m + sizeof(void*));
  memset(n, 0, sizeof(*n));
  n->words[0] = a;
  n->words[32] = b;
  n->words[65] = c;
  n->words[1] = (void*)(uintptr_t)tag;
  return n;
}

static void** alloc_ptr_array_obstack(uint32_t len) {
  size_t sz = offsetof(sk_array_t, data) + (size_t)len * sizeof(void*);
  char* m = SKIP_Obstack_alloc(sz);
  sk_array_t* arr = (sk_array_t*)m;
  arr->unused_padding = 0;
  arr->length = len;
  arr->vtable = ptr_arr_vtable;
  return (void**)arr->data;
}

// 1-4. Small obstack allocations (16, 24, 32, 48 B) — measures BOTH latency AND
// exact memory footprint + page count (#2091, #2099).
static void bench_alloc_small(size_t obj_size, int quick) {
  const uint64_t n = quick ? 1000000ULL : 4000000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  uint64_t t0 = bench_now_ns();
  uint64_t sum = 0;
  for (uint64_t i = 0; i < n; i++) {
    char* p = SKIP_Obstack_alloc(obj_size);
    *(uint64_t*)p = i;
    ((uint64_t*)p)[(obj_size / 8) - 1] = i ^ 0xFFULL;
    sum += (uintptr_t)p;
  }
  uint64_t t1 = bench_now_ns();

  size_t pages = sk_get_nbr_pages(NULL, NULL);
  bench_sink_u64 = sum;
  SKIP_destroy_Obstack(saved);

  double ns_op = (double)(t1 - t0) / (double)n;
  double ms = bench_elapsed_ms(t0, t1);
  double mops = ((double)n / ((double)(t1 - t0) / 1e9)) / 1e6;
  double footprint_mb = ((double)pages * (double)PAGE_SIZE) / (1024.0 * 1024.0);

  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("ns_per_op", ns_op, "ns/op", "lower", 5.0);
  bench_emit_metric("mops_s", mops, "Mops/s", "higher", 5.0);
  bench_emit_metric("footprint_mb", footprint_mb, "MB", "lower", 1.0);
  bench_emit_metric("page_count", (double)pages, "pages", "lower", 1.0);
}

// 5. page-churn: repeated region enter/alloc-pages/destroy cycles (#1684,
// #2099).
static void bench_page_churn(int quick) {
  const int cycles = quick ? 40 : 200;
  // Allocate ~10 MiB per cycle (>1 8 MiB page) and destroy to measure page
  // pool reuse vs OS allocation/page-fault churn.
  const int allocs_per_cycle = 40000;

  uint64_t t0 = bench_now_ns();
  uint64_t sum = 0;
  for (int c = 0; c < cycles; c++) {
    sk_saved_obstack_t* saved = SKIP_new_Obstack();
    for (int i = 0; i < allocs_per_cycle; i++) {
      char* p = SKIP_Obstack_alloc(256);
      *(uint64_t*)p = (uint64_t)(c + i);
      sum += *(uint64_t*)p;
    }
    SKIP_destroy_Obstack(saved);
  }
  uint64_t t1 = bench_now_ns();
  bench_sink_u64 = sum;

  double ms = bench_elapsed_ms(t0, t1);
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("us_per_cycle", (ms * 1000.0) / (double)cycles, "us/op",
                    "lower", 5.0);
  bench_emit_metric("peak_rss_mb", bench_peak_rss_mb(), "MB", "lower", 5.0);
}

// 6-8. sk_get_obstack_idx lookup latency over 64 and 512 pages (#2091).
static double run_lookup_bench(size_t n_pages, int mode, uint64_t n_lookups) {
  sk_cell_t* pages = (sk_cell_t*)calloc(n_pages, sizeof(sk_cell_t));
  const uintptr_t base = 0x100000000ULL;
  const uintptr_t stride = PAGE_SIZE + 0x10000ULL;
  for (size_t i = 0; i < n_pages; i++) {
    uintptr_t start = base + i * stride;
    pages[i].key = (sk_obstack_t*)start;
    pages[i].value = (uint64_t)(start + PAGE_SIZE);
    pages[i].next = NULL;
  }

  // Pre-build deterministic query table (65536 entries) to avoid RNG overhead
  // dominating 1 ns lookups.
  const uint32_t qmask = 65535u;
  char** queries = (char**)malloc((qmask + 1) * sizeof(char*));
  bench_rng_t rng;
  bench_rng_seed(
      &rng, 0x13579BDF2468ACE0ULL ^ (uint64_t)n_pages ^ ((uint64_t)mode << 32));
  for (uint32_t i = 0; i <= qmask; i++) {
    uint64_t r = bench_rng_next(&rng);
    int want_oor = 0;
    if (mode == 0) {
      want_oor = 1;  // 100% OOR
    } else if (mode == 1) {
      want_oor = (r % 5) != 0;  // 80% OOR / 20% in-range
    } else {
      want_oor = 0;  // 100% in-range
    }
    if (want_oor) {
      uintptr_t addr =
          (r & 1) ? (base - 0x20000ULL - (r & 0xFFFFULL))
                  : (base + n_pages * stride + 0x20000ULL + (r & 0xFFFFULL));
      queries[i] = (char*)addr;
    } else {
      size_t idx = (size_t)(r % n_pages);
      uintptr_t off = (uintptr_t)((r >> 16) % (PAGE_SIZE - 64)) + 32;
      queries[i] = (char*)((uintptr_t)pages[idx].key + off);
    }
  }

  uint64_t t0 = bench_now_ns();
  size_t acc = 0;
  for (uint64_t i = 0; i < n_lookups; i++) {
    acc += sk_get_obstack_idx(queries[i & qmask], pages, n_pages);
  }
  uint64_t t1 = bench_now_ns();
  bench_sink_u64 = (uint64_t)acc;

  free(queries);
  free(pages);
  return (double)(t1 - t0) / (double)n_lookups;
}

static void bench_page_lookup(int mode, int quick) {
  const uint64_t n = quick ? 2000000ULL : 10000000ULL;
  double ns64 = run_lookup_bench(64, mode, n);
  double ns512 = run_lookup_bench(512, mode, n);
  bench_emit_metric("ns_per_lookup_64p", ns64, "ns/op", "lower", 5.0);
  bench_emit_metric("ns_per_lookup_512p", ns512, "ns/op", "lower", 5.0);
}

// 9. copy-external-root: SKIP_copy_with_pages on root outside 8 pages (#2096).
static void bench_copy_external_root(int quick) {
  const uint64_t n = quick ? 2000000ULL : 10000000ULL;
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  node4_t* ext_root = alloc_node4(NULL, NULL, 99);

  sk_saved_obstack_t* inner = SKIP_new_Obstack();
  // Allocate across 8 pages in inner region.
  for (int i = 0; i < 8; i++) {
    char* big = SKIP_Obstack_alloc(PAGE_SIZE - 1024);
    big[0] = (char)i;
  }
  size_t nbr_pages = sk_get_nbr_pages(NULL, NULL);
  if (nbr_pages > 8) nbr_pages = 8;
  sk_cell_t* pages = sk_get_pages(NULL, nbr_pages);
  sk_heap_sort(pages, nbr_pages);

  uint64_t t0 = bench_now_ns();
  uintptr_t acc = 0;
  for (uint64_t i = 0; i < n; i++) {
    void* res = SKIP_copy_with_pages(ext_root, nbr_pages, pages);
    acc += (uintptr_t)res;
  }
  uint64_t t1 = bench_now_ns();
  bench_sink_u64 = (uint64_t)acc;

  sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);
  SKIP_destroy_Obstack(inner);
  SKIP_destroy_Obstack(outer);

  bench_emit_metric("ns_per_call", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 10. copy-graph-mixed: Graph A from #2091 (multi-page small+wide+string+large
// graph + older detached arena, 60% outer refs).
static void bench_copy_graph_mixed(int quick) {
  const uint32_t n_small = quick ? 45000u : 180000u;
  const uint32_t n_wide = quick ? 500u : 2000u;
  const uint32_t n_str = quick ? 4000u : 16000u;
  const uint32_t page_stride = n_small / 16u;
  const uint32_t total_objs = n_small + n_wide + n_str + 5u;

  // Older arena objects (outside the inner copied region).
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  void** outer_pool = alloc_ptr_array_obstack(1024);
  for (uint32_t i = 0; i < 1024; i++) {
    outer_pool[i] = alloc_node4(NULL, NULL, i);
  }

  sk_saved_obstack_t* inner = SKIP_new_Obstack();
  void** smalls = alloc_ptr_array_obstack(n_small);
  void** wides = alloc_ptr_array_obstack(n_wide);
  void** strs = alloc_ptr_array_obstack(n_str);
  char* large_str = sk_string_alloc(PAGE_SIZE + 64u);
  large_str[0] = 'L';

  bench_rng_t rng;
  bench_rng_seed(&rng, 0xABCD1234EF567890ULL);

  for (uint32_t i = 0; i < n_str; i++) {
    char buf[40];
    int len = snprintf(buf, sizeof(buf), "bench_str_%08u_payload", i);
    strs[i] = sk_string_create(buf, (uint32_t)len);
  }
  for (uint32_t i = 0; i < n_small; i++) {
    if (i > 0 && (i % page_stride) == 0) {
      sk_new_page();
    }
    uint64_t r = bench_rng_next(&rng);
    void* a = (r % 10 < 6) ? outer_pool[r & 1023]
                           : (i > 0 ? smalls[(r >> 8) % i] : strs[i % n_str]);
    void* b = ((i & 127u) == 0)
                  ? (void*)large_str
                  : (((r >> 16) % 10 < 6) ? outer_pool[(r >> 24) & 1023]
                                          : strs[i % n_str]);
    smalls[i] = alloc_node4(a, b, i);
  }
  for (uint32_t i = 0; i < n_wide; i++) {
    uint64_t r = bench_rng_next(&rng);
    wides[i] = alloc_wide72(outer_pool[r & 1023], smalls[i % n_small],
                            strs[i % n_str], i);
  }

  void** root = alloc_ptr_array_obstack(4);
  root[0] = smalls;
  root[1] = wides;
  root[2] = strs;
  root[3] = large_str;

  // Measure SKIP_destroy_Obstack_with_value (which calls SKIP_copy_with_pages
  // over all inner pages and frees the old region).
  uint64_t t0 = bench_now_ns();
  void* copied = SKIP_destroy_Obstack_with_value(inner, root);
  uint64_t t1 = bench_now_ns();
  bench_sink_ptr = copied;

  SKIP_destroy_Obstack(outer);

  double ms = bench_elapsed_ms(t0, t1);
  double mobjs_s = ((double)total_objs / ((double)(t1 - t0) / 1e9)) / 1e6;
  bench_emit_metric("time_ms", ms, "ms", "lower", 5.0);
  bench_emit_metric("mobjs_s", mobjs_s, "Mobjs/s", "higher", 5.0);
}

// 11. copy-graph-sparse: Graph B from #2091 (sparse 16-word + 72-word structs
// + strings across many pages, 80% outer vs 10% outer).
static double run_sparse_copy(int quick, int outer_pct) {
  const uint32_t n_sparse = quick ? 30000u : 120000u;
  const uint32_t n_wide = quick ? 1500u : 6000u;
  const uint32_t n_str = quick ? 3000u : 12000u;
  const uint32_t page_stride = n_sparse / 16u;

  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  void** outer_pool = alloc_ptr_array_obstack(1024);
  for (uint32_t i = 0; i < 1024; i++) {
    outer_pool[i] = alloc_node4(NULL, NULL, i);
  }

  sk_saved_obstack_t* inner = SKIP_new_Obstack();
  void** sparses = alloc_ptr_array_obstack(n_sparse);
  void** wides = alloc_ptr_array_obstack(n_wide);
  void** strs = alloc_ptr_array_obstack(n_str);

  bench_rng_t rng;
  bench_rng_seed(&rng, 0xFACEB00C11223344ULL ^ (uint64_t)outer_pct);

  for (uint32_t i = 0; i < n_str; i++) {
    char buf[36];
    int len = snprintf(buf, sizeof(buf), "sparse_%08u_str", i);
    strs[i] = sk_string_create(buf, (uint32_t)len);
  }
  for (uint32_t i = 0; i < n_sparse; i++) {
    if (i > 0 && (i % page_stride) == 0) {
      sk_new_page();
    }
    uint64_t r = bench_rng_next(&rng);
    void* r0 = ((int)(r % 100) < outer_pct)
                   ? outer_pool[r & 1023]
                   : (i > 0 ? sparses[(r >> 8) % i] : strs[i % n_str]);
    void* r1 = ((int)((r >> 16) % 100) < outer_pct)
                   ? outer_pool[(r >> 24) & 1023]
                   : strs[i % n_str];
    sparses[i] = alloc_sparse16(r0, r1, i);
  }
  for (uint32_t i = 0; i < n_wide; i++) {
    uint64_t r = bench_rng_next(&rng);
    wides[i] = alloc_wide72(outer_pool[r & 1023], sparses[i % n_sparse],
                            strs[i % n_str], i);
  }

  void** root = alloc_ptr_array_obstack(3);
  root[0] = sparses;
  root[1] = wides;
  root[2] = strs;

  uint64_t t0 = bench_now_ns();
  void* copied = SKIP_destroy_Obstack_with_value(inner, root);
  uint64_t t1 = bench_now_ns();
  bench_sink_ptr = copied;

  SKIP_destroy_Obstack(outer);
  return bench_elapsed_ms(t0, t1);
}

static void bench_copy_graph_sparse(int quick) {
  double ms_80 = run_sparse_copy(quick, 80);
  double ms_10 = run_sparse_copy(quick, 10);
  bench_emit_metric("outer80_ms", ms_80, "ms", "lower", 5.0);
  bench_emit_metric("outer10_ms", ms_10, "ms", "lower", 5.0);
}

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <bench_name> [--quick]\n", argv[0]);
    return 1;
  }
  const char* name = argv[1];
  int quick = (argc >= 3 && strcmp(argv[2], "--quick") == 0);

  if (strcmp(name, "alloc-small-16") == 0) {
    bench_alloc_small(16, quick);
  } else if (strcmp(name, "alloc-small-24") == 0) {
    bench_alloc_small(24, quick);
  } else if (strcmp(name, "alloc-small-32") == 0) {
    bench_alloc_small(32, quick);
  } else if (strcmp(name, "alloc-small-48") == 0) {
    bench_alloc_small(48, quick);
  } else if (strcmp(name, "page-churn") == 0) {
    bench_page_churn(quick);
  } else if (strcmp(name, "page-lookup-oor") == 0) {
    bench_page_lookup(0, quick);
  } else if (strcmp(name, "page-lookup-mixed") == 0) {
    bench_page_lookup(1, quick);
  } else if (strcmp(name, "page-lookup-inrange") == 0) {
    bench_page_lookup(2, quick);
  } else if (strcmp(name, "copy-external-root") == 0) {
    bench_copy_external_root(quick);
  } else if (strcmp(name, "copy-graph-mixed") == 0) {
    bench_copy_graph_mixed(quick);
  } else if (strcmp(name, "copy-graph-sparse") == 0) {
    bench_copy_graph_sparse(quick);
  } else {
    fprintf(stderr, "Unknown runtime-obstack benchmark: %s\n", name);
    return 1;
  }
  return 0;
}
