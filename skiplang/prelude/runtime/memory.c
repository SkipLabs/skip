#include "runtime.h"

#ifdef SKIP64

#ifdef MEMORY_CHECK
char sk_init_over = 0;
sk_htbl_t sk_malloc_table_holder;
sk_htbl_t* sk_malloc_table = &sk_malloc_table_holder;
#endif

void* malloc(size_t);
void free(void*);
#endif

/*****************************************************************************/
/* Free table. */
/*****************************************************************************/

#ifdef SKIP32
#include "alloc_size_classes.h"

// Homogeneous 64 KiB segment allocator for Wasm32 linear memory (matching the
// 64 KiB Wasm page size). Pointer-bearing graph objects and pointerless binary
// (`noscan`) objects are placed in separate 64 KiB segments (`graph_partial`
// vs `noscan_partial`) while sharing one `free_segs` list so freed segments
// are immediately reused across size classes and pools without growing
// `bump_pointer`.
#define SK32_SEG_SIZE ((size_t)65536)
#define SK32_SEG_MASK (SK32_SEG_SIZE - 1)
#define SK32_SEG_HDR_SIZE ((size_t)32)
#define SK32_SEG_SMALL_MAX ((size_t)16384)
#define SK32_SMALL_SLOT_COUNT 128
_Static_assert(SMALL_ALLOC_SLOTS + (14 - 8) * 8 < SK32_SMALL_SLOT_COUNT,
               "SK32_SMALL_SLOT_COUNT too small for 16 KiB");

typedef struct sk32_seg {
  uint16_t slot;
  uint8_t in_partial;
  uint8_t is_noscan;
  uint32_t live_count;
  uint32_t bump_off;
  void* free_list;
  struct sk32_seg* prev;
  struct sk32_seg* next;
  uint8_t is_persistent;
  uint8_t pad[3];
  uint32_t reserved;
} sk32_seg_t;
_Static_assert(sizeof(sk32_seg_t) == SK32_SEG_HDR_SIZE,
               "sk32_seg_t must be 32 bytes");

static sk32_seg_t* sk32_p_graph_partial[SK32_SMALL_SLOT_COUNT] = {0};
static sk32_seg_t* sk32_m_graph_partial[SK32_SMALL_SLOT_COUNT] = {0};
static sk32_seg_t* sk32_noscan_partial[SK32_SMALL_SLOT_COUNT] = {0};

static inline sk32_seg_t** sk32_partial_table(int is_noscan,
                                              int is_persistent) {
  if (is_noscan) return sk32_noscan_partial;
  return is_persistent ? sk32_p_graph_partial : sk32_m_graph_partial;
}
static void* sk32_large_free[SK_ALLOC_SLOT_COUNT] = {0};
static void* sk32_p_large_free[SK_ALLOC_SLOT_COUNT] = {0};
static sk32_seg_t* sk32_free_segs = NULL;
static uint32_t sk32_free_seg_count = 0;
// Persistent 64 KiB segments freed while local GC is active are quarantined
// here until the next major GC sweeps dead OLD GC objects and clears `remset`:
// they are immediately reusable by `sk_palloc*`, but never handed to
// `sk_malloc` (GC blocks/large objects) while a dead OLD GC object could still
// hold a stale pointer into that persistent address range.
static sk32_seg_t* sk32_quarantine_p_segs = NULL;

static void sk32_partial_push(sk32_seg_t** table, slot_t slot,
                              sk32_seg_t* seg) {
  sk32_seg_t* head = table[slot];
  seg->prev = NULL;
  seg->next = head;
  if (head != NULL) {
    head->prev = seg;
    sk_persistent_write((char*)&head->prev, sizeof(head->prev));
  }
  table[slot] = seg;
  seg->in_partial = 1;
  sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
}

