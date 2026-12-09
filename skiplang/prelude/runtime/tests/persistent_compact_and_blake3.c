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
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);

  sk_create_mapping(path, 64 * 1024 * 1024);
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
  assert(punched_after >= 10 * (SkipInt)(SK_SEG_SIZE - SK_OS_PAGE_SIZE));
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
  rmdir(dir);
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
  printf("persistent compact and canonical blake3: OK\n");
  return 0;
}
