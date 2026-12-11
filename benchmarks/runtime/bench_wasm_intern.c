// Copyright (c) SkipLabs, Inc. and its affiliates. All rights reserved.
// Licensed under the MIT License.
//
// Wasm32 (SKIP32) microbenchmark for SKIP_intern_shared on small and large DAGs
// (reproduces PR #2066 Wasm32 intern_small & intern_large benchmarks).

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
  for (size_t i = 0; i < n; i++) p[i] = (unsigned char)c;
  return dst;
}

void* memcpy(void* dst, const void* src, size_t n) {
  unsigned char* d = (unsigned char*)dst;
  const unsigned char* s = (unsigned char*)src;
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
extern unsigned char* real_heap_end;

int sk_is_static(void* ptr) {
  return (char*)ptr < end_of_static;
}
void* SKIP_getExn(void) {
  return NULL;
}
unsigned char* decr_heap_end(size_t size) {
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
            .m_typeIdentity = 40},
    .mask = {0x3ULL},
};
static void* wnode_vtable[2] = {NULL, &wnode_ty.hdr};

static wnode_t* alloc_wnode(void* a, void* b, uint32_t val) {
  char* m = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(wnode_t));
  *(void**)m = wnode_vtable;
  wnode_t* n = (wnode_t*)(m + sizeof(void*));
  n->a = a;
  n->b = b;
  n->val = val;
  n->pad = 0;
  return n;
}

static int g_inited = 0;

void bench_init(void) {
  if (g_inited) return;
  uintptr_t cur = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)cur;
  real_heap_end = (unsigned char*)(cur + 96 * 1024 * 1024);
  heap_end = real_heap_end;
  end_of_static = (char*)&__heap_base;
  SKIP_gc_enable();
  g_inited = 1;
}

uint32_t bench_intern_dag(uint32_t iters, uint32_t nodes) {
  bench_init();
  uint32_t acc = 0;
  for (uint32_t it = 0; it < iters; it++) {
    wnode_t* prev = NULL;
    wnode_t* prev2 = NULL;
    for (uint32_t i = 0; i < nodes; i++) {
      wnode_t* cur = alloc_wnode(prev, prev2, i);
      prev2 = prev;
      prev = cur;
    }
    void* p = SKIP_intern_shared(prev);
    acc += ((wnode_t*)p)->val;
    sk_free_root((Contexts)p);
    SKIP_gc_collect();
  }
  return acc;
}
