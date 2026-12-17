// Stress test for the thread-local non-moving mark-region GC (gc_heap.c):
// - Separate 64 KiB SCAN and NOSCAN blocks
// - Exact shadow-stack rooting + exception-unwind frame restore
// - Cyclic `mutable` of `mutable` graphs surviving when rooted, reclaimed when
//   unrooted
// - Large objects (> 16 KiB) reclaimed on sweep
// - Stress poisoning (0xDE) verifying zero live-object corruption across many
//   collections
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "../copy.c"
#include "../gc_heap.c"
#include "../obstack.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}
void sk_free_size(void* p, size_t size) {
  (void)size;
  free(p);
}
void sk_intern_set_gc_owns_hook(int (*hook)(const void*)) {
  (void)hook;
}
void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void* SKIP_getExn(void) {
  return NULL;
}
void SKIP_invalid_utf8(void) {
  abort();
}

typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} test_gctype_t;

// Node: { void* a; void* b; int64_t val; } -> refMask bit 0 and bit 1
static test_gctype_t node_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 24},
    .mask = {0x3},
};
static void* node_vtable[2] = {NULL, &node_ty};

// Blob: { int64_t a; int64_t b; } -> pointerless (noscan)
static test_gctype_t blob_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 16},
    .mask = {0x0},
};
static void* blob_vtable[2] = {NULL, &blob_ty};

typedef struct {
  void* a;
  void* b;
  int64_t val;
} test_node_t;

typedef struct {
  int64_t a;
  int64_t b;
} test_blob_t;

static test_node_t* alloc_node(void* a, void* b, int64_t val) {
  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(test_node_t));
  *(void**)mem = node_vtable;
  test_node_t* n = (test_node_t*)(mem + sizeof(void*));
  n->a = a;
  n->b = b;
  n->val = val;
  return n;
}

static test_blob_t* alloc_blob(int64_t a, int64_t b) {
  char* mem = SKIP_gc_alloc_noscan(sizeof(void*) + sizeof(test_blob_t));
  *(void**)mem = blob_vtable;
  test_blob_t* bl = (test_blob_t*)(mem + sizeof(void*));
  bl->a = a;
  bl->b = b;
  return bl;
}

static char* alloc_str(const char* text) {
  uint32_t len = (uint32_t)strlen(text);
  char* mem = SKIP_gc_alloc_noscan(sk_string_header_size + len + 1);
  sk_string_t* hdr = (sk_string_t*)mem;
  hdr->size = len;
  char* s = mem + sk_string_header_size;
  memcpy(s, text, len + 1);
  sk_string_set_hash(s);
  return s;
}

typedef struct {
  const void* parent_gc;
  test_node_t* parent_node;
  void* detached;
  test_node_t* root;
} gc_worker_stress_arg_t;

static void* gc_worker_stress_entry(void* raw) {
  gc_worker_stress_arg_t* arg = (gc_worker_stress_arg_t*)raw;
  sk_gc_set_parent_heap(arg->parent_gc);
  assert(sk_obstack_gc_enabled() == 0);
  SKIP_gc_worker_enable();
  assert(sk_obstack_gc_enabled() == 1);
  assert(g_gc_heap.gc_threads == 1);
  // Verify sk_gc_owns_ptr classifies parent object as 2 (read-only parent).
  assert(sk_gc_owns_ptr(arg->parent_node) == 2);

  // Allocate scratch to trigger worker minor/major GC.
  for (int i = 0; i < 4000; i++) {
    (void)alloc_node(NULL, alloc_str("worker_scratch"), i);
  }

  // Build shared cyclic DAG + large string (> 8 KiB) + borrowed parent ptr +
  // a chain of 2500 nodes so a tight parent nursery exercises mid-transfer
  // minor GC write barriers under SK_GC_VERIFY_WB=1.
  char* lmem = SKIP_gc_alloc_noscan(sk_string_header_size + 10001);
  sk_string_t* lstr = (sk_string_t*)lmem;
  lstr->size = 10000;
  char* large_s = lmem + sk_string_header_size;
  memset(large_s, 'W', 10000);
  large_s[10000] = '\0';
  sk_string_set_hash(large_s);

  test_node_t* chain = NULL;
  for (int i = 0; i < 2500; i++) {
    chain = alloc_node(chain, NULL, i);
  }
  test_node_t* shared = alloc_node(arg->parent_node, large_s, 4242);
  test_node_t* left = alloc_node(shared, NULL, 101);
  test_node_t* right = alloc_node(shared, left, 202);
  left->b = right;  // cycle
  SKIP_gc_write_barrier(left, right);
  chain->b = left;
  SKIP_gc_write_barrier(chain, left);

  arg->root = chain;
  arg->detached = SKIP_gc_worker_detach();
  assert(sk_obstack_gc_enabled() == 0);
  sk_gc_set_parent_heap(NULL);
  return NULL;
}

static pthread_t g_test_main_tid;
static volatile sig_atomic_t g_sigusr1_main_hits = 0;
static volatile sig_atomic_t g_sigusr1_wrong_thread = 0;

static void test_sigusr1_handler(int sig) {
  (void)sig;
  if (pthread_equal(pthread_self(), g_test_main_tid)) {
    g_sigusr1_main_hits++;
  } else {
    g_sigusr1_wrong_thread++;
  }
}

static char* alloc_sized_str(size_t len, char fill, int64_t tag) {
  char* mem = SKIP_gc_alloc_noscan(sk_string_header_size + len + 1);
  sk_string_t* hdr = (sk_string_t*)mem;
  hdr->size = (uint32_t)len;
  char* s = mem + sk_string_header_size;
  memset(s, fill, len);
  int n = snprintf(s, len + 1, "tag_%" PRId64 "_", tag);
  if (n > 0 && (size_t)n < len) {
    s[n] = fill;
  }
  s[len] = '\0';
  sk_string_set_hash(s);
  return s;
}

static test_node_t* build_par_tree(int depth, int64_t base_id) {
  if (depth == 0) {
    char* leaf_s = alloc_sized_str(4096, (char)('A' + (base_id % 26)), base_id);
    return alloc_node(NULL, leaf_s, base_id);
  }
  test_node_t* l = build_par_tree(depth - 1, base_id * 2);
  test_node_t* r = build_par_tree(depth - 1, base_id * 2 + 1);
  return alloc_node(l, r, base_id);
}

static int verify_par_tree(test_node_t* n, int depth, int64_t base_id) {
  if (n == NULL || n->val != base_id) return 0;
  if (depth == 0) {
    char* s = (char*)n->b;
    if (s == NULL || get_sk_string(s)->size != 4096) return 0;
    char prefix[32];
    int plen = snprintf(prefix, sizeof(prefix), "tag_%" PRId64 "_", base_id);
    return memcmp(s, prefix, (size_t)plen) == 0 &&
           s[4095] == (char)('A' + (base_id % 26));
  }
  return verify_par_tree((test_node_t*)n->a, depth - 1, base_id * 2) &&
         verify_par_tree((test_node_t*)n->b, depth - 1, base_id * 2 + 1);
}

typedef struct {
  const void* parent_gc;
  void* detached;
  test_node_t* root;
  void* orig_str;
  void* orig_clone;
  int enabled_during;
  int enabled_after;
  int str_owned_by_worker;
  int clone_owned_by_worker;
  int obstack_untouched;
} gc_worker_obstack_arg_t;

