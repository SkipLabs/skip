// Regression tests for SKIP64 hybrid generational GC edge cases.
// Each case runs in a forked child process so thread-local GC heap state is
// completely isolated between cases.
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../copy.c"
#include "../gc_heap.c"
#include "../obstack.c"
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
void sk_intern_set_gc_owns_hook(int (*hook)(const void*)) {
  (void)hook;
}
void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void* SKIP_getExn(void) {
  return g_fake_exn;
}
static void test_save_exn(void* e) {
  g_fake_exn = e;
  SKIP_gc_set_exn_root(e);
}
void SKIP_invalid_utf8(void) {
  abort();
}

typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
} test_gctype_t;

static test_gctype_t node_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_userByteSize = 24},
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

static test_gctype_t ref_arr_ty = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindArray,
            .m_userByteSize = sizeof(void*)},
    .mask = {0x1},
};
static void* ref_arr_vtable[2] = {NULL, &ref_arr_ty};

typedef struct {
  void* a;
  void* b;
  int64_t val;
} test_node_t;

static void** alloc_ref_array(uint32_t len) {
  size_t total = offsetof(sk_array_t, data) + (size_t)len * sizeof(void*);
  char* mem = SKIP_gc_alloc_scan(total);
  sk_array_t* hdr = (sk_array_t*)mem;
  hdr->unused_padding = 0;
  hdr->length = len;
  hdr->vtable = ref_arr_vtable;
  void** data = (void**)hdr->data;
  memset(data, 0, (size_t)len * sizeof(void*));
  return data;
}

static test_node_t* alloc_node(void* a, void* b, int64_t val) {
  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(test_node_t));
  *(void**)mem = node_vtable;
  test_node_t* n = (test_node_t*)(mem + sizeof(void*));
  n->a = a;
  n->b = b;
  n->val = val;
  return n;
}

