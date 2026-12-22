// Tests for Jalon 4 runtime primitives:
// - SKIP_estimate_bytes (strings, nested classes, arrays, cycles, NULL)
// - SKIP_canonical_blake3 (256-bit injectivity across lengths, type identities,
//   and pointer-address independence)
// - SKIP_palloc_compact_if_needed (compacting fragmented persistent 64 KiB
//   segments and reclaiming empty segments via punch-hole)
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../blake3.c"
#include "../free.c"
#include "../hashtable.c"
#include "../intern.c"
#include "../memory.c"
#include "../obstack.c"
#include "../palloc.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}

typedef struct {
  uint32_t magic;
  uint32_t value;
  char* destructor;
} test_ep_t;

char* sk_get_external_pointer_destructor(char* obj) {
  return obj != NULL ? ((test_ep_t*)obj)->destructor : NULL;
}
uint32_t sk_get_external_pointer_value(char* obj) {
  return obj != NULL ? ((test_ep_t*)obj)->value : 0;
}
uint32_t sk_get_magic_number(char* obj) {
  return obj != NULL ? ((test_ep_t*)obj)->magic : 0;
}
void sk_call_external_pointer_destructor(char* d, uint32_t v) {
  (void)d;
  (void)v;
}

typedef struct {
  void* a;
  void* b;
  int64_t val;
} pair_obj_t;

typedef struct {
  SKIP_gc_type_t type;
  SkipInt mask[1];
} pair_gc_type_t;

static pair_gc_type_t pair_type_A = {
    .type = {.m_refsHintMask = 1,
             .m_kind = kSkipGcKindClass,
             .m_hasName = 0,
             .m_userByteSize = sizeof(pair_obj_t),
             .m_typeIdentity = 101},
    .mask = {0x3},  // fields a (word 0) and b (word 1) are refs
};

static pair_gc_type_t pair_type_B = {
    .type = {.m_refsHintMask = 1,
             .m_kind = kSkipGcKindClass,
             .m_hasName = 0,
             .m_userByteSize = sizeof(pair_obj_t),
             .m_typeIdentity = 202},
    .mask = {0x3},
};

static void* pair_vtable_A[2] = {NULL, &pair_type_A.type};
static void* pair_vtable_B[2] = {NULL, &pair_type_B.type};

static pair_obj_t* alloc_obstack_pair(void** vtable, void* a, void* b,
                                      int64_t val) {
  char* mem = SKIP_Obstack_alloc(sizeof(void*) + sizeof(pair_obj_t));
  *(void**)mem = vtable;
  pair_obj_t* p = (pair_obj_t*)(mem + sizeof(void*));
  p->a = a;
  p->b = b;
  p->val = val;
  return p;
}

static pair_obj_t* alloc_persistent_pair(void* a, void* b, int64_t val) {
  size_t total = sizeof(uintptr_t) + sizeof(void*) + sizeof(pair_obj_t);
  char* raw = (char*)sk_palloc(total);
  *(uintptr_t*)raw = 1;
  char* meta = raw + sizeof(uintptr_t);
  *(void**)meta = pair_vtable_A;
  pair_obj_t* p = (pair_obj_t*)(meta + sizeof(void*));
  p->a = a;
  p->b = b;
  p->val = val;
  return p;
}

static void test_estimate_and_blake3(void) {
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  assert(SKIP_estimate_bytes(NULL) == 0);
  char* s1 = sk_string_create("ab", 2);
  char* s2 = sk_string_create("c", 1);
  char* s3 = sk_string_create("a", 1);
  char* s4 = sk_string_create("bc", 2);

  assert(SKIP_estimate_bytes(s1) == (SkipInt)(sk_string_header_size + 3));

  pair_obj_t* p1 = alloc_obstack_pair(pair_vtable_A, s1, s2, 42);
  pair_obj_t* p2 = alloc_obstack_pair(pair_vtable_A, s3, s4, 42);
  pair_obj_t* p1_copy = alloc_obstack_pair(
      pair_vtable_A, sk_string_create("ab", 2), sk_string_create("c", 1), 42);
  pair_obj_t* p1_diff_type = alloc_obstack_pair(pair_vtable_B, s1, s2, 42);

  SkipInt est = SKIP_estimate_bytes((char*)p1);
  assert(est >= (SkipInt)(sizeof(void*) + sizeof(pair_obj_t) + 20));

  char* h1 = SKIP_canonical_blake3((char*)p1);
  char* h2 = SKIP_canonical_blake3((char*)p2);
  char* h1_copy = SKIP_canonical_blake3((char*)p1_copy);
  char* h1_diff = SKIP_canonical_blake3((char*)p1_diff_type);

  assert(SKIP_String_byteSize(h1) == 64);
  // Different addresses, identical structure -> identical 256-bit digest.
  assert(strcmp(h1, h1_copy) == 0);
  // Boundary-ambiguous strings ("ab"+"c" vs "a"+"bc") -> distinct digests.
  assert(strcmp(h1, h2) != 0);
  // Distinct m_typeIdentity with identical fields -> distinct digests.
  assert(strcmp(h1, h1_diff) != 0);

  // Cycle safety for SKIP_estimate_bytes.
  pair_obj_t* cyc = alloc_obstack_pair(pair_vtable_A, NULL, NULL, 7);
  cyc->a = cyc;
  assert(SKIP_estimate_bytes((char*)cyc) ==
         (SkipInt)(sizeof(void*) + sizeof(pair_obj_t)));

  // ExternalPointer instances with distinct values/magic/destructors must
  // hash to distinct digests, and identical ones to identical digests.
  static SKIP_gc_type_t ep_type = {.m_refsHintMask = 1,
                                   .m_kind = kSkipGcKindClass,
                                   .m_hasName = 0,
                                   .m_userByteSize = sizeof(test_ep_t),
                                   .m_typeIdentity = 303};
  static void* ep_vtable[2] = {NULL, &ep_type};
  SKIP_gc_type_t* saved_ep_ty = epointer_ty;
  epointer_ty = &ep_type;
  char* ep1_mem = SKIP_Obstack_alloc(sizeof(void*) + sizeof(test_ep_t));
  *(void**)ep1_mem = ep_vtable;
  test_ep_t* ep1 = (test_ep_t*)(ep1_mem + sizeof(void*));
  ep1->magic = 234567;
  ep1->value = 1;
  ep1->destructor = NULL;
  char* ep1_same_mem = SKIP_Obstack_alloc(sizeof(void*) + sizeof(test_ep_t));
  *(void**)ep1_same_mem = ep_vtable;
  test_ep_t* ep1_same = (test_ep_t*)(ep1_same_mem + sizeof(void*));
  ep1_same->magic = 234567;
  ep1_same->value = 1;
  ep1_same->destructor = NULL;
  char* ep2_mem = SKIP_Obstack_alloc(sizeof(void*) + sizeof(test_ep_t));
  *(void**)ep2_mem = ep_vtable;
  test_ep_t* ep2 = (test_ep_t*)(ep2_mem + sizeof(void*));
  ep2->magic = 234566;
  ep2->value = 2;
  ep2->destructor = NULL;
  char* hep1 = SKIP_canonical_blake3((char*)ep1);
  char* hep1_same = SKIP_canonical_blake3((char*)ep1_same);
  char* hep2 = SKIP_canonical_blake3((char*)ep2);
  assert(strcmp(hep1, hep1_same) == 0);
  assert(strcmp(hep1, hep2) != 0);
  epointer_ty = saved_ep_ty;

  SKIP_destroy_Obstack(saved);
}

static void test_persistent_compaction(void) {
  char dir[] = "/tmp/skip-compact-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
#ifdef __APPLE__
  char lpath[256];
#endif
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);
#ifdef __APPLE__
  snprintf(lpath, sizeof(lpath), "%s/state.db.lock", dir);
#endif

  sk_create_mapping(path, 64 * 1024 * 1024);
#ifdef __APPLE__
  sk_global_lock_open(path);