static void* gc_worker_obstack_entry(void* raw) {
  gc_worker_obstack_arg_t* arg = (gc_worker_obstack_arg_t*)raw;
  sk_gc_set_parent_heap(arg->parent_gc);
  SKIP_gc_worker_enable();

  arg->enabled_during = sk_obstack_gc_enabled();

  // Exercise C runtime paths that allocate via SKIP_Obstack_alloc:
  // sk_string_create -> sk_string_alloc -> SKIP_Obstack_alloc, and
  // SKIP_Obstack_shallowClone -> SKIP_Obstack_alloc.
  const char* msg = "worker_obstack_hook_string";
  char* s = sk_string_create(msg, (uint32_t)strlen(msg));
  test_node_t* orig = alloc_node(s, NULL, 777);
  test_node_t* clone =
      (test_node_t*)SKIP_Obstack_shallowClone(sizeof(test_node_t), (char*)orig);
  // Also exercise obstack region hooks on the worker thread.
  sk_saved_obstack_t* rtok = SKIP_new_Obstack();
  (void)sk_string_create("ephemeral_region_str", 20);
  SKIP_destroy_Obstack(rtok);

  arg->str_owned_by_worker = (sk_gc_owns_ptr(s) == 1);
  arg->clone_owned_by_worker = (sk_gc_owns_ptr(clone) == 1);
  arg->orig_str = s;
  arg->orig_clone = clone;
  arg->root = alloc_node(clone, s, 888);

  arg->detached = SKIP_gc_worker_detach();
  arg->enabled_after = sk_obstack_gc_enabled();
  arg->obstack_untouched = (page == NULL);
  sk_gc_set_parent_heap(NULL);
  return NULL;
}