static char* alloc_large_bytes(size_t payload_len, uint8_t fill) {
  size_t total = offsetof(sk_array_t, data) + payload_len;
  char* mem = SKIP_gc_alloc_noscan(total);
  sk_array_t* hdr = (sk_array_t*)mem;
  hdr->unused_padding = 0;
  hdr->length = (uint32_t)payload_len;
  hdr->vtable = u8_arr_vtable;
  memset(hdr->data, fill, payload_len);
  return hdr->data;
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

static void alloc_scratch_blocks(size_t num_blocks) {
  size_t count = num_blocks * 2100;
  for (size_t i = 0; i < count; i++) {
    (void)alloc_node(NULL, NULL, (int64_t)i);
  }
}

// 1. SKIP64 obstack-region external root on native stack.
static void test_region_native_stack_root(void) {
  setenv("SK_GC_STRESS", "1", 1);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  test_node_t* volatile kept = alloc_node(NULL, NULL, 111);
  test_node_t* volatile live_local = alloc_node(NULL, NULL, 222);
  alloc_scratch_blocks(33);

  kept = (test_node_t*)SKIP_collect_Obstack_with_value(saved, (void*)kept);
  int64_t after_val = live_local->val;
  int64_t kept_val = kept->val;
  SKIP_destroy_Obstack(saved);
  assert(after_val == 222 && kept_val == 111);
}

// 2. Region exit leaves SKIP_getExn() pointing to freed memory when it matches
//    a returned root.
static void test_region_exn_root_valid(void) {
  setenv("SK_GC_STRESS", "1", 1);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  void* tok = SKIP_gc_region_enter();
  test_node_t* exc = alloc_node(NULL, NULL, 0xCAFE);
  test_save_exn(exc);
  alloc_scratch_blocks(33);

  test_node_t* orig_exc = exc;
  test_node_t* moved_exc = (test_node_t*)SKIP_gc_region_exit_ptr(tok, exc);
  test_node_t* active_exn = (test_node_t*)SKIP_getExn();
  assert(moved_exc == orig_exc && active_exn == moved_exc &&
         active_exn->val == 0xCAFE);
}

// 3. Region exit updates pin entries matching an evacuated root so pinned
//    handles never dangle.
static void test_region_pin_root_updated(void) {
  setenv("SK_GC_STRESS", "1", 1);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  void* tok = SKIP_gc_region_enter();
  test_node_t* obj = alloc_node(NULL, NULL, 0xBEEF);
  SKIP_gc_pin(obj);
  alloc_scratch_blocks(33);

  test_node_t* orig_obj = obj;
  test_node_t* moved_obj = (test_node_t*)SKIP_gc_region_exit_ptr(tok, obj);
  test_node_t* pinned = (test_node_t*)g_gc_heap.pin_inline[0];
  assert(moved_obj != orig_obj && pinned == moved_obj && pinned->val == 0xBEEF);
}

// 4. sk_gc_region_free_detached double-subtracts OLD large objects from
//    old_live_bytes and old_bytes_since_major.
static void test_region_old_large_accounting(void) {
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  char* volatile r0_keep = alloc_large_bytes(1024 * 1024, 0xAA);
  SKIP_gc_collect();
  size_t live_before = SKIP_gc_live_bytes();
  assert(live_before >= 1024 * 1024);

  void* tok = SKIP_gc_region_enter();
  char* volatile r1_large = alloc_large_bytes(1024 * 1024, 0xBB);
  SKIP_gc_collect_minor();
  assert(r1_large[0] == (char)0xBB);
  r1_large = NULL;
  SKIP_gc_region_exit_void(tok);

  size_t live_after = SKIP_gc_live_bytes();
  (void)r0_keep;
  assert(live_after >= 1024 * 1024 && live_after == live_before);
}

// 5. Region evacuation never triggers Major GC when old_bytes_since_major
//    crosses major_threshold.
static void test_region_evac_triggers_major_gc(void) {
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 32 * 1024 * 1024;
  g_gc_heap.nursery_budget = 32 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;
  g_gc_heap.major_min_threshold = 256 * 1024;
  g_gc_heap.major_threshold = 256 * 1024;

  uint64_t major0 = SKIP_gc_major_collections();
  for (int iter = 0; iter < 30; iter++) {
    void* tok = SKIP_gc_region_enter();
    test_node_t* chain = NULL;
    for (int i = 0; i < 4000; i++) {
      chain = alloc_node(chain, NULL, i);
    }
    alloc_scratch_blocks(33);
    test_node_t* res = (test_node_t*)SKIP_gc_region_exit_ptr(tok, chain);
    (void)res;
  }
  uint64_t majors = SKIP_gc_major_collections() - major0;
  assert(majors >= 1 && g_gc_heap.old_bytes_since_major < 1024 * 1024);
}

// 6. 32-bit next_region_id wraparound collides with an open ancestor region.
static void test_region_id_wraparound(void) {
  setenv("SK_GC_STRESS", "1", 1);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  void* tok1 = SKIP_gc_region_enter();
  assert(g_gc_heap.region_stack[1].id == 1);
  char* volatile outer_large = alloc_large_bytes(16384, 0x42);

  g_gc_heap.next_region_id = UINT32_MAX;
  void* tok2 = SKIP_gc_region_enter();
  uint32_t id2 = g_gc_heap.region_stack[2].id;
  (void)alloc_node(NULL, NULL, 1);
  (void)alloc_large_bytes(16384, 0x11);
  SKIP_gc_region_exit_void(tok2);

  int still_present = (sk_gc_find_large_obj((void*)outer_large) != NULL);
  int data_intact = (still_present && outer_large[0] == 0x42);
  SKIP_gc_region_exit_void(tok1);
  assert(id2 != 0 && id2 != 1 && still_present && data_intact);
}

// 7. Pinning > 64 objects via SKIP_gc_pin must not evict earlier roots.
static void test_pin_table_growth(void) {
  setenv("SK_GC_STRESS", "1", 1);
  SKIP_gc_enable();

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

  char* first = alloc_str("critical_first_js_arg");
  SKIP_gc_pin(first);
  for (int i = 0; i < 8; i++) (void)alloc_str("padding_to_next_immix_line");
  for (int i = 0; i < 64; i++) {
    SKIP_gc_pin(alloc_str("other_arg"));
  }
  SKIP_gc_collect();

  int ok = (strcmp(first, "critical_first_js_arg") == 0);
  SKIP_gc_clear_pins();
  SKIP_gc_pop_frame(&frame.hdr);
  assert(ok);
}

// 8. Parallel Major GC must record 4 GiB-aligned class vtables.
__attribute__((noinline)) static test_node_t* setup_par_mark_vt4g(
    void** vt4g, uint32_t* out_vt4g_after_par) {
  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(test_node_t));
  *(void**)mem = vt4g;
  test_node_t* target = (test_node_t*)(mem + sizeof(void*));
  target->a = NULL;
  target->b = NULL;
  target->val = 0x7777;
  alloc_scratch_blocks(2);

  test_node_t* volatile head = target;
  target = NULL;
  mem = NULL;
  for (int i = 0; i < 600; i++) {
    head = alloc_node(head, NULL, i);
  }
  test_node_t* volatile blocks_keep = NULL;
  for (int b = 0; b < 520; b++) {
    blocks_keep = alloc_node(blocks_keep, NULL, b);
    alloc_scratch_blocks(1);
  }
  assert(g_gc_heap.block_set_len >= 512);

  SKIP_gc_collect();
  *out_vt4g_after_par = g_gc_heap.vt_4g_count;

  test_node_t* cur = head;
  for (int i = 0; i < 600; i++) cur = (test_node_t*)cur->a;
  assert(cur->val == 0x7777);
  return cur;
}

