// Copyright (c) SkipLabs, Inc. and its affiliates. All rights reserved.
// Licensed under the MIT License.
//
// Fine-grained C microbenchmarks for runtime graph walkers, hashing, Ryu float
// parse/format, and persistent heap compaction:
//   intern.c, free.c, native_eq.c, hash.c, xxhash64.c, xxh3.c, blake3.c,
//   ryu/{s2d,d2s}.c, string.c, palloc.c.
// Covers PRs #1287, #1288, #1714, #1848, #1851, #1879, #1932, #1969, #2035,
// #2096, #2098.

#include <unistd.h>

#include "bench_common.h"

// Real palloc.o is linked here, so we only define host stubs (NOT malloc stubs,
// since palloc.o provides sk_malloc/sk_free_size/sk_palloc/sk_is_static/etc.).
void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code ? code : 1);
}
void* SKIP_getExn(void) {
  return NULL;
}
void SKIP_invalid_utf8(void) {
  abort();
}
void SKIP_print_char(uint32_t c) {
  (void)c;
}
void SKIP_exit(SkipInt code) {
  exit((int)code);
}
void SKIP_call_finalize(char* a, char* b) {
  (void)a;
  (void)b;
}
uint32_t SKIP_has_fork_context(Contexts c, Fork f) {
  (void)c;
  (void)f;
  return 0;
}
char* sk_get_external_pointer(void) {
  return NULL;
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

typedef struct sk_saved_obstack sk_saved_obstack_t;
extern sk_saved_obstack_t* SKIP_new_Obstack(void);
extern void SKIP_destroy_Obstack(sk_saved_obstack_t* saved);
extern void sk_create_mapping(char* fileName, size_t icapacity);
extern double SKIP_String__toFloat_raw(char* str);
extern char* SKIP_Float_toStringShortest(double value);
extern SkipInt SKIP_hash(void* obj);

typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} gctype1_t;

// Sparse 16-word node: 2 ref fields (words 0, 8) + 14 scalar words (matches PR
// #2096 benchmark workload).
typedef struct {
  void* r0;
  uint64_t s1[7];
  void* r1;
  uint64_t s2[7];
} sparse16_t;

static gctype1_t sparse16_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(sparse16_t),
            .m_typeIdentity = 30},
    .mask = {(1ULL << 0) | (1ULL << 8)},
};
static void* sparse16_vtable[2] = {NULL, &sparse16_ty.hdr};

// Small 2-ref node for diamond DAG equality & compaction benchmarks.
typedef struct {
  void* a;
  void* b;
  int64_t val;
} pair_t;

static gctype1_t pair_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(pair_t),
            .m_typeIdentity = 31},
    .mask = {0x3ULL},
};
static void* pair_vtable[2] = {NULL, &pair_ty.hdr};

// Immutable noscan leaf (32 bytes) for palloc compaction & dedup (#2098).
typedef struct {
  uint64_t a;
  uint64_t b;
  uint64_t c;
  uint64_t d;
} noscan_leaf_t;

static gctype1_t noscan_leaf_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(noscan_leaf_t),
            .m_typeIdentity = 32},
    .mask = {0x0ULL},
};
static void* noscan_leaf_vtable[2] = {NULL, &noscan_leaf_ty.hdr};

static inline sparse16_t* alloc_sparse16_obstack(void* r0, void* r1,
                                                 uint64_t tag) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(sparse16_t));
  *(void**)m = sparse16_vtable;
  sparse16_t* n = (sparse16_t*)(m + sizeof(void*));
  memset(n, 0, sizeof(*n));
  n->r0 = r0;
  n->r1 = r1;
  n->s1[0] = tag;
  n->s2[0] = tag * 31ULL + 7ULL;
  return n;
}

static inline pair_t* alloc_pair_obstack(void* a, void* b, int64_t val) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(pair_t));
  *(void**)m = pair_vtable;
  pair_t* p = (pair_t*)(m + sizeof(void*));
  p->a = a;
  p->b = b;
  p->val = val;
  return p;
}