static void sk32_partial_unlink(sk32_seg_t** table, slot_t slot,
                                sk32_seg_t* seg) {
  if (!seg->in_partial) return;
  if (seg->prev != NULL) {
    seg->prev->next = seg->next;
    sk_persistent_write((char*)&seg->prev->next, sizeof(seg->prev->next));
  } else {
    table[slot] = seg->next;
  }
  if (seg->next != NULL) {
    seg->next->prev = seg->prev;
    sk_persistent_write((char*)&seg->next->prev, sizeof(seg->next->prev));
  }
  seg->prev = NULL;
  seg->next = NULL;
  seg->in_partial = 0;
  sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
}
#endif

/*****************************************************************************/
/* Common primitives . */
/*****************************************************************************/

#ifdef MEMORY_CHECK
void free_size(void* ptr, size_t size) {
  free(ptr);
}
#endif

void sk_memory_check_init() {
#ifdef MEMORY_CHECK
  sk_htbl_init(sk_malloc_table, 20);
#endif
}

void sk_memory_check_init_over() {
#ifdef MEMORY_CHECK
  sk_init_over = 1;
#endif
}

/*****************************************************************************/
/* 32bits Memory allocation. */
/*****************************************************************************/

#ifdef SKIP32
extern unsigned char __heap_base;
extern unsigned char* heap_end;

unsigned char* bump_pointer = &__heap_base;
unsigned long total_size = 0;
unsigned char* decr_heap_end(size_t size);

static void (*sk32_gc_oom_hook)(void) = NULL;

void sk_memory_set_gc_oom_hook(void (*collect_hook)(void)) {
  sk32_gc_oom_hook = collect_hook;
}

static void sk32_reclaim_large_block_to(void* ptr, size_t ext_bytes,
                                        sk32_seg_t** dst_list,
                                        uint32_t* dst_count) {
  char* p = (char*)ptr;
  size_t n = ext_bytes / SK32_SEG_SIZE;
  for (size_t i = 0; i < n; i++) {
    sk32_seg_t* seg = (sk32_seg_t*)(p + i * SK32_SEG_SIZE);
    seg->next = *dst_list;
    seg->prev = NULL;
    sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
    *dst_list = seg;
    if (dst_count != NULL) (*dst_count)++;
  }
}

static int sk32_drain_one_large_block(void** table, sk32_seg_t** dst_list,
                                      uint32_t* dst_count) {
  for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) {
    void** blk = (void**)table[s];
    if (blk == NULL) continue;
    size_t chunk_sz = sk_size_of_slot((slot_t)s);
    size_t ext_bytes = (chunk_sz + SK32_SEG_MASK) & ~SK32_SEG_MASK;
    table[s] = *blk;
    sk32_reclaim_large_block_to(blk, ext_bytes, dst_list, dst_count);
    return 1;
  }
  return 0;
}

static int sk32_drain_smaller_large_blocks(void** table, size_t limit_ext_bytes,
                                           sk32_seg_t** dst_list,
                                           uint32_t* dst_count) {
  int reclaimed = 0;
  for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) {
    void** blk = (void**)table[s];
    if (blk == NULL) continue;
    size_t chunk_sz = sk_size_of_slot((slot_t)s);
    size_t ext_bytes = (chunk_sz + SK32_SEG_MASK) & ~SK32_SEG_MASK;
    if (ext_bytes >= limit_ext_bytes) break;
    table[s] = NULL;
    while (blk != NULL) {
      void** next = (void**)*blk;
      sk32_reclaim_large_block_to(blk, ext_bytes, dst_list, dst_count);
      reclaimed = 1;
      blk = next;
    }
  }
  return reclaimed;
}

// 4 GiB / 64 KiB = 65536 segments -> 1024 x 64-bit words = 8 KiB static bitmap.
#define SK32_BITMAP_WORDS 1024U
static uint64_t sk32_coalesce_bitmap[SK32_BITMAP_WORDS];

static void sk32_mark_segs_bitmap(sk32_seg_t* head, size_t* min_word,
                                  size_t* max_word, size_t* seen) {
  for (sk32_seg_t* seg = head; seg != NULL; seg = seg->next) {
    size_t idx = (size_t)((uintptr_t)seg >> 16);
    size_t word = idx >> 6;
    if (word >= SK32_BITMAP_WORDS) continue;
    sk32_coalesce_bitmap[word] |= UINT64_C(1) << (idx & 63);
    if (word < *min_word) *min_word = word;
    if (word > *max_word) *max_word = word;
    (*seen)++;
  }
}

