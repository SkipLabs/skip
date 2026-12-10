// Wasm32 (SKIP32) regression tests for hybrid generational GC, memory.c
// persistent quarantine, intern.c OOM safety, copy.c rooting, and string.c
// size overflow guards.
#define SKIP32 1
#include "../copy.c"
#include "../gc_heap.c"
#include "../hashtable.c"
#include "../intern.c"
#include "../memory.c"
#include "../obstack.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

extern unsigned char* real_heap_end;
extern char* end_of_static;
extern void js_throw_oom(int32_t code);

void* memset(void* dst, int c, size_t n) {
  unsigned char* p = (unsigned char*)dst;
  for (size_t i = 0; i < n; i++) p[i] = (unsigned char)c;
  return dst;
}

void* memcpy(void* dst, const void* src, size_t n) {
  unsigned char* d = (unsigned char*)dst;
  const unsigned char* s = (const unsigned char*)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
  return dst;
}

void js_replace_exn(void* old, void* n) {
  (void)old;
  (void)n;
}

char* sk_get_external_pointer(void) {
  return NULL;
}

void SKIP_throw_cruntime(int32_t code) {
  js_throw_oom(code);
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

typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} test_gctype_t;

static test_gctype_t node_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 16},
    .mask = {0x3},
};
static void* node_vtable[2] = {NULL, &node_ty};

static test_gctype_t u8_arr_ty = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = 1},
    .mask = {0x0},
};
static void* u8_arr_vtable[2] = {NULL, &u8_arr_ty};

static test_gctype_t ptr_arr_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = sizeof(void*)},
    .mask = {0x1},
};
static void* ptr_arr_vtable[2] = {NULL, &ptr_arr_ty};

typedef struct {
  void* a;
  void* b;
  uint32_t val;
  uint32_t pad;
} test_node_t;

static test_node_t* alloc_node(void* a, void* b, uint32_t val) {
  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(test_node_t));
  *(void**)mem = node_vtable;
  test_node_t* n = (test_node_t*)(mem + sizeof(void*));
  n->a = a;
  n->b = b;
  n->val = val;
  n->pad = 0;
  return n;
}

static char* alloc_large_bytes(uint32_t payload_len, uint8_t fill) {
  size_t total = offsetof(sk_array_t, data) + payload_len;
  char* mem = SKIP_gc_alloc_noscan(total);
  sk_array_t* hdr = (sk_array_t*)mem;
  hdr->length = payload_len;
  hdr->vtable = u8_arr_vtable;
  memset(hdr->data, fill, payload_len);
  return hdr->data;
}

static char* alloc_str(const char* text) {
  uint32_t len = 0;
  while (text[len] != '\0') len++;
  char* mem = SKIP_gc_alloc_noscan(sk_string_header_size + len + 1);
  sk_string_t* hdr = (sk_string_t*)mem;
  hdr->size = len;
  hdr->hash = 2;
  char* s = mem + sk_string_header_size;
  memcpy(s, text, len + 1);
  sk_string_set_hash(s);
  return s;
}

static void init_wasm_heap(size_t max_bytes) {
  uintptr_t cur = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)cur;
  real_heap_end = (unsigned char*)(cur + max_bytes);
  heap_end = real_heap_end;
  end_of_static = (char*)&__heap_base;
}

// W1: Persistent quarantine must not be bypassed by shared sk32_graph_partial.
int test_w1_quarantine_isolation(void) {
  init_wasm_heap(8 * 1024 * 1024);
  SKIP_gc_enable();

  void* P = sk_palloc(64);
  void* M = sk_malloc(64);
  uintptr_t segP = (uintptr_t)P & ~SK32_SEG_MASK;

  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[2];
    } f;
  } frame;
  memset(&frame, 0, sizeof(frame));
  SKIP_gc_push_frame(&frame.hdr, 2);

  test_node_t* O = alloc_node(P, NULL, 100);
  frame.f.roots[0] = O;
  SKIP_gc_collect_minor();

  test_node_t* Y = alloc_node(NULL, NULL, 200);
  O->b = Y;
  SKIP_gc_write_barrier(O, Y);

  sk_pfree_size(P, 64);
  sk_free_size(M, 64);

  while (g_gc_heap.empty_blocks != NULL) {
    sk_gc_block_t* eb = g_gc_heap.empty_blocks;
    g_gc_heap.empty_blocks = eb->next;
    g_gc_heap.empty_block_count--;
    sk_gc_free_block_os(eb);
  }
  sk_gc_block_t* reused = NULL;
  for (int i = 0; i < 64; i++) {
    sk_gc_block_t* blk = sk_gc_obtain_fresh_block(SK_GC_KIND_SCAN);
    if ((uintptr_t)blk == segP) {
      reused = blk;
      break;
    }
  }
  int bypassed = (reused != NULL && sk_gc_find_block(O->a) == reused &&
                  reused->has_young == 1 && SKIP_gc_major_collections() == 0);
  SKIP_gc_pop_frame(&frame.hdr);
  return (!bypassed && ((uintptr_t)M & ~SK32_SEG_MASK) != segP) ? 0 : 1;
}

