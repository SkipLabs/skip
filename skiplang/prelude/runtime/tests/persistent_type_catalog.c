// Regression test for cross-binary state.db hot reload & vtable arena:
// 1. Static .rodata strings and stateless singletons interned in persistent
//    mode are copied into state.db.blobs (zero .rodata pointers remain), and
//    interned objects receive immutable vtable pointers in VTABLE_ARENA_ADDR.
// 2. Append-only persistent type registry saves self-contained SKIP_gc_type_t
//    blobs and maps each class to its binary's vtable (surviving ASLR and
//    cross-binary upgrades, including __ClosureN renumbering via
//    (layout_hash, transitive_code_hash), and sentinel vtables for changed
//    closures).
// 3. Name-keyed persistent constants (SKIP_intern_named_const) share unchanged
//    values and allow cross-binary updates without ERROR_CHANGING_CONST.
// 4. v1 schema validation rejects changed layout_hash on live objects and
//    rejects live ExternalPointers with ERROR_MAPPING_SCHEMA_MISMATCH before
//    mutating state.db.
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../consts.c"
#include "../hashtable.c"
#include "../intern.c"
#include "../native_eq.c"
#include "../obstack.c"
#include "../palloc.c"
#include "../stack.c"
#include "../string.c"

void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}
void sk_free_size(void* p, size_t size) {
  (void)size;
  free(p);
}
SKIP_gc_type_t* get_gc_type(char* obj) {
  void** vtable = container_of(obj, sk_class_inst_t, data)->vtable;
  return (SKIP_gc_type_t*)vtable[1];
}
sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}
char* sk_get_external_pointer(void) {
  return NULL;
}
void sk_free_root(Contexts root) {
  (void)root;
}
void sk_free_obj(sk_stack_t* st, char* obj) {
  (void)st;
  (void)obj;
}
void sk_free_external_pointers(void) {}
void SKIP_call_finalize(char* f, char* obj) {
  (void)f;
  (void)obj;
}

static int fn_b1_method(void) {
  return 101;
}
static int fn_b2_method(void) {
  return 202;
}
static int fn_closure_stable_b1(void) {
  return 11;
}
static int fn_closure_stable_b2(void) {
  return 22;
}
static int fn_closure_changed_b1(void) {
  return 33;
}
static int fn_closure_changed_b2(void) {
  return 44;
}

// Synthetic Skip class with 2 GC-pointer fields (m_userByteSize = 16).
typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
  char name[12];
} pair_gctype_t;

static pair_gctype_t g_pair_gctype_b1 = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = 2 * sizeof(void*),
            .m_typeIdentity = 0x1111222233334444ULL},
    .mask = {0x3ULL},
    .name = "Test.Pair",
};
static pair_gctype_t g_pair_gctype_b2 = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = 2 * sizeof(void*),
            .m_typeIdentity = 0x1111222233334444ULL},
    .mask = {0x3ULL},
    .name = "Test.Pair",
};

static void* g_pair_vtable_b1[5] = {NULL, &g_pair_gctype_b1.hdr, NULL,
                                    (void*)0x1111222233334444ULL,
                                    (void*)&fn_b1_method};
static void* g_pair_vtable_b2[5] = {NULL, &g_pair_gctype_b2.hdr, NULL,
                                    (void*)0x1111222233334444ULL,
                                    (void*)&fn_b2_method};

// Synthetic SKStore.Parent container (2 GC-pointer fields) used to hold
// replaceable EagerDir mapper closures across hot reloads.
typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
  char name[20];
} parent_gctype_t;

static parent_gctype_t g_parent_gctype_b1 = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = 2 * sizeof(void*),
            .m_typeIdentity = 0x1111222233334455ULL},
    .mask = {0x3ULL},
    .name = "SKStore.Parent",
};
static parent_gctype_t g_parent_gctype_b2 = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = 2 * sizeof(void*),
            .m_typeIdentity = 0x1111222233334455ULL},
    .mask = {0x3ULL},
    .name = "SKStore.Parent",
};
static void* g_parent_vtable_b1[4] = {NULL, &g_parent_gctype_b1.hdr, NULL,
                                      (void*)0x1111222233334455ULL};
static void* g_parent_vtable_b2[4] = {NULL, &g_parent_gctype_b2.hdr, NULL,
                                      (void*)0x1111222233334455ULL};

// Synthetic stateless singleton class (m_refsHintMask = 0).
typedef struct {
  SKIP_gc_type_t hdr;
  char name[12];
} unit_gctype_t;

static unit_gctype_t g_unit_gctype_b1 = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x5555666677778888ULL},
    .name = "Test.Unit",
};
static unit_gctype_t g_unit_gctype_b2 = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x5555666677778888ULL},
    .name = "Test.Unit",
};

static void* g_unit_vtable_b1[4] = {NULL, &g_unit_gctype_b1.hdr, NULL,
                                    (void*)0x5555666677778888ULL};
static void* g_unit_vtable_b2[4] = {NULL, &g_unit_gctype_b2.hdr, NULL,
                                    (void*)0x5555666677778888ULL};

typedef struct {
  void** vtable;
  uint64_t pad;
} unit_image_t;

static unit_image_t g_unit_image_b1 = {.vtable = g_unit_vtable_b1, .pad = 0};
static unit_image_t g_unit_image_b2 = {.vtable = g_unit_vtable_b2, .pad = 0};