static void sk32_unlink_seg_range(sk32_seg_t** list, uint32_t* count,
                                  size_t run_start, size_t run_end) {
  sk32_seg_t** pp = list;
  while (*pp != NULL) {
    sk32_seg_t* seg = *pp;
    size_t idx = (size_t)((uintptr_t)seg >> 16);
    if (idx >= run_start && idx < run_end) {
      *pp = seg->next;
      if (pp != list) {
        sk_persistent_write((char*)pp, sizeof(*pp));
      }
      if (count != NULL) (*count)--;
    } else {
      pp = &seg->next;
    }
  }
}

// Coalesce `ext_bytes / SK32_SEG_SIZE` physically contiguous 64 KiB segments
// into a single large block on the OOM slow path. Zero dynamic allocation;
// returns NULL if no contiguous run of the requested length exists.
// For persistent allocations (`is_persistent != 0`), inspects the union of
// `sk32_quarantine_p_segs` and `sk32_free_segs` while keeping quarantine
// strictly excluded from non-persistent (GC) allocations.
static void* sk32_coalesce_free_segs_for(int is_persistent, size_t ext_bytes) {
  size_t need = ext_bytes / SK32_SEG_SIZE;
  if (need == 0) return NULL;
  if (!is_persistent) {
    if (sk32_free_segs == NULL || sk32_free_seg_count < need) return NULL;
  } else if (sk32_quarantine_p_segs == NULL &&
             (sk32_free_segs == NULL || sk32_free_seg_count < need)) {
    return NULL;
  }

  memset(sk32_coalesce_bitmap, 0, sizeof(sk32_coalesce_bitmap));
  size_t min_word = SK32_BITMAP_WORDS;
  size_t max_word = 0;
  size_t seen = 0;
  if (is_persistent) {
    sk32_mark_segs_bitmap(sk32_quarantine_p_segs, &min_word, &max_word, &seen);
  }
  sk32_mark_segs_bitmap(sk32_free_segs, &min_word, &max_word, &seen);
  if (seen < need || min_word >= SK32_BITMAP_WORDS) return NULL;

  size_t run_start = 0;
  size_t run_len = 0;
  int found = 0;
  for (size_t w = min_word; w <= max_word && !found; w++) {
    uint64_t bits = sk32_coalesce_bitmap[w];
    if (bits == 0) {
      run_len = 0;
      continue;
    }
    if (bits == UINT64_MAX) {
      if (run_len == 0) run_start = w << 6;
      run_len += 64;
      if (run_len >= need) {
        found = 1;
        break;
      }
      continue;
    }
    for (size_t b = 0; b < 64; b++) {
      if ((bits >> b) & 1U) {
        if (run_len == 0) run_start = (w << 6) + b;
        run_len++;
        if (run_len >= need) {
          found = 1;
          break;
        }
      } else {
        run_len = 0;
      }
    }
  }
  if (!found) return NULL;

  size_t run_end = run_start + need;
  if (is_persistent) {
    sk32_unlink_seg_range(&sk32_quarantine_p_segs, NULL, run_start, run_end);
  }
  sk32_unlink_seg_range(&sk32_free_segs, &sk32_free_seg_count, run_start,
                        run_end);
  return (void*)(uintptr_t)(run_start << 16);
}

void sk_memory_release_persistent_quarantine(void) {
  while (sk32_quarantine_p_segs != NULL) {
    sk32_seg_t* seg = sk32_quarantine_p_segs;
    sk32_quarantine_p_segs = seg->next;
    seg->next = sk32_free_segs;
    seg->prev = NULL;
    sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
    sk32_free_segs = seg;
    sk32_free_seg_count++;
  }
  for (size_t s = 0; s < SK_ALLOC_SLOT_COUNT; s++) {
    void** blk = (void**)sk32_p_large_free[s];
    if (blk == NULL) continue;
    sk32_p_large_free[s] = NULL;
    while (blk != NULL) {
      void** next = (void**)*blk;
      *blk = sk32_large_free[s];
      sk_persistent_write((char*)blk, sizeof(void*));
      sk32_large_free[s] = blk;
      blk = next;
    }
  }
}