__attribute__((noinline)) static void clobber_stack_frame(void) {
  volatile uint64_t wipe[256];
  for (int i = 0; i < 256; i++) wipe[i] = 0;
}

static void test_par_mark_records_vt4g(void) {
  setenv("SK_GC_THREADS", "2", 1);
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 128 * 1024 * 1024;
  g_gc_heap.nursery_budget = 128 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  void* vt_page = MAP_FAILED;
  for (uintptr_t hint = 0x400000000ULL; hint <= 0x4000000000ULL;
       hint += 0x100000000ULL) {
    void* p = mmap((void*)hint, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p != MAP_FAILED && ((uint32_t)(uintptr_t)p) == 0) {
      vt_page = p;
      break;
    }
    if (p != MAP_FAILED) munmap(p, 4096);
  }
  if (vt_page == MAP_FAILED) return;

  void** vt4g = (void**)vt_page;
  vt4g[0] = NULL;
  vt4g[1] = &node_ty;

  uint32_t vt4g_after_par = 99;
  test_node_t* volatile only_target =
      setup_par_mark_vt4g(vt4g, &vt4g_after_par);
  clobber_stack_frame();

  g_gc_heap.stress_mode = 1;
  SKIP_gc_collect();

  int swept = (sk_gc_find_block((void*)only_target) == NULL);
  int64_t val = swept ? 0 : only_target->val;
  munmap(vt_page, 4096);
  assert(vt4g_after_par >= 1 && !swept && val == 0x7777);
}

// 9. Nested SKIP_new_Obstack() inside a @gc region must not leak
//    sk_gc_region_depth.
static void test_gc_with_region_depth_no_leak(void) {
  SKIP_gc_enable();
  int before = sk_gc_region_depth;
  for (int i = 0; i < 100; i++) {
    void* tok = SKIP_gc_region_enter();
    (void)SKIP_new_Obstack();
    SKIP_gc_region_exit_void(tok);
  }
  int after = sk_gc_region_depth;
  assert(after == before);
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
} worker_obstack_hook_arg_t;

