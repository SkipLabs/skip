#include "runtime.h"

/*****************************************************************************/
/* Copying primitives. */
/*****************************************************************************/

extern size_t total_palloc_size;

void sk_stack_grow(sk_stack_t* st);
void sk_stack3_grow(sk_stack3_t* st);

// sk_stack_push / sk_stack_pop / sk_stack3_push / sk_stack3_pop (stack.c),
// inlined: the copy loop does one push and one pop per object and per child.
static inline void copy_push(sk_stack_t* st, void** value, void** slot) {
  st->values[st->head].value = value;
  st->values[st->head].slot = slot;
  st->head++;
  if (st->head >= st->capacity) {
    sk_stack_grow(st);
  }
}

static inline sk_value_t copy_pop(sk_stack_t* st) {
  st->head--;
  return st->values[st->head];
}

static inline void copy_push3(sk_stack3_t* st, void* value1, void* value2,
                              void* value3) {
  st->values[st->head].value1 = value1;
  st->values[st->head].value2 = value2;
  st->values[st->head].value3 = value3;
  st->head++;
  if (st->head >= st->capacity) {
    sk_stack3_grow(st);
  }
}

static inline sk_value3_t copy_pop3(sk_stack3_t* st) {
  st->head--;
  return st->values[st->head];
}

static void (*sk_copy_gc_wb_hook)(void*, void*) = NULL;
static sk_gc_frame_t* (*sk_copy_gc_get_frame_hook)(void) = NULL;
static void (*sk_copy_gc_push_frame_hook)(sk_gc_frame_t*, uint32_t) = NULL;
static void (*sk_copy_gc_pop_frame_hook)(sk_gc_frame_t*) = NULL;
static void (*sk_copy_gc_pin_push_hook)(void) = NULL;
static void (*sk_copy_gc_pin_pop_hook)(void) = NULL;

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

// Only children in [low, high), the address range of the pages being copied
// out, are pushed: anything else is older data, which the copy keeps as is
// (shallow_copy already wrote its address).
static char* SKIP_copy_obj_internal(sk_stack_t* st, sk_stack3_t* st3, char* obj,
                                    sk_cell_t* large_page, void** inflight_root,
                                    char* low, char* high) {
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  size_t leftsize = uninterned_metadata_byte_size(ty);
  char* result = shallow_copy(obj, memsize, leftsize, large_page);
  if (inflight_root != NULL) {
    *inflight_root = result;
  }

  if ((ty->m_refsHintMask & 1) != 0) {
    // The reference slots of each element: the set bits of its mask, one bit
    // per word of the element, 64 to a mask word.
    size_t words = (size_t)ty->m_userByteSize / sizeof(void*);
    void** ohead = (void**)obj;
    void** rhead = (void**)result;
    size_t e;
    if (words <= 64) {
      uint64_t mask = (uint64_t)ty->m_refMask[0];
      if (words < 64) mask &= ((uint64_t)1 << words) - 1;
      for (e = 0; e < len; e++, ohead += words, rhead += words) {
        uint64_t bits = mask;
        while (bits != 0) {
          size_t k = (size_t)__builtin_ctzll(bits);
          bits &= bits - 1;
          char* child = (char*)ohead[k];
          if (child != NULL && !sk_is_tagged_int(child) && child >= low &&
              child < high) {
            if (st3 != NULL) {
              copy_push3(st3, ohead + k, rhead + k, result);
            } else {
              copy_push(st, ohead + k, rhead + k);
            }
          }
        }
      }
    } else {
      for (e = 0; e < len; e++, ohead += words, rhead += words) {
        size_t w;
        for (w = 0; w * 64 < words; w++) {
          uint64_t bits = (uint64_t)ty->m_refMask[w];
          size_t rest = words - w * 64;
          if (rest < 64) bits &= ((uint64_t)1 << rest) - 1;
          while (bits != 0) {
            size_t k = w * 64 + (size_t)__builtin_ctzll(bits);
            bits &= bits - 1;
            char* child = (char*)ohead[k];
            if (child != NULL && !sk_is_tagged_int(child) && child >= low &&
                child < high) {
              if (st3 != NULL) {
                copy_push3(st3, ohead + k, rhead + k, result);
              } else {
                copy_push(st, ohead + k, rhead + k);
              }
            }
          }
        }
      }
    }
  }

  return result;
}

__attribute__((unused)) static char* SKIP_copy_obj(sk_stack_t* st, char* obj,
                                                   sk_cell_t* large_page,
                                                   char* low, char* high) {
  return SKIP_copy_obj_internal(st, NULL, obj, large_page, NULL, low, high);
}