#endif
  sk_global_lock();

  // Allocate ~40,000 persistent pairs across ~25+ 64 KiB segments, keeping only
  // 1 in every 200 live (0.5% occupancy per segment -> heavy fragmentation,
  // zero empty segments yet!).
  const int N = 40000;
  pair_obj_t** arr = (pair_obj_t**)malloc((size_t)N * sizeof(pair_obj_t*));
  assert(arr != NULL);
  for (int i = 0; i < N; i++) {
    arr[i] = alloc_persistent_pair(NULL, NULL, i);
  }
  // Link every 200th node into a live chain rooted at ginfo->contexts, and free
  // the remaining 99.5% of nodes (leaving 1-2 live nodes in every segment!).
  pair_obj_t* head = NULL;
  int live_count = 0;
  for (int i = 0; i < N; i++) {
    if (i % 200 == 0) {
      arr[i]->a = head;
      head = arr[i];
      live_count++;
    } else {
      sk_free_root((char*)arr[i]);
    }
  }
  free(arr);
  ginfo->contexts = (char*)head;
  sk_global_unlock();

  SkipInt live_before = SKIP_get_persistent_live_bytes();
  SkipInt mapped_before = SKIP_get_persistent_mapped_bytes();
  SkipInt punched_before = SKIP_get_persistent_punched_bytes();
  assert(live_before > 0);
  assert(mapped_before > live_before * 10);  // heavily fragmented!
  assert(punched_before == 0);               // no segment is 100% empty yet!

  // Trigger compaction with threshold 0.5: must compact and punch freed segs!
  SkipInt did_compact = SKIP_palloc_compact_if_needed(0.5);
  assert(did_compact == 1);

  SkipInt live_after = SKIP_get_persistent_live_bytes();
  SkipInt punched_after = SKIP_get_persistent_punched_bytes();
  assert(live_after == live_before);
  assert(punched_after >= 10 * (SkipInt)(SK_SEG_SIZE - sk_os_page_size()));
  assert(ginfo->pool.free_seg_count >= 10);

  // Verify entire live chain survived compaction with exact values!
  pair_obj_t* cur = (pair_obj_t*)ginfo->contexts;
  int seen = 0;
  int expected_val = (live_count - 1) * 200;
  while (cur != NULL) {
    assert(cur->val == expected_val);
    expected_val -= 200;
    cur = (pair_obj_t*)cur->a;
    seen++;
  }
  assert(seen == live_count);

  // Calling again immediately after compaction must NOT re-compact: all live
  // nodes are now packed into 1 segment, leaving 0 reclaimable segments.
  SkipInt did_compact_again = SKIP_palloc_compact_if_needed(0.5);
  assert(did_compact_again == 0);

  unlink(path);
  unlink(bpath);
#ifdef __APPLE__
  unlink(lpath);
#endif
  rmdir(dir);
}

// Multi-word refMask (> 64 pointer-sized words) and pointer-array compaction.
typedef struct {
  void* slots[70];
} wide_obj_t;

typedef struct {
  SKIP_gc_type_t type;
  SkipInt mask[2];
} wide_gc_type_t;

static wide_gc_type_t wide_type = {
    .type = {.m_refsHintMask = 1,
             .m_kind = kSkipGcKindClass,
             .m_hasName = 0,
             .m_userByteSize = sizeof(wide_obj_t),
             .m_typeIdentity = 404},
    // Word 0 and word 67 are references; all other words are scalars.
    .mask = {UINT64_C(1), UINT64_C(1) << 3},
};
static void* wide_vtable[2] = {NULL, &wide_type.type};

typedef struct {
  SKIP_gc_type_t type;
  SkipInt mask[1];
} ptr_array_gc_type_t;

static ptr_array_gc_type_t ptr_array_type = {
    .type = {.m_refsHintMask = 1,
             .m_kind = kSkipGcKindArray,
             .m_hasName = 0,
             .m_userByteSize = sizeof(void*),
             .m_typeIdentity = 405},
    .mask = {1},
};
static void* ptr_array_vtable[2] = {NULL, &ptr_array_type.type};

static void test_wide_refmask_and_ptr_array_compaction(void) {
  sk_create_mapping(NULL, 64 * 1024 * 1024);

  pair_obj_t* leaf0 = alloc_persistent_pair(NULL, NULL, 111);
  pair_obj_t* leaf1 = alloc_persistent_pair(NULL, NULL, 222);

  // Pointer array referencing leaf0, NULL, and leaf1.
  size_t arr_total = sizeof(uintptr_t) + sizeof(sk_array_t) + 3 * sizeof(void*);
  char* arr_raw = (char*)sk_palloc(arr_total);
  *(uintptr_t*)arr_raw = 1;
  sk_array_t* arr_hdr = (sk_array_t*)(arr_raw + sizeof(uintptr_t));
  arr_hdr->unused_padding = 0;
  arr_hdr->length = 3;
  arr_hdr->vtable = ptr_array_vtable;
  void** arr_data = (void**)arr_hdr->data;
  arr_data[0] = leaf0;
  arr_data[1] = NULL;
  arr_data[2] = leaf1;
  sk_incr_ref_count(leaf1);  // also referenced by wide->slots[67]

  // Wide object (> 64 words) holding the pointer array at word 0 and leaf1 at
  // word 67, with sentinel scalar patterns in non-ref words.
  size_t wide_total = sizeof(uintptr_t) + sizeof(void*) + sizeof(wide_obj_t);
  char* wide_raw = (char*)sk_palloc(wide_total);
  *(uintptr_t*)wide_raw = 1;
  char* wide_meta = wide_raw + sizeof(uintptr_t);
  *(void**)wide_meta = wide_vtable;
  wide_obj_t* wide = (wide_obj_t*)(wide_meta + sizeof(void*));
  memset(wide, 0, sizeof(*wide));
  wide->slots[0] = arr_data;
  wide->slots[1] = (void*)(uintptr_t)0xdeadbeefULL;
  wide->slots[66] = (void*)(uintptr_t)0xcafebabeULL;
  wide->slots[67] = leaf1;
  wide->slots[69] = (void*)(uintptr_t)0x12345678ULL;

  ginfo->contexts = (char*)wide;
  SkipInt live_before = SKIP_get_persistent_live_bytes();

  // Force unconditional compaction (threshold >= 1.0).
  assert(SKIP_palloc_compact_if_needed(1.0) == 1);
  assert(SKIP_get_persistent_live_bytes() == live_before);

  wide_obj_t* new_wide = (wide_obj_t*)ginfo->contexts;
  assert(new_wide != wide);
  assert(new_wide->slots[1] == (void*)(uintptr_t)0xdeadbeefULL);
  assert(new_wide->slots[66] == (void*)(uintptr_t)0xcafebabeULL);
  assert(new_wide->slots[69] == (void*)(uintptr_t)0x12345678ULL);

  void** new_arr = (void**)new_wide->slots[0];
  assert(new_arr != arr_data);
  assert(skip_array_len((char*)new_arr) == 3);
  pair_obj_t* new_leaf0 = (pair_obj_t*)new_arr[0];
  pair_obj_t* new_leaf1 = (pair_obj_t*)new_arr[2];
  assert(new_arr[1] == NULL);
  assert(new_leaf0 != leaf0 && new_leaf0->val == 111);
  assert(new_leaf1 != leaf1 && new_leaf1->val == 222);
  // DAG sharing preserved between word 67 and pointer array slot 2.
  assert(new_wide->slots[67] == new_leaf1);
  assert(sk_get_ref_count(new_leaf0) == 1);
  assert(sk_get_ref_count(new_leaf1) == 2);

  // Free entire compacted graph cleanly with zero leaks.
  sk_free_root(ginfo->contexts);
  ginfo->contexts = NULL;
  assert(SKIP_get_persistent_live_bytes() == 0);
}

typedef struct {
  int64_t x;
  int64_t y;
} noscan_leaf_t;

