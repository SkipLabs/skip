#include "runtime.h"

#ifdef SKIP64
#include <pthread.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#endif

/*****************************************************************************/
/* Obstack. */
/*****************************************************************************/

// The obstack is structured as a linked list of pages. The size of the page is
// determined by PAGE_SIZE. If an Obstack_alloc attempts to allocate something
// larger than an obstack page, then the size of the page will the exactly
// the size of the allocation (plus meta-data). Every time a page runs out of
// space, we allocate a new page, and we maintain a pointer to the old page.

/* The linked list of pages used by the obstack.

     ------------
    | PAGE 1     |
    |------------|
  ->| NULL       |
  | | SIZE       |
  | |------------|
  | | USER DATA  |
  | | ...        |
  |  ------------
  |
  |  -------------
  | | PAGE 2      |
  | |-------------|
  --| ADDR PAGE 1 |
    | SIZE        |
    |-------------|
    | USER DATA   |
    | ...         |
     -------------
*/

#ifdef SKIP32
// In 32bits mode there are no threads, so the obstack does not have to be
// thread local. This is because wasm doesn't support threads (at least not
// well).
#define __thread
#endif

// page: The beginning of the current obstack page
// SKIP_obstack_head: The current position in the page (exported for
//   preamble64.ll's inline SKIP_Obstack_alloc fast path).
// SKIP_obstack_end: The end of the page. Always NULL alongside
//   SKIP_obstack_head when sk_obstack_gc_alloc_hook != NULL so the inline
//   fast path automatically falls through to SKIP_Obstack_alloc_slow.
static __thread struct sk_obstack* page = NULL;
__thread char* SKIP_obstack_head = NULL;
__thread char* SKIP_obstack_end = NULL;

#ifdef SKIP32
static struct sk_obstack* free_list = NULL;

unsigned char* decr_heap_end(size_t size);
void reset_heap_end();
#else
// Bounded thread-safe warm pool of PAGE_SIZE obstack pages (2 * 8 MiB =
// 16 MiB max) to avoid repeated page faults and allocator contention across
// regions without inflating RSS across multi-process obstack workloads.
// Large pages (> PAGE_SIZE) bypass the pool and are freed directly.
#define SK_OBSTACK_POOL_CAP 2

static pthread_mutex_t sk_page_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static struct sk_obstack* sk_page_pool_head = NULL;
static size_t sk_page_pool_count = 0;
static pthread_once_t sk_page_pool_atfork_once = PTHREAD_ONCE_INIT;

static void sk_page_pool_atfork_prepare(void) {
  pthread_mutex_lock(&sk_page_pool_mu);
}

static void sk_page_pool_atfork_parent(void) {
  pthread_mutex_unlock(&sk_page_pool_mu);
}

static void sk_page_pool_atfork_child(void) {
  // The prepare handler held sk_page_pool_mu across fork(), so the pool list
  // is consistent in the child; reinitialize the mutex so child threads never
  // deadlock.
  (void)pthread_mutex_init(&sk_page_pool_mu, NULL);
}

static void sk_page_pool_register_atfork(void) {
  (void)pthread_atfork(sk_page_pool_atfork_prepare, sk_page_pool_atfork_parent,
                       sk_page_pool_atfork_child);
}

static inline void sk_page_pool_acquire(void) {
  (void)pthread_once(&sk_page_pool_atfork_once, sk_page_pool_register_atfork);
  pthread_mutex_lock(&sk_page_pool_mu);
}

static inline void sk_page_pool_release(void) {
  pthread_mutex_unlock(&sk_page_pool_mu);
}
#endif

/*****************************************************************************/
/* Obstack allocation. */
/*****************************************************************************/

typedef struct {
  char* head;
  struct sk_obstack* page;
  char* end;
} sk_saved_obstack_t;

typedef struct sk_obstack {
  struct sk_obstack* previous;
  size_t size;
  sk_saved_obstack_t saved;
  char user_data[0];
} sk_obstack_t;

static __thread sk_saved_obstack_t init_saved = {NULL, NULL, NULL};
static sk_saved_obstack_t sk_gc_bypass_saved = {NULL, NULL, NULL};
static __thread char* (*sk_obstack_gc_alloc_hook)(size_t) = NULL;
static __thread size_t (*sk_obstack_gc_bytes_hook)(void) = NULL;
static __thread void (*sk_obstack_gc_collect_hook)(void) = NULL;
static __thread int sk_gc_region_depth = 0;
static __thread void* (*sk_obstack_gc_region_push_hook)(void) = NULL;
static __thread int (*sk_obstack_gc_region_destroy_hook)(void*) = NULL;
static void (*sk_obstack_on_free_page_hook)(const void* start,
                                            const void* end) = NULL;
static void (*sk_obstack_mark_doomed_hook)(const void* start,
                                           const void* end) = NULL;
static void (*sk_obstack_sweep_doomed_hook)(void) = NULL;

void sk_obstack_set_on_free_page_hook(void (*hook)(const void*, const void*)) {
  __atomic_store_n(&sk_obstack_on_free_page_hook, hook, __ATOMIC_RELAXED);
}

void sk_obstack_set_trace_doom_hooks(void (*mark_doomed_fn)(const void*,
                                                            const void*),
                                     void (*sweep_doomed_fn)(void)) {
  __atomic_store_n(&sk_obstack_mark_doomed_hook, mark_doomed_fn,
                   __ATOMIC_RELAXED);
  __atomic_store_n(&sk_obstack_sweep_doomed_hook, sweep_doomed_fn,
                   __ATOMIC_RELAXED);
}
static __thread int (*sk_obstack_gc_region_destroy_val_hook)(void*, void*,
                                                             void**) = NULL;