// W2: sk_gc_obtain_fresh_block_gen must not return a freed block on OOM GC.
int test_w2_fresh_block_reentrant_oom(void) {
  init_wasm_heap(14 * 1024 * 1024);
  SKIP_gc_enable();
  SKIP_gc_collect();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  for (int i = 0; i < 179; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  while (sk32_free_segs != NULL) {
    sk32_seg_t* s = sk32_free_segs;
    sk32_free_segs = s->next;
    sk32_free_seg_count--;
  }
  slot_t sl = sk_slot_of_size(512 * sizeof(uintptr_t));
  sk32_m_graph_partial[sl] = NULL;

  uintptr_t cur = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)cur;
  heap_end = (unsigned char*)(cur + SK32_SEG_SIZE);

  sk_gc_block_t* blk = sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  int in_set = (sk_gc_find_block((char*)blk + SK_GC_DATA_START) == blk);
  return (blk != NULL && in_set) ? 0 : 1;
}

// W3: sk_gc_alloc_slow (large) must not return a freed large object on OOM GC.
int test_w3_large_alloc_reentrant_oom(void) {
  init_wasm_heap(14 * 1024 * 1024);
  SKIP_gc_enable();
  SKIP_gc_collect();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  for (int i = 0; i < 44; i++) {
    (void)alloc_large_bytes(16384, 0x33);
  }
  for (int i = 0; i < 20; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  slot_t sl512 = sk_slot_of_size(128 * sizeof(sk_gc_large_t*));
  sk32_m_graph_partial[sl512] = NULL;
  for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) sk32_large_free[s] = NULL;
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;

  uintptr_t cur = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)cur;
  heap_end = (unsigned char*)(cur + SK32_SEG_SIZE);

  char* fresh = alloc_large_bytes(40000, 0x77);
  int in_set = (sk_gc_find_large_obj(fresh) != NULL);
  return (fresh != NULL && in_set && fresh[0] == 0x77) ? 0 : 1;
}

// W4: SKIP_gc_write_barrier must not trigger re-entrant Major GC.
static uint64_t g_w4_major_before = 0;

void test_w4_write_barrier_no_reentrant_gc(void) {
  init_wasm_heap(14 * 1024 * 1024);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[1];
    } f;
  } frame;
  memset(&frame, 0, sizeof(frame));
  SKIP_gc_push_frame(&frame.hdr, 1);

  test_node_t* head = NULL;
  for (int i = 0; i < 130; i++) {
    head = alloc_node(head, NULL, (uint32_t)i);
    frame.f.roots[0] = head;
  }
  SKIP_gc_collect_minor();

  test_node_t* Y = alloc_node(NULL, NULL, 0xFACE);
  test_node_t* cur = head;
  for (int i = 0; i < 128; i++) {
    cur->b = Y;
    SKIP_gc_write_barrier(cur, Y);
    cur = (test_node_t*)cur->a;
  }
  for (int i = 0; i < 20; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  slot_t sl1024 = sk_slot_of_size(256 * sizeof(void*));
  sk32_m_graph_partial[sl1024] = NULL;
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;

  uintptr_t bp = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)bp;
  heap_end = (unsigned char*)bp;

  g_w4_major_before = SKIP_gc_major_collections();
  cur->b = Y;
  SKIP_gc_write_barrier(cur, Y);
}

int test_w4_write_barrier_check(void) {
  SKIP_gc_restore_frame(NULL);
  return (SKIP_gc_major_collections() == g_w4_major_before &&
          g_gc_heap.remset_overflow == 1 && g_gc_heap.oom_pause_depth == 0)
             ? 0
             : 1;
}