static void* worker_obstack_hook_entry(void* raw) {
  worker_obstack_hook_arg_t* arg = (worker_obstack_hook_arg_t*)raw;
  sk_gc_set_parent_heap(arg->parent_gc);
  SKIP_gc_worker_enable();

  arg->enabled_during = sk_obstack_gc_enabled();

  const char* msg = "worker_obstack_hook_string";
  char* s = sk_string_create(msg, (uint32_t)strlen(msg));
  test_node_t* orig = alloc_node(s, NULL, 777);
  test_node_t* clone =
      (test_node_t*)SKIP_Obstack_shallowClone(sizeof(test_node_t), (char*)orig);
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

// 10. Worker thread obstack GC hooks must be wired in SKIP_gc_worker_enable()
//     and cleared in SKIP_gc_worker_detach().
static void test_worker_obstack_gc_hooks(void) {
  SKIP_gc_enable();
  worker_obstack_hook_arg_t arg = {
      .parent_gc = sk_gc_get_current_heap(),
  };
  pthread_t tid;
  assert(pthread_create(&tid, NULL, worker_obstack_hook_entry, &arg) == 0);
  assert(pthread_join(tid, NULL) == 0);
  assert(arg.enabled_during == 1);
  assert(arg.enabled_after == 0);
  assert(arg.str_owned_by_worker == 1);
  assert(arg.clone_owned_by_worker == 1);
  assert(arg.obstack_untouched == 1);
  assert(arg.detached != NULL && arg.root != NULL);

  test_node_t* root =
      (test_node_t*)SKIP_gc_worker_transfer(arg.detached, arg.root);
  SKIP_gc_worker_release(arg.detached);

  SKIP_gc_pin(root);
  SKIP_gc_collect();
  assert(sk_gc_owns_ptr(root) == 1);
  assert(root->val == 888);
  test_node_t* clone = (test_node_t*)root->a;
  char* str = (char*)root->b;
  assert(sk_gc_owns_ptr(clone) == 1);
  assert(sk_gc_owns_ptr(str) == 1);
  assert((void*)clone != arg.orig_clone);
  assert((void*)str != arg.orig_str);
  assert(clone->val == 777);
  assert((char*)clone->a == str);
  assert(strcmp(str, "worker_obstack_hook_string") == 0);
  SKIP_gc_clear_pins();
}

typedef struct {
  const void* parent_gc;
  void** vt4g;
  void* detached;
  test_node_t* root;
} worker_vt4g_arg_t;

static void* worker_vt4g_entry(void* raw) {
  worker_vt4g_arg_t* arg = (worker_vt4g_arg_t*)raw;
  sk_gc_set_parent_heap(arg->parent_gc);
  SKIP_gc_worker_enable();

  char* mem = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(test_node_t));
  *(void**)mem = arg->vt4g;
  test_node_t* n = (test_node_t*)(mem + sizeof(void*));
  n->a = NULL;
  n->b = NULL;
  n->val = 0x5678;

  arg->root = n;
  arg->detached = SKIP_gc_worker_detach();
  sk_gc_set_parent_heap(NULL);
  return NULL;
}

// 11. SKIP_gc_worker_transfer() must record 4 GiB-aligned class vtables in the
//     parent heap so conservative stack scanning retains transferred objects.
static void test_worker_transfer_records_vt4g(void) {
  setenv("SK_GC_STRESS", "1", 1);
  SKIP_gc_enable();

  void* vt_page = MAP_FAILED;
  for (uintptr_t hint = 0x400000000ULL; hint <= 0x4000000000ULL;
       hint += 0x100000000ULL) {
    void* p = mmap((void*)hint, 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p != MAP_FAILED && ((uint32_t)(uintptr_t)p) == 0) {
      vt_page = p;
      break;
    }
    if (p != MAP_FAILED) munmap(p, 4096);
  }
  if (vt_page == MAP_FAILED) return;

  void** vt4g = (void**)vt_page;
  vt4g[0] = NULL;
  vt4g[1] = &node_ty;

  worker_vt4g_arg_t arg = {
      .parent_gc = sk_gc_get_current_heap(),
      .vt4g = vt4g,
  };
  pthread_t tid;
  assert(pthread_create(&tid, NULL, worker_vt4g_entry, &arg) == 0);
  assert(pthread_join(tid, NULL) == 0);

  test_node_t* volatile transferred =
      (test_node_t*)SKIP_gc_worker_transfer(arg.detached, arg.root);
  SKIP_gc_worker_release(arg.detached);

  SKIP_gc_collect();

  int swept = (sk_gc_find_block((void*)transferred) == NULL);
  int64_t val = swept ? 0 : transferred->val;
  munmap(vt_page, 4096);
  assert(g_gc_heap.vt_4g_count >= 1 && !swept && val == 0x5678);
}

