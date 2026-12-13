// Regression test for concurrent shared-library (.so) processes under ASLR
// sharing a single state.db via VTABLE_ARENA_ADDR, plus concurrent append-only
// class registration synchronized on sk_global_lock().
//
// Build:
//   clang -std=c2x -O2 -g -Wall -Wextra -Werror -shared -fPIC
//   -DBUILD_SHARED_LIB
//         -Wl,--build-id -pthread persistent_so_concurrent_aslr.c -o libso.so
//   clang -std=c2x -O2 -g -Wall -Wextra -Werror -pthread
//         persistent_so_concurrent_aslr.c -ldl -o runner
#define _DEFAULT_SOURCE
#define SKIP64 1

#ifdef BUILD_SHARED_LIB

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static int so_method_box(void) {
  return 777;
}

typedef struct {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
  char name[16];
} box_gctype_t;

static box_gctype_t g_box_gctype = {
    .hdr = {.m_refsHintMask = 1,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x4242000000000001ULL},
    .mask = {0x1ULL},
    .name = "SoTest.Box",
};

static void* g_box_vtable[5] = {NULL, &g_box_gctype.hdr, NULL,
                                (void*)0x4242000000000001ULL,
                                (void*)&so_method_box};

typedef struct {
  SKIP_gc_type_t hdr;
  char name[16];
} extra_gctype_t;

static extra_gctype_t g_extra_gctype = {
    .hdr = {.m_refsHintMask = 0,
            .m_kind = kSkipGcKindClass,
            .m_hasName = 1,
            .m_uninternedMetadataByteSize = sizeof(void*),
            .m_userByteSize = sizeof(void*),
            .m_typeIdentity = 0x4242000000000002ULL},
    .name = "SoTest.Extra",
};

static void* g_extra_vtable[4] = {NULL, &g_extra_gctype.hdr, NULL,
                                  (void*)0x4242000000000002ULL};

typedef struct {
  sk_string_t hdr;
  char data[32];
} static_str_t;

static static_str_t g_msg = {.hdr = {.hash = 0, .size = 9},
                             .data = "from_so_1"};

static const sk_runtime_type_desc_t g_cat_p1[1] = {
    {.class_hash = 0x5050000000000001ULL,
     .layout_hash = 0x6060000000000001ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_box_vtable,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 1},
};

static const sk_runtime_type_desc_t g_cat_p2[2] = {
    {.class_hash = 0x5050000000000001ULL,
     .layout_hash = 0x6060000000000001ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_box_vtable,
     .singleton_addr = NULL,
     .flags = SK_TYPE_FLAG_HAS_REFS,
     .vtable_slots = 1},
    {.class_hash = 0x5050000000000002ULL,
     .layout_hash = 0x6060000000000002ULL,
     .transitive_code_hash = 0,
     .vtable_addr = g_extra_vtable,
     .singleton_addr = NULL,
     .flags = 0,
     .vtable_slots = 0},
};

__attribute__((visibility("default"))) uint64_t so_p1_create(char* path) {
  sk_string_set_hash(g_msg.data);
  SKIP_register_type_catalog(g_cat_p1, 1);
  sk_create_mapping(path, 64 * 1024 * 1024);
  assert(sk_vtable_arena_active());

  sk_global_lock();
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  char* raw = SKIP_Obstack_alloc(sizeof(void*) + sizeof(void*));
  sk_class_inst_t* box = (sk_class_inst_t*)raw;
  box->vtable = g_box_vtable;
  ((void**)box->data)[0] = g_msg.data;

  char* p_box = (char*)SKIP_intern_shared(box->data);
  void** vt = container_of(p_box, sk_class_inst_t, data)->vtable;
  assert(sk_is_vtable_arena_ptr(vt));
  assert(((int (*)(void))vt[4])() == 777);
  ginfo->contexts = p_box;
  SKIP_destroy_Obstack(saved);
  sk_global_unlock();
  return sk_read_image_base();
}

__attribute__((visibility("default"))) void so_p1_verify_synced(void) {
  // Taking sk_global_lock() must lazily sync the new class appended by P2 into
  // P1's private VTABLE_ARENA_ADDR as a sentinel vtable backed by saved_gctype.
  sk_global_lock();
  assert(sk_get_persisted_type_count() == 2);
  const sk_persisted_type_desc_t* ents = sk_get_persisted_type_entries();
  void** extra_vt = (void**)((char*)VTABLE_ARENA_ADDR + ents[1].arena_offset);
  assert(extra_vt[0] == (void*)&sk_stale_closure_trap);
  const SKIP_gc_type_t* ty = (const SKIP_gc_type_t*)extra_vt[1];
  assert(ty != NULL && sk_is_blob_ptr((void*)ty));
  assert(strcmp((const char*)(ty + 1), "SoTest.Extra") == 0);
  sk_global_unlock();
}