// W5: Mid-intern OOM must not leave live GC objects with corrupted vtables.
static test_node_t* g_intern_root = NULL;
static void* g_intern_orig_vtable = NULL;

void test_w5_intern_oom_trigger(void) {
  init_wasm_heap(4 * 1024 * 1024);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  test_node_t* head = NULL;
  for (int i = 0; i < 5000; i++) {
    head = alloc_node(head, NULL, (uint32_t)i);
  }
  g_intern_root = head;
  g_intern_orig_vtable =
      container_of((char*)head, sk_class_inst_t, data)->vtable;

  uintptr_t bp = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)bp;
  heap_end = (unsigned char*)(bp + 4 * SK32_SEG_SIZE);
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;
  for (size_t s = 0; s < SK32_SMALL_SLOT_COUNT; s++) {
    sk32_p_graph_partial[s] = NULL;
    sk32_m_graph_partial[s] = NULL;
    sk32_noscan_partial[s] = NULL;
  }

  (void)SKIP_intern_shared(head);
}

int test_w5_intern_oom_check(void) {
  SKIP_gc_restore_frame(NULL);
  void* vt_now =
      container_of((char*)g_intern_root, sk_class_inst_t, data)->vtable;
  return (sk_gc_in_collect == 0 && vt_now == g_intern_orig_vtable &&
          (((uintptr_t)vt_now) & 1) == 0 && g_gc_heap.oom_pause_depth == 0)
             ? 0
             : 1;
}

// W6: Single OOM-triggered 64 KiB allocation must run at most 1 Major GC.
int test_w6_single_major_gc_on_oom(void) {
  init_wasm_heap(4 * 1024 * 1024);
  SKIP_gc_enable();
  SKIP_gc_collect();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  for (int i = 0; i < 20; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;
  uintptr_t bp = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)bp;
  heap_end = (unsigned char*)bp;

  uint64_t m0 = SKIP_gc_major_collections();
  void* seg = sk_malloc(SK_GC_BLOCK_SIZE);
  uint64_t m1 = SKIP_gc_major_collections();
  return (seg != NULL && (m1 - m0) == 1) ? 0 : 1;
}

// W7: Clearing pins before destroying runWithGc obstack enables O(1) reclaim.
int test_w7_runWithGc_region_reclaim(void) {
  init_wasm_heap(8 * 1024 * 1024);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  sk_saved_obstack_t* obsPos = SKIP_new_Obstack();
  char* s = alloc_str("hello");
  SKIP_gc_pin(s);
  for (int i = 0; i < 32; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  uint64_t freed0 = g_gc_heap.region_destroy_freed_blocks;
  uint64_t merged0 = g_gc_heap.region_merge_calls;

  // Clear pins BEFORE destroying the outermost runWithGc obstack so the
  // region reclaims its blocks in O(1) instead of falling back to a merge.
  SKIP_gc_clear_pins();
  SKIP_destroy_Obstack(obsPos);
  return (g_gc_heap.region_destroy_freed_blocks >= freed0 + 32 &&
          g_gc_heap.region_merge_calls == merged0)
             ? 0
             : 1;
}

// W8: Void region exit must not leave freed sk_gc_large_t* in large_set on OOM.
static sk_gc_large_t* g_freed_lg = NULL;

void test_w8_void_exit_oom_trigger(void) {
  init_wasm_heap(8 * 1024 * 1024);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  (void)alloc_large_bytes(10000, 0xAA);
  void* tok = SKIP_gc_region_enter();
  char* r1_lg = alloc_large_bytes(10000, 0xBB);
  g_freed_lg = sk_gc_find_large_obj(r1_lg);

  slot_t sl256 = sk_slot_of_size(64 * sizeof(sk_gc_large_t*));
  sk32_m_graph_partial[sl256] = NULL;
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;
  uintptr_t bp = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)bp;
  heap_end = (unsigned char*)bp;

  SKIP_gc_region_exit_void(tok);
}

int test_w8_void_exit_oom_check(void) {
  SKIP_gc_restore_frame(NULL);
  int still_in_large_set = 0;
  for (size_t i = 0; i < g_gc_heap.large_set_cap; i++) {
    if (g_gc_heap.large_set[i] == g_freed_lg) {
      still_in_large_set = 1;
      break;
    }
  }
  return (sk_gc_in_collect == 0 && g_gc_heap.region_depth == 0 &&
          !still_in_large_set)
             ? 0
             : 1;
}

