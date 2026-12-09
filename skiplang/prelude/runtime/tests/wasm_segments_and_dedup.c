// Wasm32 regression test for 64 KiB dual-pool segments (graph vs noscan),
// cross-size-class segment reuse without growing bump_pointer, and persistent
// string deduplication with backward-shift deletion.
#define SKIP32 1
#include "../memory.c"
#include "../runtime.c"
#include "../runtime32_specific.c"
#include "../string.c"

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

void sk_persistent_write(char* addr, size_t size) {
  (void)addr;
  (void)size;
}

void js_throw(void* exc, uint32_t rethow) {
  (void)exc;
  (void)rethow;
  __builtin_trap();
}

void js_replace_exn(void* old, void* n) {
  (void)old;
  (void)n;
}

char* sk_get_external_pointer(void) {
  return NULL;
}

void SKIP_destroy_Obstack(void* p) {
  (void)p;
}
void SKIP_gc_set_exn_root(void* exc) {
  (void)exc;
}

char* SKIP_Obstack_alloc(size_t size) {
  return (char*)sk_malloc(size);
}

void SKIP_throw_cruntime(int32_t code) {
  (void)code;
  __builtin_trap();
}

void SKIP_invalid_utf8(void) {
  __builtin_trap();
}

void sk_incr_ref_count(void* obj) {
  uintptr_t* rc = (uintptr_t*)obj - 3;
  *rc = *rc + 1;
}

static uintptr_t str_refcount(char* s) {
  return *((uintptr_t*)s - 3);
}

static void decr_and_free_str(char* s) {
  uintptr_t* rc = (uintptr_t*)s - 3;
  if (*rc == 0) __builtin_trap();
  *rc = *rc - 1;
  if (*rc == 0) {
    sk_unintern_string(s);
    size_t memsize = get_sk_string(s)->size + 1 + sk_string_header_size;
    sk_pfree_size(s - sk_string_header_size - sizeof(uintptr_t),
                  memsize + sizeof(uintptr_t));
  }
}

static char* make_temp_string(const char* text, uint32_t forced_hash) {
  uint32_t len = 0;
  while (text[len] != '\0') len++;
  char* mem = (char*)sk_malloc(sk_string_header_size + len + 1);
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
  size_t len = get_sk_string(obj)->size;
  sk_free_size(obj - sk_string_header_size, sk_string_header_size + len + 1);
}

static void dummy_gc_oom_hook(void) {}