static __thread int (*sk_obstack_gc_region_collect_val_hook)(void*, void*,
                                                             void**) = NULL;
static __thread int (*sk_obstack_gc_region_is_token_hook)(void*) = NULL;
static __thread void (*sk_obstack_gc_pin_push_hook)(void) = NULL;
static __thread void (*sk_obstack_gc_pin_pop_hook)(void) = NULL;

void sk_obstack_set_gc_hook(char* (*hook)(size_t)) {
  sk_obstack_gc_alloc_hook = hook;
  if (hook != NULL) {
    // Keep SKIP_obstack_head == SKIP_obstack_end == NULL whenever GC is active
    // on this thread so preamble64.ll's inline SKIP_Obstack_alloc fast path
    // always falls through to SKIP_Obstack_alloc_slow -> hook with zero extra
    // branch on the obstack fast path.
    SKIP_obstack_head = NULL;
    SKIP_obstack_end = NULL;
  } else {
    sk_gc_region_depth = 0;
  }
}

void sk_obstack_set_gc_pin_hooks(void (*push_fn)(void), void (*pop_fn)(void)) {
  sk_obstack_gc_pin_push_hook = push_fn;
  sk_obstack_gc_pin_pop_hook = pop_fn;
}

void sk_obstack_set_gc_mem_hooks(size_t (*bytes_fn)(void),
                                 void (*collect_fn)(void)) {
  sk_obstack_gc_bytes_hook = bytes_fn;
  sk_obstack_gc_collect_hook = collect_fn;
}

void sk_obstack_set_gc_region_hooks(void* (*push_fn)(void),
                                    int (*destroy_fn)(void*),
                                    int (*destroy_val_fn)(void*, void*, void**),
                                    int (*collect_val_fn)(void*, void*, void**),
                                    int (*is_token_fn)(void*)) {
  sk_obstack_gc_region_push_hook = push_fn;
  sk_obstack_gc_region_destroy_hook = destroy_fn;
  sk_obstack_gc_region_destroy_val_hook = destroy_val_fn;
  sk_obstack_gc_region_collect_val_hook = collect_val_fn;
  sk_obstack_gc_region_is_token_hook = is_token_fn;
}

int sk_obstack_gc_enabled(void) {
  return sk_obstack_gc_alloc_hook != NULL;
}

size_t sk_page_size(sk_obstack_t* page) {
  return page->size;
}

int sk_is_large_page(sk_obstack_t* page) {
  return sk_page_size(page) > PAGE_SIZE;
}

#ifdef SKIP64
void SKIP_Obstack_trim_pool(void) {
  sk_page_pool_acquire();
  sk_obstack_t* list = sk_page_pool_head;
  sk_page_pool_head = NULL;
  sk_page_pool_count = 0;
  sk_page_pool_release();

  while (list != NULL) {
    sk_obstack_t* next = list->previous;
    sk_free_size(list, list->size);
    list = next;
  }
}
#endif

void sk_free_page(sk_obstack_t* page) {
#ifdef SKIP32
  if (sk_is_large_page(page)) {
    sk_free_size(page, page->size);
  } else {
    page->previous = free_list;
    free_list = page;
  }
#else
  if (!sk_is_large_page(page) && page->size == PAGE_SIZE) {
    sk_page_pool_acquire();
    if (sk_page_pool_count < SK_OBSTACK_POOL_CAP) {
      page->previous = sk_page_pool_head;
      sk_page_pool_head = page;
      sk_page_pool_count++;
      sk_page_pool_release();
      return;
    }
    sk_page_pool_release();
  }
  sk_free_size(page, page->size);
#endif
}

sk_obstack_t* sk_malloc_page(size_t block_size) {
#ifdef SKIP32
  if (free_list != NULL) {
    sk_obstack_t* newpage = free_list;
    free_list = newpage->previous;
    return newpage;
  }
  return (sk_obstack_t*)decr_heap_end(block_size);
#else
  if (block_size == PAGE_SIZE) {
    sk_page_pool_acquire();
    sk_obstack_t* newpage = sk_page_pool_head;
    if (newpage != NULL) {
      sk_page_pool_head = newpage->previous;
      sk_page_pool_count--;
      sk_page_pool_release();
      return newpage;
    }
    sk_page_pool_release();
  }
  return (sk_obstack_t*)sk_malloc(block_size);
#endif
}

void sk_obstack_attach_page(sk_obstack_t* lpage, sk_obstack_t* next) {
  if (next != NULL) {
    next->previous = lpage->previous;
  }
  if (page == NULL) {
    lpage->previous = NULL;
    page = lpage;
    return;
  }
  lpage->previous = page->previous;
  page->previous = lpage;
}

// Keep predecessor descriptors current as source pages are removed. A saved
// predecessor may otherwise already belong to the destination heap, so
// unlinking through that stale pointer can create a cycle in the destination's
// page chain.
void sk_obstack_unlink_page(sk_cell_t* entry, sk_cell_t* pages, size_t count) {
  sk_obstack_t* source = entry->key;
  sk_obstack_t* previous = source->previous;
  if (entry->next != NULL) {
    ((sk_obstack_t*)entry->next)->previous = previous;
  }
  size_t index = sk_get_obstack_idx((char*)previous, pages, count);
  if (index < count) pages[index].next = entry->next;
}