static SKIP_gc_type_t noscan_leaf_type_A = {
    .m_refsHintMask = 0,
    .m_kind = kSkipGcKindClass,
    .m_hasName = 0,
    .m_userByteSize = sizeof(noscan_leaf_t),
    .m_typeIdentity = 501,
};

static SKIP_gc_type_t noscan_leaf_type_B = {
    .m_refsHintMask = 0,
    .m_kind = kSkipGcKindClass,
    .m_hasName = 0,
    .m_userByteSize = sizeof(noscan_leaf_t),
    .m_typeIdentity = 502,
};

static SKIP_gc_type_t noscan_u8_array_type = {
    .m_refsHintMask = 0,
    .m_kind = kSkipGcKindArray,
    .m_hasName = 0,
    .m_userByteSize = sizeof(uint8_t),
    .m_typeIdentity = 503,
};

static void* noscan_leaf_vtable_A[2] = {NULL, &noscan_leaf_type_A};
static void* noscan_leaf_vtable_B[2] = {NULL, &noscan_leaf_type_B};
static void* noscan_u8_array_vtable[2] = {NULL, &noscan_u8_array_type};

static noscan_leaf_t* alloc_persistent_noscan_leaf(void** vtable, int64_t x,
                                                   int64_t y) {
  size_t total = sizeof(uintptr_t) + sizeof(void*) + sizeof(noscan_leaf_t);
  char* raw = (char*)sk_palloc_noscan(total);
  *(uintptr_t*)raw = 1;
  char* meta = raw + sizeof(uintptr_t);
  *(void**)meta = vtable;
  noscan_leaf_t* leaf = (noscan_leaf_t*)(meta + sizeof(void*));
  leaf->x = x;
  leaf->y = y;
  return leaf;
}

static uint8_t* alloc_persistent_u8_array(size_t len, uint8_t fill) {
  size_t total = sizeof(uintptr_t) + sizeof(sk_array_t) + len;
  char* raw = (char*)sk_palloc_noscan(total);
  *(uintptr_t*)raw = 1;
  sk_array_t* hdr = (sk_array_t*)(raw + sizeof(uintptr_t));
  hdr->unused_padding = 0;
  hdr->length = (uint32_t)len;
  hdr->vtable = noscan_u8_array_vtable;
  uint8_t* data = (uint8_t*)hdr->data;
  if (len > 0) memset(data, fill, len);
  return data;
}

static void** alloc_persistent_ptr_array(size_t len) {
  size_t total = sizeof(uintptr_t) + sizeof(sk_array_t) + len * sizeof(void*);
  char* raw = (char*)sk_palloc(total);
  *(uintptr_t*)raw = 1;
  sk_array_t* hdr = (sk_array_t*)(raw + sizeof(uintptr_t));
  hdr->unused_padding = 0;
  hdr->length = (uint32_t)len;
  hdr->vtable = ptr_array_vtable;
  void** data = (void**)hdr->data;
  memset(data, 0, len * sizeof(void*));
  return data;
}

static void test_noscan_dedup_compaction(void) {
  sk_create_mapping(NULL, 64 * 1024 * 1024);

  // Register pinned types (Mutex, Condition, ExternalPointer) that happen to
  // have m_refsHintMask == 0 and identical payload bytes, to verify they are
  // never deduplicated or moved.
  static SKIP_gc_type_t fake_mutex_type = {.m_refsHintMask = 0,
                                           .m_kind = kSkipGcKindClass,
                                           .m_hasName = 0,
                                           .m_userByteSize = 40,
                                           .m_typeIdentity = 601};
  static SKIP_gc_type_t fake_cond_type = {.m_refsHintMask = 0,
                                          .m_kind = kSkipGcKindClass,
                                          .m_hasName = 0,
                                          .m_userByteSize = 48,
                                          .m_typeIdentity = 602};
  static SKIP_gc_type_t fake_ep_type = {.m_refsHintMask = 0,
                                        .m_kind = kSkipGcKindClass,
                                        .m_hasName = 0,
                                        .m_userByteSize = sizeof(test_ep_t),
                                        .m_typeIdentity = 603};
  static void* fake_mutex_vtable[2] = {NULL, &fake_mutex_type};
  static void* fake_cond_vtable[2] = {NULL, &fake_cond_type};
  static void* fake_ep_vtable[2] = {NULL, &fake_ep_type};

  SKIP_gc_type_t* saved_ep_ty = epointer_ty;
  SKIP_gc_type_t* saved_mutex_ty = sk_mutex_ty;
  SKIP_gc_type_t* saved_cond_ty = sk_cond_ty;

  // Allocate two identical pinned objects of each kind.
  char* mut1_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 40);
  *(uintptr_t*)mut1_raw = 1;
  *(void**)(mut1_raw + sizeof(uintptr_t)) = fake_mutex_vtable;
  void* mut1 = mut1_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(mut1, 0, 40);

  char* mut2_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 40);
  *(uintptr_t*)mut2_raw = 1;
  *(void**)(mut2_raw + sizeof(uintptr_t)) = fake_mutex_vtable;
  void* mut2 = mut2_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(mut2, 0, 40);

  char* cond1_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 48);
  *(uintptr_t*)cond1_raw = 1;
  *(void**)(cond1_raw + sizeof(uintptr_t)) = fake_cond_vtable;
  void* cond1 = cond1_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(cond1, 0, 48);

  char* cond2_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 48);
  *(uintptr_t*)cond2_raw = 1;
  *(void**)(cond2_raw + sizeof(uintptr_t)) = fake_cond_vtable;
  void* cond2 = cond2_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(cond2, 0, 48);

  char* ep1_raw =
      (char*)sk_palloc(sizeof(uintptr_t) + sizeof(void*) + sizeof(test_ep_t));
  *(uintptr_t*)ep1_raw = 1;
  *(void**)(ep1_raw + sizeof(uintptr_t)) = fake_ep_vtable;
  test_ep_t* ep1 = (test_ep_t*)(ep1_raw + sizeof(uintptr_t) + sizeof(void*));
  ep1->magic = 234567;
  ep1->value = 7;
  ep1->destructor = NULL;

  char* ep2_raw =
      (char*)sk_palloc(sizeof(uintptr_t) + sizeof(void*) + sizeof(test_ep_t));
  *(uintptr_t*)ep2_raw = 1;
  *(void**)(ep2_raw + sizeof(uintptr_t)) = fake_ep_vtable;
  test_ep_t* ep2 = (test_ep_t*)(ep2_raw + sizeof(uintptr_t) + sizeof(void*));
  ep2->magic = 234567;
  ep2->value = 7;
  ep2->destructor = NULL;

  sk_mutex_ty = NULL;
  sk_cond_ty = NULL;
  SKIP_palloc_register_pinned_types(mut1, cond1);
  epointer_ty = &fake_ep_type;

  // Duplicate immutable noscan class instances (with DAG sharing on both).
  noscan_leaf_t* leaf_a1 =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 11, 22);
  noscan_leaf_t* leaf_a2 =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 11, 22);
  noscan_leaf_t* leaf_a_diff =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 11, 99);
  noscan_leaf_t* leaf_b_same_bytes =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_B, 11, 22);

  // Duplicate immutable noscan arrays: non-empty, empty, distinct, and > 4096B.
  uint8_t* arr1 = alloc_persistent_u8_array(64, 0x5a);
  uint8_t* arr2 = alloc_persistent_u8_array(64, 0x5a);
  uint8_t* arr_diff_len = alloc_persistent_u8_array(32, 0x5a);
  uint8_t* empty1 = alloc_persistent_u8_array(0, 0);
  uint8_t* empty2 = alloc_persistent_u8_array(0, 0);
  uint8_t* big1 = alloc_persistent_u8_array(5000, 0x33);
  uint8_t* big2 = alloc_persistent_u8_array(5000, 0x33);

  // Root pointer array holding all test objects.
  void** root = alloc_persistent_ptr_array(19);
  root[0] = leaf_a1;
  root[1] = leaf_a1;
  sk_incr_ref_count(leaf_a1);
  root[2] = leaf_a2;
  root[3] = leaf_a2;
  sk_incr_ref_count(leaf_a2);
  root[4] = leaf_a_diff;
  root[5] = leaf_b_same_bytes;
  root[6] = arr1;
  root[7] = arr2;
  root[8] = arr_diff_len;
  root[9] = empty1;
  root[10] = empty2;
  root[11] = big1;
  root[12] = big2;
  root[13] = mut1;
  root[14] = mut2;
  root[15] = cond1;
  root[16] = cond2;
  root[17] = ep1;
  root[18] = ep2;

  ginfo->contexts = (char*)root;
  SkipInt live_before = SKIP_get_persistent_live_bytes();

  // Force compaction and verify deduplication occurred.
  assert(SKIP_palloc_compact_if_needed(1.0) == 1);
  SkipInt live_after = SKIP_get_persistent_live_bytes();
  assert(live_after < live_before);

  void** new_root = (void**)ginfo->contexts;
  assert(new_root != root);

  // All 4 references to identical leaf_a1 / leaf_a2 must share one object with
  // exact refcount == 4.
  noscan_leaf_t* dedup_leaf = (noscan_leaf_t*)new_root[0];
  assert(dedup_leaf != leaf_a1 && dedup_leaf != leaf_a2);
  assert(new_root[1] == dedup_leaf);
  assert(new_root[2] == dedup_leaf);
  assert(new_root[3] == dedup_leaf);
  assert(dedup_leaf->x == 11 && dedup_leaf->y == 22);
  assert(sk_get_ref_count(dedup_leaf) == 4);

  // Different bytes or different type identity must NOT be deduplicated.
  assert(new_root[4] != dedup_leaf);
  assert(((noscan_leaf_t*)new_root[4])->y == 99);
  assert(sk_get_ref_count(new_root[4]) == 1);
  assert(new_root[5] != dedup_leaf);
  assert(get_gc_type((char*)new_root[5]) == &noscan_leaf_type_B);
  assert(sk_get_ref_count(new_root[5]) == 1);

  // Identical small arrays (non-empty and empty) must be deduplicated.
  assert(new_root[6] == new_root[7]);
  assert(skip_array_len((char*)new_root[6]) == 64);
  assert(((uint8_t*)new_root[6])[0] == 0x5a &&
         ((uint8_t*)new_root[6])[63] == 0x5a);
  assert(sk_get_ref_count(new_root[6]) == 2);
  assert(new_root[8] != new_root[6]);
  assert(skip_array_len((char*)new_root[8]) == 32);
  assert(sk_get_ref_count(new_root[8]) == 1);
  assert(new_root[9] == new_root[10]);
  assert(skip_array_len((char*)new_root[9]) == 0);
  assert(sk_get_ref_count(new_root[9]) == 2);

  // Oversized noscan arrays (> SK_COMPACT_DEDUP_MAX_BYTES) are NOT deduped.
  assert(new_root[11] != new_root[12]);
  assert(sk_get_ref_count(new_root[11]) == 1);
  assert(sk_get_ref_count(new_root[12]) == 1);

  // Pinned types (Mutex, Condition, ExternalPointer) stay at original distinct
  // addresses with refcount == 1.
  assert(new_root[13] == mut1 && new_root[14] == mut2);
  assert(sk_get_ref_count(mut1) == 1 && sk_get_ref_count(mut2) == 1);
  assert(new_root[15] == cond1 && new_root[16] == cond2);
  assert(sk_get_ref_count(cond1) == 1 && sk_get_ref_count(cond2) == 1);
  assert(new_root[17] == ep1 && new_root[18] == ep2);
  assert(sk_get_ref_count(ep1) == 1 && sk_get_ref_count(ep2) == 1);

  // Freeing the compacted graph must release every object cleanly with zero
  // leaks and zero double-frees.
  sk_free_root(ginfo->contexts);
  ginfo->contexts = NULL;
  assert(SKIP_get_persistent_live_bytes() == 0);

  epointer_ty = saved_ep_ty;
  sk_mutex_ty = saved_mutex_ty;
  sk_cond_ty = saved_cond_ty;
}

