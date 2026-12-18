// Standalone regression test for deferred persistent heap opening
// (`sk_open_persistent_heap`, `SKIP_intern_const`, `SKIP_register_const_slot`,
// bootstrap graph + `.blobs` deep copying in `SKIP_intern_shared`, and
// interoperability with the hybrid generational GC).
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../consts.c"
#include "../copy.c"
#include "../gc_heap.c"
#include "../intern.c"
#include "../memory.c"
#include "../obstack.c"
#include "../palloc.c"
#include "../runtime.c"
#include "../runtime_cli_default.c"
#include "../stack.c"

// Minimal stubs required by the included runtime translation units.
void SKIP_invalid_utf8(void) {
  abort();
}
void SKIP_throw_cruntime(int32_t code) {
  _exit(code);
}
void* SKIP_getExn(void) {
  return NULL;
}
void sk_call_external_pointer_destructor(char* p, uint32_t v) {
  (void)p;
  (void)v;
}
char* sk_get_external_pointer(void) {
  return NULL;
}
void sk_free_root(Contexts c) {
  (void)c;
}
void sk_string_set_gc_pin_hooks(void (*push_fn)(void), void (*pop_fn)(void)) {
  (void)push_fn;
  (void)pop_fn;
}
char* sk_string_create(const char* buffer, uint32_t size) {
  size_t total = sizeof(sk_string_t) + size + 1;
  char* mem = SKIP_Obstack_alloc(total);
  sk_string_t* str = (sk_string_t*)mem;
  str->size = size;
  str->hash = 0;
  if (size > 0) memcpy(str->data, buffer, size);
  str->data[size] = '\0';
  return str->data;
}
char* sk_string_create_pinned(const char* buffer, uint32_t size) {
  return sk_string_create(buffer, size);
}
void sk_string_check_c_safe(char* str) {
  (void)str;
}

// Two-pointer SCAN class (lives in `ginfo` graph mapping).
typedef struct {
  void* left;
  void* right;
} test_pair_t;

static struct {
  SKIP_gc_type_t hdr;
  SkipInt refMask[1];
} pair_gc_type_storage = {
    .hdr =
        {
            .m_refsHintMask = 1,
            .m_kind = 0,
            .m_unused_tilesPerMask = 0,
            .m_hasName = 0,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_unused_internedMetadataByteSize = 2 * sizeof(void*),
            .m_userByteSize = sizeof(test_pair_t),
            .m_typeIdentity = 1,
        },
    .refMask = {0x3},
};

static void* pair_vtable_slots[2] = {NULL, &pair_gc_type_storage.hdr};

// Pure scalar NOSCAN class (lives in companion `.blobs` mapping).
typedef struct {
  int64_t a;
  int64_t b;
} test_noscan_t;

static SKIP_gc_type_t noscan_gc_type_storage = {
    .m_refsHintMask = 0,
    .m_kind = 0,
    .m_unused_tilesPerMask = 0,
    .m_hasName = 0,
    .m_uninternedMetadataByteSize = sizeof(void*),
    .m_unused_internedMetadataByteSize = 2 * sizeof(void*),
    .m_userByteSize = sizeof(test_noscan_t),
    .m_typeIdentity = 2,
};

static void* noscan_vtable_slots[2] = {NULL, &noscan_gc_type_storage};

static test_pair_t* make_obstack_pair(void* left, void* right) {
  size_t total = sizeof(void*) + sizeof(test_pair_t);
  char* mem = SKIP_Obstack_alloc(total);
  *(void**)mem = &pair_vtable_slots[0];
  test_pair_t* p = (test_pair_t*)(mem + sizeof(void*));
  p->left = left;
  p->right = right;
  return p;
}

static test_noscan_t* make_obstack_noscan(int64_t a, int64_t b) {
  size_t total = sizeof(void*) + sizeof(test_noscan_t);
  char* mem = SKIP_Obstack_alloc(total);
  *(void**)mem = &noscan_vtable_slots[0];
  test_noscan_t* p = (test_noscan_t*)(mem + sizeof(void*));
  p->a = a;
  p->b = b;
  return p;
}