// Closures (stable across __ClosureN shift, and modified code).
static unit_gctype_t g_cstable_gctype_b1 = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x7777000000000001ULL},
    .name = "Closure1",
};
static unit_gctype_t g_cstable_gctype_b2 = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x7777000000000002ULL},
    .name = "Closure2",
};
static void* g_cstable_vtable_b1[4] = {(void*)&fn_closure_stable_b1,
                                       &g_cstable_gctype_b1.hdr, NULL,
                                       (void*)0x7777000000000001ULL};
static void* g_cstable_vtable_b2[4] = {(void*)&fn_closure_stable_b2,
                                       &g_cstable_gctype_b2.hdr, NULL,
                                       (void*)0x7777000000000002ULL};

static unit_gctype_t g_cchanged_gctype_b1 = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x8888000000000001ULL},
    .name = "Closure3",
};
static unit_gctype_t g_cchanged_gctype_b2 = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x8888000000000001ULL},
    .name = "Closure3",
};
static void* g_cchanged_vtable_b1[4] = {(void*)&fn_closure_changed_b1,
                                        &g_cchanged_gctype_b1.hdr, NULL,
                                        (void*)0x8888000000000001ULL};
static void* g_cchanged_vtable_b2[4] = {(void*)&fn_closure_changed_b2,
                                        &g_cchanged_gctype_b2.hdr, NULL,
                                        (void*)0x8888000000000001ULL};

static unit_gctype_t g_extra_gctype_b2 = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x9999000000000001ULL},
    .name = "Test.Extra",
};
static void* g_extra_vtable_b2[4] = {NULL, &g_extra_gctype_b2.hdr, NULL,
                                     (void*)0x9999000000000001ULL};

// Static .rodata-style string literals.
typedef struct {
  sk_string_t hdr;
  char data[32];
} static_str_t;

static static_str_t g_static_hello = {.hdr = {.hash = 0, .size = 5},
                                      .data = "hello"};
static static_str_t g_static_v1 = {.hdr = {.hash = 0, .size = 2}, .data = "v1"};
static static_str_t g_static_v2 = {.hdr = {.hash = 0, .size = 2}, .data = "v2"};

static const sk_runtime_type_desc_t g_catalog_b1[5] = {
    {.class_hash = 0xaaaa000000000001ULL,
     .layout_hash = 0xbbbb000000000001ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_pair_vtable_b1,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 1},
    {.class_hash = 0xaaaa000000000002ULL,
     .layout_hash = 0xbbbb000000000002ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_unit_vtable_b1,
     .singleton_addr = &g_unit_image_b1.pad,
     .flags = SK_TYPE_FLAG_SINGLETON,
     .vtable_slots = 0},
    // Closure that will shift class_hash in B2 (same layout & code hash).
    {.class_hash = 0xaaaa000000000010ULL,
     .layout_hash = 0xbbbb000000000010ULL,
     .transitive_code_hash = 0xcccc000000000010ULL,
     .vtable_addr = g_cstable_vtable_b1,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_CLOSURE,
     .vtable_slots = 0},
    // Closure whose transitive_code_hash changes in B2.
    {.class_hash = 0xaaaa000000000020ULL,
     .layout_hash = 0xbbbb000000000020ULL,
     .transitive_code_hash = 0xcccc000000000020ULL,
     .vtable_addr = g_cchanged_vtable_b1,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_CLOSURE,
     .vtable_slots = 0},
    // SKStore.Parent container for EagerDir mapper closures.
    {.class_hash = 0xaaaa000000000005ULL,
     .layout_hash = 0xbbbb000000000005ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_parent_vtable_b1,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 0},
};

static const sk_runtime_type_desc_t g_catalog_b2[6] = {
    {.class_hash = 0xaaaa000000000001ULL,
     .layout_hash = 0xbbbb000000000001ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_pair_vtable_b2,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 1},
    {.class_hash = 0xaaaa000000000002ULL,
     .layout_hash = 0xbbbb000000000002ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_unit_vtable_b2,
     .singleton_addr = &g_unit_image_b2.pad,
     .flags = SK_TYPE_FLAG_SINGLETON,
     .vtable_slots = 0},
    // Shifted class_hash (0x11 instead of 0x10), same layout + code hash!
    {.class_hash = 0xaaaa000000000011ULL,
     .layout_hash = 0xbbbb000000000010ULL,
     .transitive_code_hash = 0xcccc000000000010ULL,
     .vtable_addr = g_cstable_vtable_b2,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_CLOSURE,
     .vtable_slots = 0},
    // Same class_hash, DIFFERENT transitive_code_hash!
    {.class_hash = 0xaaaa000000000020ULL,
     .layout_hash = 0xbbbb000000000020ULL,
     .transitive_code_hash = 0xcccc000000000099ULL,
     .vtable_addr = g_cchanged_vtable_b2,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_CLOSURE,
     .vtable_slots = 0},
    // SKStore.Parent container.
    {.class_hash = 0xaaaa000000000005ULL,
     .layout_hash = 0xbbbb000000000005ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_parent_vtable_b2,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 0},
    // New class in B2.
    {.class_hash = 0xaaaa000000000030ULL,
     .layout_hash = 0xbbbb000000000030ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_extra_vtable_b2,
     .singleton_addr = NULL,
     .flags = 0,
     .vtable_slots = 0},
};