char* sk_large_page(size_t size) {
  size_t block_size = size + sizeof(sk_obstack_t);
  // SKIP32
  // large pages are create directly on persistence side memory
  // to prevent persistence copy
  sk_obstack_t* lpage = (sk_obstack_t*)sk_malloc(block_size);
  sk_obstack_attach_page(lpage, NULL);

  lpage->size = block_size;
  sk_saved_obstack_t* saved = &lpage->saved;
  saved->head = NULL;
  saved->end = NULL;
  saved->page = NULL;
  return lpage->user_data;
}

void sk_new_page() {
  size_t block_size = PAGE_SIZE;
  sk_obstack_t* previous_page = page;
  page = sk_malloc_page(block_size);
  page->previous = previous_page;
  page->size = block_size;
  sk_saved_obstack_t* saved = &page->saved;
  saved->head = NULL;
  saved->end = NULL;
  saved->page = NULL;
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL, 0)) {
    SKIP_obstack_head = NULL;
    SKIP_obstack_end = NULL;
  } else {
    SKIP_obstack_end = (char*)page + block_size;
    SKIP_obstack_head = page->user_data;
  }
}

__attribute__((noinline)) char* SKIP_Obstack_alloc_slow(size_t size) {
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL, 0)) {
    return sk_obstack_gc_alloc_hook(size);
  }
  if (__builtin_expect(size - 1 >= SIZE_MAX - 8 - sizeof(sk_obstack_t) - 7,
                       0)) {
    if (size == 0) {
      size = 8;
    } else {
      SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
    }
  }
  char* result;
  size = (size + 7) & ~(size_t)7;

  if (size >= (uintptr_t)SKIP_obstack_end - (uintptr_t)SKIP_obstack_head) {
    // Only large pages keep a spare word ahead of the object (they can be
    // adopted by the persistent heap as they are, which needs a count there).
    if (size > PAGE_SIZE - 8 - sizeof(sk_obstack_t)) {
      if (page == NULL) sk_new_page();
      result = sk_large_page(size + 8);
      result += 8;
      return result;
    } else {
      sk_new_page();
    }
  }

  result = SKIP_obstack_head;
  SKIP_obstack_head += size;
  return result;
}

char* SKIP_Obstack_alloc(size_t size) {
  if (__builtin_expect(size - 1 < SIZE_MAX - 7, 1)) {
    size_t aligned = (size + 7) & ~(size_t)7;
    char* h = SKIP_obstack_head;
    char* e = SKIP_obstack_end;
    if (__builtin_expect((uintptr_t)e - (uintptr_t)h > aligned, 1)) {
      SKIP_obstack_head = h + aligned;
      return h;
    }
  }
  return SKIP_Obstack_alloc_slow(size);
}

void* SKIP_Obstack_calloc(size_t size) {
  char* result = SKIP_Obstack_alloc(size);
  memset(result, 0, size);
  return result;
}

char* SKIP_Obstack_shallowClone(size_t /* size */, char* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) return obj;
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t memsize = ty->m_userByteSize;
  size_t leftsize = uninterned_metadata_byte_size(ty);
  size_t size = memsize + leftsize;

#ifdef SKIP32
  if (sk_obstack_gc_pin_push_hook != NULL) sk_obstack_gc_pin_push_hook();
#endif
  char* mem = SKIP_Obstack_alloc(size);
  memcpy(mem, obj - leftsize, size);
#ifdef SKIP32
  if (sk_obstack_gc_pin_pop_hook != NULL) sk_obstack_gc_pin_pop_hook();
#endif
  return mem + leftsize;
}

/*****************************************************************************/
/* Obstack creation/destruction. */
/*****************************************************************************/

sk_saved_obstack_t* sk_saved_obstack(sk_obstack_t* page) {
  return &page->saved;
}

sk_saved_obstack_t* SKIP_new_Obstack() {
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL, 0)) {
    if (sk_obstack_gc_region_push_hook != NULL) {
      void* tok = sk_obstack_gc_region_push_hook();
      if (tok != NULL) return (sk_saved_obstack_t*)tok;
      return &sk_gc_bypass_saved;
    }
    sk_gc_region_depth++;
    return &sk_gc_bypass_saved;
  }
  sk_saved_obstack_t* saved;
  if (SKIP_obstack_head == NULL && page == NULL && SKIP_obstack_end == NULL) {
    saved = &init_saved;
  } else {
    saved = sk_saved_obstack(page);
  }

  saved->head = SKIP_obstack_head;
  saved->page = page;
  saved->end = SKIP_obstack_end;

  sk_new_page();

  return saved;
}