static test_pair_t* make_gc_pair(void* left, void* right) {
  size_t total = sizeof(void*) + sizeof(test_pair_t);
  char* mem = (char*)SKIP_gc_alloc_scan(total);
  *(void**)mem = &pair_vtable_slots[0];
  test_pair_t* p = (test_pair_t*)(mem + sizeof(void*));
  p->left = left;
  p->right = right;
  return p;
}

uint32_t SKIP_is_string(char* obj) {
  if (obj == NULL) return 0;
  void* vtable = *((void**)obj - 1);
  return vtable != &pair_vtable_slots[0] && vtable != &noscan_vtable_slots[0];
}

uint32_t SKIP_String_byteSize(char* obj) {
  return get_sk_string(obj)->size;
}

SkipInt SKIP_isEq(char* obj1, char* obj2) {
  if (obj1 == obj2) return 0;
  if (obj1 == NULL || obj2 == NULL) return 1;
  uint32_t is_str1 = SKIP_is_string(obj1);
  uint32_t is_str2 = SKIP_is_string(obj2);
  if (is_str1 != is_str2) return 1;
  if (!is_str1) {
    void* vt1 = *((void**)obj1 - 1);
    void* vt2 = *((void**)obj2 - 1);
    if (vt1 != vt2) return 1;
    if (vt1 == &noscan_vtable_slots[0]) {
      test_noscan_t* n1 = (test_noscan_t*)obj1;
      test_noscan_t* n2 = (test_noscan_t*)obj2;
      return (n1->a == n2->a && n1->b == n2->b) ? 0 : 1;
    }
    test_pair_t* p1 = (test_pair_t*)obj1;
    test_pair_t* p2 = (test_pair_t*)obj2;
    return SKIP_isEq((char*)p1->left, (char*)p2->left) == 0 &&
                   SKIP_isEq((char*)p1->right, (char*)p2->right) == 0
               ? 0
               : 1;
  }
  uint32_t s1 = SKIP_String_byteSize(obj1);
  uint32_t s2 = SKIP_String_byteSize(obj2);
  if (s1 != s2) return 1;
  return memcmp(obj1, obj2, s1) == 0 ? 0 : 1;
}

static char* make_obstack_string(const char* s) {
  uint32_t len = (uint32_t)strlen(s);
  size_t total = sk_string_header_size + len + 1;
  char* mem = SKIP_Obstack_alloc(total);
  char* data = mem + sk_string_header_size;
  sk_string_t* hdr = get_sk_string(data);
  hdr->size = len;
  hdr->hash = 2;  // Tag as string (matches sk_string_alloc).
  memcpy(data, s, len + 1);
  return data;
}

static int in_current_persistent_heap(void* ptr) {
  return !sk_is_static(ptr);
}

static int run_in_child(void (*fn)(const char*), const char* path) {
  pid_t pid = fork();
  if (pid == 0) {
    fn(path);
    _exit(0);
  }
  int status = 0;
  if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
    return -1;
  }
  return WEXITSTATUS(status);
}

