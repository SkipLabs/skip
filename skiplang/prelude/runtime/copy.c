#include "runtime.h"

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

static char* SKIP_copy_obj_internal(sk_stack_t* st, sk_stack3_t* st3, char* obj,
                                    sk_cell_t* large_page,
                                    void** inflight_root) {
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  size_t leftsize = uninterned_metadata_byte_size(ty);
  char* result = shallow_copy(obj, memsize, leftsize, large_page);
  if (inflight_root != NULL) {
    *inflight_root = result;
  }

  if ((ty->m_refsHintMask & 1) != 0) {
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
              if (st3 != NULL) {
                sk_stack3_push(st3, ptr, slot, result);
              } else {
                sk_stack_push(st, ptr, slot);
              }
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

__attribute__((unused)) static char* SKIP_copy_obj(sk_stack_t* st, char* obj,
                                                   sk_cell_t* large_page) {
  return SKIP_copy_obj_internal(st, NULL, obj, large_page, NULL);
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
  sk_stack3_push(st, &obj, &gc_frame.body.roots[0], NULL);
  sk_cell_t* large_page = NULL;

  while (st->head > 0) {
    sk_value3_t delayed = sk_stack3_pop(st);
    void* toCopy = *(void**)delayed.value1;
    void** slot = (void**)delayed.value2;
    void* owner = delayed.value3;

    if (toCopy == NULL || sk_is_tagged_int(toCopy)) {
      continue;
    }

    size_t obstack_idx = sk_get_obstack_idx(toCopy, pages, nbr_pages);

    if (obstack_idx >= nbr_pages) {
      continue;
    }

    large_page = NULL;

    // Under --local-gc the target thread uses the Immix GC heap rather than an
    // obstack page list (its obstack `page` is NULL), so worker large pages
    // must be copied into the GC heap rather than attached directly.
    if (!gc_enabled && sk_is_large_page(pages[obstack_idx].key)) {
      large_page = &pages[obstack_idx];
      sk_obstack_unlink_page(large_page, pages, nbr_pages);
      pages[obstack_idx].value = (uint64_t)pages[obstack_idx].key;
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
      sk_stack3_push(st3, (void**)toCopy, *(void**)toCopy,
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
                                          &gc_frame.body.roots[1]);
      sk_stack_push(restore, (void**)addr_vtable_ptr, vtable_ptr);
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
