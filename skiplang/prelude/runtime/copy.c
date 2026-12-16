#include "runtime.h"

#ifdef SKIP64
#include <pthread.h>
#include <stdlib.h>
#endif

extern void sk_stack_grow(sk_stack_t* st);
extern void sk_stack3_grow(sk_stack3_t* st);

/*****************************************************************************/
/* Copying primitives. */
/*****************************************************************************/

extern size_t total_palloc_size;

static void (*sk_copy_gc_wb_hook)(void*, void*) = NULL;
static sk_gc_frame_t* (*sk_copy_gc_get_frame_hook)(void) = NULL;
static void (*sk_copy_gc_push_frame_hook)(sk_gc_frame_t*, uint32_t) = NULL;
static void (*sk_copy_gc_pop_frame_hook)(sk_gc_frame_t*) = NULL;
static void (*sk_copy_gc_pin_push_hook)(void) = NULL;
static void (*sk_copy_gc_pin_pop_hook)(void) = NULL;
static void (*sk_copy_on_move_hook)(void* old_obj, void* new_obj) = NULL;

void sk_copy_set_on_move_hook(void (*hook)(void* old_obj, void* new_obj)) {
  __atomic_store_n(&sk_copy_on_move_hook, hook, __ATOMIC_RELAXED);
}

void sk_copy_set_gc_wb_hook(void (*hook)(void*, void*)) {
  sk_copy_gc_wb_hook = hook;
}

void sk_copy_set_gc_frame_hooks(sk_gc_frame_t* (*get_fn)(void),
                                void (*push_fn)(sk_gc_frame_t*, uint32_t),
                                void (*pop_fn)(sk_gc_frame_t*)) {
  sk_copy_gc_get_frame_hook = get_fn;
  sk_copy_gc_push_frame_hook = push_fn;
  sk_copy_gc_pop_frame_hook = pop_fn;
}

void sk_copy_set_gc_pin_hooks(void (*push_fn)(void), void (*pop_fn)(void)) {
  sk_copy_gc_pin_push_hook = push_fn;
  sk_copy_gc_pin_pop_hook = pop_fn;
}

static inline void sk_copy_stack_push(sk_stack_t* st, void** value,
                                      void** slot) {
  size_t head = st->head;
  st->values[head].value = value;
  st->values[head].slot = slot;
  head++;
  st->head = head;
  if (__builtin_expect(head >= st->capacity, 0)) {
    sk_stack_grow(st);
  }
}

#ifdef SKIP64
#define SK_COPY_TLS_MAX_CAP (65536)

typedef struct {
  sk_stack3_t st;
  sk_stack_t restore;
  sk_stack3_t st3;
  int in_use;
} sk_copy_tls_t;

static pthread_key_t sk_copy_tls_key;
static pthread_once_t sk_copy_tls_once = PTHREAD_ONCE_INIT;
static __thread sk_copy_tls_t* sk_copy_tls = NULL;

static void sk_copy_tls_destroy(void* arg) {
  sk_copy_tls_t* tls = (sk_copy_tls_t*)arg;
  if (tls == NULL) return;
  free(tls->st.values);
  free(tls->restore.values);
  free(tls->st3.values);
  free(tls);
}

static void sk_copy_tls_make_key(void) {
  (void)pthread_key_create(&sk_copy_tls_key, sk_copy_tls_destroy);
}

static sk_copy_tls_t* sk_copy_tls_get(void) {
  sk_copy_tls_t* tls = sk_copy_tls;
  if (__builtin_expect(tls != NULL, 1)) {
    return tls;
  }
  (void)pthread_once(&sk_copy_tls_once, sk_copy_tls_make_key);
  tls = (sk_copy_tls_t*)calloc(1, sizeof(sk_copy_tls_t));
  if (tls == NULL) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  sk_copy_tls = tls;
  (void)pthread_setspecific(sk_copy_tls_key, tls);
  return tls;
}