static void child_create_and_persist(const char* path) {
  volatile uintptr_t stack_anchor = 0;
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  void* slot3 = NULL;
  void* slot4 = NULL;
  void* slot5 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-alpha"), &slot1);
  // Test reordered legacy SKIP_register_const_slot (two SKIP_intern calls
  // before their two stores/registrations, as happens in multi-slot consts).
  slot2 = SKIP_intern(make_obstack_string("const-beta-longer-string"));
  slot3 = SKIP_intern(make_obstack_string("const-gamma"));
  SKIP_register_const_slot(&slot2);
  SKIP_register_const_slot(&slot3);
  // Cross-constant sharing: slot4 references slot1 twice (graph -> blobs).
  slot4 = SKIP_intern_const(make_obstack_pair(slot1, slot1), &slot4);
  // Pure noscan constant living in companion `.blobs` mapping.
  slot5 = SKIP_intern_const(make_obstack_noscan(17, 42), &slot5);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  // Enable hybrid GC after startup const init (matching SKIP_initializeSkip).
  SKIP_gc_enable();
  g_gc_heap.stack_high = (uintptr_t)&stack_anchor;

  assert(sk_is_nofile_mode());
  void* old_slot1 = slot1;
  void* old_slot2 = slot2;
  void* old_slot3 = slot3;
  void* old_slot4 = slot4;
  void* old_slot5 = slot5;
  // Simulate pre-open references into both anonymous graph and blobs heaps.
  void* cli_str_ref = old_slot1;
  void* cli_noscan_ref = old_slot5;
  void* cli_pair_ref = old_slot4;

  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
  assert(!sk_is_nofile_mode());
  // Unused VA tails of both 4 MiB anonymous bootstrap heaps must be munmap'd.
  assert(sk_bootstrap_va_len > 0 && sk_bootstrap_va_len < 4 * 1024 * 1024);
  assert(sk_bootstrap_blobs_va_len > 0 &&
         sk_bootstrap_blobs_va_len < 4 * 1024 * 1024);

  // All const global slots must now point into the persistent mapping, and
  // cross-constant sharing between slot4 and slot1 must be preserved.
  assert(slot1 != old_slot1);
  assert(slot2 != old_slot2);
  assert(slot3 != old_slot3);
  assert(slot4 != old_slot4);
  assert(slot5 != old_slot5);
  assert(in_current_persistent_heap(slot1));
  assert(in_current_persistent_heap(slot2));
  assert(in_current_persistent_heap(slot3));
  assert(in_current_persistent_heap(slot4));
  assert(in_current_persistent_heap(slot5));
  assert(sk_is_blob_ptr(slot1));
  assert(sk_is_blob_ptr(slot5));
  assert(!sk_is_blob_ptr(slot4));
  assert(strcmp((char*)slot1, "const-alpha") == 0);
  assert(strcmp((char*)slot2, "const-beta-longer-string") == 0);
  assert(strcmp((char*)slot3, "const-gamma") == 0);
  test_pair_t* shared_const = (test_pair_t*)slot4;
  assert(shared_const->left == slot1);
  assert(shared_const->right == slot1);
  assert(sk_get_ref_count(slot1) == 3);
  test_noscan_t* noscan_const = (test_noscan_t*)slot5;
  assert(noscan_const->a == 17 && noscan_const->b == 42);

  // Verify direct interning of a read-only bootstrap `.blobs` noscan object
  // works even when nbr_pages == 0 and GC is active (regression check for
  // SKIP_intern_shared early-return guards).
  sk_global_lock();
  test_noscan_t* copied_noscan =
      (test_noscan_t*)SKIP_intern_shared(cli_noscan_ref);
  sk_global_unlock();
  assert(copied_noscan != cli_noscan_ref);
  assert(in_current_persistent_heap(copied_noscan));
  assert(sk_is_blob_ptr(copied_noscan));
  assert(copied_noscan->a == 17 && copied_noscan->b == 42);

  // Build a GC-heap pair referencing the read-only bootstrap pair and string,
  // run minor + major GC (bootstrap pointers must stay valid and ignored by
  // GC), then intern the GC graph into the persistent file.
  volatile test_pair_t* gc_pair = make_gc_pair(cli_pair_ref, cli_pair_ref);
  volatile test_pair_t* gc_wrap = make_gc_pair((void*)gc_pair, cli_str_ref);
  SKIP_gc_collect_minor();
  SKIP_gc_collect();
  assert(strcmp((char*)cli_str_ref, "const-alpha") == 0);

  sk_global_lock();
  test_pair_t* persisted_wrap =
      (test_pair_t*)SKIP_intern_shared((void*)gc_wrap);
  sk_global_unlock();
  assert(in_current_persistent_heap(persisted_wrap));
  // Deduplicated string in `.blobs` resolves directly to `slot1`.
  assert(persisted_wrap->right == slot1);
  test_pair_t* persisted_pair = (test_pair_t*)persisted_wrap->left;
  assert(in_current_persistent_heap(persisted_pair));
  // DAG sharing of the read-only bootstrap `cli_pair_ref` preserved via ro_fwd
  // without mutating PROT_READ bootstrap pages.
  assert(persisted_pair->left != cli_pair_ref);
  assert(persisted_pair->left == persisted_pair->right);
  assert(in_current_persistent_heap(persisted_pair->left));
  assert(sk_get_ref_count(persisted_pair->left) == 2);
  test_pair_t* inner = (test_pair_t*)persisted_pair->left;
  assert(inner->left == slot1 && inner->right == slot1);

  // Stash it in ginfo->contexts so the reload child verifies cross-process
  // persistence without the anonymous bootstrap heaps existing.
  sk_contexts_set((Contexts)persisted_wrap);
}