static void* sk32_pop_larger_block(void** table, slot_t slot, size_t ext_bytes,
                                   sk32_seg_t** rem_segs, uint32_t* rem_count) {
  for (size_t s = (size_t)slot + 1; s < SK_ALLOC_SLOT_COUNT; s++) {
    void** blk = (void**)table[s];
    if (blk == NULL) continue;
    size_t big_chunk = sk_size_of_slot((slot_t)s);
    size_t big_ext = (big_chunk + SK32_SEG_MASK) & ~SK32_SEG_MASK;
    if (big_ext < ext_bytes) continue;
    table[s] = *blk;
    if (big_ext > ext_bytes) {
      sk32_reclaim_large_block_to((char*)blk + ext_bytes, big_ext - ext_bytes,
                                  rem_segs, rem_count);
    }
    return blk;
  }
  return NULL;
}

#ifdef __wasm__
static void (*sk32_grow_hook)(uintptr_t) = NULL;

void sk_memory_set_grow_hook(void (*hook)(uintptr_t)) {
  sk32_grow_hook = hook;
}

#define SK32_WASM_MAX_PAGES 65535U
#define SK32_WASM_GROW_MIN_PAGES 1024U  // 64 MiB

static int sk32_try_wasm_grow(uintptr_t aligned, size_t bytes,
                              uintptr_t limit) {
  size_t cur_pages = __builtin_wasm_memory_size(0);
  if (cur_pages >= SK32_WASM_MAX_PAGES) return 0;
  uintptr_t wasm_end = (uintptr_t)cur_pages * 65536U;
  // Only grow when `limit` matches the full Wasm linear memory end (no active
  // obstack carved from the top and no artificial test cap on `heap_end`).
  if (limit != wasm_end) return 0;
  if (bytes > UINTPTR_MAX - aligned) return 0;
  uintptr_t needed_end = aligned + bytes;
  if (needed_end <= wasm_end) return 1;
  size_t need_pages = (size_t)(((needed_end - wasm_end) + 65535U) / 65536U);
  size_t avail_pages = SK32_WASM_MAX_PAGES - cur_pages;
  if (need_pages > avail_pages) return 0;
  size_t grow_pages = need_pages < SK32_WASM_GROW_MIN_PAGES
                          ? SK32_WASM_GROW_MIN_PAGES
                          : need_pages;
  if (grow_pages > avail_pages) grow_pages = avail_pages;
  size_t prev = __builtin_wasm_memory_grow(0, grow_pages);
  if (prev == (size_t)-1 && grow_pages > need_pages) {
    prev = __builtin_wasm_memory_grow(0, need_pages);
  }
  if (prev == (size_t)-1) return 0;
  uintptr_t new_limit = (uintptr_t)__builtin_wasm_memory_size(0) * 65536U;
  if (sk32_grow_hook != NULL) {
    sk32_grow_hook(new_limit);
  } else if (heap_end != NULL) {
    heap_end = (unsigned char*)new_limit;
  }
  return 1;
}
#endif

