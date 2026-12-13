// Standalone native regression tests for SKIP_isEq: early fast paths, inline
// stack zero-allocation traversal, string (hash, size) fast path, wide
// reference masks, stack spill, cyclic graphs, and O(N) diamond DAG equality.
#define SKIP64 1
#include "../native_eq.c"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../stack.c"

static size_t malloc_calls = 0;
static size_t free_calls = 0;

void* sk_malloc(size_t size) {
  malloc_calls++;
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}

int sk_palloc_closures_code_equal(const SKIP_gc_type_t* ty1,
                                  const SKIP_gc_type_t* ty2) {
  (void)ty1;
  (void)ty2;
  return 0;
}

void sk_free_size(void* p, size_t size) {
  (void)size;
  free_calls++;
  free(p);
}

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

uint32_t SKIP_is_string(char* obj) {
  void** vtable_ptr = container_of(obj, sk_class_inst_t, data)->vtable;
  return (uintptr_t)vtable_ptr & 0x2;
}

SKIP_gc_type_t* get_gc_type(char* skip_object) {
  void** vtable_ptr = container_of(skip_object, sk_class_inst_t, data)->vtable;
  return *((SKIP_gc_type_t**)(vtable_ptr + 1));
}

typedef struct {
  sk_string_t header;
  char data[128];
} test_string_t;

static char* make_string(test_string_t* s, const char* bytes, uint32_t len,
                         uint32_t hash) {
  s->header.size = len;
  s->header.hash = hash | 0x2u;
  if (len > 0) memcpy(s->data, bytes, len);
  s->data[len] = '\0';
  return s->data;
}

// 2-ref Pair(left, right)
static struct {
  SKIP_gc_type_t type;
  SkipInt mask[1];
} pair_gc = {
    .type =
        {
            .m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 2 * sizeof(void*),
            .m_typeIdentity = 101,
        },
    .mask = {UINT64_C(0x3)},
};
static void* pair_vtable[2] = {NULL, &pair_gc.type};

typedef struct {
  void** vtable;
  void* left;
  void* right;
} test_pair_t;

static char* make_pair(test_pair_t* p, void* left, void* right) {
  p->vtable = pair_vtable;
  p->left = left;
  p->right = right;
  return (char*)&p->left;
}

// Mixed scalar + ref class: Node(tag: Int, child: ?Obj, value: Int)
static struct {
  SKIP_gc_type_t type;
  SkipInt mask[1];
} mixed_gc = {
    .type =
        {
            .m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 3 * sizeof(void*),
            .m_typeIdentity = 102,
        },
    .mask = {UINT64_C(0x2)},
};
static void* mixed_vtable[2] = {NULL, &mixed_gc.type};

typedef struct {
  void** vtable;
  uint64_t tag;
  void* child;
  uint64_t value;
} test_mixed_t;

static char* make_mixed(test_mixed_t* m, uint64_t tag, void* child,
                        uint64_t value) {
  m->vtable = mixed_vtable;
  m->tag = tag;
  m->child = child;
  m->value = value;
  return (char*)&m->tag;
}

// Scalar-only Box(val: Int) with two distinct GC types
static SKIP_gc_type_t box_a_gc = {
    .m_refsHintMask = 0,
    .m_kind = kSkipGcKindClass,
    .m_userByteSize = sizeof(uint64_t),
    .m_typeIdentity = 201,
};
static SKIP_gc_type_t box_b_gc = {
    .m_refsHintMask = 0,
    .m_kind = kSkipGcKindClass,
    .m_userByteSize = sizeof(uint64_t),
    .m_typeIdentity = 202,
};
static void* box_a_vtable[2] = {NULL, &box_a_gc};
static void* box_b_vtable[2] = {NULL, &box_b_gc};

typedef struct {
  void** vtable;
  uint64_t value;
} test_box_t;

static char* make_box(test_box_t* b, void** vt, uint64_t v) {
  b->vtable = vt;
  b->value = v;
  return (char*)&b->value;
}

// Wide object (> 64 words) with refs in both mask words
enum { WIDE_WORDS = 72 };
static struct {
  SKIP_gc_type_t type;
  SkipInt masks[2];
} wide_gc = {
    .type =
        {
            .m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = WIDE_WORDS * sizeof(void*),
            .m_typeIdentity = 301,
        },
    .masks = {UINT64_C(1) | (UINT64_C(1) << 63), UINT64_C(1) << 5},
};
static void* wide_vtable[2] = {NULL, &wide_gc.type};

typedef struct {
  void** vtable;
  void* words[WIDE_WORDS];
} test_wide_t;

// Reference array for testing stack spill (> 64 entries)
static struct {
  SKIP_gc_type_t type;
  SkipInt mask[1];
} ref_arr_gc = {
    .type =
        {
            .m_refsHintMask = 1,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 401,
        },
    .mask = {UINT64_C(0x1)},
};
static void* ref_arr_vtable[2] = {NULL, &ref_arr_gc.type};

