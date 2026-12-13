// Regression test for separate persistent binary/noscan mapping (.blobs) and
// persistent string deduplication (open-addressed intern table with
// backward-shift deletion, growth, reload persistence, and nonce validation).
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "../palloc.c"
#include "../string.c"

void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void sk_free_root(Contexts root) {
  (void)root;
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
char* SKIP_Obstack_alloc(size_t size) {
  return (char*)sk_malloc(size);
}
SKIP_gc_type_t* get_gc_type(char* obj) {
  (void)obj;
  abort();
}
sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

static char* make_temp_string(const char* text, uint32_t forced_hash) {
  uint32_t len = (uint32_t)strlen(text);
  char* mem = (char*)malloc(sk_string_header_size + len + 1);
  assert(mem != NULL);
  sk_string_t* hdr = (sk_string_t*)mem;
  hdr->size = len;
  char* obj = mem + sk_string_header_size;
  memcpy(obj, text, len + 1);
  if (forced_hash != 0) {
    hdr->hash = forced_hash | 0x2u;
  } else {
    sk_string_set_hash(obj);
  }
  return obj;
}

static void free_temp_string(char* obj) {
  free(obj - sk_string_header_size);
}

static uintptr_t str_refcount(char* s) {
  return *((uintptr_t*)s - 2);
}

static void decr_and_free_str(char* s) {
  uintptr_t* rc = (uintptr_t*)s - 2;
  assert(*rc > 0);
  *rc = *rc - 1;
  if (*rc == 0) {
    sk_unintern_string(s);
    size_t memsize = get_sk_string(s)->size + 1 + sk_string_header_size;
    sk_pfree_size(s - sk_string_header_size - sizeof(uintptr_t),
                  memsize + sizeof(uintptr_t));
  }
}

int main(void) {
  char dir[] = "/tmp/skip-blobs-dedup-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);

  sk_create_mapping(path, 64 * 1024 * 1024);
  sk_global_lock();

  // 1. Graph vs blobs address separation.
  void* gptr = sk_palloc(64);
  void* bptr = sk_palloc_noscan(64);
  assert(!sk_is_static(gptr) && !sk_is_blob_ptr(gptr));
  assert(!sk_is_static(bptr) && sk_is_blob_ptr(bptr));
  assert((char*)gptr >= (char*)BOTTOM_ADDR && (char*)gptr < ginfo->end);
  assert((char*)bptr >= (char*)BLOBS_BOTTOM_ADDR && (char*)bptr < binfo->end);
  sk_pfree_size(gptr, 64);
  sk_pfree_size(bptr, 64);
  assert(ginfo->total_palloc_size == 0);
  assert(binfo->total_palloc_size == 0);

  // 2. String deduplication: empty, short (< 8B), and normal strings.
  const char* samples[] = {"", "a", "Int", "Box<Int>", "a longer test string"};
  for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
    char* t1 = make_temp_string(samples[i], 0);
    char* t2 = make_temp_string(samples[i], 0);
    char* i1 = sk_intern_string_palloc(t1);
    char* i2 = sk_intern_string_palloc(t2);
    assert(sk_is_blob_ptr(i1));
    assert(i1 == i2);
    assert(str_refcount(i1) == 2);
    free_temp_string(t1);
    free_temp_string(t2);
  }
  assert(binfo->str_tab_len == 5);

  // 3. Forced hash collisions + backward-shift deletion.
  char* c1 = make_temp_string("coll_aaa", 0x12345679u);
  char* c2 = make_temp_string("coll_bbb", 0x12345679u);
  char* c3 = make_temp_string("coll_ccc", 0x12345679u);
  char* ic1 = sk_intern_string_palloc(c1);
  char* ic2 = sk_intern_string_palloc(c2);
  char* ic3 = sk_intern_string_palloc(c3);
  assert(ic1 != ic2 && ic2 != ic3 && ic1 != ic3);
  // Delete the first colliding entry; ic2 and ic3 must still be found!
  decr_and_free_str(ic1);
  char* ic2_again = sk_intern_string_palloc(c2);
  char* ic3_again = sk_intern_string_palloc(c3);
  assert(ic2_again == ic2 && str_refcount(ic2) == 2);
  assert(ic3_again == ic3 && str_refcount(ic3) == 2);
  decr_and_free_str(ic2_again);
  decr_and_free_str(ic2);
  decr_and_free_str(ic3_again);
  decr_and_free_str(ic3);
  free_temp_string(c1);
  free_temp_string(c2);
  free_temp_string(c3);
  assert(binfo->str_tab_len == 5);

  // 4. Table growth (> 16384 initial cap) + blob file growth (> 4 MiB).
  const size_t N = 20000;
  char** kept = (char**)malloc(N * sizeof(char*));
  assert(kept != NULL);
  for (size_t i = 0; i < N; i++) {
    char buf[64];
    snprintf(buf, sizeof(buf), "unique_key_%zu_padding_for_blob_growth", i);
    char* tmp = make_temp_string(buf, 0);
    kept[i] = sk_intern_string_palloc(tmp);
    assert(sk_is_blob_ptr(kept[i]));
    free_temp_string(tmp);
  }
  assert(binfo->str_tab_cap >= 32768);
  assert(binfo->str_tab_len == N + 5);
  // Verify dedup after growth.
  for (size_t i = 0; i < 100; i++) {
    char buf[64];
    snprintf(buf, sizeof(buf), "unique_key_%zu_padding_for_blob_growth",
             i * 199);
    char* tmp = make_temp_string(buf, 0);
    char* dup = sk_intern_string_palloc(tmp);
    assert(dup == kept[i * 199]);
    assert(str_refcount(dup) == 2);
    decr_and_free_str(dup);
    free_temp_string(tmp);
  }

  // Trigger blob file growth past BLOBS_INITIAL_CAPACITY (4 MiB).
  void* big = sk_palloc_noscan(5 * 1024 * 1024);
  assert(sk_is_blob_ptr(big));
  memset(big, 0x5a, 5 * 1024 * 1024);
  sk_pfree_size(big, 5 * 1024 * 1024);
  struct stat bst;
  assert(fstat(sk_blobs_fd, &bst) == 0 &&
         (size_t)bst.st_size > BLOBS_INITIAL_CAPACITY + 1);

  // Remember pointer of kept[42] to verify reload dedup in child process.
  char* expected_ptr = kept[42];
  free(kept);
  sk_global_unlock();
  close(sk_data_fd);
  sk_data_fd = -1;
  close(sk_blobs_fd);
  sk_blobs_fd = -1;

  // 5. Reload in child: interning the same string returns the exact persisted
  // ptr.
  pid_t child = fork();
  if (child == 0) {
    sk_load_mapping(path);
    sk_global_lock();
    char* tmp = make_temp_string("unique_key_42_padding_for_blob_growth", 0);
    char* reloaded = sk_intern_string_palloc(tmp);
    assert(reloaded == expected_ptr);
    assert(str_refcount(reloaded) == 2);
    free_temp_string(tmp);
    sk_global_unlock();
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0);

  // 6. Corrupted nonce in .blobs must be rejected with ERROR_MAPPING_VERSION.
  int bfd = open(bpath, O_RDWR);
  assert(bfd >= 0);
  uint64_t bad_nonce = 0xdeadbeefULL;
  assert(pwrite(bfd, &bad_nonce, sizeof(bad_nonce),
                offsetof(blob_mapping_t, db_nonce)) ==
         (ssize_t)sizeof(bad_nonce));
  close(bfd);
  child = fork();
  if (child == 0) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, STDERR_FILENO);
    sk_load_mapping(path);
    _exit(0);
  }
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
         WEXITSTATUS(status) == ERROR_MAPPING_VERSION);

  unlink(path);
  unlink(bpath);
  rmdir(dir);
  printf("persistent blobs and string dedup: OK\n");
  return 0;
}
