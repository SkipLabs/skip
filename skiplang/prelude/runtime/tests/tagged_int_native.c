// Regression tests for @tagged_int (bit-0 tagged immediate) runtime guards
// across runtime.h, string.c, native_eq.c, hash.c, runtime.c, obstack.c,
// copy.c, intern.c, free.c, palloc.c, and gc_heap.c.
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../blake3.c"
#include "../copy.c"
#include "../free.c"
#include "../gc_heap.c"
#include "../hash.c"
#include "../hashtable.c"
#include "../intern.c"
#include "../native_eq.c"
#include "../obstack.c"
#include "../palloc.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

static void* g_fake_exn = NULL;

void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}
void sk_free_size(void* p, size_t size) {
  (void)size;
  free(p);
}
void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void* SKIP_getExn(void) {
  return g_fake_exn;
}
void SKIP_invalid_utf8(void) {
  abort();
}
void SKIP_throwInvalidSynchronization(void) {
  abort();
}
void SKIP_call_finalize(char* a, char* b) {
  (void)a;
  (void)b;
}
void SKIP_exit(SkipInt code) {
  exit((int)code);
}
char* sk_get_external_pointer(void) {
  return NULL;
}
char* sk_get_external_pointer_destructor(char* obj) {
  (void)obj;
  return NULL;
}
uint32_t sk_get_external_pointer_value(char* obj) {
  (void)obj;
  return 0;
}
uint32_t sk_get_magic_number(char* obj) {
  (void)obj;
  return 0;
}
void sk_call_external_pointer_destructor(char* d, uint32_t v) {
  (void)d;
  (void)v;
}
void todo(char* err, char* msg) {
  fprintf(stderr, "todo: %s: %s\n", err, msg);
  abort();
}
char* SKIP_floatToString(double f) {
  (void)f;
  abort();
}
char* sk_new_const(char* cst) {
  return SKIP_intern_shared(cst);
}

typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} test_gctype_t;

// A 2-field container holding two ref slots (can hold tagged ints or pointers).
static test_gctype_t pair_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 16,
            .m_typeIdentity = 101},
    .mask = {0x3},
};
static void* pair_vtable[2] = {NULL, &pair_ty};

// A 1-field NOSCAN boxed int (models overflow fallback).
static test_gctype_t boxed_int_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 8,
            .m_typeIdentity = 102},
    .mask = {0x0},
};
static void* boxed_int_vtable[2] = {NULL, &boxed_int_ty};

static void* make_tagged_63(int64_t n) {
  return (void*)(uintptr_t)(((uint64_t)n << 1) | UINT64_C(1));
}

static void* make_tagged_61(int64_t n, uint64_t subtag) {
  return (void*)(uintptr_t)(((uint64_t)n << 3) | ((subtag & 3u) << 1) |
                            UINT64_C(1));
}

static void** alloc_pair_obstack(void* a, void* b) {
  char* mem = SKIP_Obstack_alloc(sizeof(void*) + 16);
  *(void***)mem = pair_vtable;
  void** obj = (void**)(mem + sizeof(void*));
  obj[0] = a;
  obj[1] = b;
  return obj;
}

static int64_t* alloc_boxed_obstack(int64_t v) {
  char* mem = SKIP_Obstack_alloc(sizeof(void*) + 8);
  *(void***)mem = boxed_int_vtable;
  int64_t* obj = (int64_t*)(mem + sizeof(void*));
  *obj = v;
  return obj;
}

