#include "runtime.h"

#ifdef SKIP64
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#endif

extern void sk_stack_grow(sk_stack_t* st);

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

static inline void sk_free_sk_stack_push(sk_stack_t* st, void** value,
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

#ifndef SKIP64
static inline sk_value_t sk_free_sk_stack_pop(sk_stack_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}
#endif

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
    size_t step = (size_t)ty->m_userByteSize;
    size_t words = step / sizeof(void*);
    const SkipInt* ref_mask = ty->m_refMask;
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
            void* ptr = *((void**)(ohead + (size_t)bit * sizeof(void*)));
#ifndef SKIP64
            if (ptr != NULL && !sk_is_static(ptr))
#else
            if (ptr != NULL && !sk_is_tagged_int(ptr))
#endif
            {
              sk_free_sk_stack_push(st, ptr, ptr);
            }
          }
          ohead += step;
        }
      }
    } else if (words > 64) {
      while (ohead < end) {
        size_t rem_words = words;
        size_t mask_slot = 0;
        char* co = ohead;
        while (rem_words > 0) {
          size_t chunk = rem_words < 64 ? rem_words : 64;
          uint64_t mask = ref_mask[mask_slot];
          if (chunk < 64) {
            mask &= (UINT64_C(1) << chunk) - 1;
          }
          while (mask != 0) {
            unsigned int bit = (unsigned int)__builtin_ctzll(mask);
            mask &= mask - 1;
            void* ptr = *((void**)(co + (size_t)bit * sizeof(void*)));
#ifndef SKIP64
            if (ptr != NULL && !sk_is_static(ptr))
#else
            if (ptr != NULL && !sk_is_tagged_int(ptr))
#endif
            {
              sk_free_sk_stack_push(st, ptr, ptr);
            }
          }
          co += chunk * sizeof(void*);
          rem_words -= chunk;
          mask_slot++;
        }
        ohead += step;
      }
    }
  }

  free_intern(obj, memsize, leftsize);

  return;
}

#ifdef SKIP64
#define SK_FREE_TLS_MAX_CAP (65536)

typedef struct {
  void** data;
  size_t head;
  size_t cap;
} sk_free_stack_t;

typedef struct {
  sk_free_stack_t st;
  int in_use;
} sk_free_tls_t;

static pthread_key_t sk_free_tls_key;
static pthread_once_t sk_free_tls_once = PTHREAD_ONCE_INIT;
static __thread sk_free_tls_t* sk_free_tls = NULL;

static void sk_free_tls_destroy(void* arg) {
  sk_free_tls_t* tls = (sk_free_tls_t*)arg;
  if (tls == NULL) return;
  free(tls->st.data);
  free(tls);
}

static void sk_free_tls_make_key(void) {
  (void)pthread_key_create(&sk_free_tls_key, sk_free_tls_destroy);
}

static sk_free_tls_t* sk_free_tls_get(void) {
  sk_free_tls_t* tls = sk_free_tls;
  if (__builtin_expect(tls != NULL, 1)) {
    return tls;
  }
  (void)pthread_once(&sk_free_tls_once, sk_free_tls_make_key);
  tls = (sk_free_tls_t*)calloc(1, sizeof(sk_free_tls_t));
  if (tls == NULL) {
    fprintf(stderr, "Error: out of memory freeing persistent graph\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  sk_free_tls = tls;
  (void)pthread_setspecific(sk_free_tls_key, tls);
  return tls;
}

static void sk_free_stack_grow(sk_free_stack_t* st) {
  if (st->cap > SIZE_MAX / (2 * sizeof(void*))) {
    free(st->data);
    fprintf(stderr, "Error: out of memory freeing persistent graph\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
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

static inline void sk_free_stack_push(sk_free_stack_t* st, void* ptr) {
  size_t head = st->head;
  if (__builtin_expect(head == st->cap, 0)) {
    sk_free_stack_grow(st);
  }
  st->data[head] = ptr;
  st->head = head + 1;
}

static void sk_free_stack_trim(sk_free_stack_t* st) {
  st->head = 0;
  if (st->cap > SK_FREE_TLS_MAX_CAP) {
    free(st->data);
    st->data = NULL;
    st->cap = 0;
  }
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
    size_t step = (size_t)ty->m_userByteSize;
    size_t words = step / sizeof(void*);
    const SkipInt* ref_mask = ty->m_refMask;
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
            void* ptr = *((void**)(ohead + (size_t)bit * sizeof(void*)));
            if (ptr != NULL && !sk_is_tagged_int(ptr) && !sk_is_static(ptr)) {
              sk_free_stack_push(st, ptr);
            }
          }
          ohead += step;
        }
      }
    } else if (words > 64) {
      while (ohead < end) {
        size_t rem_words = words;
        size_t mask_slot = 0;
        char* co = ohead;
        while (rem_words > 0) {
          size_t chunk = rem_words < 64 ? rem_words : 64;
          uint64_t mask = ref_mask[mask_slot];
          if (chunk < 64) {
            mask &= (UINT64_C(1) << chunk) - 1;
          }
          while (mask != 0) {
            unsigned int bit = (unsigned int)__builtin_ctzll(mask);
            mask &= mask - 1;
            void* ptr = *((void**)(co + (size_t)bit * sizeof(void*)));
            if (ptr != NULL && !sk_is_tagged_int(ptr) && !sk_is_static(ptr)) {
              sk_free_stack_push(st, ptr);
            }
          }
          co += chunk * sizeof(void*);
          rem_words -= chunk;
          mask_slot++;
        }
        ohead += step;
      }
    }
  }
  free_intern(obj, memsize, leftsize);
}
#endif