static void sk_copy_raw_stack_grow(sk_stack_t* st) {
  if (st->capacity > SIZE_MAX / (2 * sizeof(sk_value_t))) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  size_t ncap = st->capacity == 0 ? STACK_INIT_CAPACITY : st->capacity * 2;
  sk_value_t* nv = (sk_value_t*)realloc(st->values, sizeof(sk_value_t) * ncap);
  if (nv == NULL) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  st->values = nv;
  st->capacity = ncap;
  st->is_inline = 0;
}

static void sk_copy_raw_stack3_grow(sk_stack3_t* st) {
  if (st->capacity > SIZE_MAX / (2 * sizeof(sk_value3_t))) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  size_t ncap = st->capacity == 0 ? STACK_INIT_CAPACITY : st->capacity * 2;
  sk_value3_t* nv =
      (sk_value3_t*)realloc(st->values, sizeof(sk_value3_t) * ncap);
  if (nv == NULL) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  st->values = nv;
  st->capacity = ncap;
}

static inline void sk_copy_restore_push(sk_stack_t* st, void** value,
                                        void** slot) {
  size_t head = st->head;
  if (__builtin_expect(head >= st->capacity, 0)) {
    sk_copy_raw_stack_grow(st);
  }
  st->values[head].value = value;
  st->values[head].slot = slot;
  st->head = head + 1;
}