void SKIP_destroy_Obstack(sk_saved_obstack_t* saved) {
  if (__builtin_expect(sk_obstack_gc_region_destroy_hook != NULL &&
                           sk_obstack_gc_region_destroy_hook(saved),
                       0)) {
    return;
  }
  if (__builtin_expect(saved == &sk_gc_bypass_saved, 0)) {
    if (sk_gc_region_depth > 0) sk_gc_region_depth--;
    if (sk_gc_region_depth == 0 && sk_obstack_gc_region_destroy_hook == NULL &&
        sk_obstack_gc_bytes_hook != NULL &&
        sk_obstack_gc_collect_hook != NULL &&
        sk_obstack_gc_bytes_hook() >= 32 * 1024 * 1024) {
      sk_obstack_gc_collect_hook();
    }
    return;
  }
  sk_obstack_t* saved_page;
  char* saved_head;
  char* saved_end;
  if (saved == NULL) {
    saved_page = NULL;
    saved_head = NULL;
    saved_end = NULL;
  } else {
    saved_page = saved->page;
    saved_head = saved->head;
    saved_end = saved->end;
  }

  void (*free_hook)(const void*, const void*) =
      __atomic_load_n(&sk_obstack_on_free_page_hook, __ATOMIC_RELAXED);
  sk_obstack_t* old_page = page;
  char* old_head = SKIP_obstack_head;
  sk_obstack_t* tofree;
  sk_obstack_t* current = page;
  while (current != NULL && current != saved_page) {
    tofree = current;
    current = current->previous;
    if (__builtin_expect(free_hook != NULL, 0)) {
      free_hook((const void*)tofree, (const char*)tofree + tofree->size);
    }
    sk_free_page(tofree);
  }
  if (__builtin_expect(free_hook != NULL && saved_page != NULL, 0)) {
    const char* rewind_end = (old_page == saved_page)
                                 ? old_head
                                 : (const char*)saved_page + saved_page->size;
    if (saved_head < rewind_end) {
      free_hook(saved_head, rewind_end);
    }
  }
  page = saved_page;
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL, 0)) {
    SKIP_obstack_head = NULL;
    SKIP_obstack_end = NULL;
  } else {
    SKIP_obstack_head = saved_head;
    SKIP_obstack_end = saved_end;
  }

  if (saved != NULL) {
    saved->page = NULL;
    saved->head = NULL;
    saved->end = NULL;
  }
#ifdef SKIP32
  if (page == NULL && SKIP_obstack_head == NULL && SKIP_obstack_end == NULL) {
    free_list = NULL;
    reset_heap_end();
  }
#endif
}

void* SKIP_destroy_Obstack_with_value(sk_saved_obstack_t* saved, void* toCopy) {
  if (__builtin_expect(sk_obstack_gc_region_destroy_val_hook != NULL, 0)) {
    void* out = NULL;
    if (sk_obstack_gc_region_destroy_val_hook(saved, toCopy, &out)) {
      return out;
    }
  }
  if (__builtin_expect(saved == &sk_gc_bypass_saved, 0)) {
    if (sk_gc_region_depth > 0) sk_gc_region_depth--;
    return toCopy;
  }
  sk_obstack_t* old_page = page;
  char* old_head = SKIP_obstack_head;
  sk_obstack_t* saved_page = saved->page;
  char* saved_head = saved->head;
  size_t nbr_pages = sk_get_nbr_pages(page, saved->page);
  sk_cell_t* pages = sk_get_pages(page, nbr_pages);

  page = saved->page;
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL, 0)) {
    SKIP_obstack_head = NULL;
    SKIP_obstack_end = NULL;
  } else {
    SKIP_obstack_head = saved->head;
    SKIP_obstack_end = saved->end;
  }

  saved->page = NULL;
  saved->head = NULL;
  saved->end = NULL;

  void (*mark_doomed_hook)(const void*, const void*) =
      __atomic_load_n(&sk_obstack_mark_doomed_hook, __ATOMIC_RELAXED);
  void (*sweep_doomed_hook)(void) =
      __atomic_load_n(&sk_obstack_sweep_doomed_hook, __ATOMIC_RELAXED);
  const char* rewind_end =
      (saved_page == NULL) ? NULL
                           : ((old_page == saved_page)
                                  ? old_head
                                  : (const char*)saved_page + saved_page->size);
  int used_doom = 0;
  if (__builtin_expect(mark_doomed_hook != NULL && sweep_doomed_hook != NULL &&
                           saved_page != NULL && saved_head < rewind_end,
                       0)) {
    // Mark all trace ring entries in the rewound tail of `saved_page` as
    // doomed before copying. Every live exception copied out (root AND nested
    // cause chains, whether placed on `saved_page` or spilled to a new page,
    // including in-place copies where `old == new`) clears its doomed flag in
    // `rekeyActiveTrace`; uncopied dead entries are evicted after the copy.
    mark_doomed_hook(saved_head, rewind_end);
    used_doom = 1;
  }

  void* result = SKIP_copy_with_pages(toCopy, nbr_pages, pages);

  void (*free_hook)(const void*, const void*) =
      __atomic_load_n(&sk_obstack_on_free_page_hook, __ATOMIC_RELAXED);
  unsigned int i;
  for (i = 0; i < nbr_pages; i++) {
    if ((uint64_t)pages[i].key != pages[i].value) {
      sk_obstack_t* fpage = (sk_obstack_t*)(pages[i].key);
      if (__builtin_expect(free_hook != NULL, 0)) {
        free_hook((const void*)fpage, (const char*)fpage + fpage->size);
      }
      sk_free_page(fpage);
    }
  }
  if (__builtin_expect(used_doom, 0)) {
    sweep_doomed_hook();
  } else if (__builtin_expect(free_hook != NULL && saved_page != NULL &&
                                  page == saved_page &&
                                  SKIP_obstack_head < rewind_end,
                              0)) {
    free_hook(SKIP_obstack_head, rewind_end);
  }

  sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);

  return result;
}

typedef struct {
  unsigned char* seen;
  size_t live;
  void* large_object;
  uint32_t* prefixes;
  void** relocated;
  size_t objects;
} sk_region_page_t;