static void test_noscan_dedup_edge_cases(void) {
  sk_create_mapping(NULL, 64 * 1024 * 1024);

  // 1. SKIP_freeze_lock / SKIP_freeze_cond must auto-register pinned types so
  // direct SKIP_palloc_compact_if_needed calls cannot clone or dedup them even
  // if SKIP_palloc_register_pinned_types was never called.
  static SKIP_gc_type_t auto_mutex_type = {.m_refsHintMask = 0,
                                           .m_kind = kSkipGcKindClass,
                                           .m_hasName = 0,
                                           .m_userByteSize = 40,
                                           .m_typeIdentity = 611};
  static SKIP_gc_type_t auto_cond_type = {.m_refsHintMask = 0,
                                          .m_kind = kSkipGcKindClass,
                                          .m_hasName = 0,
                                          .m_userByteSize = 48,
                                          .m_typeIdentity = 612};
  static void* auto_mutex_vtable[2] = {NULL, &auto_mutex_type};
  static void* auto_cond_vtable[2] = {NULL, &auto_cond_type};

  SKIP_gc_type_t* saved_mutex_ty = sk_mutex_ty;
  SKIP_gc_type_t* saved_cond_ty = sk_cond_ty;
  sk_mutex_ty = NULL;
  sk_cond_ty = NULL;

  char* m1_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 40);
  *(uintptr_t*)m1_raw = 1;
  *(void**)(m1_raw + sizeof(uintptr_t)) = auto_mutex_vtable;
  void* m1 = m1_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(m1, 0, 40);
  assert(SKIP_freeze_lock(m1) == m1);

  char* m2_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 40);
  *(uintptr_t*)m2_raw = 1;
  *(void**)(m2_raw + sizeof(uintptr_t)) = auto_mutex_vtable;
  void* m2 = m2_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(m2, 0, 40);

  char* c1_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 48);
  *(uintptr_t*)c1_raw = 1;
  *(void**)(c1_raw + sizeof(uintptr_t)) = auto_cond_vtable;
  void* c1 = c1_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(c1, 0, 48);
  assert(SKIP_freeze_cond(c1) == c1);

  char* c2_raw =
      (char*)sk_palloc_noscan(sizeof(uintptr_t) + sizeof(void*) + 48);
  *(uintptr_t*)c2_raw = 1;
  *(void**)(c2_raw + sizeof(uintptr_t)) = auto_cond_vtable;
  void* c2 = c2_raw + sizeof(uintptr_t) + sizeof(void*);
  memset(c2, 0, 48);

  // 2. Exact SK_COMPACT_DEDUP_MAX_BYTES boundary: 4096 dedups, 4097 does not.
  uint8_t* exact1 = alloc_persistent_u8_array(SK_COMPACT_DEDUP_MAX_BYTES, 0xab);
  uint8_t* exact2 = alloc_persistent_u8_array(SK_COMPACT_DEDUP_MAX_BYTES, 0xab);
  uint8_t* over1 =
      alloc_persistent_u8_array(SK_COMPACT_DEDUP_MAX_BYTES + 1, 0xab);
  uint8_t* over2 =
      alloc_persistent_u8_array(SK_COMPACT_DEDUP_MAX_BYTES + 1, 0xab);

  // 3. Bitwise float distinction: +0.0 vs -0.0 must NOT be merged.
  int64_t pos_zero_bits = 0;
  int64_t neg_zero_bits = (int64_t)(UINT64_C(1) << 63);
  noscan_leaf_t* pz =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, pos_zero_bits, 0);
  noscan_leaf_t* nz =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, neg_zero_bits, 0);

  // 4. Dedup table resize (> 70% of initial 4096 capacity -> grows to 8192):
  // 3500 unique leaves, each appearing twice as distinct allocations.
  const size_t N_UNIQUE = 3500;
  const size_t FIXED_SLOTS = 10;
  void** root = alloc_persistent_ptr_array(FIXED_SLOTS + 2 * N_UNIQUE);
  root[0] = m1;
  root[1] = m2;
  root[2] = c1;
  root[3] = c2;
  root[4] = exact1;
  root[5] = exact2;
  root[6] = over1;
  root[7] = over2;
  root[8] = pz;
  root[9] = nz;
  for (size_t i = 0; i < N_UNIQUE; i++) {
    root[FIXED_SLOTS + 2 * i] =
        alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, (int64_t)i, 777);
    root[FIXED_SLOTS + 2 * i + 1] =
        alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, (int64_t)i, 777);
  }

  ginfo->contexts = (char*)root;
  assert(SKIP_palloc_compact_if_needed(1.0) == 1);

  void** new_root = (void**)ginfo->contexts;
  // Auto-registered Mutex/Condition pinned in place, never deduped.
  assert(new_root[0] == m1 && new_root[1] == m2);
  assert(new_root[2] == c1 && new_root[3] == c2);
  assert(sk_get_ref_count(m1) == 1 && sk_get_ref_count(m2) == 1);
  assert(sk_get_ref_count(c1) == 1 && sk_get_ref_count(c2) == 1);

  // 4096B deduped (refcount 2), 4097B distinct (refcount 1 each).
  assert(new_root[4] == new_root[5]);
  assert(sk_get_ref_count(new_root[4]) == 2);
  assert(new_root[6] != new_root[7]);
  assert(sk_get_ref_count(new_root[6]) == 1);
  assert(sk_get_ref_count(new_root[7]) == 1);

  // +0.0 and -0.0 bit patterns remain distinct.
  assert(new_root[8] != new_root[9]);
  assert(((noscan_leaf_t*)new_root[8])->x == pos_zero_bits);
  assert(((noscan_leaf_t*)new_root[9])->x == neg_zero_bits);

  // Every duplicate pair across the resized dedup table merged with refcount 2.
  for (size_t i = 0; i < N_UNIQUE; i++) {
    noscan_leaf_t* a = (noscan_leaf_t*)new_root[FIXED_SLOTS + 2 * i];
    noscan_leaf_t* b = (noscan_leaf_t*)new_root[FIXED_SLOTS + 2 * i + 1];
    assert(a == b);
    assert(a->x == (int64_t)i && a->y == 777);
    assert(sk_get_ref_count(a) == 2);
  }

  sk_free_root(ginfo->contexts);
  ginfo->contexts = NULL;
  assert(SKIP_get_persistent_live_bytes() == 0);

  sk_mutex_ty = saved_mutex_ty;
  sk_cond_ty = saved_cond_ty;
}

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