static void child_reload_and_verify(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  void* slot3 = NULL;
  void* slot4 = NULL;
  void* slot5 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-alpha"), &slot1);
  slot2 = SKIP_intern(make_obstack_string("const-beta-longer-string"));
  slot3 = SKIP_intern(make_obstack_string("const-gamma"));
  SKIP_register_const_slot(&slot2);
  SKIP_register_const_slot(&slot3);
  slot4 = SKIP_intern_const(make_obstack_pair(slot1, slot1), &slot4);
  slot5 = SKIP_intern_const(make_obstack_noscan(17, 42), &slot5);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  void* old_slot1 = slot1;
  void* old_slot2 = slot2;
  void* old_slot3 = slot3;
  void* old_slot4 = slot4;
  void* old_slot5 = slot5;

  sk_open_persistent_heap(path, 0, 0);
  assert(!sk_is_nofile_mode());
  assert(slot1 != old_slot1);
  assert(slot2 != old_slot2);
  assert(slot3 != old_slot3);
  assert(slot4 != old_slot4);
  assert(slot5 != old_slot5);
  assert(in_current_persistent_heap(slot1));
  assert(in_current_persistent_heap(slot2));
  assert(in_current_persistent_heap(slot3));
  assert(in_current_persistent_heap(slot4));
  assert(in_current_persistent_heap(slot5));
  assert(strcmp((char*)slot1, "const-alpha") == 0);
  assert(strcmp((char*)slot2, "const-beta-longer-string") == 0);
  assert(strcmp((char*)slot3, "const-gamma") == 0);
  test_pair_t* shared_const = (test_pair_t*)slot4;
  assert(shared_const->left == slot1);
  assert(shared_const->right == slot1);
  test_noscan_t* noscan_const = (test_noscan_t*)slot5;
  assert(noscan_const->a == 17 && noscan_const->b == 42);

  test_pair_t* loaded_wrap = (test_pair_t*)SKIP_contexts_get();
  assert(loaded_wrap != NULL);
  assert(in_current_persistent_heap(loaded_wrap));
  assert(loaded_wrap->right == slot1);
  test_pair_t* loaded_pair = (test_pair_t*)loaded_wrap->left;
  assert(in_current_persistent_heap(loaded_pair));
  assert(loaded_pair->left == loaded_pair->right);
  test_pair_t* inner = (test_pair_t*)loaded_pair->left;
  assert(inner->left == slot1 && inner->right == slot1);
}

static void child_changing_const_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  void* slot3 = NULL;
  void* slot4 = NULL;
  void* slot5 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-alpha"), &slot1);
  // Diverge on slot #2 (after matching slot #1) to verify two-pass validation.
  slot2 = SKIP_intern(make_obstack_string("const-DIFFERENT"));
  slot3 = SKIP_intern(make_obstack_string("const-gamma"));
  SKIP_register_const_slot(&slot2);
  SKIP_register_const_slot(&slot3);
  slot4 = SKIP_intern_const(make_obstack_pair(slot1, slot1), &slot4);
  slot5 = SKIP_intern_const(make_obstack_noscan(17, 42), &slot5);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  // Must exit cleanly with ERROR_CHANGING_CONST.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_const_count_mismatch_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-alpha"), &slot1);
  slot2 = SKIP_intern(make_obstack_string("const-beta-longer-string"));
  SKIP_register_const_slot(&slot2);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  // File has 5 constants, process has 2 -> must fail with ERROR_MAPPING_MEMORY.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_zero_consts_mismatch_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  // File has 5 constants, process has 0 -> must fail with ERROR_MAPPING_MEMORY.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_double_open_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  void* slot2 = NULL;
  void* slot3 = NULL;
  void* slot4 = NULL;
  void* slot5 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("const-alpha"), &slot1);
  slot2 = SKIP_intern(make_obstack_string("const-beta-longer-string"));
  slot3 = SKIP_intern(make_obstack_string("const-gamma"));
  SKIP_register_const_slot(&slot2);
  SKIP_register_const_slot(&slot3);
  slot4 = SKIP_intern_const(make_obstack_pair(slot1, slot1), &slot4);
  slot5 = SKIP_intern_const(make_obstack_noscan(17, 42), &slot5);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  sk_open_persistent_heap(path, 0, 0);
  // Second call must fail with ERROR_MAPPING_FAILED.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_open_after_context_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  ginfo->contexts = (void*)0x1234;
  // Must fail with ERROR_MAPPING_FAILED.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_named_consts_create(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slotA = NULL;
  void* slotB = NULL;
  slotA = SKIP_intern_named_const_slot(make_obstack_string("named-alpha-value"),
                                       &slotA, 0x1111ULL, 0x2222ULL);
  slotB = SKIP_intern_named_const_slot(make_obstack_pair(slotA, slotA), &slotB,
                                       0x3333ULL, 0x4444ULL);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  sk_open_persistent_heap(path, 1, 8 * 1024 * 1024);
  assert(in_current_persistent_heap(slotA));
  assert(in_current_persistent_heap(slotB));
  test_pair_t* p = (test_pair_t*)slotB;
  assert(p->left == slotA);
  assert(p->right == slotA);

  sk_saved_obstack_t* saved2 = SKIP_new_Obstack();
  void* root = make_obstack_pair(slotA, slotB);
  sk_global_lock();
  ginfo->contexts = SKIP_intern_shared(root);
  sk_global_unlock();
  SKIP_destroy_Obstack(saved2);
}