static char* SKIP_copy_string(char* obj, sk_cell_t* large_page) {
  size_t memsize = get_sk_string(obj)->size + 1;
  char* result = shallow_copy(obj, memsize, sk_string_header_size, large_page);
  return result;
}

void* SKIP_copy_with_pages(void* obj, size_t nbr_pages, sk_cell_t* pages) {
  if (obj == NULL || sk_is_tagged_int(obj)) {
    return obj;
  }

  sk_stack3_t st_holder;
  sk_stack3_t* st = &st_holder;
  sk_stack_t restore_holder;
  sk_stack_t* restore = &restore_holder;
  sk_stack3_t st3_holder;
  sk_stack3_t* st3 = &st3_holder;

  sk_stack3_init(st, STACK_INIT_CAPACITY);
  sk_stack_init(restore, STACK_INIT_CAPACITY);
  sk_stack3_init(st3, STACK_INIT_CAPACITY);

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
  char* low = nbr_pages == 0 ? NULL : (char*)pages[0].key;
  char* high = nbr_pages == 0 ? NULL : (char*)pages[nbr_pages - 1].value;
  copy_push3(st, &obj, &gc_frame.body.roots[0], NULL);
  sk_cell_t* large_page = NULL;
  // 4-slot recent-page cache to cut `sk_get_obstack_idx` binary searches
  // when traversing objects spread across several obstack pages.
  char* c_low[4] = {NULL, NULL, NULL, NULL};
  char* c_high[4] = {NULL, NULL, NULL, NULL};
  size_t c_idx[4] = {(size_t)-1, (size_t)-1, (size_t)-1, (size_t)-1};
  unsigned c_next = 0;

  while (st->head > 0) {
    sk_value3_t delayed = copy_pop3(st);
    void* toCopy = *(void**)delayed.value1;
    void** slot = (void**)delayed.value2;
    void* owner = delayed.value3;
    if (sk_is_tagged_int(toCopy)) {
      continue;
    }

    size_t obstack_idx;
    if ((char*)toCopy >= c_low[0] && (char*)toCopy < c_high[0]) {
      obstack_idx = c_idx[0];
    } else if ((char*)toCopy >= c_low[1] && (char*)toCopy < c_high[1]) {
      obstack_idx = c_idx[1];
    } else if ((char*)toCopy >= c_low[2] && (char*)toCopy < c_high[2]) {
      obstack_idx = c_idx[2];
    } else if ((char*)toCopy >= c_low[3] && (char*)toCopy < c_high[3]) {
      obstack_idx = c_idx[3];
    } else {
      obstack_idx = sk_get_obstack_idx(toCopy, pages, nbr_pages);
      if (obstack_idx >= nbr_pages) {
        continue;
      }
      c_low[c_next] = (char*)pages[obstack_idx].key;
      c_high[c_next] = (char*)pages[obstack_idx].value;
      c_idx[c_next] = obstack_idx;
      c_next = (c_next + 1) & 3;
    }

    large_page = NULL;

    // Under --local-gc the target thread uses the Immix GC heap rather than an
    // obstack page list (its obstack `page` is NULL), so worker large pages
    // must be copied into the GC heap rather than attached directly.
    if (!gc_enabled && sk_is_large_page(pages[obstack_idx].key)) {
      large_page = &pages[obstack_idx];
      sk_obstack_unlink_page(large_page, pages, nbr_pages);
      pages[obstack_idx].value = (uint64_t)pages[obstack_idx].key;
      // Invalidate any cached entry for this unlinked large page.
      for (unsigned ci = 0; ci < 4; ci++) {
        if (c_idx[ci] == obstack_idx) {
          c_low[ci] = NULL;
          c_high[ci] = NULL;
          c_idx[ci] = (size_t)-1;
        }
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
      copy_push3(st3, (void**)toCopy, *(void**)toCopy,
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
      copied_ptr = SKIP_copy_obj_internal(
          NULL, st, toCopy, large_page, &gc_frame.body.roots[1], low, high);
      copy_push(restore, (void**)addr_vtable_ptr, vtable_ptr);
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
    sk_value_t cell = copy_pop(restore);
    *cell.value = cell.slot;
  }

  while (st3->head > 0) {
    sk_value3_t cell = copy_pop3(st3);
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
  sk_stack3_free(st);
  sk_stack_free(restore);
  sk_stack3_free(st3);

  return gc_frame.body.roots[0];
}
