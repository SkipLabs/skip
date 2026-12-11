// Copyright (c) SkipLabs, Inc. and its affiliates. All rights reserved.
// Licensed under the MIT License.
//
// Wasm32 (SKIP32) microbenchmark for obstack small-object allocation
// latency/footprint and SKIP_copy_with_pages on linear memory
// (skiplang/prelude/runtime/obstack.c, copy.c, memory.c).
// Covers PRs #1684, #2057, #2091, #2096, #2099.

#define SKIP32 1
#include "copy.c"
#include "hashtable.c"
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
void sk_persistent_write(char* addr, size_t size) {
  (void)addr;
  (void)size;
}
void* SKIP_intern_shared(void* obj) {
  return obj;
}
void sk_free_root(Contexts obj) {
  (void)obj;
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
static uint64_t g_rng_state = 0xABCD1234EF567890ULL;
static inline uint64_t rng_next(void) {
  uint64_t z = (g_rng_state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

// Synthetic Skip object layouts matching SKIP32 ABI (8-byte aligned vtables).
typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[2];
} gctype2_t;

// 4-word node: 2 refs + 2 scalars
typedef struct {
  void* a;
  void* b;
  uint32_t x;
  uint32_t y;
} wnode4_t;

static gctype2_t wnode4_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(wnode4_t),
            .m_typeIdentity = 60},
    .mask = {0x3ULL, 0},
};
static void* wnode4_vtable[2]
    __attribute__((aligned(8))) = {NULL, &wnode4_ty.hdr};

// 16-word sparse node: 2 refs (words 0, 8) + 14 scalars
typedef struct {
  void* r0;
  uint32_t s1[7];
  void* r1;
  uint32_t s2[7];
} wsparse16_t;

static gctype2_t wsparse16_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(wsparse16_t),
            .m_typeIdentity = 61},
    .mask = {(1ULL << 0) | (1ULL << 8), 0},
};
static void* wsparse16_vtable[2]
    __attribute__((aligned(8))) = {NULL, &wsparse16_ty.hdr};

// Wide 72-word node: refs at words 0, 32, 65 (exercises multi-word m_refMask)
typedef struct {
  void* words[72];
} wwide72_t;

static gctype2_t wwide72_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = sizeof(wwide72_t),
            .m_typeIdentity = 62},
    .mask = {(1ULL << 0) | (1ULL << 32), (1ULL << 1)},
};
static void* wwide72_vtable[2]
    __attribute__((aligned(8))) = {NULL, &wwide72_ty.hdr};

static gctype2_t ptr_arr_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 63},
    .mask = {0x1ULL, 0},
};
static void* ptr_arr_vtable[2]
    __attribute__((aligned(8))) = {NULL, &ptr_arr_ty.hdr};

static inline wnode4_t* alloc_wnode4(void* a, void* b, uint32_t x) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(wnode4_t));
  *(void**)m = wnode4_vtable;
  wnode4_t* n = (wnode4_t*)(m + sizeof(void*));
  n->a = a;
  n->b = b;
  n->x = x;
  n->y = x ^ 0x55AA55AAu;
  return n;
}

static inline wsparse16_t* alloc_wsparse16(void* r0, void* r1, uint32_t tag) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(wsparse16_t));
  *(void**)m = wsparse16_vtable;
  wsparse16_t* n = (wsparse16_t*)(m + sizeof(void*));
  n->r0 = r0;
  n->r1 = r1;
  n->s1[0] = tag;
  n->s2[0] = tag + 1u;
  return n;
}

static inline wwide72_t* alloc_wwide72(void* a, void* b, void* c,
                                       uint32_t tag) {
  char* m = SKIP_Obstack_alloc(sizeof(void*) + sizeof(wwide72_t));
  *(void**)m = wwide72_vtable;
  wwide72_t* n = (wwide72_t*)(m + sizeof(void*));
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
  arr->length = len;
  arr->vtable = ptr_arr_vtable;
  return (void**)arr->data;
}

static int g_inited = 0;
static volatile uint32_t g_sink = 0;
static uint32_t g_last_pages = 0;
static uint32_t g_last_footprint_bytes = 0;

void bench_init(void) {
  if (g_inited) return;
  uintptr_t cur = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)cur;
  real_heap_end = (unsigned char*)(cur + 112u * 1024u * 1024u);
  heap_end = real_heap_end;
  end_of_static = (char*)&__heap_base;
  g_inited = 1;
}

// 1. Small-object obstack allocation latency & linear-memory footprint.
uint32_t bench_alloc_small(uint32_t obj_size, uint32_t count) {
  bench_init();
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  uint32_t last_word = (obj_size / 4u) - 1u;
  uint32_t sum = 0;
  for (uint32_t i = 0; i < count; i++) {
    char* p = SKIP_Obstack_alloc(obj_size);
    uint32_t* pw = (uint32_t*)p;
    pw[0] = i;
    pw[last_word] = i ^ 0xFFu;
    sum += (uint32_t)(uintptr_t)p;
  }
  g_last_pages = (uint32_t)sk_get_nbr_pages(NULL, NULL);
  g_last_footprint_bytes = (uint32_t)SKIP_Obstack_allocated_bytes();
  SKIP_destroy_Obstack(saved);
  g_sink ^= sum;
  return sum;
}