// Mark in a bitmap, without modifying objects or retaining a second copy of
// the live graph. One bit per pointer-aligned address costs 1/64 on 64-bit;
// large pages contain just one allocation and need only one byte.
static void sk_mark_region(void* root, sk_cell_t* pages, size_t count,
                           sk_region_page_t* stats) {
  sk_stack_t stack;
  sk_stack_init(&stack, STACK_INIT_CAPACITY);
  sk_stack_push(&stack, &root, NULL);
  while (stack.head != 0) {
    char* obj = *sk_stack_pop(&stack).value;
    if (obj == NULL || sk_is_tagged_int(obj)) continue;
    size_t index = sk_get_obstack_idx(obj, pages, count);
    if (index >= count) continue;
    sk_obstack_t* source = pages[index].key;
    int is_large = sk_is_large_page(source);
    size_t bit = is_large ? 0 : (obj - (char*)source) / sizeof(void*);
    unsigned char mask = (unsigned char)(1u << (bit % 8));
    if (stats[index].seen[bit / 8] & mask) continue;
    stats[index].seen[bit / 8] |= mask;
    size_t spare = is_large ? 8 : 0;
    if (is_large) stats[index].large_object = obj;
    if (SKIP_is_string(obj)) {
      size_t bytes = sk_string_header_size + get_sk_string(obj)->size + 1;
      stats[index].live += (bytes + spare + 7) & ~(size_t)7;
      continue;
    }
    SKIP_gc_type_t* ty = get_gc_type(obj);
    size_t bytes = ty->m_userByteSize * skip_object_len(ty, obj);
    stats[index].live +=
        (bytes + uninterned_metadata_byte_size(ty) + spare + 7) & ~(size_t)7;
    if ((ty->m_refsHintMask & 1) == 0) continue;
    const size_t mask_bits = sizeof(ty->m_refMask[0]) * 8;
    char* cursor = obj;
    char* limit = obj + bytes;
    while (cursor < limit) {
      size_t remaining = ty->m_userByteSize;
      size_t slot = 0;
      while (remaining != 0) {
        for (size_t bit = 0; bit < mask_bits && remaining != 0; bit++) {
          if ((ty->m_refMask[slot] >> bit) & 1) {
            void** child = (void**)cursor;
            if (*child != NULL && !sk_is_tagged_int(*child)) {
              sk_stack_push(&stack, child, NULL);
            }
          }
          cursor += sizeof(void*);
          remaining -= sizeof(void*);
        }
        slot++;
      }
    }
  }
  sk_stack_free(&stack);
}

// Ordinary pages have one mark bit per pointer-sized word. Prefix counts make
// an object's rank in that bitmap an O(1) lookup into a compact forwarding
// array. This table survives freeing the source page; no forwarding pointer
// needs to be stored in an old object. Bitmap slices may be unaligned after
// large pages.
#define SK_REGION_BITMAP_WORDS \
  ((PAGE_SIZE + sizeof(void*) * 64 - 1) / (sizeof(void*) * 64))
static uint64_t sk_region_bits(sk_region_page_t* stats, size_t word) {
  uint64_t bits;
  memcpy(&bits, stats->seen + word * sizeof(bits), sizeof(bits));
  return bits;
}

static void* sk_region_forward(void* value, sk_cell_t* pages, size_t count,
                               sk_region_page_t* stats) {
  if (value == NULL || sk_is_tagged_int(value)) return value;
  size_t index = sk_get_obstack_idx(value, pages, count);
  if (index >= count || stats[index].relocated == NULL) return value;
  size_t bit = ((uintptr_t)value - (uintptr_t)pages[index].key) / sizeof(void*);
  size_t word = bit / 64;
  uint64_t preceding =
      sk_region_bits(&stats[index], word) & ((UINT64_C(1) << (bit % 64)) - 1);
  size_t rank = stats[index].prefixes[word] + __builtin_popcountll(preceding);
  return stats[index].relocated[rank];
}

static void sk_region_rewrite(char* obj, sk_cell_t* pages, size_t count,
                              sk_region_page_t* stats) {
  if (obj == NULL || sk_is_tagged_int(obj) || SKIP_is_string(obj)) return;
  SKIP_gc_type_t* ty = get_gc_type(obj);
  if ((ty->m_refsHintMask & 1) == 0) return;
  char* limit = obj + ty->m_userByteSize * skip_object_len(ty, obj);
  const size_t mask_bits = sizeof(ty->m_refMask[0]) * 8;
  for (char* cursor = obj; cursor < limit;) {
    size_t remaining = ty->m_userByteSize;
    size_t slot = 0;
    while (remaining != 0) {
      for (size_t bit = 0; bit < mask_bits && remaining != 0; bit++) {
        if ((ty->m_refMask[slot] >> bit) & 1) {
          void** field = (void**)cursor;
          *field = sk_region_forward(*field, pages, count, stats);
        }
        cursor += sizeof(void*);
        remaining -= sizeof(void*);
      }
      slot++;
    }
  }
}