static void* worker_detach_reset_entry(void* raw) {
  const void* parent_gc = raw;
  for (int round = 0; round < 4; round++) {
    sk_gc_set_parent_heap(parent_gc);
    SKIP_gc_worker_enable();
    assert(sk_obstack_gc_enabled() == 1);
    assert(sk_gc_stack_top == NULL);

    // Simulate an unwound shadow-stack frame and open regions before detach.
    union {
      sk_gc_frame_t hdr;
      struct {
        sk_gc_frame_t* prev;
        uint32_t count;
        uint32_t reserved;
        void* roots[1];
      } body;
    } frame;
    frame.body.roots[0] = NULL;
    SKIP_gc_push_frame(&frame.hdr, 1);
    (void)SKIP_new_Obstack();
    (void)SKIP_gc_region_enter();

    char* s = sk_string_create("worker_reuse_str", 16);
    assert(sk_gc_owns_ptr(s) == 1);

    void* det = SKIP_gc_worker_detach();
    assert(sk_gc_stack_top == NULL);
    assert(sk_obstack_gc_enabled() == 0);
    assert(page == NULL);
    SKIP_gc_worker_release(det);
    sk_gc_set_parent_heap(NULL);
  }

  // After detach, obstack APIs must cleanly fall back to thread-local obstack.
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  char* post = sk_string_create("post_detach_obstack", 19);
  assert(strcmp(post, "post_detach_obstack") == 0);
  assert(page != NULL);
  SKIP_destroy_Obstack(saved);
  return NULL;
}

// 12. SKIP_gc_worker_detach() must clear sk_gc_stack_top and leave worker
//     threads clean for reuse or post-detach obstack fallback.
static void test_worker_detach_clears_stack_top_and_reuse(void) {
  setenv("SK_GC_STRESS", "1", 1);
  setenv("SK_GC_VERIFY_WB", "1", 1);
  SKIP_gc_enable();
  pthread_t tid;
  assert(pthread_create(&tid, NULL, worker_detach_reset_entry,
                        (void*)sk_gc_get_current_heap()) == 0);
  assert(pthread_join(tid, NULL) == 0);
}

typedef struct {
  const void* parent_gc;
  test_node_t* parent_node;
  void* detached;
  void* root;
} worker_wb_stress_arg_t;

static void* worker_wb_stress_entry(void* raw) {
  worker_wb_stress_arg_t* arg = (worker_wb_stress_arg_t*)raw;
  sk_gc_set_parent_heap(arg->parent_gc);
  SKIP_gc_worker_enable();

  // Exercise worker obstack region evacuation with strings allocated via
  // sk_string_create -> SKIP_Obstack_alloc.
  sk_saved_obstack_t* rtok = SKIP_new_Obstack();
  char* reg_str = sk_string_create("survives_worker_region", 22);
  test_node_t* reg_node = alloc_node(reg_str, arg->parent_node, 1111);
  alloc_scratch_blocks(36);
  reg_node = (test_node_t*)SKIP_destroy_Obstack_with_value(rtok, reg_node);
  assert(sk_gc_owns_ptr(reg_node) == 1);
  assert(sk_gc_owns_ptr(reg_node->a) == 1);
  assert(strcmp((char*)reg_node->a, "survives_worker_region") == 0);

  // Edge-length strings (0, 1, 7, 20000 bytes) via sk_string_create.
  char* s0 = sk_string_create("", 0);
  char* s1 = sk_string_create("a", 1);
  char* s7 = sk_string_create("1234567", 7);
  char* big_buf = (char*)malloc(20000);
  assert(big_buf != NULL);
  memset(big_buf, 'Z', 20000);
  char* sbig = sk_string_create(big_buf, 20000);
  free(big_buf);

  test_node_t* n_orig = alloc_node(s0, sbig, 555);
  test_node_t* n_clone = (test_node_t*)SKIP_Obstack_shallowClone(
      sizeof(test_node_t), (char*)n_orig);

  // Large ref array (> 8 KiB) forcing parent minor/major GCs mid-transfer
  // under SK_GC_STRESS=1 + SK_GC_VERIFY_WB=1.
  uint32_t arr_len = 2500;
  void** arr = alloc_ref_array(arr_len);
  test_node_t* prev = reg_node;
  for (uint32_t i = 0; i < arr_len; i++) {
    void* leaf = (i % 4 == 0)   ? (void*)s0
                 : (i % 4 == 1) ? (void*)s1
                 : (i % 4 == 2) ? (void*)s7
                                : (void*)sbig;
    test_node_t* cur = alloc_node(prev, leaf, (int64_t)i);
    if (i == 0) {
      cur->a = n_clone;
    } else if (i == 1) {
      cur->a = arg->parent_node;
    }
    arr[i] = cur;
    prev = cur;
  }
  ((test_node_t*)arr[arr_len - 1])->a = arr;
  SKIP_gc_write_barrier(arr[arr_len - 1], arr);

  arg->root = arr;
  arg->detached = SKIP_gc_worker_detach();
  assert(sk_obstack_gc_enabled() == 0);
  assert(page == NULL);
  sk_gc_set_parent_heap(NULL);
  return NULL;
}