// 2. SKIP_copy_with_pages fast path on root outside 4 inner pages.
uint32_t bench_copy_external_root(uint32_t iters) {
  bench_init();
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  wnode4_t* ext_root = alloc_wnode4(NULL, NULL, 99u);

  sk_saved_obstack_t* inner = SKIP_new_Obstack();
  for (uint32_t i = 0; i < 4; i++) {
    char* big = SKIP_Obstack_alloc(PAGE_SIZE - 1024u);
    big[0] = (char)i;
  }
  size_t nbr_pages = sk_get_nbr_pages(NULL, NULL);
  if (nbr_pages > 4) nbr_pages = 4;
  sk_cell_t* pages = sk_get_pages(NULL, nbr_pages);

  uint32_t acc = 0;
  for (uint32_t i = 0; i < iters; i++) {
    void* res = SKIP_copy_with_pages(ext_root, nbr_pages, pages);
    acc += (uint32_t)(uintptr_t)res;
  }

  sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);
  SKIP_destroy_Obstack(inner);
  SKIP_destroy_Obstack(outer);
  g_sink ^= acc;
  return acc;
}

// 3. Multi-page mixed/sparse graph SKIP_copy_with_pages on linear memory.
static sk_saved_obstack_t* g_copy_outer = NULL;
static sk_saved_obstack_t* g_copy_inner = NULL;
static void* g_copy_root = NULL;
static uint32_t g_copy_total_objs = 0;
static uint32_t g_copy_inner_pages = 0;

uint32_t bench_copy_graph_setup(uint32_t n_small, uint32_t n_sparse,
                                uint32_t n_wide, uint32_t n_str) {
  bench_init();
  g_copy_outer = SKIP_new_Obstack();
  void** outer_pool = alloc_ptr_array_obstack(512);
  for (uint32_t i = 0; i < 512; i++) {
    outer_pool[i] = alloc_wnode4(NULL, NULL, i);
  }

  g_copy_inner = SKIP_new_Obstack();
  void** smalls = alloc_ptr_array_obstack(n_small);
  void** sparses = alloc_ptr_array_obstack(n_sparse);
  void** wides = alloc_ptr_array_obstack(n_wide);
  void** strs = alloc_ptr_array_obstack(n_str);

  g_rng_state = 0xABCD1234EF567890ULL;

  // Build deterministic 24-byte strings without libc snprintf.
  char sbuf[24];
  memcpy(sbuf, "wasm_obstack_str_000000", 23);
  sbuf[23] = '\0';
  for (uint32_t i = 0; i < n_str; i++) {
    uint32_t v = i;
    for (int d = 22; d >= 17; d--) {
      sbuf[d] = (char)('0' + (v % 10u));
      v /= 10u;
    }
    strs[i] = sk_string_create(sbuf, 23u);
  }

  for (uint32_t i = 0; i < n_small; i++) {
    uint64_t r = rng_next();
    void* a = (r % 10u < 6u) ? outer_pool[r & 511u]
                             : (i > 0 ? smalls[(uint32_t)((r >> 8) % i)]
                                      : strs[i % n_str]);
    void* b =
        ((r >> 16) % 10u < 6u) ? outer_pool[(r >> 24) & 511u] : strs[i % n_str];
    smalls[i] = alloc_wnode4(a, b, i);
  }

  for (uint32_t i = 0; i < n_sparse; i++) {
    uint64_t r = rng_next();
    void* r0 = (r % 10u < 5u) ? outer_pool[r & 511u]
                              : (i > 0 ? sparses[(uint32_t)((r >> 8) % i)]
                                       : strs[i % n_str]);
    void* r1 = ((r >> 16) % 10u < 5u) ? outer_pool[(r >> 24) & 511u]
                                      : smalls[i % n_small];
    sparses[i] = alloc_wsparse16(r0, r1, i);
  }

  for (uint32_t i = 0; i < n_wide; i++) {
    uint64_t r = rng_next();
    wides[i] = alloc_wwide72(outer_pool[r & 511u], sparses[i % n_sparse],
                             strs[i % n_str], i);
  }

  void** root = alloc_ptr_array_obstack(4);
  root[0] = smalls;
  root[1] = sparses;
  root[2] = wides;
  root[3] = strs;

  g_copy_root = root;
  g_copy_total_objs = n_small + n_sparse + n_wide + n_str + 5u;
  g_copy_inner_pages = (uint32_t)sk_get_nbr_pages(page, g_copy_inner->page);
  return g_copy_total_objs;
}

uint32_t bench_copy_graph_run(void) {
  void** copied =
      (void**)SKIP_destroy_Obstack_with_value(g_copy_inner, g_copy_root);
  g_copy_inner = NULL;
  g_copy_root = copied;
  uint32_t acc = copied != NULL ? (uint32_t)(uintptr_t)copied[0] : 0u;
  g_sink ^= acc;
  return acc;
}

void bench_copy_graph_teardown(void) {
  if (g_copy_outer != NULL) {
    SKIP_destroy_Obstack(g_copy_outer);
    g_copy_outer = NULL;
    g_copy_root = NULL;
  }
}

uint32_t bench_get_last_pages(void) {
  return g_last_pages;
}

uint32_t bench_get_last_footprint_bytes(void) {
  return g_last_footprint_bytes;
}

uint32_t bench_get_copy_inner_pages(void) {
  return g_copy_inner_pages;
}