void sk_free_root(char* obj) {
  if (obj == NULL || sk_is_tagged_int(obj) || sk_is_static(obj)) {
#ifdef CTX_TABLE
    sk_clean_ctx_table();
#endif
    return;
  }
#ifdef SKIP64
  uintptr_t root_count = sk_decr_ref_count(obj);
  if (root_count > 0) {
#ifdef CTX_TABLE
    sk_clean_ctx_table();
#endif
    return;
  }

  // Use raw realloc (aborting on OOM) so callers holding sk_global_lock or
  // detached compaction segments can never have a Skip exception unwind past
  // lock release.
  sk_free_tls_t local_holder = {{NULL, 0, 0}, 0};
  sk_free_tls_t* tls = sk_free_tls_get();
  int using_tls = !tls->in_use;
  if (using_tls) {
    tls->in_use = 1;
  } else {
    tls = &local_holder;
  }
  sk_free_stack_t* st = &tls->st;
  st->head = 0;

#ifdef CTX_TABLE
  sk_remove_ctx(obj);
#endif
  sk_free_obj_raw(st, obj);

  while (st->head > 0) {
    char* toFree = (char*)st->data[--st->head];
    uintptr_t count = sk_decr_ref_count(toFree);
    if (count == 0) {
#ifdef CTX_TABLE
      sk_remove_ctx(toFree);
#endif
      sk_free_obj_raw(st, toFree);
    }
  }

  if (using_tls) {
    sk_free_stack_trim(st);
    tls->in_use = 0;
  } else {
    free(st->data);
  }
#else
  if (sk_get_ref_count(obj) > 1) {
    (void)sk_decr_ref_count(obj);
    return;
  }

  sk_stack_t st_holder;
  sk_stack_t* st = &st_holder;

  sk_stack_init(st, STACK_INIT_CAPACITY);
  if (sk_decr_ref_count(obj) == 0) {
    sk_free_obj(st, obj);
  }

  while (st->head > 0) {
    sk_value_t delayed = sk_free_sk_stack_pop(st);
    void* toFree = delayed.value;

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

  sk_free_tls_t local_holder = {{NULL, 0, 0}, 0};
  sk_free_tls_t* tls = sk_free_tls_get();
  int using_tls = !tls->in_use;
  if (using_tls) {
    tls->in_use = 1;
  } else {
    tls = &local_holder;
  }
  sk_free_stack_t* st = &tls->st;
  st->head = 0;

  while (cursor != NULL) {
    sk_list_t* l = cursor;
    if (l->head != NULL && !sk_is_static(l->head)) {
      uintptr_t count = sk_decr_ref_count(l->head);
      if (count == 0) {
        sk_free_obj_raw(st, l->head);
      }
    }
    cursor = l->tail;
    sk_free_size(l, sizeof(sk_list_t));
  }

  while (st->head > 0) {
    char* toFree = (char*)st->data[--st->head];
    uintptr_t count = sk_decr_ref_count(toFree);
    if (count == 0) {
      sk_free_obj_raw(st, toFree);
    }
  }

  if (using_tls) {
    sk_free_stack_trim(st);
    tls->in_use = 0;
  } else {
    free(st->data);
  }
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
    if (l->head != NULL && !sk_is_static(l->head)) {
      uintptr_t count = sk_decr_ref_count(l->head);
      if (count == 0) {
        sk_free_obj(st, l->head);
      }
    }
    cursor = l->tail;
    sk_free_size(l, sizeof(sk_list_t));
  }

  while (st->head > 0) {
    sk_value_t delayed = sk_free_sk_stack_pop(st);
    void* toFree = delayed.value;

    uintptr_t count = sk_decr_ref_count(toFree);
    if (count == 0) {
      sk_free_obj(st, toFree);
    }
  }

  sk_stack_free(st);
#endif
}