// 13. Stress SKIP_gc_worker_transfer() + write-barrier fast path under
//     SK_GC_STRESS=1 and SK_GC_VERIFY_WB=1, including transfer inside an
//     active parent @gc region followed by region evacuation.
static void test_worker_transfer_stress_wb_verify(void) {
  setenv("SK_GC_STRESS", "1", 1);
  setenv("SK_GC_VERIFY_WB", "1", 1);
  SKIP_gc_enable();

  test_node_t* parent_node =
      alloc_node(sk_string_create("parent_ok", 9), NULL, 9999);
  SKIP_gc_pin(parent_node);
  SKIP_gc_collect();

  void* tok = SKIP_gc_region_enter();
  alloc_scratch_blocks(36);

  worker_wb_stress_arg_t arg = {
      .parent_gc = sk_gc_get_current_heap(),
      .parent_node = parent_node,
  };
  pthread_t tid;
  assert(pthread_create(&tid, NULL, worker_wb_stress_entry, &arg) == 0);
  assert(pthread_join(tid, NULL) == 0);

  void** arr = (void**)SKIP_gc_worker_transfer(arg.detached, arg.root);
  SKIP_gc_worker_release(arg.detached);

  arr = (void**)SKIP_gc_region_exit_ptr(tok, arr);
  SKIP_gc_pin(arr);
  alloc_scratch_blocks(2);
  SKIP_gc_collect();

  assert(sk_gc_owns_ptr(arr) == 1);
  test_node_t* n0 = (test_node_t*)arr[0];
  test_node_t* n_clone = (test_node_t*)n0->a;
  assert(n_clone->val == 555);
  assert(strcmp((char*)n_clone->a, "") == 0);
  assert(get_sk_string((char*)n_clone->b)->size == 20000);
  assert(((char*)n_clone->b)[19999] == 'Z');
  assert(n0->b == n_clone->a);
  assert(((test_node_t*)arr[3])->b == n_clone->b);
  assert(((test_node_t*)arr[1])->a == parent_node);
  assert(((test_node_t*)arr[2499])->a == arr);
  SKIP_gc_clear_pins();
}

// 14. sk_gc_copy_forward_obj must reject objects whose rounded `alloc_sz`
//     extends past the 64 KiB block end (so sk_gc_copy_obj_bytes never
//     overreads) and must preserve exact payload bytes across all small/medium
//     sizes (0..80 B).
static void test_copy_forward_bounds_and_sizes(void) {
  SKIP_gc_enable();
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;

  // Allocate an OLD holder node first (promoted via minor GC).
  test_node_t* holder = alloc_node(NULL, NULL, 0);
  SKIP_gc_pin(holder);
  SKIP_gc_collect_minor();

  // Verify small/medium byte arrays across all sizes 0..80 survive evacuation
  // with byte-for-byte identical contents.
  test_node_t* list = NULL;
  for (size_t len = 0; len <= 80; len++) {
    size_t total = offsetof(sk_array_t, data) + len;
    char* mem = SKIP_gc_alloc_noscan(total);
    sk_array_t* arr = (sk_array_t*)mem;
    arr->length = (uint32_t)len;
    arr->vtable = u8_arr_vtable;
    for (size_t j = 0; j < len; j++) {
      arr->data[j] = (char)((len * 31 + j * 7 + 1) & 0xFF);
    }
    list = alloc_node(arr->data, list, (int64_t)len);
  }
  holder->a = list;
  SKIP_gc_write_barrier(holder, list);
  list = NULL;
  SKIP_gc_collect_minor();

  test_node_t* cur = (test_node_t*)holder->a;
  for (int len = 80; len >= 0; len--) {
    assert(cur != NULL && cur->val == len);
    char* data = (char*)cur->a;
    assert(skip_array_len(data) == (uint32_t)len);
    for (int j = 0; j < len; j++) {
      assert((uint8_t)data[j] == (uint8_t)((len * 31 + j * 7 + 1) & 0xFF));
    }
    cur = (test_node_t*)cur->b;
  }
  assert(cur == NULL);

  // Craft a misaligned string 28 bytes before the end of a fresh block with
  // total_bytes = 26 (fits) but rounded alloc_sz = 32 (would overread 4 bytes
  // past block end). sk_gc_copy_forward_obj must reject it without copying.
  sk_gc_block_t* blk = sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  uintptr_t base = (uintptr_t)blk;
  char* mem = (char*)(base + SK_GC_BLOCK_SIZE - 28);
  sk_string_t* s = (sk_string_t*)mem;
  s->size = 17;  // total_bytes = 8 + 17 + 1 = 26, alloc_sz = 32 > 28
  s->hash = 0x80000002u;
  sk_gc_mark_stack_t scan_q = {NULL, 0, 0};
  sk_gc_mark_stack_init(&scan_q, 16);
  size_t out_sz = 999;
  char* res = sk_gc_copy_forward_obj(&scan_q, s->data, base,
                                     &g_gc_heap.region_stack[0], &out_sz);
  assert(res == s->data && out_sz == 0);
  sk_gc_mark_stack_free(&scan_q);
  SKIP_gc_clear_pins();
}