static void child_named_consts_reload_reordered(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  // Initialize in reversed order and add a brand-new named constant.
  void* slotA = NULL;
  void* slotB = NULL;
  void* slotC = NULL;
  void* tmpA = make_obstack_string("named-alpha-value");
  slotB = SKIP_intern_named_const_slot(make_obstack_pair(tmpA, tmpA), &slotB,
                                       0x3333ULL, 0x4444ULL);
  slotA = SKIP_intern_named_const_slot(tmpA, &slotA, 0x1111ULL, 0x2222ULL);
  slotC = SKIP_intern_named_const_slot(make_obstack_string("named-gamma-new"),
                                       &slotC, 0x5555ULL, 0x6666ULL);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  sk_open_persistent_heap(path, 0, 0);
  assert(in_current_persistent_heap(slotA));
  assert(in_current_persistent_heap(slotB));
  assert(in_current_persistent_heap(slotC));

  test_pair_t* root = (test_pair_t*)ginfo->contexts;
  assert(root != NULL);
  assert(root->left == slotA);
  assert(root->right == slotB);
  assert(strcmp((char*)slotC, "named-gamma-new") == 0);
}

static void child_named_consts_changing_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slotA = NULL;
  slotA =
      SKIP_intern_named_const_slot(make_obstack_string("named-alpha-DIFFERENT"),
                                   &slotA, 0x1111ULL, 0x2222ULL);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  // Must abort init cleanly and exit with ERROR_CHANGING_CONST.
  sk_open_persistent_heap(path, 0, 0);
}

static void child_cse_duplicate_slots_create(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  // Simulate CSE of Intern in ..initializeConst: one SKIP_intern call stored
  // into two distinct global slots and registered twice.
  void* s0 = make_obstack_string("cse-shared");
  void* shared = SKIP_intern(make_obstack_pair(s0, s0));
  void* slot_a = shared;
  void* slot_b = shared;
  SKIP_register_const_slot(&slot_a);
  SKIP_register_const_slot(&slot_b);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  void* old_ptr = shared;
  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
  assert(slot_a != old_ptr);
  assert(slot_b != old_ptr);
  assert(slot_a == slot_b);
  assert(in_current_persistent_heap(slot_a));
  assert(pconsts_count == 1);
}

static void child_cse_duplicate_slots_reload(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* s0 = make_obstack_string("cse-shared");
  void* shared = SKIP_intern(make_obstack_pair(s0, s0));
  void* slot_a = shared;
  void* slot_b = shared;
  SKIP_register_const_slot(&slot_a);
  SKIP_register_const_slot(&slot_b);
  sk_persist_consts();
  SKIP_destroy_Obstack(saved);

  void* old_ptr = shared;
  sk_open_persistent_heap(path, 0, 0);
  assert(slot_a != old_ptr);
  assert(slot_b != old_ptr);
  assert(slot_a == slot_b);
  assert(in_current_persistent_heap(slot_a));
  assert(pconsts_count == 1);
}

