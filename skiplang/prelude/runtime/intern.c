#include "runtime.h"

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

static char* SKIP_intern_obj(sk_stack_t* st, char* obj) {
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  size_t leftsize = uninterned_metadata_byte_size(ty);
  int is_noscan = (ty != epointer_ty) && ((ty->m_refsHintMask & 1) == 0);
  char* result = shallow_intern_with(obj, memsize, leftsize, is_noscan);

  if (ty != epointer_ty && (ty->m_refsHintMask & 1) != 0) {
    const size_t refMaskWordBitSize = sizeof(ty->m_refMask[0]) * 8;
    char* rhead = result;
    char* ohead = obj;
    char* end = obj + memsize;

    while (ohead < end) {
      size_t size = ty->m_userByteSize;
      size_t mask_slot = 0;
      while (size > 0) {
        unsigned int i;
        for (i = 0; i < refMaskWordBitSize && size > 0; i++) {
          if ((ty->m_refMask[mask_slot] >> i) & 1) {
            void** ptr = (void**)ohead;
            if (*ptr != NULL && !sk_is_tagged_int(*ptr)) {
              void** slot = (void**)rhead;
              sk_stack_push(st, ptr, slot);
            }
          }
          ohead += sizeof(void*);
          rhead += sizeof(void*);
          size -= sizeof(void*);
        }
        mask_slot++;
      }
    }
  }

  return result;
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

typedef struct {
  void* src;
  void* dst;
} sk_ro_fwd_entry_t;

typedef struct {
  sk_ro_fwd_entry_t* entries;
  size_t cap;
  size_t len;
} sk_ro_fwd_t;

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

void* SKIP_intern_shared(void* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) {
    return obj;
  }

#ifdef SKIP32
  // Clean up any prior aborted intern (defensive) and pause OOM-triggered
  // major GC BEFORE any setup allocation so an unrooted `obj` passed from C
  // runtime code cannot be swept during setup, and so mid-intern allocations
  // never trigger re-entrant collections.
  sk_intern_abort_cleanup();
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
#else
  sk_stack_t st_holder;
  sk_stack_t* st = &st_holder;
  sk_stack_t restore_holder;
  sk_stack_t* restore = &restore_holder;
  sk_stack3_t st3_holder;
  sk_stack3_t* st3 = &st3_holder;
#endif
  sk_ro_fwd_t ro_fwd = {NULL, 0, 0};
  size_t nbr_pages = sk_get_nbr_pages(NULL, NULL);
  sk_cell_t* pages = sk_get_pages(NULL, nbr_pages);
#ifdef SKIP32
  sk32_intern_pages = pages;
  sk32_intern_nbr_pages = nbr_pages;
#endif

  sk_stack_init(st, STACK_INIT_CAPACITY);
  sk_stack_init(restore, STACK_INIT_CAPACITY);
  sk_stack3_init(st3, STACK_INIT_CAPACITY);

  void* result = obj;
  sk_stack_push(st, &obj, &result);

  while (st->head > 0) {
    sk_value_t delayed = sk_stack_pop(st);
    void* toCopy = *delayed.value;
    if (toCopy == NULL || sk_is_tagged_int(toCopy)) {
      continue;
    }
    size_t obstack_idx = sk_get_obstack_idx(toCopy, pages, nbr_pages);
    int gc_owned = (obstack_idx >= nbr_pages && sk_intern_gc_owns_hook != NULL)
                       ? sk_intern_gc_owns_hook(toCopy)
                       : 0;

    if (obstack_idx >= nbr_pages && gc_owned == 0) {
      if (!sk_is_static(toCopy)) {
        sk_incr_ref_count(toCopy);
      }

      continue;
    }

    // Read-only parent-thread GC objects (shared across concurrent
    // `parallel_map` workers) must NEVER have their headers or string lengths
    // mutated in place; track forwarding out-of-line in `ro_fwd`.
    if (gc_owned == 2) {
      void* existing = sk_ro_fwd_find(&ro_fwd, toCopy);
      if (existing != NULL) {
        *delayed.slot = existing;
        sk_incr_ref_count(existing);
        continue;
      }
      void* interned_ptr = SKIP_is_string(toCopy) ? SKIP_intern_string(toCopy)
                                                  : SKIP_intern_obj(st, toCopy);
      sk_ro_fwd_put(&ro_fwd, toCopy, interned_ptr);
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
      sk_stack3_push(st3, (void**)toCopy, *(void**)toCopy,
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
      interned_ptr = SKIP_intern_obj(st, toCopy);
      sk_stack_push(restore, (void**)addr_vtable_ptr, vtable_ptr);
      *addr_vtable_ptr = (void*)((uintptr_t)interned_ptr | 1);
    } else {
      interned_ptr = (void*)((uintptr_t)vtable_ptr & ~1);
      sk_incr_ref_count(interned_ptr);
    }

    *delayed.slot = interned_ptr;
  }

  while (restore->head > 0) {
    sk_value_t cell = sk_stack_pop(restore);
    *cell.value = cell.slot;
  }

  while (st3->head > 0) {
    sk_value3_t cell = sk_stack3_pop(st3);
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

  if (ro_fwd.entries != NULL) {
    sk_free_size(ro_fwd.entries, ro_fwd.cap * sizeof(sk_ro_fwd_entry_t));
  }
  sk_free_size(pages, sizeof(sk_cell_t) * nbr_pages);
  sk_stack_free(st);
  sk_stack_free(restore);
  sk_stack3_free(st3);
#ifdef SKIP32
  st->values = NULL;
  restore->values = NULL;
  st3->values = NULL;
#endif

  return result;
}

void* SKIP_intern(void* obj) {
  return sk_new_const(obj);
}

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
