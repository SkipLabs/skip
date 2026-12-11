// Regression test for homogeneous 64 KiB persistent segments:
// - partial <-> full <-> empty transitions
// - cross-size-class reuse of freed segments without bumping `head`
// - MADV_DONTNEED + FALLOC_FL_PUNCH_HOLE on empty segments and large extents
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../palloc.c"

void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}

int main(void) {
  char dir[] = "/tmp/skip-seg-reclaim-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char path[256];
  char bpath[256];
  snprintf(path, sizeof(path), "%s/state.db", dir);
  snprintf(bpath, sizeof(bpath), "%s/state.db.blobs", dir);

  sk_create_mapping(path, 64 * 1024 * 1024);
  sk_global_lock();

  // 1. Fill ~4 MiB with 56-byte chunks, touching every byte.
  const size_t n56 = 70000;
  void** ptrs56 = (void**)malloc(n56 * sizeof(void*));
  assert(ptrs56 != NULL);
  for (size_t i = 0; i < n56; i++) {
    ptrs56[i] = sk_palloc(56);
    assert(ptrs56[i] != NULL);
    memset(ptrs56[i], (int)(i & 0xff), 56);
  }
  char* head_after_56 = ginfo->head;
  assert(ginfo->total_palloc_size == n56 * 56);

  // Free all 56-byte chunks: every segment must return to free_segs.
  for (size_t i = 0; i < n56; i++) {
    sk_pfree_size(ptrs56[i], 56);
  }
  free(ptrs56);
  assert(ginfo->total_palloc_size == 0);
  assert(ginfo->pool.free_seg_count >= 50);
  assert(ginfo->pool.punched_bytes >= 50 * (SK_SEG_SIZE - sk_os_page_size()));
  for (size_t s = 0; s < SK_SMALL_SLOT_COUNT; s++) {
    for (unsigned b = 0; b < SK_PARTIAL_BUCKETS; b++) {
      assert(ginfo->pool.partial.buckets[s][b] == NULL);
    }
  }

  // 2. Cross-class reuse: allocate 4096-byte chunks into those exact segments!
  //    Each 64 KiB segment holds 15 chunks of 4096 bytes.
  const size_t n4k = 50 * 15;
  void** ptrs4k = (void**)malloc(n4k * sizeof(void*));
  assert(ptrs4k != NULL);
  for (size_t i = 0; i < n4k; i++) {
    ptrs4k[i] = sk_palloc(4096);
    assert(ptrs4k[i] != NULL);
    memset(ptrs4k[i], 0x3c, 4096);
  }
  // Head must NOT have bumped at all — 100% cross-class segment reuse!
  // Reused segments must also decrement pool.punched_bytes.
  assert(ginfo->head == head_after_56);
  assert(ginfo->total_palloc_size == n4k * 4096);
  assert(ginfo->pool.punched_bytes < (uint64_t)(ginfo->head - (char*)ginfo));

  // Free half, re-allocate, then free all (tests full -> partial -> full ->
  // empty).
  for (size_t i = 0; i < n4k; i += 2) {
    sk_pfree_size(ptrs4k[i], 4096);
  }
  for (size_t i = 0; i < n4k; i += 2) {
    ptrs4k[i] = sk_palloc(4096);
    memset(ptrs4k[i], 0x7e, 4096);
  }
  assert(ginfo->head == head_after_56);
  for (size_t i = 0; i < n4k; i++) {
    sk_pfree_size(ptrs4k[i], 4096);
  }
  free(ptrs4k);
  assert(ginfo->total_palloc_size == 0);

  // 3. Large extents (> 16 KiB): 64 KiB reuses free_segs; 512 KiB uses
  // large_free.
  void* l64 = sk_palloc(64 * 1024);
  assert(ginfo->head == head_after_56);
  memset(l64, 0xaa, 64 * 1024);
  sk_pfree_size(l64, 64 * 1024);

  void* l512a = sk_palloc(512 * 1024);
  memset(l512a, 0xbb, 512 * 1024);
  char* head_after_512 = ginfo->head;
  sk_pfree_size(l512a, 512 * 1024);
  assert(ginfo->pool.large_free_count == 1);
  void* l512b = sk_palloc(512 * 1024);
  assert(l512b == l512a);
  assert(ginfo->head == head_after_512);
  sk_pfree_size(l512b, 512 * 1024);
  assert(ginfo->total_palloc_size == 0);

  // 4. Same check on blobs pool (sk_palloc_noscan).
  const size_t nb = 10000;
  void** bptrs = (void**)malloc(nb * sizeof(void*));
  for (size_t i = 0; i < nb; i++) {
    bptrs[i] = sk_palloc_noscan(128);
    memset(bptrs[i], 0x11, 128);
  }
  char* bhead = binfo->head;
  for (size_t i = 0; i < nb; i++) {
    sk_pfree_size(bptrs[i], 128);
  }
  free(bptrs);
  assert(binfo->total_palloc_size == 0);
  assert(binfo->pool.free_seg_count > 0);
  void* b4k = sk_palloc_noscan(4096);
  assert(binfo->head == bhead);
  sk_pfree_size(b4k, 4096);
  assert(binfo->total_palloc_size == 0);

  sk_global_unlock();
  close(sk_data_fd);
  sk_data_fd = -1;
  close(sk_blobs_fd);
  sk_blobs_fd = -1;
  unlink(path);
  unlink(bpath);
  rmdir(dir);
  printf("persistent segments reclaim: OK\n");
  return 0;
}