static void* sk32_bump_segs(size_t bytes, int is_persistent, int allow_oom_gc) {
  uintptr_t cur = (uintptr_t)bump_pointer;
  if (cur > UINTPTR_MAX - SK32_SEG_MASK) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  uintptr_t aligned = (cur + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  uintptr_t limit = (uintptr_t)heap_end;
#ifdef __wasm__
  if (limit == 0) {
    limit = (uintptr_t)__builtin_wasm_memory_size(0) * 65536U;
  }
#endif
  if (bytes > UINTPTR_MAX - aligned ||
      (limit != 0 && aligned + bytes > limit)) {
    if (bytes == SK32_SEG_SIZE) {
      if (is_persistent && sk32_quarantine_p_segs != NULL) {
        sk32_seg_t* seg = sk32_quarantine_p_segs;
        sk32_quarantine_p_segs = seg->next;
        return seg;
      }
      if (sk32_free_segs != NULL) {
        sk32_seg_t* seg = sk32_free_segs;
        sk32_free_segs = seg->next;
        sk32_free_seg_count--;
        return seg;
      }
      if (is_persistent &&
          sk32_drain_one_large_block(sk32_p_large_free, &sk32_quarantine_p_segs,
                                     NULL) &&
          sk32_quarantine_p_segs != NULL) {
        sk32_seg_t* seg = sk32_quarantine_p_segs;
        sk32_quarantine_p_segs = seg->next;
        return seg;
      }
      if (sk32_drain_one_large_block(sk32_large_free, &sk32_free_segs,
                                     &sk32_free_seg_count) &&
          sk32_free_segs != NULL) {
        sk32_seg_t* seg = sk32_free_segs;
        sk32_free_segs = seg->next;
        sk32_free_seg_count--;
        return seg;
      }
      if (allow_oom_gc && sk32_gc_oom_hook != NULL) {
        sk32_gc_oom_hook();
        if (is_persistent && sk32_quarantine_p_segs != NULL) {
          sk32_seg_t* seg = sk32_quarantine_p_segs;
          sk32_quarantine_p_segs = seg->next;
          return seg;
        }
        if (sk32_free_segs != NULL) {
          sk32_seg_t* seg = sk32_free_segs;
          sk32_free_segs = seg->next;
          sk32_free_seg_count--;
          return seg;
        }
        if (is_persistent &&
            sk32_drain_one_large_block(sk32_p_large_free,
                                       &sk32_quarantine_p_segs, NULL) &&
            sk32_quarantine_p_segs != NULL) {
          sk32_seg_t* seg = sk32_quarantine_p_segs;
          sk32_quarantine_p_segs = seg->next;
          return seg;
        }
        if (sk32_drain_one_large_block(sk32_large_free, &sk32_free_segs,
                                       &sk32_free_seg_count) &&
            sk32_free_segs != NULL) {
          sk32_seg_t* seg = sk32_free_segs;
          sk32_free_segs = seg->next;
          sk32_free_seg_count--;
          return seg;
        }
      }
    } else {
      void* coalesced = sk32_coalesce_free_segs_for(is_persistent, bytes);
      if (coalesced != NULL) return coalesced;
      if (allow_oom_gc && sk32_gc_oom_hook != NULL) {
        sk32_gc_oom_hook();
        coalesced = sk32_coalesce_free_segs_for(is_persistent, bytes);
        if (coalesced != NULL) return coalesced;
      }
      int drained = 0;
      if (is_persistent) {
        drained |= sk32_drain_smaller_large_blocks(
            sk32_p_large_free, bytes, &sk32_quarantine_p_segs, NULL);
      }
      drained |= sk32_drain_smaller_large_blocks(
          sk32_large_free, bytes, &sk32_free_segs, &sk32_free_seg_count);
      if (drained) {
        coalesced = sk32_coalesce_free_segs_for(is_persistent, bytes);
        if (coalesced != NULL) return coalesced;
      }
    }
    int grew = 0;
#ifdef __wasm__
    {
      uintptr_t cur2 = (uintptr_t)bump_pointer;
      if (cur2 <= UINTPTR_MAX - SK32_SEG_MASK) {
        uintptr_t aligned2 = (cur2 + SK32_SEG_MASK) & ~SK32_SEG_MASK;
        uintptr_t limit2 = (uintptr_t)heap_end;
        if (limit2 == 0) {
          limit2 = (uintptr_t)__builtin_wasm_memory_size(0) * 65536U;
        }
        if (sk32_try_wasm_grow(aligned2, bytes, limit2)) {
          aligned = aligned2;
          grew = 1;
        }
      }
    }
#endif
    if (!grew) {
      SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
    }
  }
  bump_pointer = (unsigned char*)(aligned + bytes);
  return (void*)aligned;
}

static void* sk32_alloc_pool(size_t size, int is_noscan, int is_persistent) {
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);

  if (chunk_sz <= SK32_SEG_SMALL_MAX) {
    sk32_seg_t** table = sk32_partial_table(is_noscan, is_persistent);
    sk32_seg_t* seg = table[slot];
    if (seg != NULL) {
      void* ptr;
      if (seg->free_list != NULL) {
        ptr = seg->free_list;
        seg->free_list = *(void**)ptr;
      } else {
        ptr = (char*)seg + seg->bump_off;
        seg->bump_off += (uint32_t)chunk_sz;
      }
      seg->live_count++;
      sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
      if (seg->free_list == NULL && seg->bump_off + chunk_sz > SK32_SEG_SIZE) {
        sk32_partial_unlink(table, slot, seg);
      }
      total_size += chunk_sz;
      return ptr;
    }

    if (is_persistent && sk32_quarantine_p_segs != NULL) {
      seg = sk32_quarantine_p_segs;
      sk32_quarantine_p_segs = seg->next;
    } else if (sk32_free_segs != NULL) {
      seg = sk32_free_segs;
      sk32_free_segs = seg->next;
      sk32_free_seg_count--;
    } else {
      seg = (sk32_seg_t*)sk32_bump_segs(SK32_SEG_SIZE, is_persistent, 1);
    }
    seg->slot = (uint16_t)slot;
    seg->in_partial = 0;
    seg->is_noscan = (uint8_t)(is_noscan ? 1 : 0);
    seg->is_persistent = (uint8_t)(is_persistent ? 1 : 0);
    seg->live_count = 1;
    seg->bump_off = (uint32_t)(SK32_SEG_HDR_SIZE + chunk_sz);
    seg->free_list = NULL;
    seg->prev = NULL;
    seg->next = NULL;
    sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
    if (seg->bump_off + chunk_sz <= SK32_SEG_SIZE) {
      sk32_partial_push(table, slot, seg);
    }
    total_size += chunk_sz;
    return (char*)seg + SK32_SEG_HDR_SIZE;
  }

  size_t ext_bytes = (chunk_sz + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  if (ext_bytes == SK32_SEG_SIZE) {
    if (is_persistent && sk32_quarantine_p_segs != NULL) {
      sk32_seg_t* seg = sk32_quarantine_p_segs;
      sk32_quarantine_p_segs = seg->next;
      total_size += chunk_sz;
      return seg;
    }
    if (sk32_free_segs != NULL) {
      sk32_seg_t* seg = sk32_free_segs;
      sk32_free_segs = seg->next;
      sk32_free_seg_count--;
      total_size += chunk_sz;
      return seg;
    }
  }
  if (is_persistent && sk32_p_large_free[slot] != NULL) {
    void** lptr = sk32_p_large_free[slot];
    sk32_p_large_free[slot] = *lptr;
    total_size += chunk_sz;
    return lptr;
  }
  void** lptr = sk32_large_free[slot];
  if (lptr != NULL) {
    sk32_large_free[slot] = *lptr;
    total_size += chunk_sz;
    return lptr;
  }
  uintptr_t cur_bp = (uintptr_t)bump_pointer;
  uintptr_t lim = (uintptr_t)heap_end;
#ifdef __wasm__
  if (lim == 0) {
    lim = (uintptr_t)__builtin_wasm_memory_size(0) * 65536U;
  }
#endif
  int oom_would_hit = cur_bp > UINTPTR_MAX - SK32_SEG_MASK;
  if (!oom_would_hit) {
    uintptr_t aligned_bp = (cur_bp + SK32_SEG_MASK) & ~SK32_SEG_MASK;
    oom_would_hit = ext_bytes > UINTPTR_MAX - aligned_bp ||
                    (lim != 0 && aligned_bp + ext_bytes > lim);
  }
  int ran_oom_gc = 0;
  if (oom_would_hit) {
    if (is_persistent) {
      void* split = sk32_pop_larger_block(sk32_p_large_free, slot, ext_bytes,
                                          &sk32_quarantine_p_segs, NULL);
      if (split != NULL) {
        total_size += chunk_sz;
        return split;
      }
    }
    void* split = sk32_pop_larger_block(sk32_large_free, slot, ext_bytes,
                                        &sk32_free_segs, &sk32_free_seg_count);
    if (split != NULL) {
      total_size += chunk_sz;
      return split;
    }
    if (ext_bytes > SK32_SEG_SIZE) {
      void* coalesced = sk32_coalesce_free_segs_for(is_persistent, ext_bytes);
      if (coalesced != NULL) {
        total_size += chunk_sz;
        return coalesced;
      }
    }
    if (sk32_gc_oom_hook != NULL) {
      sk32_gc_oom_hook();
      ran_oom_gc = 1;
      if (ext_bytes == SK32_SEG_SIZE) {
        if (is_persistent && sk32_quarantine_p_segs != NULL) {
          sk32_seg_t* seg = sk32_quarantine_p_segs;
          sk32_quarantine_p_segs = seg->next;
          total_size += chunk_sz;
          return seg;
        }
        if (sk32_free_segs != NULL) {
          sk32_seg_t* seg = sk32_free_segs;
          sk32_free_segs = seg->next;
          sk32_free_seg_count--;
          total_size += chunk_sz;
          return seg;
        }
      }
      if (is_persistent && sk32_p_large_free[slot] != NULL) {
        lptr = sk32_p_large_free[slot];
        sk32_p_large_free[slot] = *lptr;
        total_size += chunk_sz;
        return lptr;
      }
      lptr = sk32_large_free[slot];
      if (lptr != NULL) {
        sk32_large_free[slot] = *lptr;
        total_size += chunk_sz;
        return lptr;
      }
      if (is_persistent) {
        split = sk32_pop_larger_block(sk32_p_large_free, slot, ext_bytes,
                                      &sk32_quarantine_p_segs, NULL);
        if (split != NULL) {
          total_size += chunk_sz;
          return split;
        }
      }
      split = sk32_pop_larger_block(sk32_large_free, slot, ext_bytes,
                                    &sk32_free_segs, &sk32_free_seg_count);
      if (split != NULL) {
        total_size += chunk_sz;
        return split;
      }
      if (ext_bytes > SK32_SEG_SIZE) {
        void* coalesced =
            sk32_coalesce_free_segs_for(is_persistent, ext_bytes);
        if (coalesced != NULL) {
          total_size += chunk_sz;
          return coalesced;
        }
      }
    }
  }
  void* res = sk32_bump_segs(ext_bytes, is_persistent, !ran_oom_gc);
  total_size += chunk_sz;
  return res;
}

static void sk32_free_pool(void* ptr, size_t size, int is_persistent) {
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);
  total_size -= chunk_sz;
  int quarantine = is_persistent && sk32_gc_oom_hook != NULL;
  sk32_seg_t** dst_segs =
      quarantine ? &sk32_quarantine_p_segs : &sk32_free_segs;
  uint32_t* dst_count = quarantine ? NULL : &sk32_free_seg_count;
  void** dst_large = quarantine ? sk32_p_large_free : sk32_large_free;

  if (chunk_sz <= SK32_SEG_SMALL_MAX) {
    sk32_seg_t* seg = (sk32_seg_t*)((uintptr_t)ptr & ~SK32_SEG_MASK);
    sk32_seg_t** table = sk32_partial_table(seg->is_noscan, seg->is_persistent);
    if (seg->is_persistent && sk32_gc_oom_hook != NULL) {
      dst_segs = &sk32_quarantine_p_segs;
      dst_count = NULL;
    }
    int was_full = !seg->in_partial;
    *(void**)ptr = seg->free_list;
    sk_persistent_write((char*)ptr, sizeof(void*));
    seg->free_list = ptr;
    seg->live_count--;
    if (seg->live_count == 0) {
      sk32_partial_unlink(table, slot, seg);
      seg->next = *dst_segs;
      seg->prev = NULL;
      sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
      *dst_segs = seg;
      if (dst_count != NULL) (*dst_count)++;
    } else if (was_full) {
      sk32_partial_push(table, slot, seg);
    } else {
      sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
    }
    return;
  }

  size_t ext_bytes = (chunk_sz + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  if (ext_bytes == SK32_SEG_SIZE) {
    sk32_seg_t* seg = (sk32_seg_t*)ptr;
    seg->next = *dst_segs;
    seg->prev = NULL;
    sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
    *dst_segs = seg;
    if (dst_count != NULL) (*dst_count)++;
  } else {
    // Keep freed large blocks intact on the per-slot free list so obstack
    // pages (`PAGE_SIZE = 1 MiB`) and large arrays are reused in O(1) without
    // shattering linear memory; `sk32_bump_segs()` and `sk32_pop_larger_block`
    // split them back into 64 KiB segments on demand when `bump_pointer` hits
    // the linear memory limit.
    *(void**)ptr = dst_large[slot];
    sk_persistent_write((char*)ptr, sizeof(void*));
    dst_large[slot] = ptr;
  }
}

void* sk_malloc(size_t size) {
  return sk32_alloc_pool(size, 0, 0);
}

void sk_free_size(void* ptr, size_t size) {
  sk32_free_pool(ptr, size, 0);
}

void* sk_palloc(size_t size) {
  return sk32_alloc_pool(size, 0, 1);
}

void* sk_palloc_noscan(size_t size) {
  return sk32_alloc_pool(size, 1, 1);
}

void sk_pfree_size(void* ptr, size_t size) {
  sk32_free_pool(ptr, size, 1);
}

void SKIP_memory_init() {}

void SKIP_load_context() {}

int memcmp(const void* ptr1, const void* ptr2, size_t num) {
  char* str1 = (char*)ptr1;
  char* str2 = (char*)ptr2;
  char* end1 = str1 + num;
  char* end2 = str2 + num;

  while (1) {
    if (str1 == end1 && str2 == end2) {
      return 0;
    }
    if (str1 == end1) {
      return -1;
    }
    if (str2 == end2) {
      return 1;
    }
    char c1 = *str1;
    char c2 = *str2;
    int diff = c1 - c2;
    if (diff != 0) return diff;
    str1++;
    str2++;
  }
}

#endif

/*****************************************************************************/
/* 64 bits Memory allocation. */
/*****************************************************************************/

#ifdef SKIP64
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

void* sk_malloc(size_t size) {
  void* result = malloc(size);
  if (result == NULL) {
    perror("malloc");
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }

#ifdef MEMORY_CHECK
  static size_t alloc_count = 0;
  if (sk_init_over) {
    size_t capacity = 1 << sk_malloc_table->bitcapacity;

    if (sk_malloc_table->size >= capacity / 2) {
      fprintf(stderr, "MEMORY CHECK TABLE SIZE TOO SMALL\n");
      exit(ERROR_MEMORY_CHECK);
    }

    sk_htbl_add(sk_malloc_table, result, (uint64_t)alloc_count);
    alloc_count++;
  }
#endif
  return result;
}

void sk_free_size(void* ptr, size_t /* size */) {
#ifdef MEMORY_CHECK
  sk_htbl_remove(sk_malloc_table, ptr);
#endif
  free(ptr);
}
#endif

void SKIP_check_memory() {
#ifdef MEMORY_CHECK
  size_t capacity = 1 << sk_malloc_table->bitcapacity;
  size_t i;

  for (i = 0; i < capacity; i++) {
    if (sk_malloc_table->data[i].key != 0) {
      if (sk_malloc_table->data[i].value != TOMB) {
        fprintf(stderr, "FOUND A LEAK! %p %ld\n", sk_malloc_table->data[i].key,
                (size_t)sk_malloc_table->data[i].value);
      }
      sk_malloc_table->data[i].key = 0;
    }
  }
#endif
}