// W9: SKIP_copy_with_pages must keep newly copied object rooted across stack
// grow.
int test_w9_copy_roots_inflight_obj(void) {
  init_wasm_heap(14 * 1024 * 1024);
  size_t page_sz = 16384;
  sk_obstack_t* fake_page = (sk_obstack_t*)sk_malloc(page_sz);
  fake_page->size = page_sz;
  fake_page->previous = NULL;
  sk_array_t* src_arr = (sk_array_t*)((char*)fake_page + sizeof(sk_obstack_t));
  src_arr->length = 1200;
  src_arr->vtable = ptr_arr_vtable;
  // Place the shared target inside `fake_page` so range-filtered reference
  // scanning still enqueues all 1200 slots and forces `st` to grow.
  char* leaf_mem = (char*)fake_page + 8192;
  *(void**)leaf_mem = node_vtable;
  test_node_t* leaf = (test_node_t*)(leaf_mem + sizeof(void*));
  leaf->a = NULL;
  leaf->b = NULL;
  leaf->val = 42;
  leaf->pad = 0;
  void** elems = (void**)src_arr->data;
  for (int i = 0; i < 1200; i++) elems[i] = leaf;
  sk_cell_t page_cell;
  page_cell.key = fake_page;
  page_cell.value = (uint64_t)((uintptr_t)fake_page + page_sz);
  page_cell.next = NULL;

  SKIP_gc_enable();
  SKIP_gc_collect();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  for (int i = 0; i < 20; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  for (size_t s = 0; s < SK32_SMALL_SLOT_COUNT; s++) {
    sk32_p_graph_partial[s] = NULL;
    sk32_m_graph_partial[s] = NULL;
    sk32_noscan_partial[s] = NULL;
  }
  for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) sk32_large_free[s] = NULL;
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;
  while (g_gc_heap.empty_blocks != NULL) {
    sk_gc_block_t* eb = g_gc_heap.empty_blocks;
    g_gc_heap.empty_blocks = eb->next;
    g_gc_heap.empty_block_count--;
  }
  uintptr_t bp = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)bp;
  heap_end = (unsigned char*)(bp + 3 * SK32_SEG_SIZE);

  uint64_t m0 = SKIP_gc_major_collections();
  void* copied = SKIP_copy_with_pages(src_arr->data, 1, &page_cell);
  uint64_t m1 = SKIP_gc_major_collections();
  return (copied != NULL && sk_gc_find_block(copied) != NULL && m1 > m0) ? 0
                                                                         : 1;
}

// W10: Early OOM in sk_gc_collect_major_internal must not wipe recyclable[] or
//      region old_bytes before sk_gc_mark_stack_init succeeds.
static sk_gc_block_t* g_r10_blk = NULL;
static size_t g_r10_old_before = 0;

void test_w10_major_early_oom_trigger(void) {
  init_wasm_heap(8 * 1024 * 1024);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  (void)SKIP_gc_region_enter();
  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[1];
    } f;
  } frame;
  memset(&frame, 0, sizeof(frame));
  SKIP_gc_push_frame(&frame.hdr, 1);
  test_node_t* n = alloc_node(NULL, NULL, 123);
  frame.f.roots[0] = n;
  SKIP_gc_collect_minor();
  g_r10_blk = sk_gc_find_block(n);
  g_r10_old_before = g_gc_heap.region_stack[1].old_bytes;

  if (g_gc_heap.mark_stack.data != NULL) {
    sk_gc_sys_free(g_gc_heap.mark_stack.data,
                   g_gc_heap.mark_stack.cap * sizeof(void*));
    g_gc_heap.mark_stack.data = NULL;
    g_gc_heap.mark_stack.cap = 0;
  }
  slot_t sl = sk_slot_of_size(STACK_INIT_CAPACITY * sizeof(void*));
  sk32_m_graph_partial[sl] = NULL;
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;
  uintptr_t bp = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)bp;
  heap_end = (unsigned char*)bp;

  SKIP_gc_collect();
}

int test_w10_major_early_oom_check(void) {
  SKIP_gc_restore_frame(NULL);
  return (sk_gc_in_collect == 0 && g_r10_old_before > 0 &&
          g_gc_heap.region_stack[1].old_bytes == g_r10_old_before &&
          g_r10_blk != NULL && g_r10_blk->in_recyclable == 1 &&
          g_gc_heap.region_stack[1].recyclable[SK_GC_KIND_SCAN] == g_r10_blk)
             ? 0
             : 1;
}