// Interned strings live in `binfo->str_partial`, isolated from ephemeral
// `noscan` blobs in `binfo->pool`:
//  1) Fragmented pinned interned strings never inflate
//     `sk_pool_reclaimable_segs(&binfo->pool)` or trigger compaction.
//  2) Ephemeral `noscan` blobs of the exact same size class allocate into
//     disjoint 64 KiB segments and drain to `FALLOC_FL_PUNCH_HOLE` when freed
//     even while pinned interned strings stay live.
//  3) Closing and reopening `state.db` preserves live strings and frees them
//     cleanly back into the shared `binfo->pool.free_segs`.
static void test_str_pool_isolation_from_noscan_blobs(void) {
  char dir[] = "/tmp/skip-str-pool-iso-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
#ifdef __APPLE__
  char lpath[256];
#endif
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);
#ifdef __APPLE__
  snprintf(lpath, sizeof(lpath), "%s/state.db.lock", dir);
#endif

  sk_create_mapping(path, 64 * 1024 * 1024);
#ifdef __APPLE__
  sk_global_lock_open(path);
#endif
  sk_global_lock();

  // Allocate 16,000 unique interned strings (~48-64 bytes each -> ~16+ 64 KiB
  // segments in binfo->str_partial), then free 99% so ~16 string segments each
  // retain 1-2 pinned strings.
  const size_t N_STRS = 16000;
  const size_t STRIDE = 100;
  const size_t N_LIVE = N_STRS / STRIDE;
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  char** all_strs = (char**)malloc(N_STRS * sizeof(char*));
  assert(all_strs != NULL);
  for (size_t i = 0; i < N_STRS; i++) {
    char buf[48];
    int n =
        snprintf(buf, sizeof(buf), "pinned-string-key-%08zu-pad-01234567", i);
    char* tmp = sk_string_create(buf, (uint32_t)n);
    all_strs[i] = sk_intern_string_palloc(tmp);
  }
  SKIP_destroy_Obstack(saved);

  void** root = alloc_persistent_ptr_array(N_LIVE);
  size_t live_idx = 0;
  for (size_t i = 0; i < N_STRS; i++) {
    if (i % STRIDE == 0) {
      sk_seg_t* sseg = (sk_seg_t*)((uintptr_t)all_strs[i] & ~SK_SEG_MASK);
      assert((sseg->flags & SK_SEG_FLAG_STR_POOL) != 0);
      root[live_idx++] = all_strs[i];
    } else {
      sk_free_root(all_strs[i]);
    }
  }
  free(all_strs);
  ginfo->contexts = (char*)root;

  // Fragmented interned strings live in `str_partial`, so `binfo->pool` reports
  // ZERO reclaimable segments and compaction does NOT trigger even once.
  assert(sk_pool_reclaimable_segs(&binfo->pool) == 0);
  sk_global_unlock();
  assert(SKIP_palloc_compact_if_needed_sync(0.75, 0) == 0);

  // Allocate 8,000 ephemeral `noscan` arrays of matching size class (~64 B),
  // verify every one sits in a non-string segment, then free them all: their
  // 64 KiB segments must immediately empty and punch holes despite all pinned
  // strings remaining live.
  sk_global_lock();
  const size_t N_BLOBS = 8000;
  uint8_t** blobs = (uint8_t**)malloc(N_BLOBS * sizeof(uint8_t*));
  assert(blobs != NULL);
  for (size_t i = 0; i < N_BLOBS; i++) {
    blobs[i] = alloc_persistent_u8_array(40, (uint8_t)(i & 0xff));
    sk_seg_t* bseg = (sk_seg_t*)((uintptr_t)blobs[i] & ~SK_SEG_MASK);
    assert((bseg->flags & SK_SEG_FLAG_STR_POOL) == 0);
  }
  uint64_t punched_before = binfo->pool.punched_bytes;
  for (size_t i = 0; i < N_BLOBS; i++) {
    sk_free_root((char*)blobs[i]);
  }
  free(blobs);
  assert(binfo->pool.free_seg_count >= 5);
  assert(binfo->pool.punched_bytes >=
         punched_before + 5 * (uint64_t)(SK_SEG_SIZE - sk_os_page_size()));
  sk_global_unlock();

  // Reopen state.db and verify pinned strings survive and free cleanly back to
  // shared `binfo->pool.free_segs` with zero leaks.
  close(sk_data_fd);
  sk_data_fd = -1;
  close(sk_blobs_fd);
  sk_blobs_fd = -1;
  sk_load_mapping(path);
#ifdef __APPLE__
  sk_global_lock_open(path);
#endif
  assert(binfo->str_tab_len == N_LIVE);
  sk_global_lock();
  sk_free_root(ginfo->contexts);
  ginfo->contexts = NULL;
  assert(binfo->str_tab_len == 0);
  assert(SKIP_get_persistent_live_bytes() == 0);
  sk_global_unlock();

  unlink(path);
  unlink(bpath);
#ifdef __APPLE__
  unlink(lpath);
#endif
  rmdir(dir);
}

// Reopening a file-backed state.db across fresh CLI processes must preserve
// `pool.compact_unreclaimable_segs` so pinned-object fragmentation in
// `ginfo->pool` (e.g. `Mutex` objects) does not re-trigger fruitless full-heap
// compactions on every invocation.
static void test_reopen_unreclaimable_pinned_objects_baseline(void) {
  char dir[] = "/tmp/skip-reopen-baseline-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
#ifdef __APPLE__
  char lpath[256];
#endif
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);
#ifdef __APPLE__
  snprintf(lpath, sizeof(lpath), "%s/state.db.lock", dir);