// Evacuate sparse pages one at a time, freeing each immediately. Copying the
// entire live graph before freeing its old pages would raise the very peak
// this collector is meant to reduce. Dense and large pages keep their address.
static void* sk_compact_region(sk_saved_obstack_t* saved, void* root,
                               sk_cell_t* pages, size_t count,
                               sk_region_page_t* stats) {
  page = saved->page;
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL, 0)) {
    SKIP_obstack_head = NULL;
    SKIP_obstack_end = NULL;
  } else {
    SKIP_obstack_head = saved->head;
    SKIP_obstack_end = saved->end;
  }
  sk_new_page();
  const size_t prefix_bytes = SK_REGION_BITMAP_WORDS * sizeof(uint32_t);
  void (*free_hook)(const void*, const void*) =
      __atomic_load_n(&sk_obstack_on_free_page_hook, __ATOMIC_RELAXED);
  for (size_t i = 0; i < count; i++) {
    sk_region_page_t* info = &stats[i];
    if (info->live == 0) continue;
    if (info->large_object != NULL || info->live >= PAGE_SIZE / 2) {
      sk_obstack_attach_page(pages[i].key, NULL);
      continue;
    }
    info->prefixes = sk_malloc(prefix_bytes);
    for (size_t word = 0; word < SK_REGION_BITMAP_WORDS; word++) {
      info->prefixes[word] = info->objects;
      info->objects += __builtin_popcountll(sk_region_bits(info, word));
    }
    info->relocated = sk_malloc(info->objects * sizeof(void*));
    size_t ordinal = 0;
    for (size_t word = 0; word < SK_REGION_BITMAP_WORDS; word++) {
      uint64_t bits = sk_region_bits(info, word);
      while (bits != 0) {
        size_t bit = word * 64 + __builtin_ctzll(bits);
        char* obj = (char*)pages[i].key + bit * sizeof(void*);
        size_t left;
        size_t bytes;
        if (SKIP_is_string(obj)) {
          left = sk_string_header_size;
          bytes = get_sk_string(obj)->size + 1;
        } else {
          SKIP_gc_type_t* ty = get_gc_type(obj);
          left = uninterned_metadata_byte_size(ty);
          bytes = ty->m_userByteSize * skip_object_len(ty, obj);
        }
        char* copy = SKIP_Obstack_alloc(left + bytes);
        memcpy(copy, obj - left, left + bytes);
        info->relocated[ordinal++] = copy + left;
        bits &= bits - 1;
      }
    }
    if (__builtin_expect(free_hook != NULL, 0)) {
      free_hook((const void*)pages[i].key,
                (const char*)pages[i].key + pages[i].key->size);
    }
    sk_free_page(pages[i].key);
  }

  // All object fields still contain their original addresses. Rewrite each
  // exactly once, including fields in pages retained in place. A new page may
  // reuse an old address, so do not follow rewritten pointers while walking.
  root = sk_region_forward(root, pages, count, stats);
  for (size_t i = 0; i < count; i++) {
    sk_region_page_t* info = &stats[i];
    if (info->live == 0) continue;
    if (info->large_object != NULL) {
      sk_region_rewrite(info->large_object, pages, count, stats);
      continue;
    }
    size_t ordinal = 0;
    for (size_t word = 0; word < SK_REGION_BITMAP_WORDS; word++) {
      uint64_t bits = sk_region_bits(info, word);
      while (bits != 0) {
        size_t bit = word * 64 + __builtin_ctzll(bits);
        char* obj = info->relocated != NULL
                        ? info->relocated[ordinal++]
                        : (char*)pages[i].key + bit * sizeof(void*);
        sk_region_rewrite(obj, pages, count, stats);
        bits &= bits - 1;
      }
    }
  }
  // Keep every forwarding table until all retained objects have been fixed.
  for (size_t i = 0; i < count; i++) {
    if (stats[i].relocated != NULL) {
      sk_free_size(stats[i].relocated, stats[i].objects * sizeof(void*));
      sk_free_size(stats[i].prefixes, prefix_bytes);
    }
  }
  return root;
}

