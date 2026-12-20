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

static void* oom_release_segs[4] = {0};
static int oom_hook_called = 0;
static void release_segs_oom_hook(void) {
  oom_hook_called++;
  for (int i = 0; i < 4; i++) {
    if (oom_release_segs[i] != NULL) {
      sk_free_size(oom_release_segs[i], SK32_SEG_SIZE);
      oom_release_segs[i] = NULL;
    }
  }
}

static void dummy_gc_oom_hook(void) {}

static int grow_hook_calls = 0;
static uintptr_t grow_hook_last_limit = 0;
static void test_grow_hook(uintptr_t new_limit) {
  grow_hook_calls++;
  grow_hook_last_limit = new_limit;
  heap_end = (unsigned char*)new_limit;
}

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
  size_t baseline_total_size = total_size;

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
  if (sk32_free_segs != NULL) return 37;
  void* qp = sk_palloc(64);
  sk32_seg_t* qseg = (sk32_seg_t*)((uintptr_t)qp & ~SK32_SEG_MASK);
  sk_pfree_size(qp, 64);
  if (sk32_quarantine_p_segs != qseg || sk32_quarantine_p_seg_count != 1 ||
      sk32_free_segs != NULL) {
    return 12;
  }
  // GC block allocation (`sk_malloc(65536)`) must NOT reuse `qseg`.
  void* gc_blk = sk_malloc(SK32_SEG_SIZE);
  if ((sk32_seg_t*)gc_blk == qseg) return 13;
  // Persistent allocation (`sk_palloc`) DOES immediately reuse `qseg`.
  void* qp2 = sk_palloc(64);
  if ((sk32_seg_t*)((uintptr_t)qp2 & ~SK32_SEG_MASK) != qseg) return 14;
  if (sk32_quarantine_p_seg_count != 0) return 42;
  sk_pfree_size(qp2, 64);
  if (sk32_quarantine_p_segs != qseg || sk32_quarantine_p_seg_count != 1) {
    return 15;
  }
  // After major GC releases quarantine, `sk_malloc(65536)` can reuse `qseg`.
  sk_memory_release_persistent_quarantine();
  if (sk32_quarantine_p_segs != NULL || sk32_quarantine_p_seg_count != 0) {
    return 16;
  }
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

  // 6. Draining large blocks for a 64 KiB segment at OOM must only split ONE
  //    (smallest) large block, leaving larger blocks intact on sk32_large_free.
  //    Trigger via a small allocation (`sk_malloc(64)`) with an empty partial
  //    list and empty `sk32_free_segs` so `sk32_alloc_pool` directly calls
  //    `sk32_bump_segs(SK32_SEG_SIZE)` -> `sk32_drain_one_large_block`.
  {
    void* drain_held[128];
    size_t drain_n = 0;
    while (sk32_free_segs != NULL && drain_n < 128) {
      drain_held[drain_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    if (sk32_free_segs != NULL) return 19;
    if (sk32_partial_table(0, 0)[sk_slot_of_size(64)] != NULL) return 20;
    void* small_large = sk_malloc(256 * 1024);
    void* big_large = sk_malloc(2 * 1024 * 1024);
    sk_free_size(small_large, 256 * 1024);
    sk_free_size(big_large, 2 * 1024 * 1024);
    unsigned char* saved_end = heap_end;
    heap_end = bump_pointer;
    void* small_obj = sk_malloc(64);
    if (small_obj == NULL) return 21;
    // Splitting the single 256 KiB block yields 4 segments: 1 used for
    // `small_obj`, 3 remaining in `sk32_free_segs`.
    if (sk32_free_seg_count != 3) return 22;
    // The 2 MiB block must still be intact and reusable without OOM.
    void* big_again = sk_malloc(2 * 1024 * 1024);
    heap_end = saved_end;
    if (big_again != big_large) return 23;
    sk_free_size(big_again, 2 * 1024 * 1024);
    sk_free_size(small_obj, 64);
    for (size_t i = 0; i < drain_n; i++) {
      sk_free_size(drain_held[i], SK32_SEG_SIZE);
    }
  }

  // 7. Coalescing contiguous 64 KiB segments in sk32_free_segs into a > 64 KiB
  //    block on the OOM slow path (even when freed out of order).
  {
    // Drain free_segs and bump 8 physically contiguous 64 KiB segments.
    void* drain_held[128];
    size_t drain_n = 0;
    while (sk32_free_segs != NULL && drain_n < 128) {
      drain_held[drain_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    if (sk32_free_segs != NULL) return 24;
    // Also drain any large free blocks so only free_segs can satisfy 256 KiB,
    // recording every pointer so nothing is leaked.
    void* large_held[64];
    size_t large_held_sz[64];
    size_t large_n = 0;
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) {
      while (sk32_large_free[s] != NULL) {
        if (large_n >= 64) return 25;
        size_t sz = sk_size_of_slot((slot_t)s);
        large_held[large_n] = sk_malloc(sz);
        large_held_sz[large_n] = sz;
        large_n++;
      }
    }
    void* contig[8];
    for (int i = 0; i < 8; i++) contig[i] = sk_malloc(SK32_SEG_SIZE);
    // Free in scrambled order into sk32_free_segs.
    int order[8] = {5, 1, 7, 3, 0, 6, 2, 4};
    for (int i = 0; i < 8; i++) {
      sk_free_size(contig[order[i]], SK32_SEG_SIZE);
    }
    unsigned char* saved_end = heap_end;
    heap_end = bump_pointer;
    void* coalesced = sk_malloc(256 * 1024);
    heap_end = saved_end;
    if (coalesced == NULL) return 26;
    // Verify the coalesced block lies within the 8-segment contiguous range.
    if ((uintptr_t)coalesced < (uintptr_t)contig[0] ||
        (uintptr_t)coalesced + 256 * 1024 >
            (uintptr_t)contig[7] + SK32_SEG_SIZE) {
      return 27;
    }
    sk_free_size(coalesced, 256 * 1024);
    for (size_t i = 0; i < large_n; i++) {
      sk_free_size(large_held[i], large_held_sz[i]);
    }
    for (size_t i = 0; i < drain_n; i++) {
      sk_free_size(drain_held[i], SK32_SEG_SIZE);
    }
  }

  // 8. OOM GC hook releasing 64 KiB segments followed by coalescing satisfies
  //    a > 64 KiB allocation at the Wasm linear memory limit.
  {
    void* drain_held[128];
    size_t drain_n = 0;
    while (sk32_free_segs != NULL && drain_n < 128) {
      drain_held[drain_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    if (sk32_free_segs != NULL) return 28;
    void* large_held[64];
    size_t large_held_sz[64];
    size_t large_n = 0;
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) {
      while (sk32_large_free[s] != NULL) {
        if (large_n >= 64) return 29;
        size_t sz = sk_size_of_slot((slot_t)s);
        large_held[large_n] = sk_malloc(sz);
        large_held_sz[large_n] = sz;
        large_n++;
      }
    }
    for (int i = 0; i < 4; i++) oom_release_segs[i] = sk_malloc(SK32_SEG_SIZE);
    oom_hook_called = 0;
    sk_memory_set_gc_oom_hook(release_segs_oom_hook);
    unsigned char* saved_end = heap_end;
    heap_end = bump_pointer;
    void* after_gc = sk_malloc(256 * 1024);
    heap_end = saved_end;
    sk_memory_set_gc_oom_hook(NULL);
    if (after_gc == NULL || oom_hook_called != 1) return 30;
    sk_free_size(after_gc, 256 * 1024);
    for (size_t i = 0; i < large_n; i++) {
      sk_free_size(large_held[i], large_held_sz[i]);
    }
    for (size_t i = 0; i < drain_n; i++) {
      sk_free_size(drain_held[i], SK32_SEG_SIZE);
    }
  }

  // 9. Cross-list coalescing for persistent allocations: a contiguous 256 KiB
  //    run split across `sk32_quarantine_p_segs` and `sk32_free_segs` coalesces
  //    for `sk_palloc` while accounting `sk32_free_seg_count` accurately.
  {
    void* drain_held[128];
    size_t drain_n = 0;
    while (sk32_free_segs != NULL && drain_n < 128) {
      drain_held[drain_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    if (sk32_free_segs != NULL) return 31;
    void* large_held[64];
    size_t large_held_sz[64];
    size_t large_n = 0;
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) {
      while (sk32_large_free[s] != NULL) {
        if (large_n >= 64) return 32;
        size_t sz = sk_size_of_slot((slot_t)s);
        large_held[large_n] = sk_malloc(sz);
        large_held_sz[large_n] = sz;
        large_n++;
      }
    }
    sk_memory_set_gc_oom_hook(dummy_gc_oom_hook);
    // Bump 4 physically contiguous 64 KiB segments, interleaving persistent
    // (quarantined on free) and non-persistent (`sk32_free_segs` on free).
    void* m0 = sk_palloc(SK32_SEG_SIZE);
    void* m1 = sk_malloc(SK32_SEG_SIZE);
    void* m2 = sk_palloc(SK32_SEG_SIZE);
    void* m3 = sk_malloc(SK32_SEG_SIZE);
    sk_pfree_size(m0, SK32_SEG_SIZE);
    sk_free_size(m1, SK32_SEG_SIZE);
    sk_pfree_size(m2, SK32_SEG_SIZE);
    sk_free_size(m3, SK32_SEG_SIZE);
    if (sk32_free_seg_count != 2 || sk32_quarantine_p_seg_count != 2 ||
        sk32_quarantine_p_segs == NULL) {
      return 33;
    }
    // O(1) short-circuit when free + quarantined count < requested segments.
    sk32_coalesce_bitmap_scans = 0;
    if (sk32_coalesce_free_segs_for(1, 512 * 1024) != NULL) return 40;
    if (sk32_coalesce_bitmap_scans != 0) return 41;
    // Non-persistent coalescing must NOT touch quarantined persistent segments.
    if (sk32_coalesce_free_segs_for(0, 256 * 1024) != NULL) return 37;
    unsigned char* saved_end = heap_end;
    heap_end = bump_pointer;
    void* p_merged = sk_palloc(256 * 1024);
    heap_end = saved_end;
    if (p_merged != m0) return 34;
    if (sk32_free_seg_count != 0 || sk32_quarantine_p_seg_count != 0 ||
        sk32_quarantine_p_segs != NULL) {
      return 35;
    }
    sk_pfree_size(p_merged, 256 * 1024);
    sk_memory_release_persistent_quarantine();
    sk_memory_set_gc_oom_hook(NULL);
    for (size_t i = 0; i < large_n; i++) {
      sk_free_size(large_held[i], large_held_sz[i]);
    }
    for (size_t i = 0; i < drain_n; i++) {
      sk_free_size(drain_held[i], SK32_SEG_SIZE);
    }
  }

  // Test 7: Same-extent cross-slot reuse at OOM (70 KiB slot 128 -> 128 KiB
  // slot 135 both have 128 KiB backing extents) for both sk_malloc and
  // sk_palloc, without splitting any larger block or throwing OOM.
  {
    void* seg_held[64];
    size_t seg_n = 0;
    while (sk32_free_segs != NULL && seg_n < 64) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    void* lg_held[64];
    size_t lg_sz[64];
    size_t lg_n = 0;
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT && lg_n < 64; s++) {
      while (sk32_large_free[s] != NULL && lg_n < 64) {
        size_t sz = sk_size_of_slot((slot_t)s);
        lg_sz[lg_n] = sz;
        lg_held[lg_n++] = sk_malloc(sz);
      }
    }

    // Non-persistent: free 70 KiB (slot 128, ext=128 KiB), allocate 128 KiB
    // (slot 135, ext=128 KiB) with bump_pointer at heap_end.
    void* p70 = sk_malloc(70 * 1024);
    sk_free_size(p70, 70 * 1024);
    unsigned char* saved_end = heap_end;
    heap_end = bump_pointer;
    void* p128 = sk_malloc(128 * 1024);
    heap_end = saved_end;
    if (p128 != p70) return 38;

    // Persistent (quarantined via active GC OOM hook): same-extent reuse from
    // sk32_p_large_free[128] for a 128 KiB sk_palloc at OOM (keep p128 live so
    // sk32_large_free[135] stays empty).
    sk_memory_set_gc_oom_hook(dummy_gc_oom_hook);
    void* q70 = sk_palloc(70 * 1024);
    sk_pfree_size(q70, 70 * 1024);
    saved_end = heap_end;
    heap_end = bump_pointer;
    void* q128 = sk_palloc(128 * 1024);
    heap_end = saved_end;
    if (q128 != q70) return 39;
    sk_pfree_size(q128, 128 * 1024);
    sk_free_size(p128, 128 * 1024);
    sk_memory_release_persistent_quarantine();
    sk_memory_set_gc_oom_hook(NULL);

    for (size_t i = 0; i < lg_n; i++) {
      sk_free_size(lg_held[i], lg_sz[i]);
    }
    for (size_t i = 0; i < seg_n; i++) {
      sk_free_size(seg_held[i], SK32_SEG_SIZE);
    }
  }

  // 10. 4 GiB wraparound guard: 65536 Wasm pages must clamp to UINTPTR_MAX
  //     instead of wrapping to 0 in 32-bit arithmetic.
  if (sk32_limit_from_pages(65535) != (uintptr_t)0xFFFF0000U) return 43;
  if (sk32_limit_from_pages(65536) != UINTPTR_MAX) return 44;
  if (sk32_limit_from_pages(65537) != UINTPTR_MAX) return 45;
  if (sk32_coalesce_free_segs_for(0, 0) != NULL) return 46;

  // 11. sk32_bump_segs must exhaust fallbacks instead of early-throwing when
  //     bump_pointer is in the final 64 KiB (cur > UINTPTR_MAX -
  //     SK32_SEG_MASK).
  {
    void* seg_held[128];
    size_t seg_n = 0;
    while (sk32_free_segs != NULL && seg_n < 128) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    if (sk32_free_segs != NULL) return 47;
    void* lg_held[64];
    size_t lg_sz[64];
    size_t lg_n = 0;
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT - 1 && lg_n < 64; s++) {
      while (sk32_large_free[s] != NULL && lg_n < 64) {
        size_t sz = sk_size_of_slot((slot_t)s);
        lg_sz[lg_n] = sz;
        lg_held[lg_n++] = sk_malloc(sz);
      }
    }
    // Check sk32_bump_would_oom boundary arithmetic near 4 GiB.
    unsigned char* saved_bp = bump_pointer;
    unsigned char* saved_end = heap_end;
    heap_end = (unsigned char*)UINTPTR_MAX;
    uintptr_t aligned = 0;
    bump_pointer = (unsigned char*)(uintptr_t)0xFFFE0000U;
    if (sk32_bump_would_oom(SK32_SEG_SIZE, &aligned) != 0 ||
        aligned != (uintptr_t)0xFFFE0000U) {
      bump_pointer = saved_bp;
      heap_end = saved_end;
      return 48;
    }
    bump_pointer = (unsigned char*)(uintptr_t)0xFFFF0000U;
    if (sk32_bump_would_oom(SK32_SEG_SIZE, NULL) != 1) {
      bump_pointer = saved_bp;
      heap_end = saved_end;
      return 49;
    }
    bump_pointer = saved_bp;
    heap_end = saved_end;

    // Small allocation at cur = 0xFFFF0001 must drain a free 256 KiB block.
    void* b256 = sk_malloc(256 * 1024);
    sk_free_size(b256, 256 * 1024);
    saved_bp = bump_pointer;
    saved_end = heap_end;
    bump_pointer = (unsigned char*)(uintptr_t)0xFFFF0001U;
    void* small_obj = sk_malloc(64);
    bump_pointer = saved_bp;
    heap_end = saved_end;
    if (small_obj == NULL || sk32_free_seg_count != 3) return 50;
    sk_free_size(small_obj, 64);
    while (sk32_free_segs != NULL && seg_n < 128) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }

    // Large allocation at cur = 0xFFFF0001 must coalesce two contiguous 128 KiB
    // blocks rather than throwing early in sk32_bump_segs.
    void* c1 = sk_malloc(128 * 1024);
    void* c2 = sk_malloc(128 * 1024);
    sk_free_size(c1, 128 * 1024);
    sk_free_size(c2, 128 * 1024);
    saved_bp = bump_pointer;
    saved_end = heap_end;
    bump_pointer = (unsigned char*)(uintptr_t)0xFFFF0001U;
    void* big_obj = sk_malloc(256 * 1024);
    bump_pointer = saved_bp;
    heap_end = saved_end;
    if (big_obj != c1) return 51;
    sk_free_size(big_obj, 256 * 1024);

    for (size_t i = 0; i < lg_n; i++) {
      sk_free_size(lg_held[i], lg_sz[i]);
    }
    for (size_t i = 0; i < seg_n; i++) {
      sk_free_size(seg_held[i], SK32_SEG_SIZE);
    }
  }

  // 12. Redundant post-GC sk32_coalesce_free_segs_for scan avoidance:
  //     when GC frees 0 segments, neither the post-GC branch nor sk32_bump_segs
  //     entry may re-scan sk32_free_segs.
  {
    void* seg_held[128];
    size_t seg_n = 0;
    while (sk32_free_segs != NULL && seg_n < 128) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    if (sk32_free_segs != NULL) return 52;
    void* lg_held[64];
    size_t lg_sz[64];
    size_t lg_n = 0;
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT - 1 && lg_n < 64; s++) {
      while (sk32_large_free[s] != NULL && lg_n < 64) {
        size_t sz = sk_size_of_slot((slot_t)s);
        lg_sz[lg_n] = sz;
        lg_held[lg_n++] = sk_malloc(sz);
      }
    }
    // Create 4 non-contiguous 64 KiB segments separated by held guards.
    void* noncontig[4];
    void* guards[4];
    for (int i = 0; i < 4; i++) {
      noncontig[i] = sk_malloc(SK32_SEG_SIZE);
      guards[i] = sk_malloc(SK32_SEG_SIZE);
    }
    for (int i = 0; i < 4; i++) sk_free_size(noncontig[i], SK32_SEG_SIZE);
    // Two contiguous 128 KiB blocks so allocation succeeds via fallback.
    void* a = sk_malloc(128 * 1024);
    void* b = sk_malloc(128 * 1024);
    sk_free_size(a, 128 * 1024);
    sk_free_size(b, 128 * 1024);

    sk_memory_set_gc_oom_hook(dummy_gc_oom_hook);
    unsigned char* saved_end = heap_end;
    heap_end = bump_pointer;
    sk32_coalesce_bitmap_scans = 0;
    void* got = sk_malloc(256 * 1024);
    heap_end = saved_end;
    sk_memory_set_gc_oom_hook(NULL);
    // Only the pre-GC segment scan ran (1); post-GC & bump_segs entry skipped.
    if (got != a || sk32_coalesce_bitmap_scans != 1) return 53;
    sk_free_size(got, 256 * 1024);

    for (int i = 0; i < 4; i++) sk_free_size(guards[i], SK32_SEG_SIZE);
    for (size_t i = 0; i < lg_n; i++) {
      sk_free_size(lg_held[i], lg_sz[i]);
    }
    for (size_t i = 0; i < seg_n; i++) {
      sk_free_size(seg_held[i], SK32_SEG_SIZE);
    }
  }

  // 13. Non-destructive bitmap coalescing of smaller large blocks: preserves
  //     unrelated intact large blocks, reclaims protruding boundary segments,
  //     does zero mutation on failure, and enforces quarantine isolation.
  {
    void* seg_held[128];
    size_t seg_n = 0;
    while (sk32_free_segs != NULL && seg_n < 128) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    if (sk32_free_segs != NULL) return 54;
    void* lg_held[64];
    size_t lg_sz[64];
    size_t lg_n = 0;
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT - 1 && lg_n < 64; s++) {
      while (sk32_large_free[s] != NULL && lg_n < 64) {
        size_t sz = sk_size_of_slot((slot_t)s);
        lg_sz[lg_n] = sz;
        lg_held[lg_n++] = sk_malloc(sz);
      }
    }

    // (a) Selective preservation: unrelated 128 KiB block stays intact on
    //     sk32_large_free while two adjacent 128 KiB blocks coalesce to 256
    //     KiB.
    void* a = sk_malloc(128 * 1024);
    void* b = sk_malloc(128 * 1024);
    void* sep = sk_malloc(SK32_SEG_SIZE);
    void* other = sk_malloc(128 * 1024);
    sk_free_size(a, 128 * 1024);
    sk_free_size(b, 128 * 1024);
    sk_free_size(other, 128 * 1024);
    unsigned char* saved_end = heap_end;
    heap_end = bump_pointer;
    void* merged = sk_malloc(256 * 1024);
    heap_end = saved_end;
    slot_t slot128 = sk_slot_of_size(128 * 1024);
    if (merged != a || sk32_large_free[slot128] != other ||
        sk32_free_seg_count != 0) {
      return 55;
    }
    void* other_reused = sk_malloc(128 * 1024);
    if (other_reused != other) return 56;
    sk_free_size(merged, 256 * 1024);
    sk_free_size(other_reused, 128 * 1024);
    sk_free_size(sep, SK32_SEG_SIZE);
    while (sk32_free_segs != NULL && seg_n < 128) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT - 1 && lg_n < 64; s++) {
      while (sk32_large_free[s] != NULL && lg_n < 64) {
        size_t sz = sk_size_of_slot((slot_t)s);
        lg_sz[lg_n] = sz;
        lg_held[lg_n++] = sk_malloc(sz);
      }
    }

    // (b) Protruding suffix split: 128 KiB + 64 KiB + 192 KiB -> 256 KiB
    //     leaves exact 2 protruding 64 KiB segments in sk32_free_segs.
    void* p0 = sk_malloc(128 * 1024);
    void* p1 = sk_malloc(SK32_SEG_SIZE);
    void* p2 = sk_malloc(192 * 1024);
    sk_free_size(p0, 128 * 1024);
    sk_free_size(p1, SK32_SEG_SIZE);
    sk_free_size(p2, 192 * 1024);
    saved_end = heap_end;
    heap_end = bump_pointer;
    void* m256 = sk_malloc(256 * 1024);
    heap_end = saved_end;
    if (m256 != p0 || sk32_free_seg_count != 2) return 57;
    void* r0 = sk_malloc(SK32_SEG_SIZE);
    void* r1 = sk_malloc(SK32_SEG_SIZE);
    if (sk32_free_seg_count != 0) return 58;
    sk_free_size(r0, SK32_SEG_SIZE);
    sk_free_size(r1, SK32_SEG_SIZE);
    sk_free_size(m256, 256 * 1024);
    while (sk32_free_segs != NULL && seg_n < 128) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT - 1 && lg_n < 64; s++) {
      while (sk32_large_free[s] != NULL && lg_n < 64) {
        size_t sz = sk_size_of_slot((slot_t)s);
        lg_sz[lg_n] = sz;
        lg_held[lg_n++] = sk_malloc(sz);
      }
    }

    // (c) Non-destructive on failure: two non-contiguous 128 KiB blocks stay
    //     intact when no 256 KiB contiguous run exists.
    void* nc1 = sk_malloc(128 * 1024);
    void* mid_guard = sk_malloc(SK32_SEG_SIZE);
    void* nc2 = sk_malloc(128 * 1024);
    sk_free_size(nc1, 128 * 1024);
    sk_free_size(nc2, 128 * 1024);
    if (sk32_coalesce_with_large_blocks(0, 256 * 1024) != NULL) return 59;
    if (sk32_free_seg_count != 0 || sk32_large_free[slot128] == NULL) return 60;
    void* got1 = sk_malloc(128 * 1024);
    void* got2 = sk_malloc(128 * 1024);
    if (!((got1 == nc1 && got2 == nc2) || (got1 == nc2 && got2 == nc1))) {
      return 61;
    }
    sk_free_size(got1, 128 * 1024);
    sk_free_size(got2, 128 * 1024);
    sk_free_size(mid_guard, SK32_SEG_SIZE);
    while (sk32_free_segs != NULL && seg_n < 128) {
      seg_held[seg_n++] = sk_malloc(SK32_SEG_SIZE);
    }
    for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT - 1 && lg_n < 64; s++) {
      while (sk32_large_free[s] != NULL && lg_n < 64) {
        size_t sz = sk_size_of_slot((slot_t)s);
        lg_sz[lg_n] = sz;
        lg_held[lg_n++] = sk_malloc(sz);
      }
    }

    // (d) Quarantine isolation across sk32_p_large_free + sk32_large_free.
    sk_memory_set_gc_oom_hook(dummy_gc_oom_hook);
    void* qp128 = sk_palloc(128 * 1024);
    void* np128 = sk_malloc(128 * 1024);
    sk_pfree_size(qp128, 128 * 1024);
    sk_free_size(np128, 128 * 1024);
    if (sk32_coalesce_with_large_blocks(0, 256 * 1024) != NULL) return 62;
    if (sk32_p_large_free[slot128] != qp128) return 63;
    saved_end = heap_end;
    heap_end = bump_pointer;
    void* p256 = sk_palloc(256 * 1024);
    heap_end = saved_end;
    if (p256 != qp128) return 64;
    sk_pfree_size(p256, 256 * 1024);
    sk_memory_release_persistent_quarantine();
    sk_memory_set_gc_oom_hook(NULL);

    for (size_t i = 0; i < lg_n; i++) {
      sk_free_size(lg_held[i], lg_sz[i]);
    }
    for (size_t i = 0; i < seg_n; i++) {
      sk_free_size(seg_held[i], SK32_SEG_SIZE);
    }
  }

  // 13b. Issue #89 regression: repeated allocate/free cycles must not advance
  //      bump_pointer or grow Wasm linear memory after warm-up, and live
  //      bytes (total_size) must return to baseline after each cycle.
  //      Simulates a resource working set — mixed small graph/noscan/
  //      persistent objects plus large blocks — across instantiate/destroy
  //      cycles. Sub-test (a) covers the direct-reuse path (no GC OOM hook);
  //      sub-test (b) covers the persistent quarantine path (GC OOM hook
  //      active, quarantine released between cycles to simulate major GC).
  {
    enum { WS_SMALL = 128, WS_LARGE = 4, WARMUP = 3, MEASURED = 20 };
    void* ws_graph[WS_SMALL];
    void* ws_noscan[WS_SMALL];
    void* ws_palloc[WS_SMALL];
    void* ws_large[WS_LARGE];
    void* ws_plarge[WS_LARGE];
    size_t graph_sz[WS_SMALL], noscan_sz[WS_SMALL], palloc_sz[WS_SMALL];
    size_t large_sz[WS_LARGE], plarge_sz[WS_LARGE];
    unsigned char* bump_base;
    size_t pages_base, live_base;

    // Precompute sizes so alloc and free always agree.
    for (int i = 0; i < WS_SMALL; i++) {
      graph_sz[i] = 64 + (i % 8) * 32;    // 64..288 B
      noscan_sz[i] = 128 + (i % 4) * 64;  // 128..320 B
      palloc_sz[i] = 96 + (i % 4) * 48;   // 96..240 B
    }
    for (int i = 0; i < WS_LARGE; i++) {
      large_sz[i] = 128 * 1024 + i * 64 * 1024;    // 128..320 KiB
      plarge_sz[i] = 256 * 1024 + i * 128 * 1024;  // 256..640 KiB
    }

    // (a) Direct-reuse path: no GC OOM hook, freed segments go straight to
    // sk32_free_segs / sk32_large_free and are immediately reusable.
    for (int cycle = 0; cycle < WARMUP + MEASURED; cycle++) {
      for (int i = 0; i < WS_SMALL; i++) {
        ws_graph[i] = sk_malloc(graph_sz[i]);
        ws_noscan[i] = sk_palloc_noscan(noscan_sz[i]);
        ws_palloc[i] = sk_palloc(palloc_sz[i]);
      }
      for (int i = 0; i < WS_LARGE; i++) {
        ws_large[i] = sk_malloc(large_sz[i]);
        ws_plarge[i] = sk_palloc(plarge_sz[i]);
      }
      for (int i = 0; i < WS_SMALL; i++) {
        sk_free_size(ws_graph[i], graph_sz[i]);
        sk_pfree_size(ws_noscan[i], noscan_sz[i]);
        sk_pfree_size(ws_palloc[i], palloc_sz[i]);
      }
      for (int i = 0; i < WS_LARGE; i++) {
        sk_free_size(ws_large[i], large_sz[i]);
        sk_pfree_size(ws_plarge[i], plarge_sz[i]);
      }
      if (cycle == WARMUP - 1) {
        bump_base = bump_pointer;
        pages_base = __builtin_wasm_memory_size(0);
        live_base = total_size;
      }
      if (cycle >= WARMUP) {
        if (bump_pointer != bump_base) return 81;
        if (__builtin_wasm_memory_size(0) != pages_base) return 82;
        if (total_size != live_base) return 83;
      }
    }

    // (b) Persistent quarantine path: GC OOM hook active, so sk_pfree_size
    // sends persistent segments to sk32_quarantine_p_segs. Release the
    // quarantine between cycles to simulate a major GC, then verify the same
    // no-growth invariants hold.
    sk_memory_set_gc_oom_hook(dummy_gc_oom_hook);
    for (int cycle = 0; cycle < WARMUP + MEASURED; cycle++) {
      for (int i = 0; i < WS_SMALL; i++) {
        ws_graph[i] = sk_malloc(graph_sz[i]);
        ws_noscan[i] = sk_palloc_noscan(noscan_sz[i]);
        ws_palloc[i] = sk_palloc(palloc_sz[i]);
      }
      for (int i = 0; i < WS_LARGE; i++) {
        ws_large[i] = sk_malloc(large_sz[i]);
        ws_plarge[i] = sk_palloc(plarge_sz[i]);
      }
      for (int i = 0; i < WS_SMALL; i++) {
        sk_free_size(ws_graph[i], graph_sz[i]);
        sk_pfree_size(ws_noscan[i], noscan_sz[i]);
        sk_pfree_size(ws_palloc[i], palloc_sz[i]);
      }
      for (int i = 0; i < WS_LARGE; i++) {
        sk_free_size(ws_large[i], large_sz[i]);
        sk_pfree_size(ws_plarge[i], plarge_sz[i]);
      }
      // Simulate major GC: release quarantined persistent segments so they
      // become available to both persistent and non-persistent allocations.
      sk_memory_release_persistent_quarantine();
      if (cycle == WARMUP - 1) {
        bump_base = bump_pointer;
        pages_base = __builtin_wasm_memory_size(0);
        live_base = total_size;
      }
      if (cycle >= WARMUP) {
        if (bump_pointer != bump_base) return 84;
        if (__builtin_wasm_memory_size(0) != pages_base) return 85;
        if (total_size != live_base) return 86;
      }
    }
    sk_memory_set_gc_oom_hook(NULL);
    sk_memory_release_persistent_quarantine();
  }

  // 14. Wasm32 linear memory growth fallback: refusal when limit != wasm_end,
  //     grow hook invocation, and minimal growth past wasm_end - aligned(bump).
  {
    size_t pages_before = __builtin_wasm_memory_size(0);
    uintptr_t wasm_end = (uintptr_t)pages_before * 65536U;
    uintptr_t aligned =
        ((uintptr_t)bump_pointer + SK32_SEG_MASK) & ~SK32_SEG_MASK;
    // Request the full current linear memory size so neither bump nor
    // coalescing existing free segments/large blocks can satisfy it without
    // growing Wasm32 linear memory.
    size_t req = (size_t)wasm_end;

    // Must refuse when limit != wasm_end (e.g. active top-of-heap obstack).
    if (sk32_try_wasm_grow(aligned, req, wasm_end - 65536U) != 0) return 65;
    if (__builtin_wasm_memory_size(0) != pages_before) return 66;

    // Must grow and invoke grow hook when limit == wasm_end.
    grow_hook_calls = 0;
    grow_hook_last_limit = 0;
    sk_memory_set_grow_hook(test_grow_hook);
    heap_end = (unsigned char*)wasm_end;
    void* grown = sk_malloc(req);
    size_t pages_after = __builtin_wasm_memory_size(0);
    sk_memory_set_grow_hook(NULL);
    if (grown == NULL || pages_after <= pages_before) return 67;
    if (grow_hook_calls != 1) return 68;
    if (grow_hook_last_limit != (uintptr_t)pages_after * 65536U) return 69;
    if ((uintptr_t)heap_end != (uintptr_t)pages_after * 65536U) return 70;
    sk_free_size(grown, req);
    heap_end = (unsigned char*)((uintptr_t)pages_after * 65536U);

    // 15. Overflow-free page ceiling near UINTPTR_MAX: previously
    //     ((diff + 65535U) / 65536U) wrapped to 0 for diff > 0xFFFF0000U.
    if (sk32_bytes_to_wasm_pages(0) != 0) return 71;
    if (sk32_bytes_to_wasm_pages(1) != 1) return 72;
    if (sk32_bytes_to_wasm_pages(65536U) != 1) return 73;
    if (sk32_bytes_to_wasm_pages(65537U) != 2) return 74;
    if (sk32_bytes_to_wasm_pages(0xFFFF0000U) != 65535U) return 75;
    if (sk32_bytes_to_wasm_pages(0xFFFF0001U) != 65536U) return 76;
    if (sk32_bytes_to_wasm_pages(UINTPTR_MAX) != 65536U) return 77;
    // Also verify sk32_try_wasm_grow refuses requests whose diff exceeds
    // 0xFFFF0000U without wrapping need_pages to 0 and growing.
    uintptr_t cur_end = sk32_limit_from_pages(pages_after);
    if (cur_end <= 65535U) return 78;
    // aligned = 0, bytes = UINTPTR_MAX => needed_end - cur_end can exceed
    // 0xFFFF0000U when cur_end <= 0xFFFEU, or test aligned = 65536U with
    // bytes = UINTPTR_MAX - 65536U (needed_end = UINTPTR_MAX -> exceeds
    // SK32_WASM_MAX_PAGES cleanly without wrapping).
    if (sk32_try_wasm_grow(65536U, (size_t)(UINTPTR_MAX - 65536U), cur_end) !=
        0) {
      return 79;
    }
    if (__builtin_wasm_memory_size(0) != pages_after) return 80;
  }

  if (total_size != baseline_total_size) return 36;
  return 0;
}