// B3 changes Pair's layout_hash (must be rejected with
// ERROR_MAPPING_SCHEMA_MISMATCH without mutating state.db).
static const sk_runtime_type_desc_t g_catalog_b3_bad_layout[3] = {
    {.class_hash = 0xaaaa000000000001ULL,
     .layout_hash = 0xdddd000000000001ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_pair_vtable_b2,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 1},
    {.class_hash = 0xaaaa000000000002ULL,
     .layout_hash = 0xbbbb000000000002ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_unit_vtable_b2,
     .singleton_addr = &g_unit_image_b2.pad,
     .flags = SK_TYPE_FLAG_SINGLETON,
     .vtable_slots = 0},
    {.class_hash = 0xaaaa000000000005ULL,
     .layout_hash = 0xbbbb000000000005ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_parent_vtable_b2,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 0},
};

static uint64_t hash_file_fnv64(const char* path) {
  int fd = open(path, O_RDONLY);
  assert(fd >= 0);
  uint64_t h = 14695981039346656037ULL;
  unsigned char buf[4096];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    assert(n >= 0);
    if (n == 0) break;
    for (ssize_t i = 0; i < n; i++) {
      h ^= (uint64_t)buf[i];
      h *= 1099511628211ULL;
    }
  }
  close(fd);
  return h;
}

static void flip_build_id_byte(const char* path) {
  int fd = open(path, O_RDWR);
  assert(fd >= 0);
  off_t off = (off_t)offsetof(file_mapping_t, header.build_id);
  unsigned char b = 0;
  assert(pread(fd, &b, 1, off) == 1);
  b ^= 0xffu;
  assert(pwrite(fd, &b, 1, off) == 1);
  close(fd);
}