// 15. Removing the last block or large object must reset block_min/max_addr
//     and large_min/max_addr to 0 so range pre-filters never retain stale
//     bounds.
static void test_empty_set_resets_addr_bounds(void) {
  SKIP_gc_enable();
  sk_gc_frame_t empty_frame;
  memset(&empty_frame, 0, sizeof(empty_frame));
  SKIP_gc_push_frame(&empty_frame, 0);
  (void)alloc_large_bytes(16384, 0x5A);
  assert(g_gc_heap.large_set_len == 1 && g_gc_heap.large_min_addr != 0 &&
         g_gc_heap.large_max_addr > g_gc_heap.large_min_addr);
  SKIP_gc_collect();
  SKIP_gc_pop_frame(&empty_frame);
  assert(g_gc_heap.large_set_len == 0);
  assert(g_gc_heap.large_min_addr == 0 && g_gc_heap.large_max_addr == 0);
}

// 16. Parallel major GC (>= 512 blocks, gc_threads = 4) must preserve all
//     reachable objects across:
//     (a) a deep linear chain (> bfs_budget = 1024, frontier_n == 1),
//     (b) a narrow multi-branch tree (2 <= frontier_n < nt * 16), and
//     (c) > 1024 pinned roots (n_roots > bfs_budget),
//     while sweeping unreferenced filler blocks.
static void test_par_major_frontier_edge_cases(void) {
  SKIP_gc_enable();
  g_gc_heap.gc_threads = 4;
  g_gc_heap.min_nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.nursery_budget = 64 * 1024 * 1024;
  g_gc_heap.fixed_nursery = 1;
  g_gc_heap.stress_mode = 1;
  sk_gc_frame_t empty_frame;
  memset(&empty_frame, 0, sizeof(empty_frame));
  SKIP_gc_push_frame(&empty_frame, 0);

  // (a) Deep 2500-node linear chain rooted via pin table.
  test_node_t* chain = NULL;
  for (int i = 0; i < 2500; i++) {
    chain = alloc_node(chain, NULL, 10000 + i);
  }
  SKIP_gc_pin(chain);
  chain = NULL;

  // Push >= 512 unreferenced filler blocks so parallel major GC activates.
  for (int i = 0; i < 540; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  assert(g_gc_heap.block_set_len >= 512);
  SKIP_gc_collect();

  // Verify entire 2500-node chain survived and dead filler blocks were swept.
  test_node_t* cur = (test_node_t*)*sk_gc_pin_slot(0);
  for (int i = 2499; i >= 0; i--) {
    assert(cur != NULL && cur->val == 10000 + i);
    cur = (test_node_t*)cur->a;
  }
  assert(cur == NULL);
  assert(g_gc_heap.block_set_len < 32);

  // (b) Narrow 8-branch tree (8 deep chains of 300 nodes each) + (c) 1200
  //     pinned roots (> bfs_budget = 1024).
  SKIP_gc_clear_pins();
  test_node_t* branches[8];
  for (int b = 0; b < 8; b++) {
    test_node_t* head = NULL;
    for (int i = 0; i < 300; i++) {
      head = alloc_node(head, NULL, (int64_t)(b * 1000 + i));
    }
    branches[b] = head;
  }
  // Build a binary hub over the 8 branches so BFS reaches all 8 branches.
  test_node_t* p0 = alloc_node(branches[0], branches[1], -1);
  test_node_t* p1 = alloc_node(branches[2], branches[3], -2);
  test_node_t* p2 = alloc_node(branches[4], branches[5], -3);
  test_node_t* p3 = alloc_node(branches[6], branches[7], -4);
  test_node_t* q0 = alloc_node(p0, p1, -5);
  test_node_t* q1 = alloc_node(p2, p3, -6);
  test_node_t* hub = alloc_node(q0, q1, -7);
  SKIP_gc_pin(hub);
  for (int i = 0; i < 1200; i++) {
    test_node_t* leaf = alloc_node(NULL, NULL, 50000 + i);
    SKIP_gc_pin(leaf);
  }
  for (int i = 0; i < 540; i++) {
    (void)sk_gc_obtain_fresh_block(SK_GC_KIND_NOSCAN);
  }
  assert(g_gc_heap.block_set_len >= 512);
  SKIP_gc_collect();

  // Verify all 1200 pinned roots survived.
  for (int i = 0; i < 1200; i++) {
    test_node_t* leaf = (test_node_t*)*sk_gc_pin_slot((size_t)(1 + i));
    assert(leaf != NULL && leaf->val == 50000 + i);
  }
  // Verify all 8 deep branches survived.
  test_node_t* h = (test_node_t*)*sk_gc_pin_slot(0);
  assert(h != NULL && h->val == -7);
  test_node_t* qs[2] = {(test_node_t*)h->a, (test_node_t*)h->b};
  test_node_t* ps[4] = {(test_node_t*)qs[0]->a, (test_node_t*)qs[0]->b,
                        (test_node_t*)qs[1]->a, (test_node_t*)qs[1]->b};
  for (int b = 0; b < 8; b++) {
    test_node_t* c =
        (test_node_t*)((b & 1) == 0 ? ps[b >> 1]->a : ps[b >> 1]->b);
    for (int i = 299; i >= 0; i--) {
      assert(c != NULL && c->val == b * 1000 + i);
      c = (test_node_t*)c->a;
    }
    assert(c == NULL);
  }
  assert(g_gc_heap.block_set_len < 64);
  SKIP_gc_clear_pins();
  SKIP_gc_pop_frame(&empty_frame);
}

static void run_isolated(const char* name, void (*fn)(void)) {
  fflush(stdout);
  fflush(stderr);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    fn();
    _exit(0);
  }
  int status = 0;
  pid_t w = waitpid(pid, &status, 0);
  assert(w == pid);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    fprintf(stderr, "FAIL: %s (status=%d)\n", name, status);
    exit(1);
  }
}