// Replace the current region with its live graph. Dense pages stay in place:
// copying a large, mostly live compiler phase would itself double its peak.
// Reclaim dead pages before compacting sparse survivors. The caller must pass
// every live region pointer through root, retaining no other region pointers.
void* SKIP_collect_Obstack_with_value(sk_saved_obstack_t* saved, void* root) {
  if (__builtin_expect(sk_obstack_gc_region_collect_val_hook != NULL, 0)) {
    void* out = NULL;
    if (sk_obstack_gc_region_collect_val_hook(saved, root, &out)) {
      return out;
    }
  }
  if (__builtin_expect(saved == &sk_gc_bypass_saved, 0)) {
    return root;
  }
  size_t count = sk_get_nbr_pages(page, saved->page);
  sk_cell_t* pages = sk_get_pages(page, count);
  sk_region_page_t* stats = sk_malloc(count * sizeof(sk_region_page_t));
  size_t bitmap_size = 0;
  for (size_t i = 0; i < count; i++) {
    bitmap_size += sk_is_large_page(pages[i].key)
                       ? 1
                       : SK_REGION_BITMAP_WORDS * sizeof(uint64_t);
  }
  unsigned char* bitmap = sk_malloc(bitmap_size);
  memset(bitmap, 0, bitmap_size);
  size_t offset = 0;
  for (size_t i = 0; i < count; i++) {
    stats[i] = (sk_region_page_t){.seen = bitmap + offset};
    offset += sk_is_large_page(pages[i].key)
                  ? 1
                  : SK_REGION_BITMAP_WORDS * sizeof(uint64_t);
  }
  sk_mark_region(root, pages, count, stats);

  sk_obstack_t* original = page;
  sk_obstack_t* first = NULL;
  sk_obstack_t* last = NULL;
  size_t retained = 0;
  size_t live = 0;
  void (*free_hook)(const void*, const void*) =
      __atomic_load_n(&sk_obstack_on_free_page_hook, __ATOMIC_RELAXED);
  for (sk_obstack_t* cursor = page; cursor != saved->page;) {
    sk_obstack_t* previous = cursor->previous;
    size_t index = sk_get_obstack_idx((char*)cursor, pages, count);
    if (stats[index].live != 0) {
      if (last != NULL)
        last->previous = cursor;
      else
        first = cursor;
      last = cursor;
      retained += cursor->size;
      live += stats[index].live;
    } else {
      if (__builtin_expect(free_hook != NULL, 0)) {
        free_hook((const void*)cursor, (const char*)cursor + cursor->size);
      }
      sk_free_page(cursor);
    }
    cursor = previous;
  }
  if (last != NULL) last->previous = saved->page;
  page = first != NULL ? first : saved->page;

  // Bound fragmentation without copying full, long-lived input graphs on
  // every checkpoint. One partially occupied allocation page is unavoidable.
  if (retained > PAGE_SIZE && live < retained / 2) {
    root = sk_compact_region(saved, root, pages, count, stats);
  } else if (count != 0 && first != original) {
    // The head page was reclaimed, so head/end no longer name live memory and
    // a fresh page is required. An empty region (count == 0) already has
    // valid head/end on the saved page: allocate nothing.
    sk_new_page();
  }
  sk_free_size(bitmap, bitmap_size);
  sk_free_size(stats, count * sizeof(sk_region_page_t));
  sk_free_size(pages, count * sizeof(sk_cell_t));
#ifdef SKIP64
  // Phase checkpoints explicitly reclaim physical memory between compiler
  // phases; release pooled obstack pages before trimming the malloc arena.
  SKIP_Obstack_trim_pool();
#if defined(__GLIBC__)
  // glibc may keep freed 8 MiB pages in its arena after adapting its mmap
  // threshold. Return that physical memory before the next compiler phase.
  malloc_trim(0);
#endif
#endif
  return root;
}

SkipInt SKIP_Obstack_allocated_bytes(void) {
  if (__builtin_expect(sk_obstack_gc_bytes_hook != NULL, 0)) {
    return (SkipInt)sk_obstack_gc_bytes_hook();
  }
  SkipInt bytes = 0;
  for (sk_obstack_t* cursor = page; cursor != NULL; cursor = cursor->previous) {
    bytes += cursor->size;
  }
  return bytes;
}

sk_obstack_t* SKIP_switch_to_parent(sk_saved_obstack_t* saved) {
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL ||
                           saved == &sk_gc_bypass_saved ||
                           (sk_obstack_gc_region_is_token_hook != NULL &&
                            sk_obstack_gc_region_is_token_hook(saved)),
                       0)) {
    return NULL;
  }
  // Gather current obstack data
  sk_obstack_t* first = page;
  while (first != NULL && first->previous != saved->page) {
    first = first->previous;
  }

  sk_obstack_t* saved_page = page;
  char* saved_head = SKIP_obstack_head;
  char* saved_end = SKIP_obstack_end;

  // Switch to parent obstack
  page = saved->page;
  SKIP_obstack_head = saved->head;
  SKIP_obstack_end = saved->end;

  // Store obstack dat for restauration
  saved->head = saved_head;
  saved->page = first;
  saved->end = saved_end;

  return saved_page;
}

void SKIP_restore_from_parent(sk_saved_obstack_t* saved,
                              sk_obstack_t* leading) {
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL ||
                           saved == &sk_gc_bypass_saved ||
                           (sk_obstack_gc_region_is_token_hook != NULL &&
                            sk_obstack_gc_region_is_token_hook(saved)),
                       0)) {
    return;
  }
  // Save the obstack restauration data
  sk_obstack_t* first_page = saved->page;
  char* saved_head = saved->head;
  char* saved_end = saved->end;

  // Update the sub obstack with new parent obstack positions
  first_page->previous = page;
  saved->page = page;
  saved->head = SKIP_obstack_head;
  saved->end = SKIP_obstack_end;

  // Switch to sub obstack
  page = leading;
  SKIP_obstack_head = saved_head;
  SKIP_obstack_end = saved_end;
}
uint32_t SKIP_should_GC(sk_saved_obstack_t* saved) {
  if (__builtin_expect(sk_obstack_gc_alloc_hook != NULL ||
                           saved == &sk_gc_bypass_saved ||
                           (sk_obstack_gc_region_is_token_hook != NULL &&
                            sk_obstack_gc_region_is_token_hook(saved)),
                       0)) {
    return 0;
  }
  size_t nbr_page = 0;
  sk_obstack_t* cursor = page;
  while (cursor != NULL && cursor != saved->page) {
    cursor = cursor->previous;
    nbr_page++;
    if (nbr_page > 3 ||
        (nbr_page > 1 && SKIP_obstack_head != NULL &&
         (SKIP_obstack_head - page->user_data > (2 * PAGE_SIZE / 3)))) {
      return 1;
    }
  }
  return 0;
}

/*****************************************************************************/
/* Collection primitive (disabled). */
/*****************************************************************************/

void SKIP_Obstack_auto_collect() {}

void SKIP_Obstack_collect0(void* /* note */) {}

void* SKIP_Obstack_collect1(void* /* note */, void* obj) {
  return obj;
}

/*****************************************************************************/
/* Sort used to sort the pages. */
/*****************************************************************************/