#define SPILL_LEN 100
typedef struct {
  sk_array_t header;
  void* elems[SPILL_LEN];
} test_ref_array_t;

static char* make_ref_array(test_ref_array_t* arr, uint32_t len) {
  arr->header.length = len;
  arr->header.vtable = ref_arr_vtable;
  return (char*)&arr->elems[0];
}

int main(void) {
  // 1. Early fast paths: pointer equality, NULL, sentinels, strings — zero
  // allocations.
  size_t m0 = malloc_calls;
  assert(SKIP_isEq(NULL, NULL) == 0);
  assert(SKIP_isEq((char*)(uintptr_t)1, (char*)(uintptr_t)1) == 0);
  assert(SKIP_isEq((char*)(uintptr_t)1, (char*)(uintptr_t)2) == 1);
  assert(SKIP_isEq((char*)(uintptr_t)-1, (char*)(uintptr_t)-1) == 0);
  assert(SKIP_isEq((char*)(uintptr_t)-1, (char*)(uintptr_t)-2) == 1);

  test_string_t s1, s2, s3, s4, s_empty1, s_empty2;
  char* str1 = make_string(&s1, "hello world", 11, 0x12345678u);
  char* str2 = make_string(&s2, "hello world", 11, 0x12345678u);
  char* str3 = make_string(&s3, "hello worl!", 11, 0x87654321u);
  // Same hash & length, different bytes (simulates hash collision)
  char* str4 = make_string(&s4, "hello worl!", 11, 0x12345678u);
  char* emp1 = make_string(&s_empty1, "", 0, 0xaaaa0002u);
  char* emp2 = make_string(&s_empty2, "", 0, 0xaaaa0002u);

  assert(SKIP_isEq(str1, str1) == 0);
  assert(SKIP_isEq(str1, str2) == 0);
  assert(SKIP_isEq(str1, str3) == 1);
  assert(SKIP_isEq(str1, str4) == 1);
  assert(SKIP_isEq(emp1, emp2) == 0);
  assert(SKIP_isEq(str1, emp1) == 1);
  assert(SKIP_isEq(str1, NULL) == 1);
  assert(SKIP_isEq(NULL, str1) == 1);
  assert(SKIP_isEq(str1, (char*)(uintptr_t)-1) == 1);

  // 2. Small scalar/mixed objects use inline stack with zero heap allocations.
  test_box_t ba1, ba2, ba3, bb1;
  char* p_ba1 = make_box(&ba1, box_a_vtable, 42);
  char* p_ba2 = make_box(&ba2, box_a_vtable, 42);
  char* p_ba3 = make_box(&ba3, box_a_vtable, 99);
  char* p_bb1 = make_box(&bb1, box_b_vtable, 42);
  assert(SKIP_isEq(p_ba1, p_ba2) == 0);
  assert(SKIP_isEq(p_ba1, p_ba3) == 1);
  assert(SKIP_isEq(p_ba1, p_bb1) == 1);
  assert(SKIP_isEq(p_ba1, str1) == 1);

  test_mixed_t m1, m2, m3, m4;
  char* pm1 = make_mixed(&m1, 7, p_ba1, 100);
  char* pm2 = make_mixed(&m2, 7, p_ba2, 100);
  char* pm3 = make_mixed(&m3, 8, p_ba2, 100);
  char* pm4 = make_mixed(&m4, 7, p_ba3, 100);
  assert(SKIP_isEq(pm1, pm2) == 0);
  assert(SKIP_isEq(pm1, pm3) == 1);
  assert(SKIP_isEq(pm1, pm4) == 1);
  assert(malloc_calls == m0);

  // 3. Wide objects (> 64 words) across multiple mask words.
  test_wide_t w1, w2;
  memset(&w1, 0, sizeof(w1));
  memset(&w2, 0, sizeof(w2));
  w1.vtable = wide_vtable;
  w2.vtable = wide_vtable;
  for (size_t i = 0; i < WIDE_WORDS; i++) {
    w1.words[i] = (void*)(uintptr_t)(0x100 + i);
    w2.words[i] = (void*)(uintptr_t)(0x100 + i);
  }
  w1.words[0] = p_ba1;
  w2.words[0] = p_ba2;
  w1.words[63] = str1;
  w2.words[63] = str2;
  w1.words[69] = pm1;
  w2.words[69] = pm2;
  assert(SKIP_isEq((char*)w1.words, (char*)w2.words) == 0);
  // Differing scalar word in second mask word (slot 70)
  w2.words[70] = (void*)(uintptr_t)0x9999;
  assert(SKIP_isEq((char*)w1.words, (char*)w2.words) == 1);
  w2.words[70] = w1.words[70];
  // Differing ref in second mask word (slot 69)
  w2.words[69] = pm4;
  assert(SKIP_isEq((char*)w1.words, (char*)w2.words) == 1);
  assert(malloc_calls == m0);

  // 4. Stack spill (> 64 references) allocates and frees cleanly.
  test_box_t boxes1[SPILL_LEN], boxes2[SPILL_LEN];
  test_ref_array_t arr1, arr2;
  for (uint32_t i = 0; i < SPILL_LEN; i++) {
    arr1.elems[i] = make_box(&boxes1[i], box_a_vtable, i);
    arr2.elems[i] = make_box(&boxes2[i], box_a_vtable, i);
  }
  size_t m_before = malloc_calls;
  size_t f_before = free_calls;
  assert(SKIP_isEq(make_ref_array(&arr1, SPILL_LEN),
                   make_ref_array(&arr2, SPILL_LEN)) == 0);
  assert(malloc_calls > m_before);
  assert(malloc_calls - m_before == free_calls - f_before);
  boxes2[SPILL_LEN - 1].value = 99999;
  assert(SKIP_isEq(make_ref_array(&arr1, SPILL_LEN),
                   make_ref_array(&arr2, SPILL_LEN)) == 1);
  assert(malloc_calls - m_before == free_calls - f_before);

  // 5. Deep 40-level diamond DAG: O(N) via visited-pair memoization (would
  // take 2^40 steps without DAG hardening).
  enum { DAG_DEPTH = 40 };
  test_box_t leaf_a, leaf_b, leaf_diff;
  char* p_leaf_a = make_box(&leaf_a, box_a_vtable, 12345);
  char* p_leaf_b = make_box(&leaf_b, box_a_vtable, 12345);
  char* p_leaf_diff = make_box(&leaf_diff, box_a_vtable, 54321);

  test_pair_t dag_a[DAG_DEPTH];
  test_pair_t dag_b[DAG_DEPTH];
  test_pair_t dag_diff[DAG_DEPTH];
  void* cur_a = p_leaf_a;
  void* cur_b = p_leaf_b;
  void* cur_d = p_leaf_diff;
  for (int i = 0; i < DAG_DEPTH; i++) {
    cur_a = make_pair(&dag_a[i], cur_a, cur_a);
    cur_b = make_pair(&dag_b[i], cur_b, cur_b);
    cur_d = make_pair(&dag_diff[i], cur_d, cur_d);
  }

  m_before = malloc_calls;
  f_before = free_calls;
  assert(SKIP_isEq((char*)cur_a, (char*)cur_b) == 0);
  assert(malloc_calls - m_before == free_calls - f_before);

  assert(SKIP_isEq((char*)cur_a, (char*)cur_d) == 1);
  assert(malloc_calls - m_before == free_calls - f_before);

  // 5b. Flipped/symmetric 40-level diamond DAG: each level crosses
  // (a[i], b[i]) -> (b[i-1], a[i-1]) so (a, b) and (b, a) alternate, exercising
  // canonical pair deduplication in the visited set.
  test_pair_t sym_a[DAG_DEPTH];
  test_pair_t sym_b[DAG_DEPTH];
  void* sa = p_leaf_a;
  void* sb = p_leaf_b;
  for (int i = 0; i < DAG_DEPTH; i++) {
    void* next_a = make_pair(&sym_a[i], sa, sb);
    void* next_b = make_pair(&sym_b[i], sb, sa);
    sa = next_a;
    sb = next_b;
  }
  m_before = malloc_calls;
  f_before = free_calls;
  assert(SKIP_isEq((char*)sa, (char*)sb) == 0);
  assert(malloc_calls - m_before == free_calls - f_before);
  leaf_b.value = 99999;
  assert(SKIP_isEq((char*)sa, (char*)sb) == 1);
  assert(malloc_calls - m_before == free_calls - f_before);
  leaf_b.value = 12345;

  // 6. Cyclic graphs: structurally equal 2-cycles terminate and return 0;
  // differing cyclic graphs return 1.
  test_mixed_t cyc_a1, cyc_a2, cyc_b1, cyc_b2, cyc_c1, cyc_c2;
  char* pa1 = make_mixed(&cyc_a1, 1, NULL, 10);
  char* pa2 = make_mixed(&cyc_a2, 2, pa1, 20);
  cyc_a1.child = pa2;
  char* pb1 = make_mixed(&cyc_b1, 1, NULL, 10);
  char* pb2 = make_mixed(&cyc_b2, 2, pb1, 20);
  cyc_b1.child = pb2;
  char* pc1 = make_mixed(&cyc_c1, 1, NULL, 10);
  char* pc2 = make_mixed(&cyc_c2, 2, pc1, 21);
  cyc_c1.child = pc2;

  m_before = malloc_calls;
  f_before = free_calls;
  assert(SKIP_isEq(pa1, pb1) == 0);
  assert(SKIP_isEq(pa1, pc1) == 1);
  assert(malloc_calls - m_before == free_calls - f_before);

  printf("SKIP_isEq native checks: OK\n");
  return 0;
}
