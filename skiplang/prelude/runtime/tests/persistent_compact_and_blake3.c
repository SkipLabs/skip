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

int main(void) {
  test_estimate_and_blake3();
  test_persistent_compaction();
  test_anonymous_compaction();
  test_wide_refmask_and_ptr_array_compaction();
  printf("persistent compact and canonical blake3: OK\n");
  return 0;
}
