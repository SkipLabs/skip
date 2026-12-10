#include "runtime.h"

#ifdef SKIP64
#include <stdlib.h>
#include <unistd.h>
#endif

extern SKIP_gc_type_t* epointer_ty;
extern sk_list_t* sk_external_pointers;

/*****************************************************************************/
/* Primitive used to test that external pointers are freed properly. */
/*****************************************************************************/

static SkipInt test_counter = 0;

void SKIP_test_free_external_pointer(uint32_t n) {
  (void)n;
  test_counter++;
}

SkipInt SKIP_get_free_test_counter(void) {
  return test_counter;
}

/*****************************************************************************/
/* Freeing primitive. */
/*****************************************************************************/

void free_intern(char* obj, size_t memsize, size_t leftsize) {
  memsize += leftsize;
  void* addr = obj - leftsize - sizeof(uintptr_t);
  sk_pfree_size(addr, memsize + sizeof(uintptr_t));
}

void sk_free_obj(sk_stack_t* st, char* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) {
    return;
  }

  // Check if we are dealing with a string
  if (SKIP_is_string(obj)) {
    sk_unintern_string(obj);
    size_t memsize = get_sk_string(obj)->size + 1;
    size_t leftsize = sk_string_header_size;
    free_intern(obj, memsize, leftsize);
    return;
  }

  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  size_t leftsize = uninterned_metadata_byte_size(ty);

  if (ty == epointer_ty) {
#ifdef SKIP64
    if (!sk_is_nofile_mode()) {
      fprintf(stderr, "You cannot use external pointers in persistent mode.\n");
      exit(ERROR_INVALID_EXTERNAL_POINTER);
    }
#endif
    char* destructor = sk_get_external_pointer_destructor(obj);
    uint32_t value = sk_get_external_pointer_value(obj);
    uint32_t magic = sk_get_magic_number(obj);
    if (magic != 234566 && magic != 234567) {
#ifdef SKIP64
      fprintf(stderr, "Invalid external pointer found\n");
      exit(ERROR_INVALID_EXTERNAL_POINTER);
#endif
      SKIP_throw_cruntime(ERROR_INVALID_EXTERNAL_POINTER);
    }
    sk_call_external_pointer_destructor(destructor, value);
  } else if ((ty->m_refsHintMask & 1) != 0) {
    const size_t refMaskWordBitSize = sizeof(ty->m_refMask[0]) * 8;
    char* ohead = obj;
    char* end = obj + memsize;

    while (ohead < end) {
      size_t size = ty->m_userByteSize;
      size_t mask_slot = 0;
      while (size > 0) {
        unsigned int i;
        for (i = 0; i < refMaskWordBitSize && size > 0; i++) {
          if ((ty->m_refMask[mask_slot] >> i) & 1) {
            void* ptr = *((void**)ohead);
            if (ptr != NULL && !sk_is_tagged_int(ptr)) {
              sk_stack_push(st, ptr, ptr);
            }
          }
          ohead += sizeof(void*);
          size -= sizeof(void*);
        }
        mask_slot++;
      }
    }
  }

  free_intern(obj, memsize, leftsize);

  return;
}

#ifdef SKIP64
typedef struct {
  void** data;
  size_t head;
  size_t cap;
} sk_free_stack_t;

static void sk_free_stack_push(sk_free_stack_t* st, void* ptr) {
  if (st->head == st->cap) {
    size_t ncap = st->cap == 0 ? STACK_INIT_CAPACITY : st->cap * 2;
    void** nd = (void**)realloc(st->data, ncap * sizeof(void*));
    if (nd == NULL) {
      free(st->data);
      fprintf(stderr, "Error: out of memory freeing persistent graph\n");
      exit(ERROR_OUT_OF_MEMORY);
    }
    st->data = nd;
    st->cap = ncap;
  }
  st->data[st->head++] = ptr;
}

