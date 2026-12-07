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
  uint32_t reserved[2];
} sk32_seg_t;
_Static_assert(sizeof(sk32_seg_t) == SK32_SEG_HDR_SIZE,
               "sk32_seg_t must be 32 bytes");

static sk32_seg_t* sk32_graph_partial[SK32_SMALL_SLOT_COUNT] = {0};
static sk32_seg_t* sk32_noscan_partial[SK32_SMALL_SLOT_COUNT] = {0};
static void* sk32_large_free[SK_ALLOC_SLOT_COUNT] = {0};
static sk32_seg_t* sk32_free_segs = NULL;
static uint32_t sk32_free_seg_count = 0;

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

static void* sk32_bump_segs(size_t bytes) {
  uintptr_t cur = (uintptr_t)bump_pointer;
  if (cur > UINTPTR_MAX - SK32_SEG_MASK) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  uintptr_t aligned = (cur + SK32_SEG_MASK) & ~SK32_SEG_MASK;
  if (bytes > UINTPTR_MAX - aligned ||
      (heap_end != NULL && aligned + bytes > (uintptr_t)heap_end)) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  bump_pointer = (unsigned char*)(aligned + bytes);
  return (void*)aligned;
}

static void* sk32_alloc_pool(size_t size, int is_noscan) {
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);

  if (chunk_sz <= SK32_SEG_SMALL_MAX) {
    sk32_seg_t** table = is_noscan ? sk32_noscan_partial : sk32_graph_partial;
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

    if (sk32_free_segs != NULL) {
      seg = sk32_free_segs;
      sk32_free_segs = seg->next;
      sk32_free_seg_count--;
    } else {
      seg = (sk32_seg_t*)sk32_bump_segs(SK32_SEG_SIZE);
    }
    seg->slot = (uint16_t)slot;
    seg->in_partial = 0;
    seg->is_noscan = (uint8_t)(is_noscan ? 1 : 0);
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
  if (ext_bytes == SK32_SEG_SIZE && sk32_free_segs != NULL) {
    sk32_seg_t* seg = sk32_free_segs;
    sk32_free_segs = seg->next;
    sk32_free_seg_count--;
    total_size += chunk_sz;
    return seg;
  }
  void** lptr = sk32_large_free[slot];
  if (lptr != NULL) {
    sk32_large_free[slot] = *lptr;
    total_size += chunk_sz;
    return lptr;
  }
  void* res = sk32_bump_segs(ext_bytes);
  total_size += chunk_sz;
  return res;
}

void* sk_malloc(size_t size) {
  return sk32_alloc_pool(size, 0);
}

void sk_free_size(void* ptr, size_t size) {
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);
  total_size -= chunk_sz;

  if (chunk_sz <= SK32_SEG_SMALL_MAX) {
    sk32_seg_t* seg = (sk32_seg_t*)((uintptr_t)ptr & ~SK32_SEG_MASK);
    sk32_seg_t** table =
        seg->is_noscan ? sk32_noscan_partial : sk32_graph_partial;
    int was_full = !seg->in_partial;
    *(void**)ptr = seg->free_list;
    sk_persistent_write((char*)ptr, sizeof(void*));
    seg->free_list = ptr;
    seg->live_count--;
    if (seg->live_count == 0) {
      sk32_partial_unlink(table, slot, seg);
      seg->next = sk32_free_segs;
      seg->prev = NULL;
      sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
      sk32_free_segs = seg;
      sk32_free_seg_count++;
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
    seg->next = sk32_free_segs;
    seg->prev = NULL;
    sk_persistent_write((char*)seg, sizeof(sk32_seg_t));
    sk32_free_segs = seg;
    sk32_free_seg_count++;
  } else {
    *(void**)ptr = sk32_large_free[slot];
    sk_persistent_write((char*)ptr, sizeof(void*));
    sk32_large_free[slot] = ptr;
  }
}

void* sk_palloc(size_t size) {
  return sk32_alloc_pool(size, 0);
}

void* sk_palloc_noscan(size_t size) {
  return sk32_alloc_pool(size, 1);
}

void sk_pfree_size(void* ptr, size_t size) {
  sk_free_size(ptr, size);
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
