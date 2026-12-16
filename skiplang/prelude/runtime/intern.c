#include "runtime.h"

#ifdef SKIP64
#include <pthread.h>
#include <stdlib.h>
#endif

extern void sk_stack_grow(sk_stack_t* st);
extern void sk_stack3_grow(sk_stack3_t* st);

/*****************************************************************************/
/* Pointer to the type of external pointers. */
/*****************************************************************************/

SKIP_gc_type_t* epointer_ty = NULL;

#ifdef SKIP32
char sk_dirty_pages[PERSISTENT_TABLE_SIZE];
extern unsigned char* bump_pointer;

int32_t sk_dirty_pages_stack[PERSISTENT_TABLE_SIZE];
int32_t sk_dirty_pages_stack_idx = 0;

void sk_persistent_write(char* addr, size_t size) {
  while (1) {
    int32_t page_id = ((uint32_t)addr) >> PERSISTENT_PAGE_BIT_SIZE;
    if (sk_dirty_pages[page_id] == 0) {
      sk_dirty_pages[page_id] = 1;
      sk_dirty_pages_stack[sk_dirty_pages_stack_idx] = page_id;
      sk_dirty_pages_stack_idx++;
    }
    if (size > PERSISTENT_PAGE_SIZE) {
      addr += PERSISTENT_PAGE_SIZE;
      size -= PERSISTENT_PAGE_SIZE;
    } else {
      addr += size;
      size = 0;
      if ((((uint32_t)addr) >> PERSISTENT_PAGE_BIT_SIZE) == page_id) {
        return;
      }
    }
  }
}

int32_t sk_pop_dirty_page() {
  if (sk_dirty_pages_stack_idx > 0) {
    int32_t result = sk_dirty_pages_stack[sk_dirty_pages_stack_idx - 1];
    sk_dirty_pages[result] = 0;
    sk_dirty_pages_stack_idx--;
    return result;
  }
  //  sk_print_int((uint32_t)bump_pointer);
  return -1;
}

#endif

/*****************************************************************************/
/* Interning primitives. */
/*****************************************************************************/

static char* shallow_intern_with(char* obj, size_t memsize, size_t leftsize,
                                 int noscan) {
  memsize += leftsize;
  size_t alloc_size = memsize + sizeof(uintptr_t);
  char* mem = noscan ? sk_palloc_noscan(alloc_size) : sk_palloc(alloc_size);
  *(uintptr_t*)mem = 1;
  mem += sizeof(uintptr_t);
  memcpy(mem, obj - leftsize, memsize);
  mem = mem + leftsize;
#ifdef SKIP64
  if (sk_vtable_arena_active()) {
    void*** vt_slot = &(container_of(mem, sk_class_inst_t, data)->vtable);
    *vt_slot = sk_vtable_to_arena(*vt_slot);
  }
#endif
#ifdef SKIP32
  sk_persistent_write(mem, memsize);
#endif
  return mem;
}

static uintptr_t* sk_get_ref_count_addr(void* obj) {
  uintptr_t* count = obj;
  if (SKIP_is_string(obj)) {
#ifdef SKIP64
    count -= 2;
#endif
#ifdef SKIP32
    count -= 3;
#endif
  } else {
    SKIP_gc_type_t* ty = get_gc_type(obj);

    count -= 1 + uninterned_metadata_word_size(ty);
  }
  return count;
}

void sk_incr_ref_count(void* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) return;
#ifdef SKIP32
  sk_persistent_write(obj, 0);
#endif
  uintptr_t* count = sk_get_ref_count_addr(obj);
  *count = *count + 1;
}

uintptr_t sk_decr_ref_count(void* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) return 1;
#ifdef SKIP32
  sk_persistent_write(obj, 0);
#endif
  uintptr_t* count = sk_get_ref_count_addr(obj);
  *count = *count - 1;
  return *count;
}

uintptr_t sk_get_ref_count(void* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) return 1;
  uintptr_t* count = sk_get_ref_count_addr(obj);
  return *count;
}