static void sk_free_obj_raw(sk_free_stack_t* st, char* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) return;
  if (SKIP_is_string(obj)) {
    sk_unintern_string(obj);
    size_t memsize = get_sk_string(obj)->size + 1;
    free_intern(obj, memsize, sk_string_header_size);
    return;
  }
  SKIP_gc_type_t* ty = get_gc_type(obj);
  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  size_t leftsize = uninterned_metadata_byte_size(ty);
  if (ty == epointer_ty) {
    if (!sk_is_nofile_mode()) {
      fprintf(stderr, "You cannot use external pointers in persistent mode.\n");
      exit(ERROR_INVALID_EXTERNAL_POINTER);
    }
    char* destructor = sk_get_external_pointer_destructor(obj);
    uint32_t value = sk_get_external_pointer_value(obj);
    uint32_t magic = sk_get_magic_number(obj);
    if (magic != 234566 && magic != 234567) {
      fprintf(stderr, "Invalid external pointer found\n");
      exit(ERROR_INVALID_EXTERNAL_POINTER);
    }
    sk_call_external_pointer_destructor(destructor, value);
  } else if ((ty->m_refsHintMask & 1) != 0) {
    const size_t refMaskWordBitSize = sizeof(ty->m_refMask[0]) * 8;
    char* ohead = obj;
    char* end = obj + memsize;
    while (ohead < end) {
      size_t size = ty->m_userByteSize;
      size_t mask_slot = 0;
      while (size > 0) {
        for (unsigned int i = 0; i < refMaskWordBitSize && size > 0; i++) {
          if ((ty->m_refMask[mask_slot] >> i) & 1) {
            void* ptr = *((void**)ohead);
            if (ptr != NULL && !sk_is_tagged_int(ptr)) {
              sk_free_stack_push(st, ptr);
            }
          }
          ohead += sizeof(void*);
          size -= sizeof(void*);
        }
        mask_slot++;
      }
    }
  }
  free_intern(obj, memsize, leftsize);
}
#endif

void sk_free_root(char* obj) {
  if (obj == NULL || sk_is_tagged_int(obj)) return;
#ifdef SKIP64
  // Use raw realloc (aborting on OOM) so callers holding sk_global_lock or
  // detached compaction segments can never have a Skip exception unwind past
  // lock release.
  sk_free_stack_t st = {NULL, 0, 0};
  sk_free_stack_push(&st, obj);
  while (st.head > 0) {
    char* toFree = (char*)st.data[--st.head];
    if (sk_is_static(toFree)) continue;
    uintptr_t count = sk_decr_ref_count(toFree);
    if (count == 0) {
#ifdef CTX_TABLE
      sk_remove_ctx(toFree);
#endif
      sk_free_obj_raw(&st, toFree);
    }
  }
  free(st.data);
#else
  sk_stack_t st_holder;
  sk_stack_t* st = &st_holder;

  sk_stack_init(st, STACK_INIT_CAPACITY);
  sk_stack_push(st, (void**)obj, NULL);

  while (st->head > 0) {
    sk_value_t delayed = sk_stack_pop(st);
    void* toFree = delayed.value;

    if (sk_is_static(toFree)) {
      continue;
    }

    uintptr_t count = sk_decr_ref_count(toFree);
    if (count == 0) {
      sk_free_obj(st, toFree);
    }
  }

  sk_stack_free(st);
#endif
#ifdef CTX_TABLE
  sk_clean_ctx_table();
#endif
}

void sk_free_external_pointers() {
  sk_check_has_lock();
  if (sk_external_pointers == NULL) {
    return;
  }

#ifdef SKIP64
  sk_list_t* cursor = sk_external_pointers;
  sk_external_pointers = NULL;
  sk_free_stack_t st = {NULL, 0, 0};

  while (cursor != NULL) {
    sk_list_t* l = cursor;
    uintptr_t count = sk_decr_ref_count(l->head);
    if (count == 0) {
      sk_free_obj_raw(&st, l->head);
    }
    cursor = l->tail;
    sk_free_size(l, sizeof(sk_list_t));
  }

  while (st.head > 0) {
    char* toFree = (char*)st.data[--st.head];
    if (sk_is_static(toFree)) {
      continue;
    }
    uintptr_t count = sk_decr_ref_count(toFree);
    if (count == 0) {
      sk_free_obj_raw(&st, toFree);
    }
  }

  free(st.data);
#else
  sk_stack_t st_holder;
  sk_stack_t* st = &st_holder;

  // Allocate stack BEFORE detaching sk_external_pointers so a recoverable
  // SKIP32 OOM in sk_stack_init leaves the list intact.
  sk_stack_init(st, STACK_INIT_CAPACITY);
  sk_list_t* cursor = sk_external_pointers;
  sk_external_pointers = NULL;

  while (cursor != NULL) {
    sk_list_t* l = cursor;
    uintptr_t count = sk_decr_ref_count(l->head);
    if (count == 0) {
      sk_free_obj(st, l->head);
    }
    cursor = l->tail;
    sk_free_size(l, sizeof(sk_list_t));
  }

  while (st->head > 0) {
    sk_value_t delayed = sk_stack_pop(st);
    void* toFree = delayed.value;

    if (sk_is_static(toFree)) {
      continue;
    }

    uintptr_t count = sk_decr_ref_count(toFree);
    if (count == 0) {
      sk_free_obj(st, toFree);
    }
  }

  sk_stack_free(st);
#endif
}