int main(void) {
  setenv("SK_GC_STRESS", "1", 1);
  setenv("SK_GC_VERIFY_WB", "1", 1);
  SKIP_gc_enable();
  SKIP_gc_set_threshold(64 * 1024);

  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[4];
    } f;
  } frame;
  memset(&frame, 0, sizeof(frame));
  SKIP_gc_push_frame(&frame.hdr, 4);

  // 1. Mutable-of-mutable cycle + noscan string & blob survive GC.
  test_node_t* outer = alloc_node(NULL, NULL, 100);
  frame.f.roots[0] = outer;
  test_node_t* inner = alloc_node(NULL, NULL, 200);
  frame.f.roots[1] = inner;
  char* s = alloc_str("survives_gc_noscan");
  frame.f.roots[2] = s;
  test_blob_t* bl = alloc_blob(0x1111, 0x2222);
  outer->a = inner;
  inner->a = outer;  // cycle: outer <-> inner
  inner->b = s;
  outer->b = bl;
  // Drop local roots to inner and s; only outer remains rooted!
  frame.f.roots[1] = NULL;
  frame.f.roots[2] = NULL;

  // Verify SCAN and NOSCAN live in distinct 64 KiB blocks.
  sk_gc_block_t* nblk = sk_gc_find_block(outer);
  sk_gc_block_t* sblk = sk_gc_find_block(s);
  sk_gc_block_t* bblk = sk_gc_find_block(bl);
  assert(nblk != NULL && nblk->kind == SK_GC_KIND_SCAN);
  assert(sblk != NULL && sblk->kind == SK_GC_KIND_NOSCAN);
  assert(bblk != NULL && bblk->kind == SK_GC_KIND_NOSCAN);
  assert(nblk != sblk && nblk != bblk);

  // 2. Allocate > 20 MiB of garbage (small + large + strings + cycles) in a
  //    loop while keeping `outer` rooted AND periodically mutating OLD `inner`
  //    to point to a freshly allocated YOUNG string via write barrier;
  //    SK_GC_VERIFY_WB=1 verifies zero missed OLD->YOUNG edges on every minor
  //    GC!
  SKIP_gc_collect();  // promote outer + inner + bl to OLD
  for (int iter = 0; iter < 50000; iter++) {
    test_node_t* g1 = alloc_node(NULL, NULL, iter);
    test_node_t* g2 = alloc_node(g1, NULL, iter + 1);
    g1->a = g2;  // dead cycle!
    char* gs = alloc_str("ephemeral_garbage_string_payload");
    (void)gs;
    if (iter % 1000 == 0) {
      char buf[64];
      snprintf(buf, sizeof(buf), "old_to_young_%d", iter);
      char* fresh_s = alloc_str(buf);
      test_node_t* inner_cur = (test_node_t*)outer->a;
      inner_cur->b = fresh_s;
      SKIP_gc_write_barrier(inner_cur, fresh_s);
    }
    if (iter % 500 == 0) {
      // Large > 16 KiB noscan string
      char* lmem = SKIP_gc_alloc_noscan(sk_string_header_size + 32768 + 1);
      sk_string_t* lhdr = (sk_string_t*)lmem;
      lhdr->size = 32768;
      char* ls = lmem + sk_string_header_size;
      memset(ls, 'x', 32768);
      ls[32768] = '\0';
      sk_string_set_hash(ls);
    }
  }

  assert(SKIP_gc_minor_collections() >= 10);
  assert(SKIP_gc_major_collections() >= 2);
  assert(g_gc_heap.freed_large > 0);
  // Line-hole recycling should keep live blocks tiny during the 50k loop!
  assert(g_gc_heap.block_set_len <= 8);
  SKIP_gc_collect();
  assert(SKIP_gc_live_bytes() < 4096);

  // Verify rooted cyclic graph + latest OLD->YOUNG mutated child survived!
  assert(outer->val == 100);
  test_node_t* inner2 = (test_node_t*)outer->a;
  assert(inner2->val == 200);
  assert(inner2->a == outer);
  assert(strcmp((char*)inner2->b, "old_to_young_49000") == 0);
  test_blob_t* bl2 = (test_blob_t*)outer->b;
  assert(bl2->a == 0x1111 && bl2->b == 0x2222);

  // 2b. Allocate a temporary multi-block live chain (> 512 KiB) so extra
  //     64 KiB blocks are allocated, then drop it and verify full blocks are
  //     freed/recycled back (`freed_blocks > 0`).
  {
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[1];
      } f;
    } burst_frame;
    memset(&burst_frame, 0, sizeof(burst_frame));
    SKIP_gc_push_frame(&burst_frame.hdr, 1);
    test_node_t* head = NULL;
    for (int i = 0; i < 20000; i++) {
      test_node_t* n = alloc_node(head, NULL, i);
      head = n;
      burst_frame.f.roots[0] = head;
    }
    assert(g_gc_heap.block_set_len >= 8);
    burst_frame.f.roots[0] = NULL;
    SKIP_gc_pop_frame(&burst_frame.hdr);
    SKIP_gc_collect();
    assert(g_gc_heap.freed_blocks >= 6);
  }

  // 3. Simulated exception unwind: push nested frame, then restore parent.
  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[1];
    } f;
  } inner_frame;
  memset(&inner_frame, 0, sizeof(inner_frame));
  SKIP_gc_push_frame(&inner_frame.hdr, 1);
  inner_frame.f.roots[0] = alloc_node(NULL, NULL, 999);
  SKIP_gc_restore_frame(&frame.hdr);
  assert(SKIP_gc_get_frame() == &frame.hdr);

  // 4. Drop last root -> everything (including the cycle!) must be freed.
  frame.f.roots[0] = NULL;
  SKIP_gc_collect();
  assert(SKIP_gc_live_bytes() == 0);
  assert(g_gc_heap.all_blocks == NULL);
  assert(g_gc_heap.large_list == NULL);

  SKIP_gc_pop_frame(&frame.hdr);
  assert(SKIP_gc_get_frame() == NULL);

  // 5. Native stack-scan mode (`sk_gc_stack_top == NULL`): verify that objects
  //    held only in C local variables/registers — including an interior `char*`
  //    into a GC string — survive minor + major GC with 0xDE line poisoning.
  {
    test_node_t* volatile ns_a = alloc_node(NULL, NULL, 777);
    test_node_t* volatile ns_b = alloc_node(ns_a, NULL, 888);
    ns_a->a = ns_b;
    SKIP_gc_write_barrier(ns_a, ns_b);
    char* ns_str = alloc_str("native_stack_interior_probe");
    char* volatile interior_ptr =
        ns_str + 7;  // points to "stack_interior_probe"
    ns_str = NULL;
    for (int i = 0; i < 5000; i++) {
      (void)alloc_node(NULL, NULL, i);
      (void)alloc_str("ephemeral_garbage");
    }
    SKIP_gc_collect_minor();
    SKIP_gc_collect();
    assert(ns_a->val == 777);
    assert(((test_node_t*)ns_a->a)->val == 888);
    assert(((test_node_t*)ns_a->a)->a == ns_a);
    assert(strcmp((char*)interior_ptr, "stack_interior_probe") == 0);

    // 6. Native stack-scan resolution of an Array whose `length << 32` falls
    //    into the same 4 GiB address band as the process's vtables, and also
    //    when an exact 4 GiB-aligned vtable is recorded in `vt_4g`.
    static SKIP_gc_type_t u8_arr_type = {.m_refsHintMask = 0,
                                         .m_kind = kSkipGcKindArray,
                                         .m_hasName = 0,
                                         .m_userByteSize = 1,
                                         .m_typeIdentity = 99};
    static void* u8_arr_vtable[2] = {NULL, &u8_arr_type};
    uint32_t band_len = (uint32_t)((uintptr_t)node_vtable >> 32);
    if (band_len < 16 || band_len > 65536) band_len = 0x5555;
    size_t arr_total = offsetof(sk_array_t, data) + (size_t)band_len;
    char* arr_mem = (char*)SKIP_gc_alloc_noscan(arr_total);
    sk_array_t* arr_hdr = (sk_array_t*)arr_mem;
    arr_hdr->unused_padding = 0;
    arr_hdr->length = band_len;
    arr_hdr->vtable = u8_arr_vtable;
    char* volatile arr_obj = arr_hdr->data;
    ((char*)arr_obj)[0] = 'X';
    ((char*)arr_obj)[band_len - 1] = 'Z';
    SKIP_gc_collect_minor();
    SKIP_gc_collect();
    assert(((char*)arr_obj)[0] == 'X');
    assert(((char*)arr_obj)[band_len - 1] == 'Z');
    // Now also record exact `(uintptr_t)band_len << 32` in `vt_4g`: because
    // `u8_arr_vtable` was recorded above, the Array must still resolve as an
    // Array without dereferencing `(uintptr_t)band_len << 32`.
    uint32_t saved_vt4g = g_gc_heap.vt_4g_count;
    sk_gc_record_vtable((uintptr_t)band_len << 32, 0);
    SKIP_gc_collect();
    assert(((char*)arr_obj)[0] == 'X');
    assert(((char*)arr_obj)[band_len - 1] == 'Z');
    g_gc_heap.vt_4g_count = saved_vt4g;
  }

  // 7. Destructive mid-major-GC poison (`sk_gc_in_collect == 2`) must survive
  //    `SKIP_gc_restore_frame` (preventing silent Wasm32 heap corruption).
  {
    sk_gc_in_collect = 2;
    SKIP_gc_restore_frame(NULL);
    assert(sk_gc_in_collect == 2);
    sk_gc_in_collect = 1;
    SKIP_gc_restore_frame(NULL);
    assert(sk_gc_in_collect == 0);
  }

  // 8. Bridge pin ring (`SKIP_gc_pin` / `SKIP_gc_clear_pins`): objects pinned
  //    outside shadow-stack frames survive minor + major GC until cleared.
  {
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[1];
      } f;
    } empty_frame;
    memset(&empty_frame, 0, sizeof(empty_frame));
    SKIP_gc_push_frame(&empty_frame.hdr, 1);
    char* p1 = alloc_str("pin_arg_one");
    SKIP_gc_pin(p1);
    char* p2 = alloc_str("pin_arg_two");
    SKIP_gc_pin(p2);
    SKIP_gc_collect_minor();
    SKIP_gc_collect();
    assert(strcmp(p1, "pin_arg_one") == 0);
    assert(strcmp(p2, "pin_arg_two") == 0);
    SKIP_gc_clear_pins();
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);
    SKIP_gc_pop_frame(&empty_frame.hdr);
  }

  // 9. `remset_overflow` must escalate a minor GC directly to a major GC and
  //    clear the overflow flag on completion.
  {
    uint64_t major_before = SKIP_gc_major_collections();
    g_gc_heap.remset_overflow = 1;
    SKIP_gc_collect_minor();
    assert(SKIP_gc_major_collections() == major_before + 1);
    assert(g_gc_heap.remset_overflow == 0);
  }

  // 10. Copying nursery evacuation + compaction +
  // `SKIP_Obstack_allocated_bytes`
  //     accounting: allocate 10% live objects interleaved with 90% dead scratch
  //     across many 64 KiB blocks behind an OLD root; minor GC must evacuate
  //     non-pinned young blocks into dense OLD blocks and free the dead nursery
  //     blocks immediately.
  {
    g_gc_heap.stress_mode = 0;
    g_gc_heap.min_nursery_budget = 16 * 1024 * 1024;
    g_gc_heap.nursery_budget = 16 * 1024 * 1024;
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[1];
      } f;
    } evac_frame;
    memset(&evac_frame, 0, sizeof(evac_frame));
    SKIP_gc_push_frame(&evac_frame.hdr, 1);
    test_node_t* anchor = alloc_node(NULL, NULL, -1);
    evac_frame.f.roots[0] = anchor;
    SKIP_gc_collect();  // promote anchor to OLD

    const int live_count = 4000;
    for (int i = 0; i < live_count; i++) {
      // 90% dead scratch per live node -> spreads survivors across ~40 blocks.
      for (int d = 0; d < 18; d++) {
        (void)alloc_node(NULL, NULL, d);
      }
      char buf[32];
      snprintf(buf, sizeof(buf), "evac_%d", i);
      char* s = alloc_str(buf);
      test_node_t* n = alloc_node(anchor->a, s, i);
      anchor->a = n;
      SKIP_gc_write_barrier(anchor, n);
    }
    assert(SKIP_Obstack_allocated_bytes() >= (SkipInt)(30 * 65536));
    uint64_t evac_before = g_gc_heap.total_evac_objs;
    uint64_t freed_before = g_gc_heap.freed_blocks;
    SKIP_gc_collect_minor();
    // Most nursery blocks must be evacuated and freed immediately, compacting
    // 4000 nodes + 4000 strings (~256 KiB total) into <= 12 dense OLD blocks!
    assert(g_gc_heap.total_evac_objs >= evac_before + (uint64_t)live_count);
    assert(g_gc_heap.freed_blocks >= freed_before + 20);
    assert(g_gc_heap.block_set_len <= 16);

    // Walk the compacted list and verify every node and string survived intact.
    test_node_t* cur = (test_node_t*)anchor->a;
    for (int i = live_count - 1; i >= 0; i--) {
      assert(cur != NULL);
      assert(cur->val == i);
      char expected[32];
      snprintf(expected, sizeof(expected), "evac_%d", i);
      assert(strcmp((char*)cur->b, expected) == 0);
      cur = (test_node_t*)cur->a;
    }
    assert(cur == NULL);

    evac_frame.f.roots[0] = NULL;
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);
    assert(SKIP_Obstack_allocated_bytes() == 0);
    SKIP_gc_pop_frame(&evac_frame.hdr);
  }

  // 11. Hybrid region-scoped GC (`SKIP_new_Obstack` / `SKIP_destroy_Obstack*` /
  //     `SKIP_collect_Obstack_with_value`):
  //     (a) Void top-level region frees all blocks in O(1) with zero major GCs.
  //     (b) `destroy_with_value` evacuates live graph into root & frees dead.
  //     (c) `collect_with_value` rotates region id, evacuates live & frees
  //     dead. (d) Escape via write barrier from root -> region falls back to
  //     safe
  //         merge so no dangling pointer can ever be created.
  {
    g_gc_heap.stress_mode = 0;
    g_gc_heap.min_nursery_budget = 16 * 1024 * 1024;
    g_gc_heap.nursery_budget = 16 * 1024 * 1024;
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[2];
      } f;
    } rframe;
    memset(&rframe, 0, sizeof(rframe));
    SKIP_gc_push_frame(&rframe.hdr, 2);

    // (a) Void destroy reclaims all blocks in O(1) without a major GC.
    uint64_t major_before = SKIP_gc_major_collections();
    uint64_t reg_freed_before = g_gc_heap.region_destroy_freed_blocks;
    sk_saved_obstack_t* r1 = SKIP_new_Obstack();
    for (int i = 0; i < 40000; i++) {
      (void)alloc_node(NULL, NULL, i);
    }
    assert(g_gc_heap.block_set_len >= 20);
    SKIP_destroy_Obstack(r1);
    assert(g_gc_heap.block_set_len == 0);
    assert(SKIP_Obstack_allocated_bytes() == 0);
    assert(SKIP_gc_major_collections() == major_before);
    assert(g_gc_heap.region_destroy_freed_blocks >= reg_freed_before + 20);

    // (b) destroy_with_value evacuates returned list & drops dead scratch.
    sk_saved_obstack_t* r2 = SKIP_new_Obstack();
    test_node_t* list = NULL;
    for (int i = 0; i < 80000; i++) {
      test_node_t* n = alloc_node(NULL, NULL, i);
      if (i % 2000 == 0) {
        n->a = list;
        n->b = alloc_str("reg_kept");
        list = n;
      }
    }
    assert(g_gc_heap.block_set_len >= 32);
    list = (test_node_t*)SKIP_destroy_Obstack_with_value(r2, list);
    rframe.f.roots[0] = list;
    assert(g_gc_heap.block_set_len <= 4);
    int seen = 0;
    for (test_node_t* cur = list; cur != NULL; cur = (test_node_t*)cur->a) {
      assert(strcmp((char*)cur->b, "reg_kept") == 0);
      seen++;
    }
    assert(seen == 40);
    rframe.f.roots[0] = NULL;
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);

    // (c) collect_with_value rotates region id & reclaims dead scratch in
    // place.
    sk_saved_obstack_t* r3 = SKIP_new_Obstack();
    test_node_t* keep = alloc_node(NULL, alloc_str("phase_handoff"), 12345);
    for (int i = 0; i < 80000; i++) {
      (void)alloc_node(NULL, NULL, i);
    }
    assert(g_gc_heap.block_set_len >= 32);
    keep = (test_node_t*)SKIP_collect_Obstack_with_value(r3, keep);
    assert(g_gc_heap.block_set_len <= 4);
    assert(keep->val == 12345);
    assert(strcmp((char*)keep->b, "phase_handoff") == 0);
    SKIP_destroy_Obstack(r3);
    assert(g_gc_heap.block_set_len == 0);

    // (d) Escape safety: mutating a root-region object to point into region 1
    //     sets `escaped = 1` via write barrier and merges safely instead of
    //     freeing!
    test_node_t* root_holder = alloc_node(NULL, NULL, 7);
    rframe.f.roots[0] = root_holder;
    SKIP_gc_collect();  // promote root_holder in region 0
    sk_saved_obstack_t* r4 = SKIP_new_Obstack();
    test_node_t* escaped_child = alloc_node(NULL, alloc_str("escaped_ok"), 99);
    root_holder->a = escaped_child;
    SKIP_gc_write_barrier(root_holder, escaped_child);
    SKIP_destroy_Obstack(r4);
    SKIP_gc_collect();
    assert(root_holder->a != NULL);
    assert(((test_node_t*)root_holder->a)->val == 99);
    assert(strcmp((char*)((test_node_t*)root_holder->a)->b, "escaped_ok") == 0);
    rframe.f.roots[0] = NULL;
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);
    SKIP_gc_pop_frame(&rframe.hdr);
  }

  // 12. Nested explicit `@gc` regions (`SKIP_gc_region_enter` / `exit_void` /
  //     `exit_ptr` / `exit_ptrs` / `unwind`):
  //     (a) Nested `@gc` region inside an outer region reclaims in O(1) while
  //         preserving shared DAGs across multi-pointer returns (`exit_ptrs`).
  //     (b) `SKIP_gc_region_unwind` safely merges without moving in-flight
  //         exception objects.
  {
    g_gc_heap.stress_mode = 0;
    g_gc_heap.min_nursery_budget = 16 * 1024 * 1024;
    g_gc_heap.nursery_budget = 16 * 1024 * 1024;
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[3];
      } f;
    } nframe;
    memset(&nframe, 0, sizeof(nframe));
    SKIP_gc_push_frame(&nframe.hdr, 3);

    void* outer_tok = SKIP_gc_region_enter();
    assert(outer_tok != NULL);
    test_node_t* outer_n = alloc_node(NULL, alloc_str("outer_val"), 10);
    nframe.f.roots[0] = outer_n;

    // Nested `@gc` scope returning 2 pointers sharing a common child node.
    void* inner_tok = SKIP_gc_region_enter();
    assert(inner_tok != NULL);
    test_node_t* shared = alloc_node(NULL, alloc_str("shared_leaf"), 42);
    test_node_t* left = alloc_node(shared, NULL, 1);
    test_node_t* right = alloc_node(shared, NULL, 2);
    for (int i = 0; i < 80000; i++) {
      (void)alloc_node(NULL, NULL, i);
    }
    size_t blocks_before = g_gc_heap.block_set_len;
    assert(blocks_before >= 40);
    void* ret_roots[2] = {left, right};
    SKIP_gc_region_exit_ptrs(inner_tok, ret_roots, 2);
    left = (test_node_t*)ret_roots[0];
    right = (test_node_t*)ret_roots[1];
    nframe.f.roots[1] = left;
    nframe.f.roots[2] = right;
    // Inner scratch freed in O(1), and DAG sharing preserved (`left->a ==
    // right->a`).
    assert(g_gc_heap.block_set_len < blocks_before - 35);
    assert(left->val == 1 && right->val == 2);
    assert(left->a == right->a);
    assert(((test_node_t*)left->a)->val == 42);
    assert(strcmp((char*)((test_node_t*)left->a)->b, "shared_leaf") == 0);

    // Nested unwind merges without relocating `exn_obj`.
    void* unwind_tok = SKIP_gc_region_enter();
    test_node_t* exn_obj = alloc_node(NULL, alloc_str("in_flight_exn"), 555);
    test_node_t* orig_exn = exn_obj;
    SKIP_gc_region_unwind(unwind_tok);
    assert(exn_obj == orig_exn);
    assert(exn_obj->val == 555);
    assert(strcmp((char*)exn_obj->b, "in_flight_exn") == 0);

    // Exit outer region returning `left` (which transitively keeps `shared`).
    nframe.f.roots[0] = NULL;
    nframe.f.roots[1] = NULL;
    nframe.f.roots[2] = NULL;
    left = (test_node_t*)SKIP_gc_region_exit_ptr(outer_tok, left);
    nframe.f.roots[0] = left;
    assert(left->val == 1);
    assert(((test_node_t*)left->a)->val == 42);
    assert(strcmp((char*)((test_node_t*)left->a)->b, "shared_leaf") == 0);

    nframe.f.roots[0] = NULL;
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);

    // 11. Regression checks:
    // - SKIP_should_GC recognizes GC region tokens (returns 0 without reading
    //   region metadata as sk_saved_obstack_t).
    // - SKIP_gc_restore_frame resets any leaked pin_all_depth from an unwound
    //   C helper so O(1) region reclaim keeps working.
    // - SKIP_gc_region_unwind / exit_void never clear sk_gc_in_collect == 2.
    {
      sk_saved_obstack_t* rtok = SKIP_new_Obstack();
      assert(SKIP_should_GC(rtok) == 0);
      SKIP_destroy_Obstack(rtok);

      SKIP_gc_pin_all_push();
      assert(g_gc_heap.pin_all_depth == 1);
      SKIP_gc_restore_frame(&nframe.hdr);
      assert(g_gc_heap.pin_all_depth == 0);

      void* ptok = SKIP_gc_region_enter();
      sk_gc_in_collect = 2;
      SKIP_gc_region_unwind(ptok);
      assert(sk_gc_in_collect == 2);
      SKIP_gc_region_exit_void(ptok);
      assert(sk_gc_in_collect == 2);
      sk_gc_in_collect = 0;
      SKIP_gc_region_exit_void(ptok);
    }

    SKIP_gc_pop_frame(&nframe.hdr);
  }

  // 13. LLVM -O2 LSR pre-decremented stack root handling:
  //     (a) `first_obj - 32` landing inside `[base, SK_GC_DATA_START)` pins
  //         the block AND marks `first_obj` + updates its evacuated children.
  //     (b) `second_obj - 32` landing inside a preceding dead object still
  //         marks `second_obj` + updates its evacuated children.
  //     (c) `large_obj - 32` landing before a large object's payload still
  //         marks the large object.
  {
    SKIP_gc_collect();
    // Flush cursors so `first` is guaranteed to be placed at SK_GC_DATA_START.
    sk_gc_flush_cursors();
    test_node_t* first = alloc_node(NULL, NULL, 777);
    uintptr_t fbase = (uintptr_t)first & ~SK_GC_BLOCK_MASK;
    uintptr_t foff = (uintptr_t)first - fbase;
    assert(foff == SK_GC_DATA_START + sizeof(void*));
    // Allocate `child` in a different young block so minor GC evacuates it.
    sk_gc_flush_cursors();
    test_node_t* child = alloc_node(NULL, NULL, 888);
    first->a = child;
    // Also allocate a dead spacer followed by `second` in a fresh block.
    sk_gc_flush_cursors();
    (void)alloc_node(NULL, NULL, 111);
    test_node_t* second = alloc_node(NULL, NULL, 999);
    sk_gc_flush_cursors();
    test_node_t* child2 = alloc_node(NULL, NULL, 1000);
    second->a = child2;
    // Also allocate a large object (> 8 KiB).
    char* large_mem = SKIP_gc_alloc_noscan(sk_string_header_size + 12001);
    sk_string_t* lstr = (sk_string_t*)large_mem;
    lstr->size = 12000;
    char* large_obj = large_mem + sk_string_header_size;
    memset(large_obj, 'L', 12000);
    large_obj[12000] = '\0';
    sk_string_set_hash(large_obj);

    // Test sk_gc_try_push_stack_word directly with LSR pre-decremented words.
    sk_gc_mark_stack_t stk = {NULL, 0, 0};
    sk_gc_mark_stack_init(&stk, 64);

    // (a) `first - 32` lands at `SK_GC_DATA_START - 24` (< SK_GC_DATA_START).
    sk_gc_block_t* fblk = sk_gc_find_block(first);
    fblk->pinned = 0;
    sk_gc_try_push_stack_word(&stk, (uintptr_t)first - 32);
    assert(fblk->pinned == 1);
    int saw_first = 0;
    while (stk.head > 0) {
      if (sk_gc_mark_stack_pop(&stk) == first) saw_first = 1;
    }
    assert(saw_first);

    // (b) `second - 32` lands inside the dead spacer before `second`.
    sk_gc_block_t* sblk = sk_gc_find_block(second);
    sblk->pinned = 0;
    sk_gc_try_push_stack_word(&stk, (uintptr_t)second - 32);
    assert(sblk->pinned == 1);
    int saw_second = 0;
    while (stk.head > 0) {
      if (sk_gc_mark_stack_pop(&stk) == second) saw_second = 1;
    }
    assert(saw_second);

    // (c) `large_obj - 48` lands before `lg + 1`.
    sk_gc_try_push_stack_word(&stk, (uintptr_t)large_obj - 48);
    int saw_large = 0;
    while (stk.head > 0) {
      if (sk_gc_mark_stack_pop(&stk) == large_obj) saw_large = 1;
    }
    assert(saw_large);

    sk_gc_mark_stack_free(&stk);
    SKIP_gc_collect();
  }

  // 14. Multi-threaded `parallel_map` worker GC heaps:
  //     Spawn a worker thread running `SKIP_gc_worker_enable()`, allocate
  //     enough scratch to trigger worker minor/major GCs, build a cyclic DAG
  //     referencing both a parent-heap object and a large worker string,
  //     detach, transfer into the parent GC heap, release the worker heap,
  //     and verify survival across a parent Major GC.
  {
    test_node_t* parent_n = alloc_node(NULL, alloc_str("from_parent"), 1234);
    gc_worker_stress_arg_t warg = {
        sk_gc_get_current_heap(),
        parent_n,
        NULL,
        NULL,
    };
    pthread_t tid;
    assert(pthread_create(&tid, NULL, gc_worker_stress_entry, &warg) == 0);
    assert(pthread_join(tid, NULL) == 0);
    assert(warg.detached != NULL && warg.root != NULL);

    // Use a tight parent nursery so transferring the 2500-node chain triggers
    // at least one parent minor GC mid-transfer while SK_GC_VERIFY_WB=1 checks
    // every OLD->YOUNG edge.
    size_t saved_nb = g_gc_heap.nursery_budget;
    size_t saved_min_nb = g_gc_heap.min_nursery_budget;
    g_gc_heap.min_nursery_budget = 64 * 1024;
    g_gc_heap.nursery_budget = 64 * 1024;
    uint64_t minors_before_xfer = SKIP_gc_minor_collections();
    test_node_t* chain =
        (test_node_t*)SKIP_gc_worker_transfer(warg.detached, warg.root);
    SKIP_gc_worker_release(warg.detached);
    assert(SKIP_gc_minor_collections() > minors_before_xfer);
    g_gc_heap.min_nursery_budget = saved_min_nb;
    g_gc_heap.nursery_budget = saved_nb;

    // Keep `chain` alive across a parent Minor + Major GC (with WB verifier!)
    // and verify the full chain, DAG, cycle, parent pointer, and large string.
    SKIP_gc_pin(chain);
    SKIP_gc_collect_minor();
    SKIP_gc_collect();
    test_node_t* left = (test_node_t*)chain->b;
    test_node_t* cur = chain;
    for (int i = 2499; i >= 0; i--) {
      assert(cur != NULL && cur->val == i);
      cur = (test_node_t*)cur->a;
    }
    assert(cur == NULL);
    assert(left->val == 101);
    test_node_t* right = (test_node_t*)left->b;
    assert(right->val == 202);
    assert(right->b == left);
    test_node_t* shared = (test_node_t*)left->a;
    assert(shared == (test_node_t*)right->a);
    assert(shared->val == 4242);
    assert((test_node_t*)shared->a == parent_n);
    assert(parent_n->val == 1234);
    assert(strcmp((char*)parent_n->b, "from_parent") == 0);
    char* large_s = (char*)shared->b;
    assert(get_sk_string(large_s)->size == 10000);
    assert(large_s[0] == 'W' && large_s[9999] == 'W');
    SKIP_gc_clear_pins();

    // Also verify `SKIP_gc_worker_transfer` when an active shadow-stack frame
    // (`sk_gc_stack_top != NULL`) is pushed and a mid-transfer GC runs under
    // `stress_mode = 1` (0xDE poisoning): `new_root` and `owner` must stay
    // rooted in the shadow stack so the in-flight graph is never swept.
    {
      union {
        sk_gc_frame_t hdr;
        struct {
          sk_gc_frame_t* prev;
          uint32_t count;
          uint32_t reserved;
          void* roots[1];
        } f;
      } sframe;
      memset(&sframe, 0, sizeof(sframe));
      SKIP_gc_push_frame(&sframe.hdr, 1);
      sframe.f.roots[0] = parent_n;
      gc_worker_stress_arg_t warg2 = {
          sk_gc_get_current_heap(),
          parent_n,
          NULL,
          NULL,
      };
      pthread_t tid2;
      assert(pthread_create(&tid2, NULL, gc_worker_stress_entry, &warg2) == 0);
      assert(pthread_join(tid2, NULL) == 0);

      int saved_stress = g_gc_heap.stress_mode;
      g_gc_heap.stress_mode = 1;
      g_gc_heap.min_nursery_budget = 64 * 1024;
      g_gc_heap.nursery_budget = 64 * 1024;
      uint64_t minors_before2 = SKIP_gc_minor_collections();
      test_node_t* chain2 =
          (test_node_t*)SKIP_gc_worker_transfer(warg2.detached, warg2.root);
      SKIP_gc_worker_release(warg2.detached);
      assert(SKIP_gc_minor_collections() > minors_before2);
      sframe.f.roots[0] = chain2;
      SKIP_gc_collect_minor();
      SKIP_gc_collect();
      test_node_t* cur2 = chain2;
      for (int i = 2499; i >= 0; i--) {
        assert(cur2 != NULL && cur2->val == i);
        cur2 = (test_node_t*)cur2->a;
      }
      assert(cur2 == NULL);
      g_gc_heap.stress_mode = saved_stress;
      g_gc_heap.min_nursery_budget = saved_min_nb;
      g_gc_heap.nursery_budget = saved_nb;
      SKIP_gc_pop_frame(&sframe.hdr);
    }
  }

  // 15. Worker thread obstack GC hooks:
  //     SKIP_gc_worker_enable() must wire the thread-local obstack hooks so
  //     SKIP_Obstack_alloc / sk_string_alloc / SKIP_Obstack_shallowClone and
  //     obstack regions route to the worker GC heap and transfer cleanly into
  //     the parent GC heap, and SKIP_gc_worker_detach() must clear the hooks.
  {
    gc_worker_obstack_arg_t oarg = {
        .parent_gc = sk_gc_get_current_heap(),
    };
    pthread_t tid;
    assert(pthread_create(&tid, NULL, gc_worker_obstack_entry, &oarg) == 0);
    assert(pthread_join(tid, NULL) == 0);
    assert(oarg.enabled_during == 1);
    assert(oarg.enabled_after == 0);
    assert(oarg.str_owned_by_worker == 1);
    assert(oarg.clone_owned_by_worker == 1);
    assert(oarg.obstack_untouched == 1);
    assert(oarg.detached != NULL && oarg.root != NULL);

    test_node_t* root =
        (test_node_t*)SKIP_gc_worker_transfer(oarg.detached, oarg.root);
    SKIP_gc_worker_release(oarg.detached);

    SKIP_gc_pin(root);
    SKIP_gc_collect();
    assert(sk_gc_owns_ptr(root) == 1);
    assert(root->val == 888);
    test_node_t* clone = (test_node_t*)root->a;
    char* str = (char*)root->b;
    assert(sk_gc_owns_ptr(clone) == 1);
    assert(sk_gc_owns_ptr(str) == 1);
    assert((void*)clone != oarg.orig_clone);
    assert((void*)str != oarg.orig_str);
    assert(clone->val == 777);
    assert((char*)clone->a == str);
    assert(strcmp(str, "worker_obstack_hook_string") == 0);
    SKIP_gc_clear_pins();
  }

  // 16. Warm 64 KiB GC block pool reuse & bounded eviction:
  //     Verify freed blocks enter the global warm pool up to its cap, excess
  //     blocks are evicted cleanly, popped blocks reuse warm addresses with
  //     clean headers, and lowering the pool cap evicts surplus blocks.
  {
    SKIP_gc_collect();
    size_t saved_pool_limit = g_gc_block_pool_limit;
    size_t saved_empty_limit = g_gc_heap.empty_block_limit;
    sk_gc_block_pool_set_limit(0);
    assert(g_gc_block_pool_count == 0);
    sk_gc_block_pool_set_limit(8);
    g_gc_heap.empty_block_limit = 0;

    sk_gc_block_t* batch[16];
    for (int i = 0; i < 16; i++) {
      batch[i] = sk_gc_alloc_block_os();
      batch[i]->live_count = (uint32_t)(i + 1);
      batch[i]->region_id = 77;
    }
    for (int i = 0; i < 16; i++) {
      sk_gc_free_block_os(batch[i]);
    }
    // Pool must hold exactly 8 warm blocks; the other 8 were evicted.
    assert(g_gc_block_pool_count == 8);
    sk_gc_block_t* top = g_gc_block_pool_head;
    assert(top != NULL);
    sk_gc_block_t* reused = sk_gc_alloc_block_os();
    assert(reused == top);
    assert(g_gc_block_pool_count == 7);
    assert(reused->live_count == 0);
    assert(reused->region_id == 0);
    assert(reused->next == NULL);
    sk_gc_free_block_os(reused);
    assert(g_gc_block_pool_count == 8);

    // Lowering the limit must evict excess blocks down to the new cap.
    sk_gc_block_pool_set_limit(2);
    assert(g_gc_block_pool_count == 2);
    sk_gc_block_pool_set_limit(saved_pool_limit);
    g_gc_heap.empty_block_limit = saved_empty_limit;
  }

  // 17. Fast-path `SKIP_gc_calloc_{scan,noscan}` across tiny, medium, and
  //     large allocations, including after stress-mode 0xDE poisoning of
  //     recycled blocks so dirty blocks can never leak non-zero bytes.
  {
    int saved_stress = g_gc_heap.stress_mode;
    g_gc_heap.stress_mode = 1;
    // Allocate and collect scratch to populate 0xDE-poisoned recycled blocks.
    for (int i = 0; i < 4000; i++) {
      (void)alloc_node(NULL, alloc_str("poison_seed"), i);
    }
    SKIP_gc_collect();

    const size_t sizes[] = {0,  8,  16,  24,   32,   40,    48,   56,
                            64, 72, 512, 4096, 8192, 16384, 65536};
    for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
      size_t sz = sizes[si];
      unsigned char* p_scan = (unsigned char*)SKIP_gc_calloc_scan(sz);
      unsigned char* p_noscan = (unsigned char*)SKIP_gc_calloc_noscan(sz);
      size_t check_sz = sz < 16 ? 16 : sz;
      for (size_t b = 0; b < check_sz; b++) {
        assert(p_scan[b] == 0);
        assert(p_noscan[b] == 0);
      }
    }
    g_gc_heap.stress_mode = saved_stress;
    SKIP_gc_collect();
  }

  // 18. Persistent worker thread pool for parallel major GC clear/mark/sweep:
  //     Build a > 32 MiB (>= 512 blocks) multi-subtree forest so major GC runs
  //     parallel clear, mark, and sweep across multiple pauses with varying
  //     thread counts, verify worker threads are reused across pauses, verify
  //     async signals deliver to the main thread, and verify `pthread_atfork`
  //     resets pool state cleanly in a forked child.
  {
    static struct {
      SKIP_gc_type_t hdr;
      SkipInt mask[1];
    } ptr_arr_ty_full = {.hdr = {.m_refsHintMask = 1,
                                 .m_kind = kSkipGcKindArray,
                                 .m_hasName = 0,
                                 .m_userByteSize = sizeof(void*),
                                 .m_typeIdentity = 101},
                         .mask = {0x1}};
    static void* ptr_arr_vtable[2] = {NULL, &ptr_arr_ty_full.hdr};

    g_gc_heap.stress_mode = 0;
    g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
    g_gc_heap.max_nursery_budget = 64 * 1024 * 1024;
    g_gc_heap.nursery_budget = 64 * 1024 * 1024;
    g_gc_heap.major_min_threshold = 128 * 1024 * 1024;
    g_gc_heap.major_threshold = 128 * 1024 * 1024;
    g_gc_heap.gc_threads = 4;

    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[1];
      } f;
    } pframe;
    memset(&pframe, 0, sizeof(pframe));
    SKIP_gc_push_frame(&pframe.hdr, 1);

    const uint32_t n_subtrees = 68;
    const int tree_depth = 7;  // 128 leaves * 4 KiB = 512 KiB per subtree
    size_t arr_bytes =
        offsetof(sk_array_t, data) + (size_t)n_subtrees * sizeof(void*);
    char* arr_mem = SKIP_gc_calloc_scan(arr_bytes);
    sk_array_t* arr_hdr = (sk_array_t*)arr_mem;
    arr_hdr->unused_padding = 0;
    arr_hdr->length = n_subtrees;
    arr_hdr->vtable = ptr_arr_vtable;
    void** subtrees = (void**)arr_hdr->data;
    pframe.f.roots[0] = subtrees;

    for (uint32_t i = 0; i < n_subtrees; i++) {
      subtrees[i] = build_par_tree(tree_depth, (int64_t)(i + 1));
    }
    assert(g_gc_heap.block_set_len >= 512);

    uint64_t gen_before = g_gc_pool.generation;
    // Pause 1: 4 threads (spawns 3 persistent workers, runs clear+mark+sweep).
    SKIP_gc_collect();
    assert(g_gc_pool.worker_count == 3);
    assert(g_gc_pool.generation == gen_before + 3);
    for (uint32_t i = 0; i < n_subtrees; i++) {
      assert(verify_par_tree((test_node_t*)subtrees[i], tree_depth,
                             (int64_t)(i + 1)));
    }

    // Pause 2: same 4 threads (reuses existing 3 workers without respawn).
    SKIP_gc_collect();
    assert(g_gc_pool.worker_count == 3);
    assert(g_gc_pool.generation == gen_before + 6);

    // Pause 3: fewer threads (2 threads -> only 1 active worker, 2 parked).
    g_gc_heap.gc_threads = 2;
    SKIP_gc_collect();
    assert(g_gc_pool.worker_count == 3);
    assert(g_gc_pool.generation == gen_before + 9);

    // Pause 4: grow pool to 6 threads (lazily adds 2 workers -> 5 total).
    g_gc_heap.gc_threads = 6;
    SKIP_gc_collect();
    assert(g_gc_pool.worker_count == 5);
    assert(g_gc_pool.generation == gen_before + 12);
    for (uint32_t i = 0; i < n_subtrees; i++) {
      assert(verify_par_tree((test_node_t*)subtrees[i], tree_depth,
                             (int64_t)(i + 1)));
    }

    // Interleave a `parallel_map` worker thread while the persistent pool is
    // live, verifying zero interference.
    {
      gc_worker_stress_arg_t warg = {
          sk_gc_get_current_heap(),
          (test_node_t*)subtrees[0],
          NULL,
          NULL,
      };
      pthread_t tid;
      assert(pthread_create(&tid, NULL, gc_worker_stress_entry, &warg) == 0);
      assert(pthread_join(tid, NULL) == 0);
      void* moved = SKIP_gc_worker_transfer(warg.detached, warg.root);
      SKIP_gc_worker_release(warg.detached);
      assert(moved != NULL);
    }

    // Verify parked persistent GC workers mask asynchronous signals so
    // process-directed signals (e.g. SIGUSR1) always deliver to the main
    // thread rather than being stolen by a pool worker.
    {
      g_test_main_tid = pthread_self();
      g_sigusr1_main_hits = 0;
      g_sigusr1_wrong_thread = 0;
      struct sigaction sa;
      struct sigaction old_sa;
      memset(&sa, 0, sizeof(sa));
      sa.sa_handler = test_sigusr1_handler;
      assert(sigaction(SIGUSR1, &sa, &old_sa) == 0);
      for (int s = 0; s < 32; s++) {
        assert(kill(getpid(), SIGUSR1) == 0);
      }
      assert(sigaction(SIGUSR1, &old_sa, NULL) == 0);
      assert(g_sigusr1_wrong_thread == 0);
      assert(g_sigusr1_main_hits == 32);
    }

    // Verify `pthread_atfork` resets persistent pool state in a forked child
    // and allows the child to lazily spawn its own pool workers for parallel
    // major GC without hanging.
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      assert(g_gc_pool.worker_count == 0);
      assert(g_gc_pool.generation == 0);
      g_gc_heap.gc_threads = 3;
      SKIP_gc_collect();
      assert(g_gc_pool.worker_count == 2);
      assert(g_gc_pool.generation == 3);
      assert(verify_par_tree((test_node_t*)subtrees[0], tree_depth, 1));
      _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // Drop half the subtrees, run parallel major GC, verify dead blocks freed
    // and remaining half intact.
    size_t blocks_full = g_gc_heap.block_set_len;
    for (uint32_t i = n_subtrees / 2; i < n_subtrees; i++) {
      subtrees[i] = NULL;
    }
    g_gc_heap.gc_threads = 4;
    SKIP_gc_collect();
    assert(g_gc_heap.block_set_len < blocks_full / 2 + 32);
    for (uint32_t i = 0; i < n_subtrees / 2; i++) {
      assert(verify_par_tree((test_node_t*)subtrees[i], tree_depth,
                             (int64_t)(i + 1)));
    }

    pframe.f.roots[0] = NULL;
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);
    assert(g_gc_heap.all_blocks == NULL);
    SKIP_gc_pop_frame(&pframe.hdr);
  }

  // 19. Warm block pool idle RSS decay and batch-refill into empty_blocks.
  {
    size_t saved_limit = g_gc_block_pool_limit;
    size_t saved_empty_limit = g_gc_heap.empty_block_limit;
    sk_gc_block_pool_set_limit(0);
    assert(g_gc_block_pool_count == 0);

    // Seed pool with 160 warm blocks (> SK_GC_BLOCK_POOL_IDLE_FLOOR = 64).
    sk_gc_block_pool_set_limit(256);
    sk_gc_block_t* spike[160];
    for (int i = 0; i < 160; i++) {
      spike[i] = sk_gc_alloc_block_os();
    }
    for (int i = 0; i < 160; i++) {
      sk_gc_free_block_os(spike[i]);
    }
    assert(g_gc_block_pool_count == 160);

    // First idle trim initializes the min_count window; subsequent idle major
    // GCs count toward SK_GC_BLOCK_POOL_IDLE_DECAY_CYCLES and then decay the
    // untouched surplus exponentially back toward SK_GC_BLOCK_POOL_IDLE_FLOOR.
    sk_gc_block_pool_trim_idle();
    assert(g_gc_block_pool_count == 160);
    for (uint32_t c = 0; c < SK_GC_BLOCK_POOL_IDLE_DECAY_CYCLES - 1; c++) {
      sk_gc_block_pool_trim_idle();
    }
    assert(g_gc_block_pool_count == 160);
    sk_gc_block_pool_trim_idle();
    assert(g_gc_block_pool_count < 160 &&
           g_gc_block_pool_count >= SK_GC_BLOCK_POOL_IDLE_FLOOR);
    for (int c = 0; c < 12; c++) {
      sk_gc_block_pool_trim_idle();
    }
    assert(g_gc_block_pool_count == SK_GC_BLOCK_POOL_IDLE_FLOOR);

    // Batch-refill: drain thread-local empty_blocks, then request one fresh
    // block and verify up to SK_GC_BLOCK_POOL_REFILL_BATCH - 1 extra blocks
    // are prefetched into thread-local empty_blocks in a single pool pop.
    while (g_gc_heap.empty_blocks != NULL) {
      sk_gc_block_t* b = g_gc_heap.empty_blocks;
      g_gc_heap.empty_blocks = b->next;
      g_gc_heap.empty_block_count--;
      sk_gc_free_block_os(b);
    }
    g_gc_heap.empty_block_limit = 64;
    size_t pool_before = g_gc_block_pool_count;
    assert(pool_before >= SK_GC_BLOCK_POOL_REFILL_BATCH);
    sk_gc_block_t* got = sk_gc_obtain_fresh_block(SK_GC_KIND_SCAN);
    assert(got != NULL);
    assert(g_gc_heap.empty_block_count == SK_GC_BLOCK_POOL_REFILL_BATCH - 1);
    assert(g_gc_block_pool_count ==
           pool_before - SK_GC_BLOCK_POOL_REFILL_BATCH);
    SKIP_gc_collect();

    g_gc_heap.empty_block_limit = saved_empty_limit;
    sk_gc_block_pool_set_limit(saved_limit);
  }

  // 20. Skewed-graph parallel major mark (chunked work-stealing + shallowest
  //     DFS donation): 1 large deep balanced binary tree (depth 13 = 8,192
  //     leaves * 4 KiB = 32 MiB >= 512 blocks) alongside 3 tiny leaf subtrees
  //     so idle workers steal work from the single heavy branch.
  {
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[1];
      } f;
    } sframe;
    memset(&sframe, 0, sizeof(sframe));
    SKIP_gc_push_frame(&sframe.hdr, 1);

    test_node_t* heavy = build_par_tree(13, 77);
    test_node_t* tiny1 = build_par_tree(1, 2);
    test_node_t* tiny2 = build_par_tree(1, 3);
    test_node_t* tiny3 = build_par_tree(1, 4);
    test_node_t* top = alloc_node(alloc_node(heavy, tiny1, 10),
                                  alloc_node(tiny2, tiny3, 20), 30);
    sframe.f.roots[0] = top;
    assert(g_gc_heap.block_set_len >= 512);

    g_gc_heap.gc_threads = 4;
    uint64_t g0 = g_gc_pool.generation;
    SKIP_gc_collect();
    assert(g_gc_pool.generation == g0 + 3);
    test_node_t* left = (test_node_t*)top->a;
    test_node_t* right = (test_node_t*)top->b;
    assert(verify_par_tree((test_node_t*)left->a, 13, 77));
    assert(verify_par_tree((test_node_t*)left->b, 1, 2));
    assert(verify_par_tree((test_node_t*)right->a, 1, 3));
    assert(verify_par_tree((test_node_t*)right->b, 1, 4));

    sframe.f.roots[0] = NULL;
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);
    SKIP_gc_pop_frame(&sframe.hdr);
  }

  // 21. O(blocks) `SKIP_gc_worker_adopt` + `SK_GC_VERIFY_WB=1` across minor &
  //     major GC, verifying large objects, small blocks, parent references, and
  //     idempotent `SKIP_gc_worker_release` after adopt.
  {
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[2];
      } f;
    } aframe;
    memset(&aframe, 0, sizeof(aframe));
    SKIP_gc_push_frame(&aframe.hdr, 2);

    test_node_t* parent_node = alloc_node(NULL, alloc_str("parent_adopt"), 909);
    aframe.f.roots[0] = parent_node;
    SKIP_gc_collect();  // promote parent_node to OLD

    gc_worker_stress_arg_t warg = {
        sk_gc_get_current_heap(),
        parent_node,
        NULL,
        NULL,
    };
    pthread_t tid;
    assert(pthread_create(&tid, NULL, gc_worker_stress_entry, &warg) == 0);
    assert(pthread_join(tid, NULL) == 0);
    assert(warg.detached != NULL && warg.root != NULL);

    int saved_verify = g_gc_heap.verify_wb;
    g_gc_heap.verify_wb = 1;

    assert(SKIP_gc_worker_should_adopt(NULL) == 0);
    SKIP_gc_worker_adopt(warg.detached);
    aframe.f.roots[1] = warg.root;
    // Releasing after adopt must free only residual metadata, not adopted data.
    SKIP_gc_worker_release(warg.detached);

    // Store an adopted YOUNG pointer into an OLD parent node via write barrier
    // and verify minor + major GC preserve the entire adopted graph intact.
    parent_node->a = warg.root;
    SKIP_gc_write_barrier(parent_node, warg.root);

    SKIP_gc_collect_minor();
    SKIP_gc_collect();

    test_node_t* adopted = (test_node_t*)parent_node->a;
    assert(adopted != NULL);
    assert(adopted->val == 2499);
    test_node_t* left = (test_node_t*)adopted->b;
    assert(left != NULL && left->val == 101);
    test_node_t* right = (test_node_t*)left->b;
    assert(right != NULL && right->val == 202 && right->b == left);
    test_node_t* shared = (test_node_t*)left->a;
    assert(shared != NULL && shared == right->a && shared->val == 4242);
    assert(shared->a == parent_node);
    assert(shared->b != NULL && strlen((char*)shared->b) == 10000);
    assert(((char*)shared->b)[0] == 'W' && ((char*)shared->b)[9999] == 'W');
    test_node_t* cur = adopted;
    for (int i = 2499; i >= 0; i--) {
      assert(cur != NULL && cur->val == i);
      cur = (test_node_t*)cur->a;
    }
    assert(cur == NULL);

    g_gc_heap.verify_wb = saved_verify;
    aframe.f.roots[0] = NULL;
    aframe.f.roots[1] = NULL;
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);
    SKIP_gc_pop_frame(&aframe.hdr);
  }

  // 22. `SKIP_gc_calloc_{scan,noscan}_slow` direct zeroing checks (small fresh
  //     nursery block and large > 8 KiB OS-calloc allocations).
  {
    char* s_small = (char*)SKIP_gc_calloc_scan_slow(64);
    char* n_small = (char*)SKIP_gc_calloc_noscan_slow(128);
    char* s_large = (char*)SKIP_gc_calloc_scan_slow(16384);
    char* n_large = (char*)SKIP_gc_calloc_noscan_slow(24576);
    for (size_t i = 0; i < 64; i++) assert(s_small[i] == 0);
    for (size_t i = 0; i < 128; i++) assert(n_small[i] == 0);
    for (size_t i = 0; i < 16384; i++) assert(s_large[i] == 0);
    for (size_t i = 0; i < 24576; i++) assert(n_large[i] == 0);
    SKIP_gc_collect();
    assert(SKIP_gc_live_bytes() == 0);
  }

  printf("gc heap stress: OK (minor=%" PRIu64 ", major=%" PRIu64
         ", freed_blocks=%" PRIu64 ", freed_large=%" PRIu64 ")\n",
         SKIP_gc_minor_collections(), SKIP_gc_major_collections(),
         g_gc_heap.freed_blocks, g_gc_heap.freed_large);
  return 0;
}