static void test_predicates_eq_hash_blake3(void) {
  void* t0 = make_tagged_63(0);
  void* t1 = make_tagged_63(1);
  void* tm1 = make_tagged_63(-1);
  void* t_sub0 = make_tagged_61(42, 0);
  void* t_sub1 = make_tagged_61(42, 1);
  void* t_sub3 = make_tagged_61(-1, 3);
  void* even_sent_0 = (void*)(uintptr_t)0;
  void* even_sent_m2 = (void*)(uintptr_t)(intptr_t)-2;
  void* even_sent_m4 = (void*)(uintptr_t)(intptr_t)-4;

  assert(sk_is_tagged_int(t0));
  assert(sk_is_tagged_int(t1));
  assert(sk_is_tagged_int(tm1));
  assert(sk_is_tagged_int(t_sub0));
  assert(sk_is_tagged_int(t_sub1));
  assert(sk_is_tagged_int(t_sub3));
  assert(!sk_is_tagged_int(even_sent_0));
  assert(!sk_is_tagged_int(even_sent_m2));
  assert(!sk_is_tagged_int(even_sent_m4));

  // SKIP_is_string must return 0 without dereferencing.
  assert(SKIP_is_string(NULL) == 0);
  assert(SKIP_is_string((char*)t0) == 0);
  assert(SKIP_is_string((char*)tm1) == 0);
  assert(SKIP_is_string((char*)t_sub1) == 0);

  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  char* s = sk_string_create("hello", 5);
  int64_t* boxed = alloc_boxed_obstack(INT64_MAX);
  assert(!sk_is_tagged_int(s));
  assert(!sk_is_tagged_int(boxed));
  assert(SKIP_is_string(s) != 0);

  // An adversarial odd pointer whose bits fall directly inside an obstack page.
  void* odd_in_page = (void*)((uintptr_t)boxed | 1u);
  assert(sk_is_tagged_int(odd_in_page));

  // native_eq (SKIP_isEq returns 0 for equal, non-zero for unequal).
  assert(SKIP_isEq((char*)t0, (char*)t0) == 0);
  assert(SKIP_isEq((char*)tm1, (char*)tm1) == 0);
  assert(SKIP_isEq((char*)t0, (char*)t1) != 0);
  assert(SKIP_isEq((char*)t_sub0, (char*)t_sub1) != 0);
  assert(SKIP_isEq((char*)t0, NULL) != 0);
  assert(SKIP_isEq((char*)tm1, (char*)even_sent_m2) != 0);
  assert(SKIP_isEq((char*)t0, s) != 0);
  assert(SKIP_isEq((char*)t0, (char*)boxed) != 0);
  assert(SKIP_isEq((char*)odd_in_page, (char*)boxed) != 0);

  void** p1 = alloc_pair_obstack(t_sub0, odd_in_page);
  void** p2 = alloc_pair_obstack(t_sub0, odd_in_page);
  void** p3 = alloc_pair_obstack(t_sub1, odd_in_page);
  assert(SKIP_isEq((char*)p1, (char*)p2) == 0);
  assert(SKIP_isEq((char*)p1, (char*)p3) != 0);

  // SKIP_hash / SKIP_hash128.
  assert(SKIP_hash(t0) == SKIP_hash(t0));
  assert(SKIP_hash(t0) != SKIP_hash(t1));
  assert(SKIP_hash(tm1) != SKIP_hash(even_sent_m2));
  assert(SKIP_hash(t_sub0) != SKIP_hash(t_sub1));
  assert(SKIP_hash(odd_in_page) == SKIP_hash(odd_in_page));
  assert(SKIP_hash(p1) == SKIP_hash(p2));
  assert(SKIP_hash(p1) != SKIP_hash(p3));

  assert(SKIP_hash128(t0) == SKIP_hash128(t0));
  assert(SKIP_hash128(t0) != SKIP_hash128(t1));
  assert(SKIP_hash128(tm1) != SKIP_hash128(even_sent_m2));
  assert(SKIP_hash128(p1) == SKIP_hash128(p2));
  assert(SKIP_hash128(p1) != SKIP_hash128(p3));

  // SKIP_estimate_bytes: 0 for tagged immediates; container only counts itself.
  assert(SKIP_estimate_bytes((char*)t0) == 0);
  assert(SKIP_estimate_bytes((char*)tm1) == 0);
  assert(SKIP_estimate_bytes((char*)odd_in_page) == 0);
  assert(SKIP_estimate_bytes((char*)p1) == (SkipInt)(sizeof(void*) + 16));

  // SKIP_canonical_blake3: deterministic and distinct across tags/values.
  char* b_t0_a = SKIP_canonical_blake3((char*)t0);
  char* b_t0_b = SKIP_canonical_blake3((char*)t0);
  char* b_t1 = SKIP_canonical_blake3((char*)t1);
  char* b_tm1 = SKIP_canonical_blake3((char*)tm1);
  char* b_null = SKIP_canonical_blake3(NULL);
  char* b_sent = SKIP_canonical_blake3((char*)even_sent_m2);
  char* b_p1 = SKIP_canonical_blake3((char*)p1);
  char* b_p2 = SKIP_canonical_blake3((char*)p2);
  char* b_p3 = SKIP_canonical_blake3((char*)p3);
  assert(SKIP_String_cmp((unsigned char*)b_t0_a, (unsigned char*)b_t0_b) == 0);
  assert(SKIP_String_cmp((unsigned char*)b_t0_a, (unsigned char*)b_t1) != 0);
  assert(SKIP_String_cmp((unsigned char*)b_t0_a, (unsigned char*)b_null) != 0);
  assert(SKIP_String_cmp((unsigned char*)b_tm1, (unsigned char*)b_sent) != 0);
  assert(SKIP_String_cmp((unsigned char*)b_p1, (unsigned char*)b_p2) == 0);
  assert(SKIP_String_cmp((unsigned char*)b_p1, (unsigned char*)b_p3) != 0);

  // Obstack shallowClone and destroy_Obstack_with_value.
  assert(SKIP_Obstack_shallowClone(0, (char*)tm1) == (char*)tm1);
  assert(SKIP_Obstack_shallowClone(0, (char*)odd_in_page) ==
         (char*)odd_in_page);

  void* copied_imm = SKIP_destroy_Obstack_with_value(saved, odd_in_page);
  assert(copied_imm == odd_in_page);

  // Copy a container holding tagged ints out of a dying obstack.
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  sk_saved_obstack_t* inner = SKIP_new_Obstack();
  void** inner_pair = alloc_pair_obstack(tm1, t_sub1);
  void* odd_inner = (void*)((uintptr_t)inner_pair | 1u);
  inner_pair[1] = odd_inner;
  void** out_pair = (void**)SKIP_destroy_Obstack_with_value(inner, inner_pair);
  assert(out_pair != inner_pair);
  assert(out_pair[0] == tm1);
  assert(out_pair[1] == odd_inner);
  SKIP_destroy_Obstack(outer);
}