int main(void) {
  run_isolated("test_region_native_stack_root", test_region_native_stack_root);
  run_isolated("test_region_exn_root_valid", test_region_exn_root_valid);
  run_isolated("test_region_pin_root_updated", test_region_pin_root_updated);
  run_isolated("test_region_old_large_accounting",
               test_region_old_large_accounting);
  run_isolated("test_region_evac_triggers_major_gc",
               test_region_evac_triggers_major_gc);
  run_isolated("test_region_id_wraparound", test_region_id_wraparound);
  run_isolated("test_pin_table_growth", test_pin_table_growth);
  run_isolated("test_par_mark_records_vt4g", test_par_mark_records_vt4g);
  run_isolated("test_gc_with_region_depth_no_leak",
               test_gc_with_region_depth_no_leak);
  run_isolated("test_worker_obstack_gc_hooks", test_worker_obstack_gc_hooks);
  run_isolated("test_worker_transfer_records_vt4g",
               test_worker_transfer_records_vt4g);
  run_isolated("test_worker_detach_clears_stack_top_and_reuse",
               test_worker_detach_clears_stack_top_and_reuse);
  run_isolated("test_worker_transfer_stress_wb_verify",
               test_worker_transfer_stress_wb_verify);
  run_isolated("test_copy_forward_bounds_and_sizes",
               test_copy_forward_bounds_and_sizes);
  run_isolated("test_empty_set_resets_addr_bounds",
               test_empty_set_resets_addr_bounds);
  run_isolated("test_par_major_frontier_edge_cases",
               test_par_major_frontier_edge_cases);
  printf("GC native edge-case checks: OK (16 cases)\n");
  return 0;
}