__attribute__((visibility("default"))) uint64_t so_p2_load(char* path) {
  // P2 registers both Box and Extra (simulating a second concurrent process
  // loading the shared library at a different ASLR address, with an extra
  // class not known to P1).
  SKIP_register_type_catalog(g_cat_p2, 2);
  sk_load_mapping(path);
  assert(sk_vtable_arena_active());
  assert(sk_get_persisted_type_count() == 2);

  sk_global_lock();
  char* p_box = (char*)ginfo->contexts;
  assert(p_box != NULL);
  void** vt = container_of(p_box, sk_class_inst_t, data)->vtable;
  assert(sk_is_vtable_arena_ptr(vt));
  // Dispatches into P2's own mapped .so!
  assert(((int (*)(void))vt[4])() == 777);
  assert(vt[1] == &g_box_gctype.hdr);
  char* s = (char*)((void**)p_box)[0];
  assert(strcmp(s, "from_so_1") == 0);
  sk_global_unlock();
  return sk_read_image_base();
}

#else  // runner executable

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

typedef uint64_t (*so_entry_fn)(char*);
typedef void (*so_void_fn)(void);

int main(int argc, char** argv) {
  assert(argc == 2);
  const char* so_path = argv[1];

  char dir[] = "/tmp/skip-so-aslr-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);

  int p1_ready[2], p2_done[2], p1_done[2];
  assert(pipe(p1_ready) == 0);
  assert(pipe(p2_done) == 0);
  assert(pipe(p1_done) == 0);

  pid_t p1 = fork();
  assert(p1 >= 0);
  if (p1 == 0) {
    close(p1_ready[0]);
    close(p2_done[1]);
    close(p1_done[0]);
    void* h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    assert(h != NULL);
    so_entry_fn p1_create = (so_entry_fn)dlsym(h, "so_p1_create");
    so_void_fn p1_verify = (so_void_fn)dlsym(h, "so_p1_verify_synced");
    assert(p1_create != NULL && p1_verify != NULL);
    uint64_t base1 = p1_create(path);
    assert(write(p1_ready[1], &base1, sizeof(base1)) == (ssize_t)sizeof(base1));
    char tok = 0;
    assert(read(p2_done[0], &tok, 1) == 1);
    p1_verify();
    assert(write(p1_done[1], "x", 1) == 1);
    _exit(0);
  }

  close(p1_ready[1]);
  uint64_t base1 = 0;
  assert(read(p1_ready[0], &base1, sizeof(base1)) == (ssize_t)sizeof(base1));

  // Spawn P2 in a fresh exec'd child (or dlopen after reserving memory) while
  // P1 is still alive holding LOCK_SH on state.db.
  pid_t p2 = fork();
  assert(p2 >= 0);
  if (p2 == 0) {
    close(p2_done[0]);
    close(p1_done[1]);
    // Occupy P1's .so load address (1 page so it never overlaps adjacent
    // libraries) so dlopen() in P2 is guaranteed to map the shared library at
    // a different virtual base address (deterministic ASLR).
    if (base1 != 0) {
      size_t pgsz = (size_t)sysconf(_SC_PAGESIZE);
#ifdef MAP_FIXED_NOREPLACE
      void* guard =
          mmap((void*)(uintptr_t)base1, pgsz, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      assert(guard == (void*)(uintptr_t)base1 ||
             (guard == MAP_FAILED && errno == EEXIST));
#else
      (void)mmap((void*)(uintptr_t)base1, pgsz, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    }
    void* h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    assert(h != NULL);
    so_entry_fn p2_load = (so_entry_fn)dlsym(h, "so_p2_load");
    assert(p2_load != NULL);
    uint64_t base2 = p2_load(path);
#ifdef __linux__
    assert(base1 != 0 && base2 != 0 && base2 != base1);
#else
    assert(base1 == 0 || base2 != base1);
#endif
    assert(write(p2_done[1], "y", 1) == 1);
    char tok = 0;
    assert(read(p1_done[0], &tok, 1) == 1);
    _exit(0);
  }

  close(p2_done[0]);
  close(p2_done[1]);
  close(p1_done[0]);
  close(p1_done[1]);

  int st1 = 0, st2 = 0;
  assert(waitpid(p1, &st1, 0) == p1);
  assert(waitpid(p2, &st2, 0) == p2);
  assert(WIFEXITED(st1) && WEXITSTATUS(st1) == 0);
  assert(WIFEXITED(st2) && WEXITSTATUS(st2) == 0);

  unlink(path);
  unlink(bpath);
  rmdir(dir);
  printf("persistent_so_concurrent_aslr: OK\n");
  return 0;
}

#endif