int check_wasm_segments_and_dedup(void) {
  // 1. Separate 64 KiB segments for graph vs noscan.
  void* g = sk_palloc(64);
  void* n = sk_palloc_noscan(64);
  sk32_seg_t* gseg = (sk32_seg_t*)((uintptr_t)g & ~SK32_SEG_MASK);
  sk32_seg_t* nseg = (sk32_seg_t*)((uintptr_t)n & ~SK32_SEG_MASK);
  if (gseg == nseg) return 1;
  if (gseg->is_noscan != 0 || nseg->is_noscan != 1) return 2;
  sk_pfree_size(g, 64);
  sk_pfree_size(n, 64);
  if (total_size != 0 || sk32_free_seg_count != 2) return 3;

  // 2. Cross-size-class reuse without advancing bump_pointer.
  void* ptrs[2048];
  for (int i = 0; i < 2048; i++) ptrs[i] = sk_palloc(56);
  unsigned char* bump_after_56 = bump_pointer;
  for (int i = 0; i < 2048; i++) sk_pfree_size(ptrs[i], 56);
  if (total_size != 0 || sk32_free_seg_count < 2) return 4;

  // Allocate 4096-byte chunks into the freed 56-byte segments.
  for (int i = 0; i < 30; i++) ptrs[i] = sk_palloc(4096);
  if (bump_pointer != bump_after_56) return 5;
  for (int i = 0; i < 30; i++) sk_pfree_size(ptrs[i], 4096);
  if (total_size != 0) return 6;

  // 3. String deduplication in noscan segments + collisions + backward shift.
  char* t1 = make_temp_string("hello_wasm", 0);
  char* t2 = make_temp_string("hello_wasm", 0);
  char* i1 = sk_intern_string_palloc(t1);
  char* i2 = sk_intern_string_palloc(t2);
  if (i1 != i2 || str_refcount(i1) != 2) return 7;
  sk32_seg_t* sseg = (sk32_seg_t*)((uintptr_t)i1 & ~SK32_SEG_MASK);
  if (sseg->is_noscan != 1) return 8;
  free_temp_string(t1);
  free_temp_string(t2);

  char* c1 = make_temp_string("wcoll_a", 0x55aa55a9u);
  char* c2 = make_temp_string("wcoll_b", 0x55aa55a9u);
  char* c3 = make_temp_string("wcoll_c", 0x55aa55a9u);
  char* ic1 = sk_intern_string_palloc(c1);
  char* ic2 = sk_intern_string_palloc(c2);
  char* ic3 = sk_intern_string_palloc(c3);
  if (ic1 == ic2 || ic2 == ic3 || ic1 == ic3) return 9;
  decr_and_free_str(ic1);
  char* ic2b = sk_intern_string_palloc(c2);
  char* ic3b = sk_intern_string_palloc(c3);
  if (ic2b != ic2 || ic3b != ic3) return 10;
  decr_and_free_str(ic2b);
  decr_and_free_str(ic2);
  decr_and_free_str(ic3b);
  decr_and_free_str(ic3);
  decr_and_free_str(i2);
  decr_and_free_str(i1);
  free_temp_string(c1);
  free_temp_string(c2);
  free_temp_string(c3);
  if (sk32_str_tab_len != 0) return 11;

  // 4. Persistent segment quarantine when local GC is enabled: segments freed
  //    by `sk_pfree_size` are immediately reusable by `sk_palloc*`, never
  //    handed to `sk_malloc` (GC blocks) until
  //    `sk_memory_release_persistent_quarantine()` runs after a major GC.
  sk_memory_set_gc_oom_hook(dummy_gc_oom_hook);
  // Drain existing free segments so the next sk_malloc(65536) would have to
  // bump unless a non-quarantined free segment exists.
  void* held[64];
  size_t held_n = 0;
  while (sk32_free_segs != NULL && held_n < 64) {
    held[held_n++] = sk_malloc(SK32_SEG_SIZE);
  }
  void* qp = sk_palloc(64);
  sk32_seg_t* qseg = (sk32_seg_t*)((uintptr_t)qp & ~SK32_SEG_MASK);
  sk_pfree_size(qp, 64);
  if (sk32_quarantine_p_segs != qseg || sk32_free_segs != NULL) return 12;
  // GC block allocation (`sk_malloc(65536)`) must NOT reuse `qseg`.
  void* gc_blk = sk_malloc(SK32_SEG_SIZE);
  if ((sk32_seg_t*)gc_blk == qseg) return 13;
  // Persistent allocation (`sk_palloc`) DOES immediately reuse `qseg`.
  void* qp2 = sk_palloc(64);
  if ((sk32_seg_t*)((uintptr_t)qp2 & ~SK32_SEG_MASK) != qseg) return 14;
  sk_pfree_size(qp2, 64);
  if (sk32_quarantine_p_segs != qseg) return 15;
  // After major GC releases quarantine, `sk_malloc(65536)` can reuse `qseg`.
  sk_memory_release_persistent_quarantine();
  if (sk32_quarantine_p_segs != NULL) return 16;
  void* gc_blk2 = sk_malloc(SK32_SEG_SIZE);
  if ((sk32_seg_t*)gc_blk2 != qseg) return 17;
  sk_free_size(gc_blk2, SK32_SEG_SIZE);
  sk_free_size(gc_blk, SK32_SEG_SIZE);
  for (size_t i = 0; i < held_n; i++) {
    sk_free_size(held[i], SK32_SEG_SIZE);
  }
  sk_memory_set_gc_oom_hook(NULL);

  // 5. Large (> 64 KiB) blocks (e.g. 1 MiB obstack pages) stay intact on the
  //    per-slot free list so multiple freed pages are reused in O(1) without
  //    advancing bump_pointer.
  void* pages[4];
  for (int i = 0; i < 4; i++) pages[i] = sk_malloc(1024 * 1024);
  unsigned char* bump_after_pages = bump_pointer;
  for (int i = 0; i < 4; i++) sk_free_size(pages[i], 1024 * 1024);
  for (int i = 0; i < 4; i++) pages[i] = sk_malloc(1024 * 1024);
  if (bump_pointer != bump_after_pages) return 18;
  for (int i = 0; i < 4; i++) sk_free_size(pages[i], 1024 * 1024);

  return 0;
}