int main(void) {
  sk_string_set_hash(g_static_hello.data);
  sk_string_set_hash(g_static_v1.data);
  sk_string_set_hash(g_static_v2.data);

  // 1. Anonymous mode: arena disabled; static .rodata objects stay untouched.
  SKIP_register_type_catalog(g_catalog_b1, 5);
  sk_create_mapping(NULL, 64 * 1024 * 1024);
  assert(!sk_vtable_arena_active());
  assert(sk_get_persisted_type_count() == 0);
  assert(SKIP_intern_shared(g_static_hello.data) == g_static_hello.data);

  char dir[] = "/tmp/skip-type-catalog-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);

  // 2. B1 creates state.db and interns static strings, static singletons,
  //    objects, closures (held inside an EagerDir SKStore.Parent container),
  //    and named constants.
  pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    SKIP_register_type_catalog(g_catalog_b1, 5);
    sk_create_mapping(path, 64 * 1024 * 1024);
    assert(sk_vtable_arena_active());
    assert(sk_get_persisted_type_count() == 5);

    const sk_persisted_type_desc_t* ents = sk_get_persisted_type_entries();
    const SKIP_gc_type_t* saved_pair_ty =
        sk_get_persisted_type_gctype(&ents[0]);
    assert(saved_pair_ty != NULL && sk_is_blob_ptr((void*)saved_pair_ty));
    assert(saved_pair_ty->m_refMask[0] == 0x3ULL);
    assert(strcmp((const char*)(saved_pair_ty->m_refMask + 1), "Test.Pair") ==
           0);

    sk_global_lock();
    sk_saved_obstack_t* saved = SKIP_new_Obstack();

    // 2a. Root static .rodata string + singleton.
    char* p_hello = (char*)SKIP_intern_shared(g_static_hello.data);
    assert(p_hello != g_static_hello.data && sk_is_blob_ptr(p_hello));

    char* p_unit_root = (char*)SKIP_intern_shared(&g_unit_image_b1.pad);
    assert(p_unit_root != (char*)&g_unit_image_b1.pad);
    assert(!sk_is_static(p_unit_root) && sk_is_blob_ptr(p_unit_root));
    void** unit_vt = container_of(p_unit_root, sk_class_inst_t, data)->vtable;
    assert(sk_is_vtable_arena_ptr(unit_vt));

    // 2b. Build root graph: root_pair(child_pair(hello, unit),
    // SKStore.Parent(c1, c2))
    char* c1_raw = SKIP_Obstack_alloc(sizeof(void*) + sizeof(void*));
    sk_class_inst_t* c1 = (sk_class_inst_t*)c1_raw;
    c1->vtable = g_cstable_vtable_b1;
    *(uint64_t*)c1->data = 0;

    char* c2_raw = SKIP_Obstack_alloc(sizeof(void*) + sizeof(void*));
    sk_class_inst_t* c2 = (sk_class_inst_t*)c2_raw;
    c2->vtable = g_cchanged_vtable_b1;
    *(uint64_t*)c2->data = 0;

    char* cp_raw = SKIP_Obstack_alloc(sizeof(void*) + 2 * sizeof(void*));
    sk_class_inst_t* cp = (sk_class_inst_t*)cp_raw;
    cp->vtable = g_parent_vtable_b1;
    ((void**)cp->data)[0] = c1->data;
    ((void**)cp->data)[1] = c2->data;

    char* dp_raw = SKIP_Obstack_alloc(sizeof(void*) + 2 * sizeof(void*));
    sk_class_inst_t* dp = (sk_class_inst_t*)dp_raw;
    dp->vtable = g_pair_vtable_b1;
    ((void**)dp->data)[0] = g_static_hello.data;
    ((void**)dp->data)[1] = &g_unit_image_b1.pad;

    char* rp_raw = SKIP_Obstack_alloc(sizeof(void*) + 2 * sizeof(void*));
    sk_class_inst_t* rp = (sk_class_inst_t*)rp_raw;
    rp->vtable = g_pair_vtable_b1;
    ((void**)rp->data)[0] = dp->data;
    ((void**)rp->data)[1] = cp->data;

    char* p_root = (char*)SKIP_intern_shared(rp->data);
    void** root_vt = container_of(p_root, sk_class_inst_t, data)->vtable;
    assert(sk_is_vtable_arena_ptr(root_vt));
    assert(((int (*)(void))root_vt[4])() == 101);

    // native_eq between local obstack object and arena-vtable persistent object
    // must match (both share vtable[1] == &g_pair_gctype_b1.hdr).
    assert(SKIP_isEq(p_root, rp->data) == 0);

    // Both internings of the stateless Unit singleton must share one canonical
    // .blobs copy (zero per-call duplication).
    void** dp_interned = (void**)((void**)p_root)[0];
    assert(dp_interned[1] == p_unit_root);

    ginfo->contexts = p_root;

    SKIP_destroy_Obstack(saved);
    sk_global_unlock();

    // Named constants (128-bit keys).
    char* nc1 =
        (char*)SKIP_intern_named_const(g_static_v1.data, 0x12345ULL, 0x111ULL);
    char* nc2 = (char*)SKIP_intern_named_const(g_static_hello.data, 0x67890ULL,
                                               0x222ULL);
    assert(strcmp(nc1, "v1") == 0 && sk_is_blob_ptr(nc1));
    assert(strcmp(nc2, "hello") == 0 && sk_is_blob_ptr(nc2));
    assert(nc2 == p_hello);
    sk_persist_consts();

    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  // Simulate B2 having a different build-id.
  flip_build_id_byte(path);

  // 3. B3 (bad layout on live Pair) must fail with
  // ERROR_MAPPING_SCHEMA_MISMATCH
  //    without mutating a single byte of state.db or state.db.blobs.
  uint64_t db_hash_before_b3 = hash_file_fnv64(path);
  uint64_t blobs_hash_before_b3 = hash_file_fnv64(bpath);
  child = fork();
  assert(child >= 0);
  if (child == 0) {
    SKIP_register_type_catalog(g_catalog_b3_bad_layout, 3);
    sk_load_mapping(path);
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) &&
         WEXITSTATUS(status) == ERROR_MAPPING_SCHEMA_MISMATCH);
  assert(hash_file_fnv64(path) == db_hash_before_b3);
  assert(hash_file_fnv64(bpath) == blobs_hash_before_b3);

  // 4. B2 (compatible Pair + Unit + Parent, shifted stable closure, modified
  //    closure inside SKStore.Parent, new Extra class) reloads state.db cleanly
  //    in O(|classes|).
  child = fork();
  assert(child >= 0);
  if (child == 0) {
    sk_defer_shared_lock_downgrade(1);
    SKIP_register_type_catalog(g_catalog_b2, 6);
    sk_load_mapping(path);
    assert(sk_vtable_arena_active());
    assert(sk_is_cross_binary_reload() == 2);
    // 5 original slots + 2 new slots (new cchanged + new Extra).
    assert(sk_get_persisted_type_count() == 7);

    char* p_root = (char*)ginfo->contexts;
    void** root_vt = container_of(p_root, sk_class_inst_t, data)->vtable;
    assert(sk_is_vtable_arena_ptr(root_vt));
    // Virtual method now dispatches directly to B2's implementation!
    assert(((int (*)(void))root_vt[4])() == 202);
    assert(root_vt[1] == &g_pair_gctype_b2.hdr);

    void** dp_fields = (void**)((void**)p_root)[0];
    assert(strcmp((char*)dp_fields[0], "hello") == 0);
    assert(sk_is_blob_ptr(dp_fields[0]));
    void** unit_vt =
        container_of((char*)dp_fields[1], sk_class_inst_t, data)->vtable;
    assert(unit_vt[1] == &g_unit_gctype_b2.hdr);

    // Interning B2's .rodata Unit singleton reuses B1's canonical .blobs copy.
    sk_global_lock();
    char* p_unit_b2 = (char*)SKIP_intern_shared(&g_unit_image_b2.pad);
    assert(p_unit_b2 == (char*)dp_fields[1]);
    sk_global_unlock();

    void** cp_fields = (void**)((void**)p_root)[1];
    char* p_cstable = (char*)cp_fields[0];
    char* p_cchanged = (char*)cp_fields[1];

    // Shifted stable closure matched by (layout_hash, transitive_code_hash)!
    void** cstable_vt = container_of(p_cstable, sk_class_inst_t, data)->vtable;
    assert(((int (*)(void))cstable_vt[0])() == 22);
    assert(cstable_vt[1] == &g_cstable_gctype_b2.hdr);

    // Verify SKIP_isEq post-reload on closures (same closure via B2's vtable
    // and different closure must not match).
    sk_saved_obstack_t* eq_saved = SKIP_new_Obstack();
    sk_class_inst_t* local_cstable =
        (sk_class_inst_t*)SKIP_Obstack_alloc(sizeof(void*) + sizeof(void*));
    local_cstable->vtable = g_cstable_vtable_b2;
    *(uint64_t*)local_cstable->data = 0;
    assert(SKIP_isEq(p_cstable, local_cstable->data) == 0);
    sk_class_inst_t* local_cchanged =
        (sk_class_inst_t*)SKIP_Obstack_alloc(sizeof(void*) + sizeof(void*));
    local_cchanged->vtable = g_cchanged_vtable_b2;
    *(uint64_t*)local_cchanged->data = 0;
    assert(SKIP_isEq(p_cchanged, local_cchanged->data) != 0);
    SKIP_destroy_Obstack(eq_saved);

    // Modified closure mapped to sentinel vtable with saved B1 gctype in
    // .blobs.
    void** cchanged_vt =
        container_of(p_cchanged, sk_class_inst_t, data)->vtable;
    assert(cchanged_vt[0] == (void*)&sk_stale_closure_trap);
    assert(sk_is_blob_ptr(cchanged_vt[1]));
    assert(cchanged_vt[1] != &g_cchanged_gctype_b2.hdr);

    // Named constants: unchanged reused (exact pointer identity from B1!),
    // changed updated cleanly on reload while LOCK_EX is still held until
    // sk_persist_consts() / sk_finish_persistent_init().
    assert(sk_has_exclusive_data_lock());
    char* nc_same = (char*)SKIP_intern_named_const(g_static_hello.data,
                                                   0x67890ULL, 0x222ULL);
    assert(nc_same == (char*)dp_fields[0]);
    char* nc_upd =
        (char*)SKIP_intern_named_const(g_static_v2.data, 0x12345ULL, 0x111ULL);
    assert(strcmp(nc_upd, "v2") == 0);

    // P2-5: OOB positional constant in exclusive mode 2 must extend *pconsts
    // and pconsts_len so subsequent mode-0 restarts of B2 succeed.
    char* pc_oob = sk_new_const(g_static_v2.data);
    assert(strcmp(pc_oob, "v2") == 0);
    assert(sk_get_pconsts_len() == 1);

    sk_persist_consts();
    assert(!sk_has_exclusive_data_lock());

    // Record a live ExternalPointer and exit.
    sk_track_external_pointer_interned();
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  // 5a. Reloading with the SAME binary (B2 -> B2) after B1 -> B2 must see
  //     same_build_id == 1 (mode 0) because step 4 updated header.build_id,
  //     must find the persisted positional constant from P2-5, and mutating a
  //     named constant written by B2 must throw ERROR_CHANGING_CONST.
  child = fork();
  assert(child >= 0);
  if (child == 0) {
    SKIP_register_type_catalog(g_catalog_b2, 6);
    sk_load_mapping(path);
    assert(sk_is_cross_binary_reload() == 0);
    char* pc_same = sk_new_const(g_static_v2.data);
    assert(strcmp(pc_same, "v2") == 0);
    // Changing a constant already written by B2 in mode 0 must fail.
    (void)SKIP_intern_named_const(g_static_v1.data, 0x12345ULL, 0x111ULL);
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == ERROR_CHANGING_CONST);

  // 5b. Cross-binary reload with live ExternalPointer must be rejected.
  flip_build_id_byte(path);
  child = fork();
  assert(child >= 0);
  if (child == 0) {
    SKIP_register_type_catalog(g_catalog_b2, 6);
    sk_load_mapping(path);
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) &&
         WEXITSTATUS(status) == ERROR_MAPPING_SCHEMA_MISMATCH);

  unlink(path);
  unlink(bpath);

  // 6. Immutable gctype segments: growing saved SKIP_gc_type_t copies past
  //    64 KiB during a cross-binary load must never UAF earlier sentinel
  //    vtables.
  char path2[256];
  char bpath2[256];
  snprintf(path2, sizeof(path2), "%s/state_grow.db", dir);
  snprintf(bpath2, sizeof(bpath2), "%s/state_grow.db.blobs", dir);
  enum { kManyTypes = 1600 };
  typedef struct {
    SKIP_gc_type_t hdr;
    SkipInt mask[1];
    char name[48];
  } big_gctype_t;
  big_gctype_t* many_gc =
      (big_gctype_t*)calloc(kManyTypes, sizeof(big_gctype_t));
  void*(*many_vt)[4] = (void*(*)[4])calloc(kManyTypes, sizeof(void* [4]));
  sk_runtime_type_desc_t* cat_init = (sk_runtime_type_desc_t*)calloc(
      kManyTypes, sizeof(sk_runtime_type_desc_t));
  sk_runtime_type_desc_t* cat_next = (sk_runtime_type_desc_t*)calloc(
      kManyTypes, sizeof(sk_runtime_type_desc_t));
  assert(many_gc && many_vt && cat_init && cat_next);
  for (int i = 0; i < kManyTypes; i++) {
    many_gc[i].hdr.m_refsHintMask = 1;
    many_gc[i].hdr.m_kind = kSkipGcKindClass;
    many_gc[i].hdr.m_hasName = 1;
    many_gc[i].hdr.m_uninternedMetadataByteSize = sizeof(void*);
    many_gc[i].hdr.m_userByteSize = sizeof(void*);
    many_gc[i].hdr.m_typeIdentity = (SkipInt)(0x50000ULL + (uint64_t)i);
    many_gc[i].mask[0] = 0;
    snprintf(many_gc[i].name, sizeof(many_gc[i].name), "Grow.Closure%04d", i);
    many_vt[i][0] = (void*)&fn_closure_changed_b1;
    many_vt[i][1] = &many_gc[i].hdr;
    many_vt[i][2] = NULL;
    many_vt[i][3] = (void*)(uintptr_t)(0x50000ULL + (uint64_t)i);
    cat_init[i].class_hash = 0x50000ULL + (uint64_t)i;
    cat_init[i].layout_hash = 0x60000ULL + (uint64_t)i;
    cat_init[i].transitive_code_hash = 0x70000ULL + (uint64_t)i;
    cat_init[i].vtable_addr = many_vt[i];
    cat_init[i].flags = SK_TYPE_FLAG_CLOSURE;
    cat_init[i].vtable_slots = 0;

    cat_next[i] = cat_init[i];
    cat_next[i].class_hash = 0x80000ULL + (uint64_t)i;
    cat_next[i].transitive_code_hash = 0x90000ULL + (uint64_t)i;
  }
  child = fork();
  assert(child >= 0);
  if (child == 0) {
    SKIP_register_type_catalog(cat_init, 600);
    sk_create_mapping(path2, 64 * 1024 * 1024);
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  flip_build_id_byte(path2);
  child = fork();
  assert(child >= 0);
  if (child == 0) {
    // Loading 1600 new closures forces multiple 64 KiB gctype segments while
    // the 600 original closures become sentinels. Every sentinel's saved_gctype
    // must remain intact and readable.
    SKIP_register_type_catalog(cat_next, kManyTypes);
    sk_load_mapping(path2);
    assert(sk_get_persisted_type_count() == 600 + kManyTypes);
    const sk_persisted_type_desc_t* ents = sk_get_persisted_type_entries();
    for (int i = 0; i < 600; i++) {
      void** svt = (void**)((char*)VTABLE_ARENA_ADDR + ents[i].arena_offset);
      const SKIP_gc_type_t* sty = (const SKIP_gc_type_t*)svt[1];
      assert(sty != NULL && sty == ents[i].saved_gctype);
      assert(sty->m_typeIdentity == (SkipInt)(0x50000ULL + (uint64_t)i));
      char expected[48];
      snprintf(expected, sizeof(expected), "Grow.Closure%04d", i);
      assert(strcmp((const char*)(sty->m_refMask + 1), expected) == 0);
    }
    sk_finish_persistent_init();
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  free(many_gc);
  free(many_vt);
  free(cat_init);
  free(cat_next);
  unlink(path2);
  unlink(bpath2);

  // 7. Open-addressing tombstone regression test for sk_closure_index_match:
  //    two shifted closures colliding in the same hash bucket must both match
  //    even after consuming the first bucket sets its head to -1.
  {
    const uint64_t l1 = 0x1010101010101010ULL;
    const uint64_t c1 = 0x2020202020202020ULL;
    const uint64_t l2 = 0x3030303030303030ULL;
    uint64_t c2 = 0x4040404040404040ULL;
    size_t target_bucket = sk_u64_pair_mix(l1, c1) & 63u;
    while ((sk_u64_pair_mix(l2, c2) & 63u) != target_bucket) {
      c2++;
    }

    sk_runtime_type_desc_t coll_b1[2] = {
        {.class_hash = 0xa0000001ULL,
         .layout_hash = l1,
         .transitive_code_hash = c1,
         .vtable_addr = g_cstable_vtable_b1,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_CLOSURE,
         .vtable_slots = 0},
        {.class_hash = 0xa0000002ULL,
         .layout_hash = l2,
         .transitive_code_hash = c2,
         .vtable_addr = g_cchanged_vtable_b1,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_CLOSURE,
         .vtable_slots = 0},
    };
    sk_runtime_type_desc_t coll_b2[2] = {
        {.class_hash = 0xb0000001ULL,
         .layout_hash = l1,
         .transitive_code_hash = c1,
         .vtable_addr = g_cstable_vtable_b2,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_CLOSURE,
         .vtable_slots = 0},
        {.class_hash = 0xb0000002ULL,
         .layout_hash = l2,
         .transitive_code_hash = c2,
         .vtable_addr = g_cchanged_vtable_b2,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_CLOSURE,
         .vtable_slots = 0},
    };

    // Direct unit check on sk_closure_index_init / sk_closure_index_match.
    uint8_t rmatched[2] = {0, 0};
    sk_closure_hash_index_t ci;
    sk_closure_index_init(&ci, coll_b2, 2, rmatched);
    assert(ci.mask == 63u);
    assert((sk_u64_pair_mix(l1, c1) & ci.mask) ==
           (sk_u64_pair_mix(l2, c2) & ci.mask));
    // Consume first bucket (sets its head to -1 while keeping occupied == 1).
    assert(sk_closure_index_match(&ci, coll_b2, rmatched, l1, c1, 256) == 0);
    assert(rmatched[0] == 1);
    assert(ci.buckets[target_bucket].occupied == 1);
    assert(ci.buckets[target_bucket].head == -1);
    // Second colliding entry in the adjacent probe slot must still be found.
    assert(sk_closure_index_match(&ci, coll_b2, rmatched, l2, c2, 256) == 1);
    assert(rmatched[1] == 1);
    // Exhausted buckets return -1.
    assert(sk_closure_index_match(&ci, coll_b2, rmatched, l1, c1, 256) == -1);
    assert(sk_closure_index_match(&ci, coll_b2, rmatched, l2, c2, 256) == -1);
    sk_closure_index_free(&ci);

    // End-to-end reload check: neither shifted closure gets duplicated.
    char path3[256];
    char bpath3[256];
    snprintf(path3, sizeof(path3), "%s/state_coll.db", dir);
    snprintf(bpath3, sizeof(bpath3), "%s/state_coll.db.blobs", dir);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(coll_b1, 2);
      sk_create_mapping(path3, 64 * 1024 * 1024);
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    flip_build_id_byte(path3);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(coll_b2, 2);
      sk_load_mapping(path3);
      assert(sk_get_persisted_type_count() == 2);
      sk_finish_persistent_init();
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    unlink(path3);
    unlink(bpath3);
  }

  // 8. Additional regression tests: SK_BAD_CODE, SK_BAD_REMOVED, stale closure
  //    outside SKStore.Parent (P5.2), and journaled reload recovery (P11.1).
  {
    char path4[256];
    char bpath4[256];
    snprintf(path4, sizeof(path4), "%s/state_extra.db", dir);
    snprintf(bpath4, sizeof(bpath4), "%s/state_extra.db.blobs", dir);

    sk_runtime_type_desc_t extra_b1[3] = {
        {.class_hash = 0xaaaa000000000001ULL,
         .layout_hash = 0xbbbb000000000001ULL,
         .transitive_code_hash = 0,
         .vtable_addr = g_pair_vtable_b1,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_HAS_REFS,
         .vtable_slots = 1},
        // STORAGE_INVARIANT class (e.g. Key/Hashable/Orderable).
        {.class_hash = 0xaaaa000000000002ULL,
         .layout_hash = 0xbbbb000000000002ULL,
         .transitive_code_hash = 0x1111111111111111ULL,
         .vtable_addr = g_unit_vtable_b1,
         .singleton_addr = &g_unit_image_b1.pad,
         .flags = SK_TYPE_FLAG_SINGLETON | SK_TYPE_FLAG_STORAGE_INVARIANT,
         .vtable_slots = 0},
        // Closure stored directly inside Test.Pair (NOT SKStore.Parent).
        {.class_hash = 0xaaaa000000000020ULL,
         .layout_hash = 0xbbbb000000000020ULL,
         .transitive_code_hash = 0xcccc000000000020ULL,
         .vtable_addr = g_cchanged_vtable_b1,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_CLOSURE,
         .vtable_slots = 0},
    };
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(extra_b1, 3);
      sk_create_mapping(path4, 64 * 1024 * 1024);
      sk_global_lock();
      sk_saved_obstack_t* saved = SKIP_new_Obstack();
      sk_class_inst_t* c2 =
          (sk_class_inst_t*)SKIP_Obstack_alloc(sizeof(void*) + sizeof(void*));
      c2->vtable = g_cchanged_vtable_b1;
      *(uint64_t*)c2->data = 0;
      sk_class_inst_t* rp = (sk_class_inst_t*)SKIP_Obstack_alloc(
          sizeof(void*) + 2 * sizeof(void*));
      rp->vtable = g_pair_vtable_b1;
      ((void**)rp->data)[0] = &g_unit_image_b1.pad;
      ((void**)rp->data)[1] = c2->data;
      ginfo->contexts = (char*)SKIP_intern_shared(rp->data);
      SKIP_destroy_Obstack(saved);
      sk_global_unlock();
      sk_persist_consts();
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    flip_build_id_byte(path4);

    uint64_t h_db = hash_file_fnv64(path4);
    uint64_t h_bl = hash_file_fnv64(bpath4);

    // 8a. SK_BAD_CODE: STORAGE_INVARIANT transitive_code_hash changed.
    sk_runtime_type_desc_t bad_code[3] = {extra_b1[0], extra_b1[1],
                                          extra_b1[2]};
    bad_code[1].transitive_code_hash = 0x2222222222222222ULL;
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(bad_code, 3);
      sk_load_mapping(path4);
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) &&
           WEXITSTATUS(status) == ERROR_MAPPING_SCHEMA_MISMATCH);
    assert(hash_file_fnv64(path4) == h_db);
    assert(hash_file_fnv64(bpath4) == h_bl);

    // 8b. SK_BAD_REMOVED: live Unit class removed from catalog.
    sk_runtime_type_desc_t bad_removed[2] = {extra_b1[0], extra_b1[2]};
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(bad_removed, 2);
      sk_load_mapping(path4);
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) &&
           WEXITSTATUS(status) == ERROR_MAPPING_SCHEMA_MISMATCH);
    assert(hash_file_fnv64(path4) == h_db);
    assert(hash_file_fnv64(bpath4) == h_bl);

    // 8c. P5.2: modified closure stored in Test.Pair (outside SKStore.Parent)
    //     must be rejected at load time before mutating state.db.
    sk_runtime_type_desc_t bad_closure[3] = {extra_b1[0], extra_b1[1],
                                             extra_b1[2]};
    bad_closure[2].transitive_code_hash = 0xcccc000000000099ULL;
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(bad_closure, 3);
      sk_load_mapping(path4);
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) &&
           WEXITSTATUS(status) == ERROR_MAPPING_SCHEMA_MISMATCH);
    assert(hash_file_fnv64(path4) == h_db);
    assert(hash_file_fnv64(bpath4) == h_bl);

    // 8d. P11.1 / P2-4: simulate a crash mid-reload (reload_in_progress = 1
    //     with valid rollback journal, including a 4th appended type) and
    //     verify first_user rolls back type_count and preserves the root
    //     object and its arena vtable cleanly.
    sk_runtime_type_desc_t extra_b2_crash[4] = {
        extra_b1[0],
        extra_b1[1],
        extra_b1[2],
        {.class_hash = 0x4444000000000001ULL,
         .layout_hash = 0x4444000000000002ULL,
         .transitive_code_hash = 0x4444000000000003ULL,
         .vtable_addr = g_unit_vtable_b1,
         .singleton_addr = NULL,
         .flags = 0,
         .vtable_slots = 0},
    };
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      sk_defer_shared_lock_downgrade(1);
      SKIP_register_type_catalog(extra_b2_crash, 4);
      sk_load_mapping(path4);
      assert(sk_get_persisted_type_count() == 4);
      // Crash before sk_finish_persistent_init() clears reload_in_progress!
      _exit(99);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 99);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(extra_b1, 3);
      sk_load_mapping(path4);
      assert(sk_get_persisted_type_count() == 3);
      assert(ginfo->contexts != NULL);
      sk_class_inst_t* rp =
          container_of(ginfo->contexts, sk_class_inst_t, data);
      assert(sk_is_vtable_arena_ptr(rp->vtable));
      assert(rp->vtable[1] == &g_pair_gctype_b1);
      void* u_ptr = ((void**)rp->data)[0];
      void* c_ptr = ((void**)rp->data)[1];
      assert(u_ptr != NULL && c_ptr != NULL);
      sk_class_inst_t* u_inst = container_of(u_ptr, sk_class_inst_t, data);
      sk_class_inst_t* c_inst = container_of(c_ptr, sk_class_inst_t, data);
      assert(sk_is_vtable_arena_ptr(u_inst->vtable));
      assert(u_inst->vtable[1] == &g_unit_gctype_b1);
      assert(sk_is_vtable_arena_ptr(c_inst->vtable));
      assert(c_inst->vtable[1] == &g_cchanged_gctype_b1);
      // Also verify sk_abort_persistent_init() on a fresh aborted reload
      // transaction leaves state.db rolled back rather than committed.
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    // 8e. P2-3: sk_abort_persistent_init() rolls back an aborted reload
    //     transaction instead of committing a half-migrated build_id.
    flip_build_id_byte(path4);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      sk_defer_shared_lock_downgrade(1);
      SKIP_register_type_catalog(extra_b2_crash, 4);
      sk_load_mapping(path4);
      assert(sk_get_persisted_type_count() == 4);
      sk_abort_persistent_init();
      assert(sk_get_persisted_type_count() == 3);
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(extra_b1, 3);
      sk_load_mapping(path4);
      assert(sk_get_persisted_type_count() == 3);
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    unlink(path4);
    unlink(bpath4);
  }

  // 9. Cross-binary reload BFS (`sk_heap_has_live_bad_layout`) must skip
  //    @tagged_int immediates stored in ref-mask slots even when their bit
  //    pattern falls inside [BOTTOM_ADDR, ginfo->head) (regression for
  //    unaligned pointer deref / SIGSEGV when #2103 combines with #2142).
  {
    char path9[512];
    char bpath9[528];
    snprintf(path9, sizeof(path9), "%s/t9.db", dir);
    snprintf(bpath9, sizeof(bpath9), "%s.blobs", path9);

    sk_runtime_type_desc_t cat9_b1[2] = {
        {.class_hash = 0x1111222233334444ULL,
         .layout_hash = 0x9999000000000001ULL,
         .transitive_code_hash = 0x9999000000000002ULL,
         .vtable_addr = g_pair_vtable_b1,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_HAS_REFS,
         .vtable_slots = 1},
        {.class_hash = 0x9999888877776666ULL,
         .layout_hash = 0xAAAA000000000001ULL,
         .transitive_code_hash = 0xAAAA000000000002ULL,
         .vtable_addr = g_unit_vtable_b1,
         .singleton_addr = NULL,
         .flags = 0,
         .vtable_slots = 0},
    };
    // Binary 2 changes layout_hash of the UNUSED second type, forcing
    // `sk_heap_has_live_bad_layout` to walk `ginfo->contexts`.
    sk_runtime_type_desc_t cat9_b2[2] = {
        {.class_hash = 0x1111222233334444ULL,
         .layout_hash = 0x9999000000000001ULL,
         .transitive_code_hash = 0x9999000000000002ULL,
         .vtable_addr = g_pair_vtable_b2,
         .singleton_addr = NULL,
         .flags = SK_TYPE_FLAG_HAS_REFS,
         .vtable_slots = 1},
        {.class_hash = 0x9999888877776666ULL,
         .layout_hash = 0xBBBB000000000001ULL,
         .transitive_code_hash = 0xBBBB000000000002ULL,
         .vtable_addr = g_unit_vtable_b2,
         .singleton_addr = NULL,
         .flags = 0,
         .vtable_slots = 0},
    };

    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(cat9_b1, 2);
      sk_create_mapping(path9, 64ULL * 1024 * 1024);
      sk_global_lock();
      sk_saved_obstack_t* saved = SKIP_new_Obstack();
      sk_class_inst_t* rp = (sk_class_inst_t*)SKIP_Obstack_alloc(
          sizeof(void*) + 2 * sizeof(void*));
      rp->vtable = g_pair_vtable_b1;
      // Encode a @tagged_int immediate whose bit pattern lies inside
      // [g_base, g_head) with tag bit 0 set.
      void* tagged_in_heap = (void*)(((uintptr_t)ginfo + 64) | (uintptr_t)1);
      ((void**)rp->data)[0] = tagged_in_heap;
      ((void**)rp->data)[1] = NULL;
      char* p_root = (char*)SKIP_intern_shared(rp->data);
      assert(((void**)p_root)[0] == tagged_in_heap);
      ginfo->contexts = p_root;
      SKIP_destroy_Obstack(saved);
      sk_global_unlock();
      sk_persist_consts();
      _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    flip_build_id_byte(path9);

    child = fork();
    assert(child >= 0);
    if (child == 0) {
      SKIP_register_type_catalog(cat9_b2, 2);
      sk_load_mapping(path9);
      assert(ginfo->contexts != NULL);
      void* expected_tagged = (void*)(((uintptr_t)ginfo + 64) | (uintptr_t)1);
      assert(((void**)ginfo->contexts)[0] == expected_tagged);
      _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    unlink(path9);
    unlink(bpath9);
  }

  rmdir(dir);
  printf("persistent_type_catalog: OK\n");
  return 0;
}