#endif

  static SKIP_gc_type_t pinned_mut_type = {.m_refsHintMask = 1,
                                           .m_kind = kSkipGcKindClass,
                                           .m_hasName = 0,
                                           .m_userByteSize = 40,
                                           .m_typeIdentity = 621};
  static void* pinned_mut_vtable[2] = {NULL, &pinned_mut_type};
  SKIP_gc_type_t* saved_mutex_ty = sk_mutex_ty;

  sk_create_mapping(path, 64 * 1024 * 1024);
#ifdef __APPLE__
  sk_global_lock_open(path);
#endif
  sk_global_lock();

  // Allocate 16,000 pinned Mutex-typed objects in ginfo->pool (~56 B each ->
  // ~16+ 64 KiB segments), then free 99% so ~16 partial segments each retain
  // 1-2 pinned objects (> 95% unreclaimable fragmentation in ginfo->pool).
  const size_t N_OBJS = 16000;
  const size_t STRIDE = 100;
  const size_t N_LIVE = N_OBJS / STRIDE;
  void** all_objs = (void**)malloc(N_OBJS * sizeof(void*));
  assert(all_objs != NULL);
  for (size_t i = 0; i < N_OBJS; i++) {
    char* raw = (char*)sk_palloc(sizeof(uintptr_t) + sizeof(void*) + 40);
    *(uintptr_t*)raw = 1;
    *(void**)(raw + sizeof(uintptr_t)) = pinned_mut_vtable;
    void* obj = raw + sizeof(uintptr_t) + sizeof(void*);
    memset(obj, 0, 40);
    all_objs[i] = obj;
  }
  sk_mutex_ty = &pinned_mut_type;

  void** root = alloc_persistent_ptr_array(N_LIVE + 1);
  size_t live_idx = 0;
  for (size_t i = 0; i < N_OBJS; i++) {
    if (i % STRIDE == 0) {
      root[live_idx++] = all_objs[i];
    } else {
      sk_free_root((char*)all_objs[i]);
    }
  }
  root[N_LIVE] = NULL;
  free(all_objs);
  ginfo->contexts = (char*)root;
  sk_global_unlock();

  // First compaction with sync=0 (matching SKStore.runPipeline) triggers once
  // and persists the unreclaimable pinned-object baseline in ginfo->pool.
  assert(SKIP_palloc_compact_if_needed_sync(0.75, 0) == 1);
  uint64_t persisted_g_baseline = ginfo->pool.compact_unreclaimable_segs;
  assert(persisted_g_baseline >= 10);

  // Immediately calling again in the same process is a no-op.
  assert(SKIP_palloc_compact_if_needed_sync(0.75, 0) == 0);

  // Simulate a fresh CLI process reopening state.db + state.db.blobs.
  close(sk_data_fd);
  sk_data_fd = -1;
  close(sk_blobs_fd);
  sk_blobs_fd = -1;
  sk_load_mapping(path);
#ifdef __APPLE__
  sk_global_lock_open(path);
#endif

  // Persisted baseline must survive reopen and suppress fruitless compaction.
  assert(ginfo->pool.compact_unreclaimable_segs == persisted_g_baseline);
  uint64_t t0 = now_ns();
  assert(SKIP_palloc_compact_if_needed_sync(0.75, 0) == 0);
  uint64_t elapsed_ms = (now_ns() - t0) / UINT64_C(1000000);
  assert(elapsed_ms < 50);

  // Freeing every pinned object lets g_reclaim drop to 0, ratcheting the
  // persisted baseline down to 0 so future real fragmentation compacts again.
  sk_global_lock();
  void** cur_root = (void**)ginfo->contexts;
  for (size_t i = 0; i < N_LIVE; i++) {
    sk_free_root((char*)cur_root[i]);
    cur_root[i] = NULL;
  }
  // Create fresh reclaimable fragmentation in ginfo->pool.
  const int N_PAIRS = 20000;
  pair_obj_t** pairs = (pair_obj_t**)malloc((size_t)N_PAIRS * sizeof(*pairs));
  assert(pairs != NULL);
  for (int i = 0; i < N_PAIRS; i++) {
    pairs[i] = alloc_persistent_pair(NULL, NULL, i);
  }
  pair_obj_t* head = NULL;
  for (int i = 0; i < N_PAIRS; i++) {
    if (i % 200 == 0) {
      pairs[i]->a = head;
      head = pairs[i];
    } else {
      sk_free_root((char*)pairs[i]);
    }
  }
  free(pairs);
  cur_root[N_LIVE] = head;
  sk_global_unlock();

  // Baseline ratchets down and new ginfo fragmentation triggers compaction.
  assert(SKIP_palloc_compact_if_needed_sync(0.5, 0) == 1);
  assert(ginfo->pool.compact_unreclaimable_segs == 0);
  assert(ginfo->pool.free_seg_count >= 5);
  assert(SKIP_palloc_compact_if_needed_sync(0.5, 0) == 0);

  sk_mutex_ty = saved_mutex_ty;

  unlink(path);
  unlink(bpath);
#ifdef __APPLE__
  unlink(lpath);
#endif
  rmdir(dir);
}

// Fill-ratio partial buckets prefer fuller segments so sparse segments stop
// receiving new allocations and naturally drain to FALLOC_FL_PUNCH_HOLE under
// churn with zero compaction.
static void test_partial_fill_buckets_drain_sparse_segments(void) {
  char dir[] = "/tmp/skip-partial-drain-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
#ifdef __APPLE__
  char lpath[256];
#endif
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);
#ifdef __APPLE__
  snprintf(lpath, sizeof(lpath), "%s/state.db.lock", dir);
#endif

  sk_create_mapping(path, 64 * 1024 * 1024);
#ifdef __APPLE__
  sk_global_lock_open(path);
#endif
  sk_global_lock();

  const size_t CHUNK_SZ = 64;
  const size_t PER_SEG = (SK_SEG_SIZE - SK_SEG_HDR_SIZE) / CHUNK_SZ;
  const size_t N_SEGS = 20;
  const size_t TOTAL = N_SEGS * PER_SEG;
  void** chunks = (void**)malloc(TOTAL * sizeof(void*));
  assert(chunks != NULL);
  for (size_t i = 0; i < TOTAL; i++) {
    chunks[i] = sk_palloc(CHUNK_SZ);
  }

  sk_seg_t* seg19 = (sk_seg_t*)((uintptr_t)chunks[19 * PER_SEG] & ~SK_SEG_MASK);

  // Free 5% of segment 19 FIRST (95% full -> bucket 3), THEN free 90% of
  // segments 0..18 (10% full -> bucket 0). Under the old LIFO partial list,
  // sparse segment 18 would sit at the head and absorb new allocations!
  size_t free19 = PER_SEG / 20;  // ~51 slots
  for (size_t k = 0; k < free19; k++) {
    sk_pfree_size(chunks[19 * PER_SEG + k], CHUNK_SZ);
    chunks[19 * PER_SEG + k] = NULL;
  }
  size_t sparse_keep = PER_SEG / 10;  // ~102 surviving slots per sparse seg
  for (size_t s = 0; s < N_SEGS - 1; s++) {
    for (size_t k = sparse_keep; k < PER_SEG; k++) {
      sk_pfree_size(chunks[s * PER_SEG + k], CHUNK_SZ);
      chunks[s * PER_SEG + k] = NULL;
    }
  }
  assert(seg19->in_partial == SK_PARTIAL_BUCKETS);  // bucket 3 (>= 75% full)
  sk_seg_t* seg18 = (sk_seg_t*)((uintptr_t)chunks[18 * PER_SEG] & ~SK_SEG_MASK);
  assert(seg18->in_partial == 1);  // bucket 0 (< 25% full)

  // Allocate 40 fresh chunks: every single one must land in fuller segment 19
  // (bucket 3), leaving sparse segments 0..18 untouched.
  void* fresh[40];
  for (size_t i = 0; i < 40; i++) {
    fresh[i] = sk_palloc(CHUNK_SZ);
    sk_seg_t* s = (sk_seg_t*)((uintptr_t)fresh[i] & ~SK_SEG_MASK);
    assert(s == seg19);
  }

  // Churn segment 19 (staying in bucket 3) while draining the remaining 10%
  // of sparse segments 0..17: sparse segments must empty and punch holes with
  // zero compaction calls.
  uint64_t punched_before = ginfo->pool.punched_bytes;
  for (size_t s = 0; s < N_SEGS - 2; s++) {
    // Interleave a fresh alloc/free cycle on the hot segment.
    sk_pfree_size(fresh[s % 40], CHUNK_SZ);
    fresh[s % 40] = sk_palloc(CHUNK_SZ);
    assert((sk_seg_t*)((uintptr_t)fresh[s % 40] & ~SK_SEG_MASK) == seg19);
    // Drain the remaining old objects from sparse segment `s`.
    for (size_t k = 0; k < sparse_keep; k++) {
      sk_pfree_size(chunks[s * PER_SEG + k], CHUNK_SZ);
      chunks[s * PER_SEG + k] = NULL;
    }
  }
  assert(ginfo->pool.free_seg_count >= N_SEGS - 2);
  assert(ginfo->pool.punched_bytes >=
         punched_before +
             (N_SEGS - 2) * (uint64_t)(SK_SEG_SIZE - sk_os_page_size()));

  // Clean up remaining live chunks and verify zero leaks.
  for (size_t i = 0; i < 40; i++) {
    sk_pfree_size(fresh[i], CHUNK_SZ);
  }
  for (size_t i = 0; i < TOTAL; i++) {
    if (chunks[i] != NULL) {
      sk_pfree_size(chunks[i], CHUNK_SZ);
    }
  }
  free(chunks);
  assert(SKIP_get_persistent_live_bytes() == 0);
  sk_global_unlock();

  unlink(path);
  unlink(bpath);