static inline sk_value_t sk_copy_restore_pop(sk_stack_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static inline void sk_copy_stack3_push(sk_stack3_t* st, void* value1,
                                       void* value2, void* value3) {
  size_t head = st->head;
  if (__builtin_expect(head >= st->capacity, 0)) {
    sk_copy_raw_stack3_grow(st);
  }
  st->values[head].value1 = value1;
  st->values[head].value2 = value2;
  st->values[head].value3 = value3;
  st->head = head + 1;
}

static inline sk_value3_t sk_copy_stack3_pop(sk_stack3_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static void sk_copy_raw_stack_trim(sk_stack_t* st) {
  st->head = 0;
  if (st->capacity > SK_COPY_TLS_MAX_CAP) {
    free(st->values);
    st->values = NULL;
    st->capacity = 0;
  }
}

static void sk_copy_raw_stack3_trim(sk_stack3_t* st) {
  st->head = 0;
  if (st->capacity > SK_COPY_TLS_MAX_CAP) {
    free(st->values);
    st->values = NULL;
    st->capacity = 0;
  }
}
#else
static inline void sk_copy_restore_push(sk_stack_t* st, void** value,
                                        void** slot) {
  sk_copy_stack_push(st, value, slot);
}

static inline sk_value_t sk_copy_restore_pop(sk_stack_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static inline void sk_copy_stack3_push(sk_stack3_t* st, void* value1,
                                       void* value2, void* value3) {
  size_t head = st->head;
  st->values[head].value1 = value1;
  st->values[head].value2 = value2;
  st->values[head].value3 = value3;
  head++;
  st->head = head;
  if (__builtin_expect(head >= st->capacity, 0)) {
    sk_stack3_grow(st);
  }
}

static inline sk_value3_t sk_copy_stack3_pop(sk_stack3_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}
#endif

static char* shallow_copy(char* obj, size_t memsize, size_t leftsize,
                          sk_cell_t* large_page) {
  if (large_page != NULL) {
    sk_obstack_attach_page(large_page->key, NULL);
    return obj;
  }

  memsize += leftsize;
  size_t alloc_size = memsize;
  char* mem = SKIP_Obstack_alloc(alloc_size);
  memcpy(mem, obj - leftsize, memsize);
  mem = mem + leftsize;
  return mem;
}

static char* SKIP_copy_obj_internal(sk_stack_t* st, sk_stack3_t* st3, char* obj,
                                    sk_cell_t* large_page, void** inflight_root,
                                    uint64_t range_low, uint64_t range_span,
                                    int notify_move) {
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  size_t leftsize = uninterned_metadata_byte_size(ty);
  char* result = shallow_copy(obj, memsize, leftsize, large_page);
  if (inflight_root != NULL) {
    *inflight_root = result;
  }

  if ((ty->m_refsHintMask & 1) != 0 && len > 0) {
    size_t step = (size_t)ty->m_userByteSize;
    size_t words = step / sizeof(void*);
    const SkipInt* ref_mask = ty->m_refMask;
    char* rhead = result;
    char* ohead = obj;
    char* end = obj + memsize;

    if (__builtin_expect(words > 0 && words <= 64, 1)) {
      uint64_t base_mask = ref_mask[0];
      if (words < 64) {
        base_mask &= (UINT64_C(1) << words) - 1;
      }
      if (base_mask != 0) {
        while (ohead < end) {
          uint64_t mask = base_mask;
          while (mask != 0) {
            unsigned int bit = (unsigned int)__builtin_ctzll(mask);
            mask &= mask - 1;
            void** ptr = (void**)(ohead + (size_t)bit * sizeof(void*));
            void* child = *ptr;
            if (child != NULL && !sk_is_tagged_int(child) &&
                (uint64_t)(uintptr_t)child - range_low < range_span) {
              void** slot = (void**)(rhead + (size_t)bit * sizeof(void*));
              if (st3 != NULL) {
                sk_copy_stack3_push(st3, ptr, slot, result);
              } else {
                sk_copy_stack_push(st, ptr, slot);
              }
            }
          }
          ohead += step;
          rhead += step;
        }
      }
    } else if (words > 64) {
      while (ohead < end) {
        size_t rem_words = words;
        size_t mask_slot = 0;
        char* co = ohead;
        char* cr = rhead;
        while (rem_words > 0) {
          size_t chunk = rem_words < 64 ? rem_words : 64;
          uint64_t mask = ref_mask[mask_slot];
          if (chunk < 64) {
            mask &= (UINT64_C(1) << chunk) - 1;
          }
          while (mask != 0) {
            unsigned int bit = (unsigned int)__builtin_ctzll(mask);
            mask &= mask - 1;
            void** ptr = (void**)(co + (size_t)bit * sizeof(void*));
            void* child = *ptr;
            if (child != NULL && !sk_is_tagged_int(child) &&
                (uint64_t)(uintptr_t)child - range_low < range_span) {
              void** slot = (void**)(cr + (size_t)bit * sizeof(void*));
              if (st3 != NULL) {
                sk_copy_stack3_push(st3, ptr, slot, result);
              } else {
                sk_copy_stack_push(st, ptr, slot);
              }
            }
          }
          co += chunk * sizeof(void*);
          cr += chunk * sizeof(void*);
          rem_words -= chunk;
          mask_slot++;
        }
        ohead += step;
        rhead += step;
      }
    }
  }

  if (notify_move) {
    void (*move_hook)(void*, void*) =
        __atomic_load_n(&sk_copy_on_move_hook, __ATOMIC_RELAXED);
    if (__builtin_expect(move_hook != NULL, 0)) {
      move_hook(obj, result);
    }
  }
  return result;
}

__attribute__((unused)) static char* SKIP_copy_obj(sk_stack_t* st, char* obj,
                                                   sk_cell_t* large_page) {
  return SKIP_copy_obj_internal(st, NULL, obj, large_page, NULL, 0,
                                ~UINT64_C(0), 0);
}

static char* SKIP_copy_string(char* obj, sk_cell_t* large_page) {
  size_t memsize = get_sk_string(obj)->size + 1;
  char* result = shallow_copy(obj, memsize, sk_string_header_size, large_page);
  return result;
}

typedef struct {
  uint64_t start;
  uint64_t end;
} sk_copy_page_cache_t;

void* SKIP_copy_with_pages(void* obj, size_t nbr_pages, sk_cell_t* pages) {
  if (obj == NULL || sk_is_tagged_int(obj) || nbr_pages == 0 || pages == NULL) {
    return obj;
  }

  uint64_t range_low = (uint64_t)(uintptr_t)pages[0].key;
  uint64_t range_high = pages[nbr_pages - 1].value;
  uint64_t range_span = range_high > range_low ? range_high - range_low : 0;
  if ((uint64_t)(uintptr_t)obj - range_low >= range_span) {
    return obj;
  }

#ifdef SKIP64
  sk_copy_tls_t local_holder;
  sk_copy_tls_t* tls = sk_copy_tls_get();
  int using_tls = !tls->in_use;
  if (using_tls) {
    tls->in_use = 1;
  } else {
    memset(&local_holder, 0, sizeof(local_holder));
    tls = &local_holder;
  }
  sk_stack3_t* st = &tls->st;
  sk_stack_t* restore = &tls->restore;
  sk_stack3_t* st3 = &tls->st3;
  st->head = 0;
  restore->head = 0;
  st3->head = 0;
#else
  sk_stack3_t st_holder;
  sk_stack3_t* st = &st_holder;
  sk_stack_t restore_holder;
  sk_stack_t* restore = &restore_holder;
  sk_stack3_t st3_holder;
  sk_stack3_t* st3 = &st3_holder;

  sk_stack3_init(st, STACK_INIT_CAPACITY);
  sk_stack_init(restore, STACK_INIT_CAPACITY);
  sk_stack3_init(st3, STACK_INIT_CAPACITY);
#endif

  int gc_enabled = sk_obstack_gc_enabled();
  int gc_pinned = 0;
  if (gc_enabled && sk_copy_gc_pin_push_hook != NULL &&
      sk_copy_gc_pin_pop_hook != NULL) {
    sk_copy_gc_pin_push_hook();
    gc_pinned = 1;
  }
  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[2];
    } body;
  } gc_frame;
  gc_frame.body.roots[0] = obj;
  gc_frame.body.roots[1] = NULL;
  int pushed_gc_frame = 0;
  if (gc_enabled && sk_copy_gc_push_frame_hook != NULL &&
      sk_copy_gc_pop_frame_hook != NULL
#ifdef SKIP64
      && sk_copy_gc_get_frame_hook != NULL &&
      sk_copy_gc_get_frame_hook() != NULL
#endif
  ) {
    sk_copy_gc_push_frame_hook(&gc_frame.hdr, 2);
    pushed_gc_frame = 1;
  }
  sk_copy_stack3_push(st, &obj, &gc_frame.body.roots[0], NULL);
  sk_cell_t* large_page = NULL;

  // 4-slot recent-page cache to cut `sk_get_obstack_idx` binary searches
  // when traversing objects spread across several obstack pages. Under
  // `!gc_enabled`, adopted large pages are never inserted into the cache so
  // subsequent references miss straight to `sk_get_obstack_idx` (whose range
  // has been collapsed) and cache hits never need `sk_is_large_page`.
  sk_copy_page_cache_t pcache[4] = {
      {0, 0},
      {0, 0},
      {0, 0},
      {0, 0},
  };
  unsigned int pcache_next = 0;

  while (st->head > 0) {
    sk_value3_t delayed = sk_copy_stack3_pop(st);
    void* toCopy = *(void**)delayed.value1;
    void** slot = (void**)delayed.value2;
    void* owner = delayed.value3;

    if (toCopy == NULL || sk_is_tagged_int(toCopy)) {
      continue;
    }

    large_page = NULL;
    uint64_t addr = (uint64_t)(uintptr_t)toCopy;
    if (!((addr >= pcache[0].start && addr < pcache[0].end) ||
          (addr >= pcache[1].start && addr < pcache[1].end) ||
          (addr >= pcache[2].start && addr < pcache[2].end) ||
          (addr >= pcache[3].start && addr < pcache[3].end))) {
      size_t obstack_idx = sk_get_obstack_idx(toCopy, pages, nbr_pages);
      if (obstack_idx >= nbr_pages) {
        continue;
      }
      // Under --local-gc the target thread uses the Immix GC heap rather than
      // an obstack page list (its obstack `page` is NULL), so worker large
      // pages must be copied into the GC heap rather than attached directly.
      if (!gc_enabled && sk_is_large_page(pages[obstack_idx].key)) {
        large_page = &pages[obstack_idx];
        sk_obstack_unlink_page(large_page, pages, nbr_pages);
        pages[obstack_idx].value = (uint64_t)pages[obstack_idx].key;
      } else {
        pcache[pcache_next].start = (uint64_t)(uintptr_t)pages[obstack_idx].key;
        pcache[pcache_next].end = pages[obstack_idx].value;
        pcache_next = (pcache_next + 1) & 3;
      }
    }

    void* copied_ptr;

    if (SKIP_is_string(toCopy)) {
      sk_string_t* str = get_sk_string(toCopy);
      // mark already-copied strings by setting size to -1
      if (str->size == (uint32_t)-1) {
        void* copied_ptr = *(void**)toCopy;
        *slot = copied_ptr;
        if (owner != NULL && sk_copy_gc_wb_hook != NULL) {
          sk_copy_gc_wb_hook(owner, copied_ptr);
        }
        continue;
      }
      void* copied_ptr = SKIP_copy_string(toCopy, large_page);
      gc_frame.body.roots[1] = copied_ptr;
      sk_copy_stack3_push(st3, (void**)toCopy, *(void**)toCopy,
                          (void*)(uintptr_t)(str->size));
      str->size = (uint32_t)-1;
      *(void**)toCopy = copied_ptr;
      *slot = copied_ptr;
      gc_frame.body.roots[1] = NULL;
      if (owner != NULL && sk_copy_gc_wb_hook != NULL) {
        sk_copy_gc_wb_hook(owner, copied_ptr);
      }
      continue;
    }

    void*** addr_vtable_ptr =
        &(container_of(toCopy, sk_class_inst_t, data)->vtable);
    void** vtable_ptr = *addr_vtable_ptr;
    // mark already-copied objects by replacing their vtable pointer with a
    // forwarding pointer to the copied object, with the lsb set to
    // distinguish it from vtable pointers
    if (((uintptr_t)vtable_ptr & 1) == 0) {
      copied_ptr = SKIP_copy_obj_internal(NULL, st, toCopy, large_page,
                                          &gc_frame.body.roots[1], range_low,
                                          range_span, nbr_pages > 0);
      sk_copy_restore_push(restore, (void**)addr_vtable_ptr, vtable_ptr);
      *addr_vtable_ptr = (void*)((uintptr_t)copied_ptr | 1);
    } else {
      copied_ptr = (void*)((uintptr_t)vtable_ptr & ~1);
    }

    *slot = copied_ptr;
    gc_frame.body.roots[1] = NULL;
    if (owner != NULL && sk_copy_gc_wb_hook != NULL) {
      sk_copy_gc_wb_hook(owner, copied_ptr);
    }
  }

  while (restore->head > 0) {
    sk_value_t cell = sk_copy_restore_pop(restore);
    *cell.value = cell.slot;
  }

  while (st3->head > 0) {
    sk_value3_t cell = sk_copy_stack3_pop(st3);
    void** toClean = cell.value1;
    *toClean = cell.value2;
    {
      sk_string_t* str = get_sk_string(cell.value1);
      str->size = (uint32_t)(uintptr_t)cell.value3;
    }
  }

  if (pushed_gc_frame) {
    sk_copy_gc_pop_frame_hook(&gc_frame.hdr);
  }
  if (gc_pinned) {
    sk_copy_gc_pin_pop_hook();
  }
#ifdef SKIP64
  if (using_tls) {
    sk_copy_raw_stack3_trim(st);
    sk_copy_raw_stack_trim(restore);
    sk_copy_raw_stack3_trim(st3);
    tls->in_use = 0;
  } else {
    free(st->values);
    free(restore->values);
    free(st3->values);
  }
#else
  sk_stack3_free(st);
  sk_stack_free(restore);
  sk_stack3_free(st3);
#endif

  return gc_frame.body.roots[0];
}