static void test_intern_and_free(void) {
  sk_create_mapping(NULL, 16 * 1024 * 1024);

  void* tm1 = make_tagged_63(-1);
  void* t_sub2 = make_tagged_61(12345, 2);

  assert(sk_is_static(tm1) == 1);
  assert(sk_is_static(t_sub2) == 1);
  assert(SKIP_intern_shared(tm1) == tm1);
  sk_free_root((char*)tm1);

  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  void** pair = alloc_pair_obstack(tm1, t_sub2);
  void** interned = (void**)SKIP_intern_shared(pair);
  assert(interned != NULL && interned != pair);
  assert(interned[0] == tm1);
  assert(interned[1] == t_sub2);
  assert(!sk_is_static(interned));

  // Re-interning an already-persistent container holding tagged ints increments
  // refcount without crashing on its tagged int fields.
  void** interned2 = (void**)SKIP_intern_shared(interned);
  assert(interned2 == interned);
  assert(sk_get_ref_count(interned) == 2);

  sk_free_root((char*)interned);
  assert(sk_get_ref_count(interned) == 1);
  sk_free_root((char*)interned);

  SKIP_destroy_Obstack(saved);
}

static void test_gc_heap_with_tagged_ints(void) {
  SKIP_gc_enable();

  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + 16);
  *(void***)mem = pair_vtable;
  void** old_pair = (void**)(mem + sizeof(void*));
  void* t_small = make_tagged_63(999);
  void* t_neg1 = make_tagged_63(-1);
  // Adversarial odd pointer falling inside the live GC block!
  void* odd_in_gc_blk = (void*)((uintptr_t)old_pair | 1u);
  old_pair[0] = t_small;
  old_pair[1] = odd_in_gc_blk;

  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[4];
    } body;
  } frame;
  frame.body.roots[0] = old_pair;
  frame.body.roots[1] = t_neg1;
  frame.body.roots[2] = odd_in_gc_blk;
  frame.body.roots[3] = NULL;
  SKIP_gc_push_frame(&frame.hdr, 4);

  SKIP_gc_pin(t_neg1);
  SKIP_gc_pin(odd_in_gc_blk);
  SKIP_gc_write_barrier(old_pair, t_neg1);
  SKIP_gc_write_barrier(old_pair, odd_in_gc_blk);

  // Promote old_pair to OLD generation via minor GC.
  SKIP_gc_collect_minor();
  old_pair = (void**)frame.body.roots[0];
  assert(old_pair[0] == t_small);
  assert(old_pair[1] == odd_in_gc_blk);
  assert(frame.body.roots[1] == t_neg1);
  assert(frame.body.roots[2] == odd_in_gc_blk);

  // Store tagged int into OLD object with write barrier + major GC.
  old_pair[0] = t_neg1;
  SKIP_gc_write_barrier(old_pair, t_neg1);
  SKIP_gc_collect();
  old_pair = (void**)frame.body.roots[0];
  assert(old_pair[0] == t_neg1);
  assert(old_pair[1] == odd_in_gc_blk);

  // Region enter/exit returning a tagged int and returning a container with
  // tagged ints.
  void* tok1 = SKIP_gc_region_enter();
  void* ret_imm = SKIP_gc_region_exit_ptr(tok1, odd_in_gc_blk);
  assert(ret_imm == odd_in_gc_blk);

  void* tok2 = SKIP_gc_region_enter();
  char* rmem = SKIP_gc_alloc_scan(sizeof(void*) + 16);
  *(void***)rmem = pair_vtable;
  void** rpair = (void**)(rmem + sizeof(void*));
  rpair[0] = make_tagged_61(-77, 3);
  rpair[1] = odd_in_gc_blk;
  void** evac_pair = (void**)SKIP_gc_region_exit_ptr(tok2, rpair);
  assert(evac_pair != NULL);
  assert(evac_pair[0] == make_tagged_61(-77, 3));
  assert(evac_pair[1] == odd_in_gc_blk);

  SKIP_gc_clear_pins();
  SKIP_gc_pop_frame(&frame.hdr);
}

static void run_isolated(void (*fn)(void), const char* name) {
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    fn();
    _exit(0);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    fprintf(stderr, "FAILED: %s (status=%d)\n", name, status);
    exit(1);
  }
}

int main(void) {
  run_isolated(test_predicates_eq_hash_blake3, "predicates_eq_hash_blake3");
  run_isolated(test_intern_and_free, "intern_and_free");
  run_isolated(test_gc_heap_with_tagged_ints, "gc_heap_with_tagged_ints");
  printf("tagged_int_native: all tests passed\n");
  return 0;
}