#ifdef __APPLE__
  unlink(lpath);
#endif
  rmdir(dir);
}

// Throughput & dedup-ratio regression check for 40,000 immutable noscan leaves
// (20,000 unique, 20,000 duplicates) with sync=0.
static void test_compaction_dedup_throughput(void) {
  sk_create_mapping(NULL, 64 * 1024 * 1024);

  const size_t N_UNIQUE = 20000;
  void** root = alloc_persistent_ptr_array(2 * N_UNIQUE);
  for (size_t i = 0; i < N_UNIQUE; i++) {
    root[2 * i] =
        alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, (int64_t)i, 42);
    root[2 * i + 1] =
        alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, (int64_t)i, 42);
  }
  ginfo->contexts = (char*)root;
  SkipInt live_before = SKIP_get_persistent_live_bytes();

  uint64_t t0 = now_ns();
  assert(SKIP_palloc_compact_if_needed_sync(1.0, 0) == 1);
  uint64_t compact_ms = (now_ns() - t0) / UINT64_C(1000000);
  SkipInt live_after = SKIP_get_persistent_live_bytes();

  // Dedup must reclaim at least 30% of total live persistent bytes (half of the
  // 40,000 noscan leaves).
  assert(live_after * 10 < live_before * 7);
  // Generous upper bound to catch accidental quadratic probing or regressions.
  assert(compact_ms < 5000);

  void** new_root = (void**)ginfo->contexts;
  for (size_t i = 0; i < N_UNIQUE; i++) {
    assert(new_root[2 * i] == new_root[2 * i + 1]);
    assert(sk_get_ref_count(new_root[2 * i]) == 2);
  }

  sk_free_root(ginfo->contexts);
  ginfo->contexts = NULL;
  assert(SKIP_get_persistent_live_bytes() == 0);
}

static void test_anonymous_compaction(void) {
  // Anonymous (no-file) mapping lives at an OS-chosen address (not
  // BOTTOM_ADDR). Verify threshold compaction still triggers and is idempotent
  // afterward.
  sk_create_mapping(NULL, 64 * 1024 * 1024);
  const int N = 40000;
  pair_obj_t** arr = (pair_obj_t**)malloc((size_t)N * sizeof(pair_obj_t*));
  assert(arr != NULL);
  for (int i = 0; i < N; i++) {
    arr[i] = alloc_persistent_pair(NULL, NULL, i);
  }
  pair_obj_t* head = NULL;
  for (int i = 0; i < N; i++) {
    if (i % 200 == 0) {
      arr[i]->a = head;
      head = arr[i];
    } else {
      sk_free_root((char*)arr[i]);
    }
  }
  free(arr);
  ginfo->contexts = (char*)head;

  assert(SKIP_palloc_compact_if_needed(0.5) == 1);
  assert(ginfo->pool.free_seg_count >= 10);
  assert(SKIP_palloc_compact_if_needed(0.5) == 0);
}

static void assert_active_matches_buckets(const sk_partial_lists_t* partial,
                                          slot_t slot) {
  sk_seg_t* expected = NULL;
  for (int b = SK_PARTIAL_BUCKETS - 1; b >= 0; b--) {
    if (partial->buckets[slot][b] != NULL) {
      expected = partial->buckets[slot][b];
      break;
    }
  }
  assert(partial->active[slot] == expected);
}

static void test_partial_active_and_bucket_thresholds(void) {
  sk_create_mapping(NULL, 64 * 1024 * 1024);

  // Exercise both the smallest small-segment capacity (`cap == 3` at 16 KiB)
  // and a medium slot (`cap == 511` at 128 B) across every single alloc/free
  // transition to verify `active[slot]`, `in_partial`, `lo_thresh`, and
  // `hi_thresh` stay exact at every bucket boundary.
  const size_t sizes[2] = {16384, 128};
  for (size_t si = 0; si < 2; si++) {
    size_t sz = sizes[si];
    slot_t slot = sk_slot_of_size(sz);
    size_t chunk_sz = sk_size_of_slot(slot);
    size_t cap = (SK_SEG_SIZE - SK_SEG_HDR_SIZE) / chunk_sz;
    void** ptrs = (void**)malloc(2 * cap * sizeof(void*));
    assert(ptrs != NULL);

    assert(ginfo->pool.partial.active[slot] == NULL);
    for (size_t i = 0; i < 2 * cap; i++) {
      ptrs[i] = sk_palloc(sz);
      sk_seg_t* seg = (sk_seg_t*)((uintptr_t)ptrs[i] & ~SK_SEG_MASK);
      assert_active_matches_buckets(&ginfo->pool.partial, slot);
      if (seg->live_count < seg->cap) {
        unsigned b = sk_seg_bucket(seg->live_count, seg->cap);
        assert(seg->in_partial == b + 1);
        assert(seg->live_count >= seg->lo_thresh);
        assert(seg->live_count < seg->hi_thresh);
      } else {
        assert(seg->in_partial == 0);
        assert(seg->lo_thresh == seg->cap);
        assert(seg->hi_thresh == seg->cap);
      }
    }
    assert(ginfo->pool.partial.active[slot] == NULL);

    // Free segment 0 completely while leaving segment 1 half-full, then free
    // segment 1 completely; check `active[slot]` on every step.
    for (size_t i = 0; i < cap; i++) {
      sk_pfree_size(ptrs[i], sz);
      assert_active_matches_buckets(&ginfo->pool.partial, slot);
      if (i + 1 < cap) {
        sk_seg_t* seg = (sk_seg_t*)((uintptr_t)ptrs[i] & ~SK_SEG_MASK);
        unsigned b = sk_seg_bucket(seg->live_count, seg->cap);
        assert(seg->in_partial == b + 1);
        assert(seg->live_count >= seg->lo_thresh);
        assert(seg->live_count < seg->hi_thresh);
      }
    }
    assert(ginfo->pool.partial.active[slot] == NULL);
    for (size_t i = cap; i < 2 * cap; i++) {
      sk_pfree_size(ptrs[i], sz);
      assert_active_matches_buckets(&ginfo->pool.partial, slot);
    }
    assert(ginfo->pool.partial.active[slot] == NULL);
    free(ptrs);
  }
  assert(SKIP_get_persistent_live_bytes() == 0);
}