// W11: sk_string_alloc must reject uint32 size overflow with OOM instead of
//      wrapping total size to 0 and returning a corrupted string header.
int test_w11_string_alloc_overflow(void) {
  init_wasm_heap(4 * 1024 * 1024);
  SKIP_gc_enable();
  (void)sk_string_alloc(0xFFFFFFF7u);
  return 1;
}

// W12: sk_gc_copy_forward_obj must reject a 32-bit-wrapping string size
//      (0xFFFFFFF7u => header + size + 1 wraps to 0) instead of clamping to
//      SK_GC_MIN_ALLOC and copying past the bounds check.
int test_w12_copy_forward_size_wrap(void) {
  init_wasm_heap(4 * 1024 * 1024);
  SKIP_gc_enable();
  sk_gc_block_t* blk = sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  uintptr_t base = (uintptr_t)blk;
  sk_string_t* s = (sk_string_t*)(base + SK_GC_DATA_START);
  s->size = 0xFFFFFFF7u;
  s->hash = 0x80000002u;
  sk_gc_mark_stack_t scan_q = {NULL, 0, 0};
  sk_gc_mark_stack_init(&scan_q, 16);
  size_t out_sz = 999;
  char* res = sk_gc_copy_forward_obj(&scan_q, s->data, base,
                                     &g_gc_heap.region_stack[0], &out_sz);
  return (res == s->data && out_sz == 0) ? 0 : 1;
}

// W13: Minor GC must never fail with OOM while building its young_set cache
//      on Wasm32 when linear memory is exhausted (both <= 128 and > 128 young
//      blocks).
int test_w13_minor_gc_oom_safe_young_set(void) {
  init_wasm_heap(12 * 1024 * 1024);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;
  // Pre-initialize mark_stack so only young_set could trigger an allocation.
  sk_gc_mark_stack_init(&g_gc_heap.mark_stack, STACK_INIT_CAPACITY);

  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[1];
    } f;
  } frame;
  memset(&frame, 0, sizeof(frame));
  SKIP_gc_push_frame(&frame.hdr, 1);

  // Create 135 young blocks (> 32 and > 128) with one live chain in the first
  // block (pinned) pointing to a child in an unpinned block (evacuated).
  test_node_t* child = alloc_node(NULL, NULL, 777);
  (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  sk_gc_flush_cursors();
  test_node_t* root = alloc_node(child, NULL, 888);
  frame.f.roots[0] = root;
  child = NULL;

  // Allocate an OLD destination block beforehand so evacuation itself doesn't
  // need OS memory, then allocate 135 dead young blocks.
  sk_gc_block_t* pre_old = sk_gc_obtain_fresh_block_gen(SK_GC_KIND_SCAN, 0, 0);
  g_gc_heap.region_stack[0].evac_blk[SK_GC_KIND_SCAN] = pre_old;
  g_gc_heap.region_stack[0].evac_ptr[SK_GC_KIND_SCAN] =
      (char*)pre_old + SK_GC_DATA_START;
  g_gc_heap.region_stack[0].evac_end[SK_GC_KIND_SCAN] =
      (char*)pre_old + SK_GC_BLOCK_SIZE;
  for (int i = 0; i < 135; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  size_t blocks_before = g_gc_heap.block_set_len;

  // Completely exhaust Wasm32 small-slot free lists and bump memory.
  for (size_t s = 0; s < SK32_SMALL_SLOT_COUNT; s++) {
    sk32_p_graph_partial[s] = NULL;
    sk32_m_graph_partial[s] = NULL;
    sk32_noscan_partial[s] = NULL;
  }
  for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) sk32_large_free[s] = NULL;
  sk32_free_segs = NULL;
  sk32_free_seg_count = 0;
  uintptr_t bp = ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  bump_pointer = (unsigned char*)bp;
  heap_end = (unsigned char*)bp;

  // Minor GC must succeed without throwing OOM and reclaim the dead blocks.
  SKIP_gc_collect_minor();
  SKIP_gc_pop_frame(&frame.hdr);

  test_node_t* r = (test_node_t*)frame.f.roots[0];
  test_node_t* c = r != NULL ? (test_node_t*)r->a : NULL;
  return (r != NULL && r->val == 888 && c != NULL && c->val == 777 &&
          g_gc_heap.block_set_len < blocks_before - 100)
             ? 0
             : 1;
}