static void child_post_persist_intern_named_only(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  // Zero positional constants (named-only, matching reactive backend).
  void* slotN = NULL;
  slotN = SKIP_intern_named_const_slot(make_obstack_string("named-only-val"),
                                       &slotN, 0xaaaaULL, 0xbbbbULL);
  sk_persist_consts();
  assert(pconsts_count == 0);

  // User System.intern() in anonymous mode after sk_persist_consts() must not
  // read (*pconsts)[0] out of bounds or pollute mconsts.
  void* user_interned = SKIP_intern(make_obstack_string("pre-open-user-val"));
  assert(strcmp((char*)user_interned, "pre-open-user-val") == 0);
  SKIP_destroy_Obstack(saved);

  void* old_slotN = slotN;
  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
  assert(slotN != old_slotN);
  assert(in_current_persistent_heap(slotN));
  assert(strcmp((char*)slotN, "named-only-val") == 0);
  assert(pconsts_count == 0);
}

static void child_post_create_intern_oob_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();

  void* slot1 = NULL;
  slot1 = SKIP_intern_const(make_obstack_string("pos-const-1"), &slot1);
  sk_persist_consts();
  assert(pconsts_count == 1);

  // Pre-open user intern in anonymous mode must succeed without affecting
  // startup consts.
  void* pre = SKIP_intern(make_obstack_string("pre-open-pos-user"));
  assert(strcmp((char*)pre, "pre-open-pos-user") == 0);

  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
  assert(pconsts_count == 1);
  // Post-open SKIP_intern must hit pconsts_count >= plen ->
  // ERROR_CHANGING_CONST.
  (void)SKIP_intern(make_obstack_string("post-create-extra"));
  SKIP_destroy_Obstack(saved);
}

static void child_fixed_addr_collision_graph_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  void* blocker = mmap(BOTTOM_ADDR, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  assert(blocker == BOTTOM_ADDR);
  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
}

static void child_fixed_addr_collision_blobs_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  void* blocker = mmap(BLOBS_BOTTOM_ADDR, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  assert(blocker == BLOBS_BOTTOM_ADDR);
  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
}

static void child_neg_capacity_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  SKIP_open_persistent_heap(make_obstack_string(path), 1, -1);
  SKIP_destroy_Obstack(saved);
}

static void child_load_with_capacity_fails(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  SKIP_open_persistent_heap(make_obstack_string(path), 0, 1024);
  SKIP_destroy_Obstack(saved);
}

static void cleanup_paths(const char* path) {
  char blobs[512];
  snprintf(blobs, sizeof(blobs), "%s.blobs", path);
  unlink(path);
  unlink(blobs);
}

static void child_moved_path_create(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_persist_consts();
  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
  char* reported = SKIP_persistent_heap_path();
  assert(SKIP_String_byteSize(reported) == strlen(path));
  assert(memcmp(reported, path, strlen(path)) == 0);
}

static void child_moved_path_reload(const char* path) {
  sk_create_mapping(NULL, 4 * 1024 * 1024);
  sk_persist_consts();
  sk_open_persistent_heap(path, 0, 0);
  char* reported = SKIP_persistent_heap_path();
  assert(SKIP_String_byteSize(reported) == strlen(path));
  assert(memcmp(reported, path, strlen(path)) == 0);
}

static void child_open_before_memory_init(const char* path) {
  sk_open_persistent_heap(path, 1, 2 * 1024 * 1024);
  char* reported = SKIP_persistent_heap_path();
  assert(SKIP_String_byteSize(reported) == strlen(path));
  assert(memcmp(reported, path, strlen(path)) == 0);
}