static void heapify(sk_cell_t* arr, size_t n, size_t i) {
  size_t largest = i;
  size_t l = 2 * i + 1;
  size_t r = 2 * i + 2;

  if (l < n && arr[l].key > arr[largest].key) {
    largest = l;
  }

  if (r < n && arr[r].key > arr[largest].key) {
    largest = r;
  }

  if (largest != i) {
    sk_cell_t tmp = arr[i];
    arr[i] = arr[largest];
    arr[largest] = tmp;
    heapify(arr, n, largest);
  }
}

void sk_heap_sort(sk_cell_t* arr, size_t n) {
  if (n <= 1) return;

  for (int i = n / 2 - 1; i >= 0; i--) {
    heapify(arr, n, i);
  }

  for (size_t i = n - 1; i > 0; i--) {
    sk_cell_t tmp = arr[0];
    arr[0] = arr[i];
    arr[i] = tmp;
    heapify(arr, i, 0);
  }
}

/*****************************************************************************/
/* Search. */
/*****************************************************************************/

size_t sk_get_nbr_pages(sk_obstack_t* from_page, sk_obstack_t* to_page) {
  size_t nbr_page = 0;
  sk_obstack_t* cursor = from_page != NULL ? from_page : page;
  while (cursor != NULL && cursor != to_page) {
    cursor = cursor->previous;
    nbr_page++;
  }
  return nbr_page;
}

sk_cell_t* sk_get_pages(sk_obstack_t* from_page, size_t nbr_pages) {
  sk_cell_t* result = (sk_cell_t*)sk_malloc(sizeof(sk_cell_t) * nbr_pages);
  unsigned int i = 0;
  sk_obstack_t* cursor = from_page != NULL ? from_page : page;
  sk_obstack_t* next = NULL;
  for (i = 0; i < nbr_pages; i++) {
    result[i].key = cursor;
    result[i].value = (uint64_t)cursor + cursor->size;
    result[i].next = next;
    next = cursor;
    cursor = cursor->previous;
  }
  sk_heap_sort(result, nbr_pages);
  return result;
}

size_t sk_get_obstack_idx(char* ptr, sk_cell_t* pages, size_t nbr_pages) {
  if (nbr_pages == 0 || pages == NULL) {
    return (size_t)-1;
  }
  // Pages are sorted by address. Most pointers met while copying a region out
  // refer to older data, outside the whole range: reject those at once.
  // Compare as uintptr_t to avoid cross-allocation / NULL pointer comparison
  // UB (ISO C §6.5.8).
  uintptr_t addr = (uintptr_t)ptr;
  if (addr < (uintptr_t)pages[0].key ||
      addr >= (uintptr_t)pages[nbr_pages - 1].value) {
    return (size_t)-1;
  }
  size_t low = 0;
  size_t high = nbr_pages;
  while (low < high) {
    size_t mid = low + (high - low) / 2;
    if (addr < (uintptr_t)pages[mid].key) {
      high = mid;
    } else if (addr >= (uintptr_t)pages[mid].value) {
      low = mid + 1;
    } else {
      return mid;
    }
  }
  return (size_t)-1;
}

#ifdef SKIP64
// Worker heaps outlive their TLS. Page sets also track large-page adoption.
typedef struct {
  size_t count;
  sk_cell_t* pages;
} sk_detached_arena_t;

void* SKIP_detach_Obstack(void) {
  sk_detached_arena_t* arena = sk_malloc(sizeof(sk_detached_arena_t));
  arena->count = sk_get_nbr_pages(page, NULL);
  arena->pages = arena->count ? sk_get_pages(page, arena->count) : NULL;
  page = NULL;
  SKIP_obstack_head = NULL;
  SKIP_obstack_end = NULL;
  init_saved = (sk_saved_obstack_t){NULL, NULL, NULL};
  return arena;
}

void* SKIP_transfer_Obstack(void* detached, void* root) {
  sk_detached_arena_t* arena = detached;
  if (!arena->count) return root;
  return SKIP_copy_with_pages(root, arena->count, arena->pages);
}

// After all readers have joined, move ownership of every worker page into the
// caller's current region. Objects keep their addresses. The enclosing region
// must outlive all published results; its ordinary collection/destruction owns
// these pages from here on, including pages containing only worker scratch.
void SKIP_adopt_Obstack(void* detached) {
  sk_detached_arena_t* arena = detached;
  for (size_t i = 0; i < arena->count; i++) {
    if ((uint64_t)arena->pages[i].key != arena->pages[i].value) {
      sk_obstack_attach_page(arena->pages[i].key, NULL);
      arena->pages[i].value = (uint64_t)arena->pages[i].key;
    }
  }
}

void SKIP_release_Obstack(void* detached) {
  sk_detached_arena_t* arena = detached;
  if (arena == NULL) return;
  void (*free_hook)(const void*, const void*) =
      __atomic_load_n(&sk_obstack_on_free_page_hook, __ATOMIC_RELAXED);
  for (size_t i = 0; i < arena->count; i++) {
    if ((uint64_t)arena->pages[i].key != arena->pages[i].value) {
      sk_obstack_t* fpage = arena->pages[i].key;
      if (__builtin_expect(free_hook != NULL, 0)) {
        free_hook((const void*)fpage, (const char*)fpage + fpage->size);
      }
      sk_free_page(fpage);
    }
  }
  if (arena->pages)
    sk_free_size(arena->pages, sizeof(sk_cell_t) * arena->count);
  sk_free_size(arena, sizeof(sk_detached_arena_t));
}
#endif