static inline void sk_intern_stack_push(sk_stack_t* st, void** value,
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
#define SK_INTERN_TLS_MAX_CAP (65536)

typedef struct {
  sk_stack_t st;
  sk_stack_t restore;
  sk_stack3_t st3;
  int in_use;
} sk_intern_tls_t;

static pthread_key_t sk_intern_tls_key;
static pthread_once_t sk_intern_tls_once = PTHREAD_ONCE_INIT;
static __thread sk_intern_tls_t* sk_intern_tls = NULL;

static void sk_intern_tls_destroy(void* arg) {
  sk_intern_tls_t* tls = (sk_intern_tls_t*)arg;
  if (tls == NULL) return;
  free(tls->st.values);
  free(tls->restore.values);
  free(tls->st3.values);
  free(tls);
}

static void sk_intern_tls_make_key(void) {
  (void)pthread_key_create(&sk_intern_tls_key, sk_intern_tls_destroy);
}

static sk_intern_tls_t* sk_intern_tls_get(void) {
  sk_intern_tls_t* tls = sk_intern_tls;
  if (__builtin_expect(tls != NULL, 1)) {
    return tls;
  }
  (void)pthread_once(&sk_intern_tls_once, sk_intern_tls_make_key);
  tls = (sk_intern_tls_t*)calloc(1, sizeof(sk_intern_tls_t));
  if (tls == NULL) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  sk_intern_tls = tls;
  (void)pthread_setspecific(sk_intern_tls_key, tls);
  return tls;
}

static void sk_intern_raw_stack_grow(sk_stack_t* st) {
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

static void sk_intern_raw_stack3_grow(sk_stack3_t* st) {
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

static inline void sk_intern_work_push(sk_stack_t* st, void** value,
                                       void** slot) {
  size_t head = st->head;
  if (__builtin_expect(head >= st->capacity, 0)) {
    sk_intern_raw_stack_grow(st);
  }
  st->values[head].value = value;
  st->values[head].slot = slot;
  st->head = head + 1;
}

static inline sk_value_t sk_intern_work_pop(sk_stack_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static inline void sk_intern_stack3_push(sk_stack3_t* st, void* value1,
                                         void* value2, void* value3) {
  size_t head = st->head;
  if (__builtin_expect(head >= st->capacity, 0)) {
    sk_intern_raw_stack3_grow(st);
  }
  st->values[head].value1 = value1;
  st->values[head].value2 = value2;
  st->values[head].value3 = value3;
  st->head = head + 1;
}

static inline sk_value3_t sk_intern_stack3_pop(sk_stack3_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static void sk_intern_raw_stack_trim(sk_stack_t* st) {
  st->head = 0;
  if (st->capacity > SK_INTERN_TLS_MAX_CAP) {
    free(st->values);
    st->values = NULL;
    st->capacity = 0;
  }
}

static void sk_intern_raw_stack3_trim(sk_stack3_t* st) {
  st->head = 0;
  if (st->capacity > SK_INTERN_TLS_MAX_CAP) {
    free(st->values);
    st->values = NULL;
    st->capacity = 0;
  }
}
#else
static inline void sk_intern_work_push(sk_stack_t* st, void** value,
                                       void** slot) {
  sk_intern_stack_push(st, value, slot);
}

static inline sk_value_t sk_intern_work_pop(sk_stack_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static inline void sk_intern_stack3_push(sk_stack3_t* st, void* value1,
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

static inline sk_value3_t sk_intern_stack3_pop(sk_stack3_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}
#endif

static char* SKIP_intern_obj_internal(sk_stack_t* st, char* obj,
                                      int use_work_stack) {
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  size_t leftsize = uninterned_metadata_byte_size(ty);
  int is_noscan = (ty != epointer_ty) && ((ty->m_refsHintMask & 1) == 0);
  char* result = shallow_intern_with(obj, memsize, leftsize, is_noscan);
#ifdef SKIP64
  if (ty == epointer_ty && !sk_is_nofile_mode()) {
    sk_track_external_pointer_interned();
  }
#endif

  if (ty != epointer_ty && (ty->m_refsHintMask & 1) != 0) {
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
            if (*ptr != NULL && !sk_is_tagged_int(*ptr)) {
              void** slot = (void**)(rhead + (size_t)bit * sizeof(void*));
              if (use_work_stack) {
                sk_intern_work_push(st, ptr, slot);
              } else {
                sk_intern_stack_push(st, ptr, slot);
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
            if (*ptr != NULL && !sk_is_tagged_int(*ptr)) {
              void** slot = (void**)(cr + (size_t)bit * sizeof(void*));
              if (use_work_stack) {
                sk_intern_work_push(st, ptr, slot);
              } else {
                sk_intern_stack_push(st, ptr, slot);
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

  return result;
}

__attribute__((unused)) static char* SKIP_intern_obj(sk_stack_t* st,
                                                     char* obj) {
  return SKIP_intern_obj_internal(st, obj, 0);
}

static char* SKIP_intern_string(char* obj) {
  return sk_intern_string_palloc(obj);
}

static int (*sk_intern_gc_owns_hook)(const void*) = NULL;
static void (*sk_intern_gc_oom_pause_hook)(void) = NULL;
static void (*sk_intern_gc_oom_resume_hook)(void) = NULL;

void sk_intern_set_gc_owns_hook(int (*hook)(const void*)) {
  sk_intern_gc_owns_hook = hook;
}

void sk_intern_set_gc_oom_pause_hooks(void (*pause_fn)(void),
                                      void (*resume_fn)(void)) {
  sk_intern_gc_oom_pause_hook = pause_fn;
  sk_intern_gc_oom_resume_hook = resume_fn;
}

#ifndef SKIP64
typedef struct {
  void* src;
  void* dst;
} sk_ro_fwd_entry_t;

typedef struct {
  sk_ro_fwd_entry_t* entries;
  size_t cap;
  size_t len;
} sk_ro_fwd_t;
#else
static inline int sk_is_bootstrap_heap(void* ptr) {
  uintptr_t p = (uintptr_t)ptr;
  return (sk_bootstrap_heap_start != NULL &&
          (uintptr_t)sk_bootstrap_heap_start <= p &&
          p < (uintptr_t)sk_bootstrap_heap_end) ||
         (sk_bootstrap_blobs_start != NULL &&
          (uintptr_t)sk_bootstrap_blobs_start <= p &&
          p < (uintptr_t)sk_bootstrap_blobs_end);
}

void sk_ro_fwd_free(sk_ro_fwd_t* m) {
  if (m->entries != NULL) {
    sk_free_size(m->entries, m->cap * sizeof(sk_ro_fwd_entry_t));
    m->entries = NULL;
    m->cap = 0;
    m->len = 0;
  }
}
#endif

static size_t sk_ro_fwd_hash(void* p) {
  uint64_t x = (uint64_t)(uintptr_t)p;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  return (size_t)x;
}

static void* sk_ro_fwd_find(const sk_ro_fwd_t* m, void* src) {
  if (m->cap == 0) return NULL;
  size_t mask = m->cap - 1;
  size_t idx = sk_ro_fwd_hash(src) & mask;
  while (m->entries[idx].src != NULL) {
    if (m->entries[idx].src == src) return m->entries[idx].dst;
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static void sk_ro_fwd_put(sk_ro_fwd_t* m, void* src, void* dst) {
  if ((m->len + 1) * 10 >= m->cap * 7) {
    size_t ncap = m->cap == 0 ? 64 : m->cap * 2;
    sk_ro_fwd_entry_t* ne =
        (sk_ro_fwd_entry_t*)sk_malloc(ncap * sizeof(sk_ro_fwd_entry_t));
    memset(ne, 0, ncap * sizeof(sk_ro_fwd_entry_t));
    size_t mask = ncap - 1;
    for (size_t i = 0; i < m->cap; i++) {
      if (m->entries[i].src != NULL) {
        size_t idx = sk_ro_fwd_hash(m->entries[i].src) & mask;
        while (ne[idx].src != NULL) idx = (idx + 1) & mask;
        ne[idx] = m->entries[i];
      }
    }
    if (m->entries != NULL) {
      sk_free_size(m->entries, m->cap * sizeof(sk_ro_fwd_entry_t));
    }
    m->entries = ne;
    m->cap = ncap;
  }
  size_t mask = m->cap - 1;
  size_t idx = sk_ro_fwd_hash(src) & mask;
  while (m->entries[idx].src != NULL) {
    if (m->entries[idx].src == src) {
      m->entries[idx].dst = dst;
      return;
    }
    idx = (idx + 1) & mask;
  }
  m->entries[idx].src = src;
  m->entries[idx].dst = dst;
  m->len++;
}

#ifdef SKIP32
// On single-threaded Wasm32, keep the traversal/restore stack headers in static
// storage so if a recoverable Wasm OOM unwinds mid-intern,
// `sk_intern_abort_cleanup()` (invoked by `SKIP_gc_restore_frame`) can still
// restore every in-place forwarding header and free the heap-allocated stacks
// without paying hash-table forwarding overhead on the normal fast path.
static int sk32_intern_active = 0;
static sk_stack_t sk32_intern_st;
static sk_stack_t sk32_intern_restore;
static sk_stack3_t sk32_intern_st3;
static sk_cell_t* sk32_intern_pages = NULL;
static size_t sk32_intern_nbr_pages = 0;

void sk_intern_abort_cleanup(void) {
  if (!sk32_intern_active) return;
  sk32_intern_active = 0;
  while (sk32_intern_restore.head > 0) {
    sk_value_t cell = sk_stack_pop(&sk32_intern_restore);
    *cell.value = cell.slot;
  }
  while (sk32_intern_st3.head > 0) {
    sk_value3_t cell = sk_stack3_pop(&sk32_intern_st3);
    void** toClean = cell.value1;
    *toClean = cell.value2;
    get_sk_string(cell.value1)->size = (uint32_t)(uintptr_t)cell.value3;
  }
  if (sk32_intern_pages != NULL) {
    sk_free_size(sk32_intern_pages, sizeof(sk_cell_t) * sk32_intern_nbr_pages);
    sk32_intern_pages = NULL;
    sk32_intern_nbr_pages = 0;
  }
  if (sk32_intern_st.values != NULL) {
    sk_stack_free(&sk32_intern_st);
    sk32_intern_st.values = NULL;
  }
  if (sk32_intern_restore.values != NULL) {
    sk_stack_free(&sk32_intern_restore);
    sk32_intern_restore.values = NULL;
  }
  if (sk32_intern_st3.values != NULL) {
    sk_stack3_free(&sk32_intern_st3);
    sk32_intern_st3.values = NULL;
  }
}
#endif

typedef struct {
  uint64_t start;
  uint64_t end;
  size_t idx;
} sk_intern_page_cache_t;

#ifdef SKIP64
void* sk_intern_shared_with_ro_fwd(void* obj, sk_ro_fwd_t* ro_fwd_ext) {
#else
void* SKIP_intern_shared(void* obj) {
#endif
  if (obj == NULL || sk_is_tagged_int(obj)) {
    return obj;
  }

#ifdef SKIP32
  // Clean up any prior aborted intern (defensive).
  sk_intern_abort_cleanup();
  // On SKIP32, static objects (< end_of_static) are never in an obstack or GC
  // heap and carry no refcount.
  if (sk_is_static(obj)) {
    return obj;
  }
#else
  // On SKIP64, `!sk_is_static(obj)` holds iff `obj` is already in the
  // active persistent heap (disjoint from obstack pages, the Immix GC heap,
  // and any read-only bootstrap anonymous heaps retained after a deferred
  // `sk_open_persistent_heap` switch).
  if (!sk_is_static(obj)) {
    sk_incr_ref_count(obj);
    return obj;
  }
#endif

  size_t nbr_pages = sk_get_nbr_pages(NULL, NULL);
  if (nbr_pages == 0 &&
#ifdef SKIP64
      !sk_is_bootstrap_heap(obj) &&
#endif
      (sk_intern_gc_owns_hook == NULL || sk_intern_gc_owns_hook(obj) == 0)) {
#ifdef SKIP32
    sk_incr_ref_count(obj);
    return obj;
#else
    if (!sk_is_nofile_mode()) {
      if (SKIP_is_string(obj)) {
        return SKIP_intern_string(obj);
      }
      if (sk_vtable_arena_active()) {
        // Fall through to intern static .rodata singleton / empty array via
        // ro_fwd so state.db holds zero binary .rodata pointers.
        goto do_intern_loop;
      }
    }
    return obj;
#endif
  }

#ifdef SKIP32
  // Pause OOM-triggered major GC BEFORE any setup allocation so an unrooted
  // `obj` passed from C runtime code cannot be swept during setup, and so
  // mid-intern allocations never trigger re-entrant collections.
  if (sk_intern_gc_oom_pause_hook != NULL) sk_intern_gc_oom_pause_hook();
  sk_stack_t* st = &sk32_intern_st;
  sk_stack_t* restore = &sk32_intern_restore;
  sk_stack3_t* st3 = &sk32_intern_st3;
  memset(st, 0, sizeof(*st));
  memset(restore, 0, sizeof(*restore));
  memset(st3, 0, sizeof(*st3));
  sk32_intern_pages = NULL;
  sk32_intern_nbr_pages = 0;
  sk32_intern_active = 1;
#endif

  sk_cell_t* pages = nbr_pages > 0 ? sk_get_pages(NULL, nbr_pages) : NULL;
#ifdef SKIP32
  sk32_intern_pages = pages;
  sk32_intern_nbr_pages = nbr_pages;
#endif

  uint64_t range_low = 0;
  uint64_t range_span = 0;
  if (nbr_pages > 0) {
    range_low = (uint64_t)(uintptr_t)pages[0].key;
    uint64_t range_high = pages[nbr_pages - 1].value;
    range_span = range_high > range_low ? range_high - range_low : 0;
    if ((uint64_t)(uintptr_t)obj - range_low >= range_span &&
#ifdef SKIP64
        !sk_is_bootstrap_heap(obj) &&
#endif
        (sk_intern_gc_owns_hook == NULL || sk_intern_gc_owns_hook(obj) == 0)) {
#ifdef SKIP32
      sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);
      sk32_intern_active = 0;
      sk32_intern_pages = NULL;
      sk32_intern_nbr_pages = 0;
      if (sk_intern_gc_oom_resume_hook != NULL) sk_intern_gc_oom_resume_hook();
      sk_incr_ref_count(obj);
      return obj;
#else
      if (!sk_is_nofile_mode()) {
        if (SKIP_is_string(obj)) {
          sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);
          return SKIP_intern_string(obj);
        }
        if (sk_vtable_arena_active()) {
          goto have_pages;
        }
      }
      sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);
      return obj;
#endif
    }
  }
#ifdef SKIP64
  goto have_pages;
do_intern_loop:
  pages = NULL;
  range_low = 0;
  range_span = 0;
have_pages:;
#endif

#ifdef SKIP64
  sk_intern_tls_t local_holder;
  sk_intern_tls_t* tls = sk_intern_tls_get();
  int using_tls = !tls->in_use;
  if (using_tls) {
    tls->in_use = 1;
  } else {
    memset(&local_holder, 0, sizeof(local_holder));
    tls = &local_holder;
  }
  sk_stack_t* st = &tls->st;
  sk_stack_t* restore = &tls->restore;
  sk_stack3_t* st3 = &tls->st3;
  st->head = 0;
  restore->head = 0;
  st3->head = 0;
#else
  sk_stack_init(st, STACK_INIT_CAPACITY);
  sk_stack_init(restore, STACK_INIT_CAPACITY);
  sk_stack3_init(st3, STACK_INIT_CAPACITY);
#endif

  sk_ro_fwd_t ro_fwd_local = {NULL, 0, 0};
#ifdef SKIP64
  sk_ro_fwd_t* ro_fwd = ro_fwd_ext != NULL ? ro_fwd_ext : &ro_fwd_local;
#else
  sk_ro_fwd_t* ro_fwd = &ro_fwd_local;
#endif

  sk_intern_page_cache_t pcache[4] = {
      {0, 0, (size_t)-1},
      {0, 0, (size_t)-1},
      {0, 0, (size_t)-1},
      {0, 0, (size_t)-1},
  };
  unsigned int pcache_next = 0;

  void* result = obj;
  sk_intern_work_push(st, &obj, &result);

  while (st->head > 0) {
    sk_value_t delayed = sk_intern_work_pop(st);
    void* toCopy = *delayed.value;
    if (toCopy == NULL || sk_is_tagged_int(toCopy)) {
      continue;
    }

    size_t obstack_idx = (size_t)-1;
    uint64_t addr = (uint64_t)(uintptr_t)toCopy;
    if (nbr_pages > 0 && addr - range_low < range_span) {
      for (unsigned int ci = 0; ci < 4; ci++) {
        if (addr >= pcache[ci].start && addr < pcache[ci].end) {
          obstack_idx = pcache[ci].idx;
          break;
        }
      }
      if (obstack_idx == (size_t)-1) {
        obstack_idx = sk_get_obstack_idx(toCopy, pages, nbr_pages);
        if (obstack_idx < nbr_pages) {
          pcache[pcache_next].start =
              (uint64_t)(uintptr_t)pages[obstack_idx].key;
          pcache[pcache_next].end = pages[obstack_idx].value;
          pcache[pcache_next].idx = obstack_idx;
          pcache_next = (pcache_next + 1) & 3;
        }
      }
    }
    int gc_owned = (obstack_idx >= nbr_pages && sk_intern_gc_owns_hook != NULL)
                       ? sk_intern_gc_owns_hook(toCopy)
                       : 0;
#ifdef SKIP64
    int bootstrap_owned = (obstack_idx >= nbr_pages && gc_owned == 0)
                              ? sk_is_bootstrap_heap(toCopy)
                              : 0;
#else
    int bootstrap_owned = 0;
#endif

    if (obstack_idx >= nbr_pages && gc_owned == 0 && !bootstrap_owned) {
      if (!sk_is_static(toCopy)) {
        sk_incr_ref_count(toCopy);
      }
#ifdef SKIP64
      else if (!sk_is_nofile_mode()) {
        if (SKIP_is_string(toCopy)) {
          // Never leave a pointer to a binary .rodata string literal inside
          // state.db: intern it into binfo->str_tab.
          *delayed.slot = SKIP_intern_string(toCopy);
        } else if (sk_vtable_arena_active()) {
          // Never leave a pointer to a binary .rodata singleton / empty array
          // inside state.db. Reuse the registry's canonical .blobs instance
          // for registered singletons so stateless values (None, Nil, Array[],
          // stateless closures) are allocated at most once per state.db.
          void* canon = NULL;
          uint32_t sidx = 0;
          if (sk_singleton_lookup(toCopy, &canon, &sidx)) {
            if (canon != NULL) {
              *delayed.slot = canon;
              sk_incr_ref_count(canon);
            } else {
              void* interned_ptr = SKIP_intern_obj_internal(st, toCopy, 1);
              sk_singleton_store(sidx, interned_ptr);
              *delayed.slot = interned_ptr;
            }
          } else {
            void* existing = sk_ro_fwd_find(ro_fwd, toCopy);
            if (existing != NULL) {
              *delayed.slot = existing;
              sk_incr_ref_count(existing);
            } else {
              void* interned_ptr = SKIP_intern_obj_internal(st, toCopy, 1);
              sk_ro_fwd_put(ro_fwd, toCopy, interned_ptr);
              *delayed.slot = interned_ptr;
            }
          }
        }
      }
#endif

      continue;
    }

    // Read-only parent-thread GC objects (shared across concurrent
    // `parallel_map` workers) and read-only bootstrap anonymous-heap objects
    // retained after `sk_open_persistent_heap` must NEVER have their headers
    // or string lengths mutated in place; track forwarding out-of-line in
    // `ro_fwd`.
    if (gc_owned == 2 || bootstrap_owned) {
      void* existing = sk_ro_fwd_find(ro_fwd, toCopy);
      if (existing != NULL) {
        *delayed.slot = existing;
        sk_incr_ref_count(existing);
        continue;
      }
      void* interned_ptr = SKIP_is_string(toCopy)
                               ? SKIP_intern_string(toCopy)
                               : SKIP_intern_obj_internal(st, toCopy, 1);
      sk_ro_fwd_put(ro_fwd, toCopy, interned_ptr);
      *delayed.slot = interned_ptr;
      continue;
    }

    void* interned_ptr;

    if (SKIP_is_string(toCopy)) {
      sk_string_t* str = get_sk_string(toCopy);
      // mark already-copied strings by setting size to -1
      if (str->size != (uint32_t)-1 && str->size < sizeof(void*)) {
        void* interned_ptr = SKIP_intern_string(toCopy);
        *delayed.slot = interned_ptr;
        continue;
      }

      if (str->size == (uint32_t)-1) {
        void* interned_ptr = *(void**)toCopy;
        *delayed.slot = interned_ptr;
        sk_incr_ref_count(interned_ptr);
        continue;
      }
      void* interned_ptr = SKIP_intern_string(toCopy);
      sk_intern_stack3_push(st3, (void**)toCopy, *(void**)toCopy,
                            (void*)(uintptr_t)(str->size));
      str->size = (uint32_t)-1;
      *(void**)toCopy = interned_ptr;
      *delayed.slot = interned_ptr;
      continue;
    }

    void*** addr_vtable_ptr =
        &(container_of(toCopy, sk_class_inst_t, data)->vtable);
    void** vtable_ptr = *addr_vtable_ptr;
    // mark already-copied objects by replacing their vtable pointer with a
    // forwarding pointer to the copied object, with the lsb set to
    // distinguish it from vtable pointers
    if (((uintptr_t)vtable_ptr & 1) == 0) {
      interned_ptr = SKIP_intern_obj_internal(st, toCopy, 1);
      sk_intern_work_push(restore, (void**)addr_vtable_ptr, vtable_ptr);
      *addr_vtable_ptr = (void*)((uintptr_t)interned_ptr | 1);
    } else {
      interned_ptr = (void*)((uintptr_t)vtable_ptr & ~1);
      sk_incr_ref_count(interned_ptr);
    }

    *delayed.slot = interned_ptr;
  }

  while (restore->head > 0) {
    sk_value_t cell = sk_intern_work_pop(restore);
    *cell.value = cell.slot;
  }

  while (st3->head > 0) {
    sk_value3_t cell = sk_intern_stack3_pop(st3);
    void** toClean = cell.value1;
    *toClean = cell.value2;
    {
      sk_string_t* str = get_sk_string(cell.value1);
      str->size = (uint32_t)(uintptr_t)cell.value3;
    }
  }

#ifdef SKIP32
  sk32_intern_active = 0;
  sk32_intern_pages = NULL;
  sk32_intern_nbr_pages = 0;
  if (sk_intern_gc_oom_resume_hook != NULL) sk_intern_gc_oom_resume_hook();
#endif

  if (ro_fwd_local.entries != NULL) {
    sk_free_size(ro_fwd_local.entries,
                 ro_fwd_local.cap * sizeof(sk_ro_fwd_entry_t));
  }
  if (pages != NULL) {
    sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);
  }
#ifdef SKIP64
  if (using_tls) {
    sk_intern_raw_stack_trim(st);
    sk_intern_raw_stack_trim(restore);
    sk_intern_raw_stack3_trim(st3);
    tls->in_use = 0;
  } else {
    free(st->values);
    free(restore->values);
    free(st3->values);
  }
#else
  sk_stack_free(st);
  sk_stack_free(restore);
  sk_stack3_free(st3);
  st->values = NULL;
  restore->values = NULL;
  st3->values = NULL;
#endif

  return result;
}

#ifdef SKIP64
void* SKIP_intern_shared(void* obj) {
  return sk_intern_shared_with_ro_fwd(obj, NULL);
}
#endif

void* SKIP_intern(void* obj) {
  return sk_new_const(obj);
}

void* SKIP_intern_named_const(void* obj, uint64_t name_hash_lo,
                              uint64_t name_hash_hi) {
  return sk_new_named_const((char*)obj, name_hash_lo, name_hash_hi);
}

#ifdef SKIP64
void* SKIP_intern_named_const_slot(void* obj, void** slot,
                                   uint64_t name_hash_lo,
                                   uint64_t name_hash_hi) {
  return sk_new_named_const_slot((char*)obj, slot, name_hash_lo, name_hash_hi);
}
#endif

sk_list_t* sk_external_pointers = NULL;

void* SKIP_create_external_pointer(void* obj) {
  sk_global_lock();

  void* result = SKIP_intern_shared(obj);

  sk_list_t* l = (sk_list_t*)sk_malloc(sizeof(sk_list_t));
  l->head = result;
  l->tail = sk_external_pointers;
  sk_external_pointers = l;

  sk_global_unlock();

  return result;
}