int main(void) {
  // Verify defensive checks before any mapping is initialized.
  assert(sk_is_nofile_mode() == 1);
  assert(sk_ranges_overlap(UINTPTR_MAX - 10, 100, UINTPTR_MAX - 5, 4) == 1);
  assert(sk_ranges_overlap(0x1000, UINTPTR_MAX, 0x2000, 0x100) == 1);
  assert(sk_ranges_overlap(0x1000, 0x100, 0x1100, 0x100) == 0);

  char path[] = "/tmp/test-deferred-persistent-heap-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  close(fd);
  cleanup_paths(path);

  if (run_in_child(child_create_and_persist, path) != 0) {
    cleanup_paths(path);
    return 2;
  }
  if (run_in_child(child_reload_and_verify, path) != 0) {
    cleanup_paths(path);
    return 3;
  }
  if (run_in_child(child_changing_const_fails, path) != ERROR_CHANGING_CONST) {
    cleanup_paths(path);
    return 4;
  }
  if (run_in_child(child_const_count_mismatch_fails, path) !=
      ERROR_MAPPING_MEMORY) {
    cleanup_paths(path);
    return 5;
  }
  if (run_in_child(child_zero_consts_mismatch_fails, path) !=
      ERROR_MAPPING_MEMORY) {
    cleanup_paths(path);
    return 6;
  }
  if (run_in_child(child_double_open_fails, path) != ERROR_MAPPING_FAILED) {
    cleanup_paths(path);
    return 7;
  }
  if (run_in_child(child_open_after_context_fails, path) !=
      ERROR_MAPPING_FAILED) {
    cleanup_paths(path);
    return 8;
  }

  cleanup_paths(path);

  char named_path[] = "/tmp/test-deferred-named-consts-XXXXXX";
  int nfd = mkstemp(named_path);
  if (nfd < 0) return 9;
  close(nfd);
  cleanup_paths(named_path);

  if (run_in_child(child_named_consts_create, named_path) != 0) {
    cleanup_paths(named_path);
    return 10;
  }
  if (run_in_child(child_named_consts_reload_reordered, named_path) != 0) {
    cleanup_paths(named_path);
    return 11;
  }
  if (run_in_child(child_named_consts_changing_fails, named_path) !=
      ERROR_CHANGING_CONST) {
    cleanup_paths(named_path);
    return 12;
  }
  // Verify the aborted open left state.db clean for a subsequent valid reopen.
  if (run_in_child(child_named_consts_reload_reordered, named_path) != 0) {
    cleanup_paths(named_path);
    return 13;
  }

  cleanup_paths(named_path);

  // CSE duplicate slot bindings (create + reload).
  char cse_path[] = "/tmp/test-deferred-cse-slots-XXXXXX";
  int cfd = mkstemp(cse_path);
  if (cfd < 0) return 14;
  close(cfd);
  cleanup_paths(cse_path);
  if (run_in_child(child_cse_duplicate_slots_create, cse_path) != 0) {
    cleanup_paths(cse_path);
    return 15;
  }
  if (run_in_child(child_cse_duplicate_slots_reload, cse_path) != 0) {
    cleanup_paths(cse_path);
    return 16;
  }
  cleanup_paths(cse_path);

  // Post-sk_persist_consts user SKIP_intern in anonymous mode and pconsts_count
  // enforcement after is_create.
  char intern_path[] = "/tmp/test-deferred-post-persist-XXXXXX";
  int ifd = mkstemp(intern_path);
  if (ifd < 0) return 17;
  close(ifd);
  cleanup_paths(intern_path);
  if (run_in_child(child_post_persist_intern_named_only, intern_path) != 0) {
    cleanup_paths(intern_path);
    return 18;
  }
  cleanup_paths(intern_path);
  if (run_in_child(child_post_create_intern_oob_fails, intern_path) !=
      ERROR_CHANGING_CONST) {
    cleanup_paths(intern_path);
    return 19;
  }
  cleanup_paths(intern_path);

  // Fixed-address mapping collisions must fail cleanly instead of clobbering.
  char col_path[] = "/tmp/test-deferred-collision-XXXXXX";
  int kfd = mkstemp(col_path);
  if (kfd < 0) return 20;
  close(kfd);
  cleanup_paths(col_path);
  if (run_in_child(child_fixed_addr_collision_graph_fails, col_path) !=
      ERROR_MAPPING_FAILED) {
    cleanup_paths(col_path);
    return 21;
  }
  cleanup_paths(col_path);
  if (run_in_child(child_fixed_addr_collision_blobs_fails, col_path) !=
      ERROR_MAPPING_FAILED) {
    cleanup_paths(col_path);
    return 22;
  }
  cleanup_paths(col_path);

  // C-side validation in SKIP_open_persistent_heap.
  if (run_in_child(child_neg_capacity_fails, col_path) != ERROR_ARG_PARSE) {
    cleanup_paths(col_path);
    return 23;
  }
  if (run_in_child(child_load_with_capacity_fails, col_path) !=
      ERROR_ARG_PARSE) {
    cleanup_paths(col_path);
    return 24;
  }

  // SKIP_persistent_heap_path() must report the reopened path after rename,
  // and sk_open_persistent_heap() must handle ginfo == NULL cleanly.
  char moved_a[] = "/tmp/test-deferred-moved-a-XXXXXX";
  int mfd_a = mkstemp(moved_a);
  if (mfd_a < 0) return 25;
  close(mfd_a);
  cleanup_paths(moved_a);
  char moved_b[] = "/tmp/test-deferred-moved-b-XXXXXX";
  int mfd_b = mkstemp(moved_b);
  if (mfd_b < 0) return 26;
  close(mfd_b);
  cleanup_paths(moved_b);
  if (run_in_child(child_moved_path_create, moved_a) != 0) {
    cleanup_paths(moved_a);
    cleanup_paths(moved_b);
    return 27;
  }
  if (rename(moved_a, moved_b) != 0) {
    cleanup_paths(moved_a);
    cleanup_paths(moved_b);
    return 28;
  }
  char blobs_a[512];
  char blobs_b[512];
  snprintf(blobs_a, sizeof(blobs_a), "%s.blobs", moved_a);
  snprintf(blobs_b, sizeof(blobs_b), "%s.blobs", moved_b);
  (void)rename(blobs_a, blobs_b);
  if (run_in_child(child_moved_path_reload, moved_b) != 0) {
    cleanup_paths(moved_a);
    cleanup_paths(moved_b);
    return 29;
  }
  cleanup_paths(moved_a);
  cleanup_paths(moved_b);

  char preinit_path[] = "/tmp/test-deferred-preinit-XXXXXX";
  int pfd = mkstemp(preinit_path);
  if (pfd < 0) return 30;
  close(pfd);
  cleanup_paths(preinit_path);
  if (run_in_child(child_open_before_memory_init, preinit_path) != 0) {
    cleanup_paths(preinit_path);
    return 31;
  }
  cleanup_paths(preinit_path);

  // Concurrent open-or-create (mode 2) must serialize creators without
  // failing with EEXIST / ERROR_MAPPING_EXISTS or reading a truncated header.
  char race_path[] = "/tmp/test-deferred-race-XXXXXX";
  int rfd = mkstemp(race_path);
  if (rfd < 0) return 32;
  close(rfd);
  cleanup_paths(race_path);
  {
    enum { N_RACERS = 4 };
    int ready_pipe[2];
    int go_pipe[2];
    if (pipe(ready_pipe) != 0 || pipe(go_pipe) != 0) {
      cleanup_paths(race_path);
      return 33;
    }
    pid_t pids[N_RACERS];
    for (int i = 0; i < N_RACERS; i++) {
      pid_t pid = fork();
      if (pid < 0) {
        cleanup_paths(race_path);
        return 34;
      }
      if (pid == 0) {
        close(ready_pipe[0]);
        close(go_pipe[1]);
        char b = 'R';
        (void)write(ready_pipe[1], &b, 1);
        close(ready_pipe[1]);
        if (read(go_pipe[0], &b, 1) != 1) _exit(90);
        close(go_pipe[0]);
        sk_create_mapping(NULL, 4 * 1024 * 1024);
        sk_persist_consts();
        sk_open_persistent_heap(race_path, 2, 2 * 1024 * 1024);
        if (SKIP_is_nofile_mode() != 0) _exit(91);
        _exit(0);
      }
      pids[i] = pid;
    }
    close(ready_pipe[1]);
    close(go_pipe[0]);
    for (int i = 0; i < N_RACERS; i++) {
      char b = 0;
      if (read(ready_pipe[0], &b, 1) != 1) {
        cleanup_paths(race_path);
        return 35;
      }
    }
    close(ready_pipe[0]);
    char go[N_RACERS] = {'G', 'G', 'G', 'G'};
    (void)write(go_pipe[1], go, N_RACERS);
    close(go_pipe[1]);
    for (int i = 0; i < N_RACERS; i++) {
      int st = 0;
      if (waitpid(pids[i], &st, 0) != pids[i] || !WIFEXITED(st) ||
          WEXITSTATUS(st) != 0) {
        cleanup_paths(race_path);
        return 36;
      }
    }
  }
  cleanup_paths(race_path);

  printf("Deferred persistent heap checks: OK\n");
  return 0;
}