// Verify lazy forwarding table (`src_rc == 1` bypass vs `src_rc > 1` DAG
// sharing), single-probe dedup on mixed unique/shared leaves, and inline stack
// overflow (> 256 pending work items) keep refcounts exact with zero leaks.
static void test_compaction_mixed_unique_and_shared_dag(void) {
  sk_create_mapping(NULL, 64 * 1024 * 1024);

  // Build a wide root array of 400 slots (> 256 inline stack capacity) holding:
  // - 390 unique `src_rc == 1` pair nodes (each pointing to a unique leaf)
  // - a shared DAG pair (`src_rc == 3`) referenced from slots 390..392, whose
  //   children include a shared `noscan` leaf (`src_rc == 2`)
  // - duplicate `noscan` leaves with the same payload at `src_rc == 1` and
  //   `src_rc == 2` across slots 393..399
  const size_t N = 400;
  void** root = alloc_persistent_ptr_array(N);

  noscan_leaf_t* shared_leaf =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 777, 888);
  pair_obj_t* shared_pair = alloc_persistent_pair(shared_leaf, shared_leaf, 99);
  sk_incr_ref_count(shared_leaf);  // 2 refs from shared_pair

  for (size_t i = 0; i < 390; i++) {
    noscan_leaf_t* lf =
        alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, (int64_t)i, 1);
    root[i] = alloc_persistent_pair(lf, NULL, (int64_t)i);
  }
  root[390] = shared_pair;
  root[391] = shared_pair;
  root[392] = shared_pair;
  sk_incr_ref_count(shared_pair);
  sk_incr_ref_count(shared_pair);  // src_rc == 3

  // Identical payload to `shared_leaf` (777, 888):
  //   - slot 393: unique copy (src_rc == 1)
  //   - slots 394..396: shared copy (src_rc == 3)
  //   - slots 397..399: another unique copy each (src_rc == 1)
  root[393] = alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 777, 888);
  noscan_leaf_t* dup_shared =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 777, 888);
  root[394] = dup_shared;
  root[395] = dup_shared;
  root[396] = dup_shared;
  sk_incr_ref_count(dup_shared);
  sk_incr_ref_count(dup_shared);  // src_rc == 3
  root[397] = alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 777, 888);
  root[398] = alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 777, 888);
  root[399] = alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 777, 888);

  ginfo->contexts = (char*)root;
  assert(SKIP_palloc_compact_if_needed_sync(1.0, 0) == 1);

  void** nr = (void**)ginfo->contexts;
  assert(nr != root);

  // Unique pairs stay distinct with refcount == 1 and intact payloads.
  for (size_t i = 0; i < 390; i++) {
    pair_obj_t* p = (pair_obj_t*)nr[i];
    assert(p->val == (int64_t)i);
    assert(sk_get_ref_count(p) == 1);
    noscan_leaf_t* lf = (noscan_leaf_t*)p->a;
    assert(lf->x == (int64_t)i && lf->y == 1);
    assert(sk_get_ref_count(lf) == 1);
  }

  // Shared DAG pair stays shared across slots 390..392 with refcount == 3.
  pair_obj_t* np = (pair_obj_t*)nr[390];
  assert(nr[391] == np && nr[392] == np);
  assert(np->val == 99);
  assert(sk_get_ref_count(np) == 3);
  assert(np->a == np->b);

  // All 9 incoming edges to (777, 888) — 2 inside `np` + 7 in slots 393..399 —
  // must converge on the exact same deduplicated leaf with refcount == 9.
  noscan_leaf_t* canon = (noscan_leaf_t*)np->a;
  assert(canon->x == 777 && canon->y == 888);
  for (size_t i = 393; i < 400; i++) {
    assert(nr[i] == canon);
  }
  assert(sk_get_ref_count(canon) == 9);

  sk_free_root(ginfo->contexts);
  ginfo->contexts = NULL;
  assert(SKIP_get_persistent_live_bytes() == 0);
}

static void test_parallel_compaction_workers_and_sharing(void) {
  sk_create_mapping(NULL, 512 * 1024 * 1024);

  const size_t n_branches = 512;
  const size_t depth = 250;
  void** root = alloc_persistent_ptr_array(n_branches);
  // Shared nodes referenced across many concurrent branches (`src_rc > 1`).
  noscan_leaf_t* shared_leaf =
      alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, 4242, 9999);
  pair_obj_t* shared_pair =
      alloc_persistent_pair(shared_leaf, shared_leaf, 999);
  sk_incr_ref_count(shared_leaf);  // 2 refs inside shared_pair

  for (size_t b = 0; b < n_branches; b++) {
    noscan_leaf_t* leaf =
        alloc_persistent_noscan_leaf(noscan_leaf_vtable_A, (int64_t)b, 7);
    void* cur = leaf;
    for (size_t d = 0; d < depth; d++) {
      void* right = (d == depth / 2) ? (void*)shared_pair : NULL;
      if (d == depth / 2) {
        sk_incr_ref_count(shared_pair);
      }
      cur = alloc_persistent_pair(cur, right, (int64_t)d);
    }
    root[b] = cur;
  }
  // Drop initial creation ref on shared_pair (owned by all 512 branches).
  sk_free_root((char*)shared_pair);

  ginfo->contexts = (char*)root;
  SkipInt live0 = SKIP_get_persistent_live_bytes();
  assert(live0 > 0);

  const char* worker_cfgs[3] = {"1", "4", "8"};
  for (int c = 0; c < 3; c++) {
    setenv("SK_COMPACT_WORKERS", worker_cfgs[c], 1);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(SKIP_palloc_compact_if_needed_sync(1.0, 0) == 1);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("  parallel compaction (workers=%s): %.2f ms (live=%lld B)\n",
           worker_cfgs[c], ms, (long long)SKIP_get_persistent_live_bytes());

    void** nr = (void**)ginfo->contexts;
    // Verify shared_pair identity and exact refcount across all 512 branches.
    void* found_shared = NULL;
    for (size_t b = 0; b < n_branches; b++) {
      pair_obj_t* p = (pair_obj_t*)nr[b];
      for (size_t d = depth; d > 0; d--) {
        if (d - 1 == depth / 2) {
          if (found_shared == NULL) {
            found_shared = p->b;
          } else {
            assert(p->b == found_shared);
          }
        }
        p = (pair_obj_t*)p->a;
      }
      noscan_leaf_t* lf = (noscan_leaf_t*)p;
      assert(lf->x == (int64_t)b && lf->y == 7);
    }
    assert(found_shared != NULL);
    assert(sk_get_ref_count(found_shared) == (uintptr_t)n_branches);
    pair_obj_t* sp = (pair_obj_t*)found_shared;
    assert(sp->a == sp->b);
    noscan_leaf_t* sl = (noscan_leaf_t*)sp->a;
    assert(sl->x == 4242 && sl->y == 9999);
    assert(sk_get_ref_count(sl) == 2);
  }
  unsetenv("SK_COMPACT_WORKERS");

  sk_free_root(ginfo->contexts);
  ginfo->contexts = NULL;
  assert(SKIP_get_persistent_live_bytes() == 0);
}

int main(void) {
  test_estimate_and_blake3();
  test_persistent_compaction();
  test_anonymous_compaction();
  test_wide_refmask_and_ptr_array_compaction();
  test_noscan_dedup_compaction();
  test_noscan_dedup_edge_cases();
  test_str_pool_isolation_from_noscan_blobs();
  test_reopen_unreclaimable_pinned_objects_baseline();
  test_partial_fill_buckets_drain_sparse_segments();
  test_partial_active_and_bucket_thresholds();
  test_compaction_mixed_unique_and_shared_dag();
  test_compaction_dedup_throughput();
  test_parallel_compaction_workers_and_sharing();
  printf("persistent compact and canonical blake3: OK\n");
  return 0;
}