static inline noscan_leaf_t* alloc_noscan_leaf_obstack(uint64_t k) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(noscan_leaf_t));
  *(void**)m = noscan_leaf_vtable;
  noscan_leaf_t* l = (noscan_leaf_t*)(m + sizeof(void*));
  l->a = k;
  l->b = k ^ 0x5555555555555555ULL;
  l->c = k * 0x9e3779b97f4a7c15ULL;
  l->d = k + 17ULL;
  return l;
}

// Build a 64-node sparse binary tree/DAG in the current obstack.
static sparse16_t* build_sparse_graph(int count, uint64_t seed) {
  sparse16_t* nodes[256];
  if (count > 256) count = 256;
  for (int i = 0; i < count; i++) {
    void* l = (i > 0) ? nodes[(i - 1) / 2] : NULL;
    void* r = (i > 2 && (i & 3) == 0) ? nodes[i - 2] : NULL;
    nodes[i] = alloc_sparse16_obstack(l, r, seed + (uint64_t)i);
  }
  return nodes[count - 1];
}

// 1. intern-persistent-root: SKIP_intern_shared on already-persistent root
// (#2096).
static void bench_intern_persistent_root(int quick) {
  const uint64_t n = quick ? 1000000ULL : 5000000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  sparse16_t* ob = alloc_sparse16_obstack(NULL, NULL, 42);
  void* persisted = SKIP_intern_shared(ob);
  SKIP_destroy_Obstack(saved);

  uint64_t t0 = bench_now_ns();
  uintptr_t acc = 0;
  for (uint64_t i = 0; i < n; i++) {
    void* r = SKIP_intern_shared(persisted);
    acc += (uintptr_t)r;
  }
  uint64_t t1 = bench_now_ns();
  bench_sink_u64 = (uint64_t)acc;

  bench_emit_metric("ns_per_call", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 2. intern-sparse-graph: SKIP_intern_shared on 64-node sparse obstack graphs
// (#2096).
static void bench_intern_sparse_graph(int quick) {
  const int n = quick ? 2000 : 10000;
  double total_ns = 0.0;
  for (int i = 0; i < n; i++) {
    sk_saved_obstack_t* saved = SKIP_new_Obstack();
    sparse16_t* g = build_sparse_graph(64, (uint64_t)i * 100ULL);
    uint64_t t0 = bench_now_ns();
    void* p = SKIP_intern_shared(g);
    uint64_t t1 = bench_now_ns();
    total_ns += (double)(t1 - t0);
    bench_sink_ptr = p;
    SKIP_destroy_Obstack(saved);
    sk_free_root((Contexts)p);
  }
  bench_emit_metric("ns_per_graph", total_ns / (double)n, "ns/op", "lower",
                    5.0);
}

// 3. free-refcount-gt1: sk_free_root when refcount > 1 (#2096).
static void bench_free_refcount_gt1(int quick) {
  const uint64_t n = quick ? 2000000ULL : 10000000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  sparse16_t* ob = alloc_sparse16_obstack(NULL, NULL, 7);
  void* p = SKIP_intern_shared(ob);
  SKIP_destroy_Obstack(saved);

  // Raise refcount high enough so every sk_free_root hits the >1 fast path.
  for (uint64_t i = 0; i < n + 10; i++) {
    sk_incr_ref_count(p);
  }

  uint64_t t0 = bench_now_ns();
  for (uint64_t i = 0; i < n; i++) {
    sk_free_root((Contexts)p);
  }
  uint64_t t1 = bench_now_ns();

  bench_emit_metric("ns_per_call", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 4. free-sparse-graph: sk_free_root on 64-node persistent sparse graphs
// (#2096).
static void bench_free_sparse_graph(int quick) {
  const int n = quick ? 2000 : 10000;
  void** roots = (void**)malloc((size_t)n * sizeof(void*));
  for (int i = 0; i < n; i++) {
    sk_saved_obstack_t* saved = SKIP_new_Obstack();
    sparse16_t* g = build_sparse_graph(64, (uint64_t)i * 100ULL);
    roots[i] = SKIP_intern_shared(g);
    SKIP_destroy_Obstack(saved);
  }

  uint64_t t0 = bench_now_ns();
  for (int i = 0; i < n; i++) {
    sk_free_root((Contexts)roots[i]);
  }
  uint64_t t1 = bench_now_ns();
  free(roots);

  bench_emit_metric("ns_per_graph", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 5. native-eq-strings: SKIP_isEq on unequal & equal 64-byte strings (#2096,
// #2099).
static void bench_native_eq_strings(int quick) {
  const uint64_t n = quick ? 2000000ULL : 10000000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  const char* a_lit =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  const char* b_lit =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdeX";
  char* s1 = sk_string_create(a_lit, 64);
  char* s2 = sk_string_create(b_lit, 64);
  char* s1_copy = sk_string_create(a_lit, 64);

  uint64_t t0 = bench_now_ns();
  SkipInt acc = 0;
  for (uint64_t i = 0; i < n; i++) {
    acc += SKIP_isEq(s1, s2);
  }
  uint64_t t1 = bench_now_ns();

  uint64_t t2 = bench_now_ns();
  for (uint64_t i = 0; i < n; i++) {
    acc += SKIP_isEq(s1, s1_copy);
  }
  uint64_t t3 = bench_now_ns();
  bench_sink_u64 = acc;
  SKIP_destroy_Obstack(saved);

  bench_emit_metric("unequal_ns_per_op", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
  bench_emit_metric("equal_ns_per_op", (double)(t3 - t2) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 6. native-eq-sparse-graph: SKIP_isEq on equal 16-node sparse graphs (#2096).
static void bench_native_eq_sparse_graph(int quick) {
  const uint64_t n = quick ? 100000ULL : 500000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  sparse16_t* g1 = build_sparse_graph(16, 12345);
  sparse16_t* g2 = build_sparse_graph(16, 12345);

  uint64_t t0 = bench_now_ns();
  SkipInt acc = 0;
  for (uint64_t i = 0; i < n; i++) {
    acc += SKIP_isEq((char*)g1, (char*)g2);
  }
  uint64_t t1 = bench_now_ns();
  bench_sink_u64 = acc;
  SKIP_destroy_Obstack(saved);

  bench_emit_metric("ns_per_call", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 7. native-eq-diamond-dag: SKIP_isEq on 20-level diamond DAG (catches O(2^N)
// vs O(N) regression — PR #2096).
static pair_t* build_diamond(int levels) {
  pair_t* cur = alloc_pair_obstack(NULL, NULL, 0);
  for (int i = 1; i <= levels; i++) {
    cur = alloc_pair_obstack(cur, cur, i);
  }
  return cur;
}

static void bench_native_eq_diamond_dag(int quick) {
  // 20-level diamond has 2^20 paths; keep quick at 16 levels so pre-#2096
  // baseline still finishes quickly while showing dramatic speedup.
  const int levels = quick ? 16 : 20;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  pair_t* d1 = build_diamond(levels);
  pair_t* d2 = build_diamond(levels);

  uint64_t t0 = bench_now_ns();
  SkipInt eq = SKIP_isEq((char*)d1, (char*)d2);
  uint64_t t1 = bench_now_ns();
  bench_sink_u64 = eq;
  SKIP_destroy_Obstack(saved);

  bench_emit_metric("time_us", (double)(t1 - t0) / 1000.0, "us", "lower", 5.0);
}

// 8. hash-string: SKIP_hash, SKIP_hash128, XXHash64, XXH3-128, Blake3-128
// (#1848, #1851, #1879, #1932, #2096).
static void bench_hash_string(int quick) {
  const uint64_t n_short = quick ? 1000000ULL : 5000000ULL;
  const uint64_t n_long = quick ? 100000ULL : 500000ULL;

  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  char* s28 = sk_string_create("skip_bench_short_string_28ch", 28);
  char buf1k[1024];
  for (int i = 0; i < 1024; i++) buf1k[i] = (char)('a' + (i % 26));
  char* s1k = sk_string_create(buf1k, 1024);

  uint64_t acc = 0;
  uint64_t t0 = bench_now_ns();
  for (uint64_t i = 0; i < n_short; i++) acc ^= SKIP_hash(s28);
  uint64_t t1 = bench_now_ns();

  uint64_t t2 = bench_now_ns();
  for (uint64_t i = 0; i < n_short; i++) acc ^= (uint64_t)SKIP_hash128(s28);
  uint64_t t3 = bench_now_ns();

  uint64_t t4 = bench_now_ns();
  for (uint64_t i = 0; i < n_long; i++) acc ^= SKIP_xxhash64_string(s1k, 0);
  uint64_t t5 = bench_now_ns();

  uint64_t t6 = bench_now_ns();
  for (uint64_t i = 0; i < n_long; i++) {
    acc ^= (uint64_t)SKIP_xxh3_128_string(s1k, 0);
  }
  uint64_t t7 = bench_now_ns();

  uint64_t t8 = bench_now_ns();
  for (uint64_t i = 0; i < n_long; i++) {
    acc ^= (uint64_t)SKIP_blake3_128_string(s1k);
  }
  uint64_t t9 = bench_now_ns();

  bench_sink_u64 = acc;
  SKIP_destroy_Obstack(saved);

  bench_emit_metric("skip_hash_28b_ns", (double)(t1 - t0) / (double)n_short,
                    "ns/op", "lower", 5.0);
  bench_emit_metric("skip_hash128_28b_ns", (double)(t3 - t2) / (double)n_short,
                    "ns/op", "lower", 5.0);
  bench_emit_metric("xxh64_1kb_ns", (double)(t5 - t4) / (double)n_long, "ns/op",
                    "lower", 5.0);
  bench_emit_metric("xxh3_128_1kb_ns", (double)(t7 - t6) / (double)n_long,
                    "ns/op", "lower", 5.0);
  bench_emit_metric("blake3_128_1kb_ns", (double)(t9 - t8) / (double)n_long,
                    "ns/op", "lower", 5.0);
}

// 9. hash-graph: SKIP_hash & SKIP_hash128 on 64-node sparse graph (#1851,
// #1932, #2096).
static void bench_hash_graph(int quick) {
  const uint64_t n = quick ? 20000ULL : 100000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  sparse16_t* g = build_sparse_graph(64, 98765);

  uint64_t acc = 0;
  uint64_t t0 = bench_now_ns();
  for (uint64_t i = 0; i < n; i++) acc ^= SKIP_hash(g);
  uint64_t t1 = bench_now_ns();

  uint64_t t2 = bench_now_ns();
  for (uint64_t i = 0; i < n; i++) acc ^= (uint64_t)SKIP_hash128(g);
  uint64_t t3 = bench_now_ns();

  bench_sink_u64 = acc;
  SKIP_destroy_Obstack(saved);

  bench_emit_metric("hash_64node_ns", (double)(t1 - t0) / (double)n, "ns/op",
                    "lower", 5.0);
  bench_emit_metric("hash128_64node_ns", (double)(t3 - t2) / (double)n, "ns/op",
                    "lower", 5.0);
}

// 10. float-parse-format: Ryu s2d + d2s throughput (#1287, #1288, #1714).
static void bench_float_parse_format(int quick) {
  const int table_n = 1024;
  const uint64_t n_ops = quick ? 200000ULL : 1000000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  double vals[1024];
  char* strs[1024];
  bench_rng_t rng;
  bench_rng_seed(&rng, 0x3141592653589793ULL);
  for (int i = 0; i < table_n; i++) {
    uint64_t bits = bench_rng_next(&rng);
    // Construct well-spread finite IEEE-754 doubles across exponents -50..50.
    int exp = (int)(bits % 101) - 50;
    double mant = 1.0 + (double)((bits >> 11) & ((1ULL << 52) - 1)) /
                            (double)(1ULL << 52);
    double v = mant;
    for (int e = 0; e < (exp > 0 ? exp : -exp); e++) {
      v = exp > 0 ? v * 2.0 : v * 0.5;
    }
    if (bits & 1) v = -v;
    vals[i] = v;
    strs[i] = SKIP_Float_toStringShortest(v);
  }

  uint64_t t0 = bench_now_ns();
  double sum = 0.0;
  for (uint64_t i = 0; i < n_ops; i++) {
    sum += SKIP_String__toFloat_raw(strs[i & 1023]);
  }
  uint64_t t1 = bench_now_ns();

  // Format inside small regions so obstack doesn't balloon.
  uint64_t t2 = bench_now_ns();
  uint64_t len_sum = 0;
  for (uint64_t chunk = 0; chunk < n_ops / 4096; chunk++) {
    sk_saved_obstack_t* reg = SKIP_new_Obstack();
    for (uint64_t j = 0; j < 4096; j++) {
      char* s = SKIP_Float_toStringShortest(vals[(chunk * 4096 + j) & 1023]);
      len_sum += SKIP_String_byteSize(s);
    }
    SKIP_destroy_Obstack(reg);
  }
  uint64_t t3 = bench_now_ns();
  bench_sink_u64 = (uint64_t)sum ^ len_sum;
  SKIP_destroy_Obstack(saved);

  uint64_t fmt_ops = (n_ops / 4096) * 4096;
  bench_emit_metric("to_float_ns", (double)(t1 - t0) / (double)n_ops, "ns/op",
                    "lower", 5.0);
  bench_emit_metric("to_string_ns", (double)(t3 - t2) / (double)fmt_ops,
                    "ns/op", "lower", 5.0);
}

// 10b. ryu-detail: category-level breakdown of s2d and d2s throughput across
// common floats, small integers, subnormals, scientific notation, and long
// (>17-digit / >255-byte) strings.
static double bench_s2d_table(char** strs, int table_n, uint64_t n_ops,
                              double* sink_out) {
  uint64_t t0 = bench_now_ns();
  double sum = 0.0;
  for (uint64_t i = 0; i < n_ops; i++) {
    sum += SKIP_String__toFloat_raw(strs[i & (uint64_t)(table_n - 1)]);
  }
  uint64_t t1 = bench_now_ns();
  *sink_out += sum;
  return (double)(t1 - t0) / (double)n_ops;
}

static double bench_d2s_table(const double* vals, int table_n, uint64_t n_ops,
                              uint64_t* sink_out) {
  uint64_t chunks = n_ops / 4096;
  if (chunks == 0) chunks = 1;
  uint64_t t0 = bench_now_ns();
  uint64_t len_sum = 0;
  for (uint64_t chunk = 0; chunk < chunks; chunk++) {
    sk_saved_obstack_t* reg = SKIP_new_Obstack();
    for (uint64_t j = 0; j < 4096; j++) {
      char* s = SKIP_Float_toStringShortest(
          vals[(chunk * 4096 + j) & (uint64_t)(table_n - 1)]);
      len_sum += SKIP_String_byteSize(s);
    }
    SKIP_destroy_Obstack(reg);
  }
  uint64_t t1 = bench_now_ns();
  *sink_out ^= len_sum;
  return (double)(t1 - t0) / (double)(chunks * 4096);
}

static void bench_ryu_detail(int quick) {
  enum { N = 256 };
  const uint64_t n_ops = quick ? 100000ULL : 1000000ULL;
  const uint64_t n_long_ops = quick ? 20000ULL : 200000ULL;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  double common_v[N], int_v[N], sub_v[N], sci_v[N];
  char* common_s[N];
  char* int_s[N];
  char* sub_s[N];
  char* sci_s[N];
  char* long_s[N];

  bench_rng_t rng;
  bench_rng_seed(&rng, 0x2718281828459045ULL);

  for (int i = 0; i < N; i++) {
    uint64_t r = bench_rng_next(&rng);
    // Common fixed-notation floats in [-1e6, 1e6].
    double c = (double)((int64_t)(r % 2000000000ULL) - 1000000000LL) / 1000.0;
    common_v[i] = c;
    common_s[i] = SKIP_Float_toStringShortest(c);

    // Small integers in [-10^9, 10^9].
    double iv = (double)((int64_t)(bench_rng_next(&rng) % 2000000000ULL) -
                         1000000000LL);
    int_v[i] = iv;
    int_s[i] = SKIP_Float_toStringShortest(iv);

    // Subnormals across the full 52-bit subnormal mantissa range.
    uint64_t sub_bits = ((bench_rng_next(&rng) & 1ULL) << 63) |
                        ((bench_rng_next(&rng) & ((1ULL << 52) - 1)) | 1ULL);
    double sv;
    memcpy(&sv, &sub_bits, sizeof(sv));
    sub_v[i] = sv;
    sub_s[i] = SKIP_Float_toStringShortest(sv);

    // Scientific notation floats (large/small exponents outside [-4, 14]).
    uint64_t sr = bench_rng_next(&rng);
    int sign = (int)(sr & 1ULL);
    uint64_t exp_bits =
        (i & 1) ? (1023ULL + 60ULL + (sr % 950ULL))   // large: 2^60 .. 2^1010
                : (1023ULL - 60ULL - (sr % 950ULL));  // small: 2^-60 .. 2^-1010
    uint64_t sci_bits = ((uint64_t)sign << 63) | (exp_bits << 52) |
                        (bench_rng_next(&rng) & ((1ULL << 52) - 1));
    double scv;
    memcpy(&scv, &sci_bits, sizeof(scv));
    sci_v[i] = scv;
    sci_s[i] = SKIP_Float_toStringShortest(scv);

    // Long (>17 significant digits, 40..300 bytes) decimal strings.
    char buf[384];
    int pos = 0;
    if (i & 1) buf[pos++] = '-';
    buf[pos++] = (char)('1' + (i % 9));
    buf[pos++] = '.';
    int extra = 25 + (i % 260);
    for (int d = 0; d < extra; d++) {
      buf[pos++] = (char)('0' + ((bench_rng_next(&rng)) % 10));
    }
    int e = (int)(bench_rng_next(&rng) % 500) - 250;
    pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "e%d", e);
    long_s[i] = sk_string_create(buf, (uint32_t)pos);
  }

  double sum_sink = 0.0;
  uint64_t len_sink = 0;

  double s2d_common = bench_s2d_table(common_s, N, n_ops, &sum_sink);
  double s2d_int = bench_s2d_table(int_s, N, n_ops, &sum_sink);
  double s2d_sub = bench_s2d_table(sub_s, N, n_ops, &sum_sink);
  double s2d_sci = bench_s2d_table(sci_s, N, n_ops, &sum_sink);
  double s2d_long = bench_s2d_table(long_s, N, n_long_ops, &sum_sink);

  double d2s_common = bench_d2s_table(common_v, N, n_ops, &len_sink);
  double d2s_int = bench_d2s_table(int_v, N, n_ops, &len_sink);
  double d2s_sub = bench_d2s_table(sub_v, N, n_ops, &len_sink);
  double d2s_sci = bench_d2s_table(sci_v, N, n_ops, &len_sink);

  bench_sink_u64 = (uint64_t)sum_sink ^ len_sink;
  SKIP_destroy_Obstack(saved);

  bench_emit_metric("s2d_common_ns", s2d_common, "ns/op", "lower", 5.0);
  bench_emit_metric("s2d_int_ns", s2d_int, "ns/op", "lower", 5.0);
  bench_emit_metric("s2d_subnormal_ns", s2d_sub, "ns/op", "lower", 5.0);
  bench_emit_metric("s2d_sci_ns", s2d_sci, "ns/op", "lower", 5.0);
  bench_emit_metric("s2d_long_ns", s2d_long, "ns/op", "lower", 5.0);
  bench_emit_metric("d2s_common_ns", d2s_common, "ns/op", "lower", 5.0);
  bench_emit_metric("d2s_int_ns", d2s_int, "ns/op", "lower", 5.0);
  bench_emit_metric("d2s_subnormal_ns", d2s_sub, "ns/op", "lower", 5.0);
  bench_emit_metric("d2s_sci_ns", d2s_sci, "ns/op", "lower", 5.0);
}

// 11. palloc-compact: persistent heap compaction & noscan leaf dedup (#1969,
// #2035, #2098).
static void bench_palloc_compact(int quick) {
  const int n_total = quick ? 10000 : 40000;
  const int distinct_leaves =
      100;  // 400x duplication -> measures dedup (#2098)

  void** persisted = (void**)malloc((size_t)n_total * sizeof(void*));
  for (int i = 0; i < n_total; i++) {
    sk_saved_obstack_t* saved = SKIP_new_Obstack();
    noscan_leaf_t* leaf =
        alloc_noscan_leaf_obstack((uint64_t)(i % distinct_leaves));
    pair_t* node = alloc_pair_obstack(NULL, leaf, i);
    persisted[i] = SKIP_intern_shared(node);
    SKIP_destroy_Obstack(saved);
  }

  // Keep 1 out of every 5 nodes alive (80% fragmentation across segments),
  // chained through contexts root with exact refcount == 1 per node.
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  void* head = NULL;
  for (int i = 0; i < n_total; i++) {
    if (i % 5 == 0) {
      pair_t* link = alloc_pair_obstack(head, persisted[i], i);
      void* next_head = SKIP_intern_shared(link);
      if (head != NULL) sk_free_root((Contexts)head);
      head = next_head;
    }
    sk_free_root((Contexts)persisted[i]);
  }
  SKIP_destroy_Obstack(saved);
  free(persisted);

  sk_contexts_set_unsafe((Contexts)head);
  // sk_contexts_set_unsafe does not adopt ownership; keep refcount == 1.
  if (sk_get_ref_count(head) > 1) sk_decr_ref_count(head);

  SkipInt live_before = SKIP_get_persistent_live_bytes();
  SkipInt mapped_before = SKIP_get_persistent_mapped_bytes();

  uint64_t t0 = bench_now_ns();
  SkipInt compacted = SKIP_palloc_compact_if_needed(0.5);
  uint64_t t1 = bench_now_ns();
  if (compacted != 1) {
    fprintf(stderr, "bench_palloc_compact: expected compaction to trigger\n");
    exit(1);
  }

  SkipInt live_after = SKIP_get_persistent_live_bytes();
  SkipInt mapped_after = SKIP_get_persistent_mapped_bytes();
  SkipInt punched_after = SKIP_get_persistent_punched_bytes();

  // Immediately invoke again to measure no-op check latency (#2098).
  uint64_t t2 = bench_now_ns();
  SkipInt noop = SKIP_palloc_compact_if_needed(0.5);
  uint64_t t3 = bench_now_ns();
  bench_sink_u64 = (uint64_t)(compacted + noop);

  bench_emit_metric("compact_ms", bench_elapsed_ms(t0, t1), "ms", "lower", 5.0);
  bench_emit_metric("noop_check_us", (double)(t3 - t2) / 1000.0, "us", "lower",
                    10.0);
  bench_emit_metric("live_before_mb", (double)live_before / (1024.0 * 1024.0),
                    "MB", "info", 0.0);
  bench_emit_metric("live_after_mb", (double)live_after / (1024.0 * 1024.0),
                    "MB", "lower", 2.0);
  bench_emit_metric("mapped_before_mb",
                    (double)mapped_before / (1024.0 * 1024.0), "MB", "info",
                    0.0);
  bench_emit_metric("mapped_after_mb", (double)mapped_after / (1024.0 * 1024.0),
                    "MB", "lower", 2.0);
  bench_emit_metric("punched_mb", (double)punched_after / (1024.0 * 1024.0),
                    "MB", "higher", 2.0);
}

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <bench_name> [--quick]\n", argv[0]);
    return 1;
  }
  const char* name = argv[1];
  int quick = (argc >= 3 && strcmp(argv[2], "--quick") == 0);

  sk_create_mapping(NULL, 512ULL * 1024ULL * 1024ULL);

  if (strcmp(name, "intern-persistent-root") == 0) {
    bench_intern_persistent_root(quick);
  } else if (strcmp(name, "intern-sparse-graph") == 0) {
    bench_intern_sparse_graph(quick);
  } else if (strcmp(name, "free-refcount-gt1") == 0) {
    bench_free_refcount_gt1(quick);
  } else if (strcmp(name, "free-sparse-graph") == 0) {
    bench_free_sparse_graph(quick);
  } else if (strcmp(name, "native-eq-strings") == 0) {
    bench_native_eq_strings(quick);
  } else if (strcmp(name, "native-eq-sparse-graph") == 0) {
    bench_native_eq_sparse_graph(quick);
  } else if (strcmp(name, "native-eq-diamond-dag") == 0) {
    bench_native_eq_diamond_dag(quick);
  } else if (strcmp(name, "hash-string") == 0) {
    bench_hash_string(quick);
  } else if (strcmp(name, "hash-graph") == 0) {
    bench_hash_graph(quick);
  } else if (strcmp(name, "float-parse-format") == 0) {
    bench_float_parse_format(quick);
  } else if (strcmp(name, "ryu-detail") == 0) {
    bench_ryu_detail(quick);
  } else if (strcmp(name, "palloc-compact") == 0) {
    bench_palloc_compact(quick);
  } else {
    fprintf(stderr, "Unknown runtime-graph benchmark: %s\n", name);
    return 1;
  }
  return 0;
}
