#include "rapidhash.h"
#include "runtime.h"

static inline uint64_t sk_hash_u64(uint64_t state, uint64_t value) {
  return sk_rapid_mix(state ^ sk_rapid_secret[0], value ^ sk_rapid_secret[1]);
}

static inline uint64_t sk_hash_word(uint64_t state, const void* p) {
  uintptr_t w;
  memcpy(&w, p, sizeof(uintptr_t));
  return sk_hash_u64(state, (uint64_t)w);
}

SkipInt SKIP_hash_combine(SkipInt h1, SkipInt h2) {
  return (SkipInt)sk_hash_u64((uint64_t)h1, (uint64_t)h2);
}

/*****************************************************************************/
/* Hashing of SKIP objects. */
/*****************************************************************************/

static uint64_t sk_hash_string(char* obj) {
  size_t size = get_sk_string(obj)->size;  // don't need to hash nul terminator
  return sk_rapidhash_bytes(obj, size, SK_HASH_SEED);
}

static uint64_t sk_hash_obj(sk_stack_t* st, char* obj) {
  if (obj < (char*)64) {
    return (uint64_t)(uintptr_t)obj;
  }

  // Check if we are dealing with a string
  if (SKIP_is_string(obj)) {
    return sk_hash_string(obj);
  }

  uint64_t h = SK_HASH_SEED;
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;

  if ((ty->m_refsHintMask & 1) == 0) {
    h = sk_rapidhash_bytes(obj, memsize, h);
  } else {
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
            void** ptr = (void**)ohead;
            if (*ptr != NULL) {
              // Mix a distinct non-NULL marker so ref-slot presence/position
              // is preserved when NULL and non-NULL slots are swapped (e.g.
              // Foo(None(), Some(x)) vs Foo(Some(x), None())).
              h = sk_hash_u64(h, UINT64_C(1));
              sk_stack_push(st, ptr, ptr);
            } else {
              h = sk_hash_u64(h, UINT64_C(0));
            }
          } else {
            h = sk_hash_word(h, ohead);
          }
          ohead += sizeof(void*);
          size -= sizeof(void*);
        }
        mask_slot++;
      }
    }
  }

  // Mix element length so empty vs non-empty arrays and different array shapes
  // with identical concatenated fields remain distinct.
  h = sk_hash_u64(h, (uint64_t)len);
  // Hash the compiler-assigned nominal type identity (deterministic across
  // runs/ASLR in both debug and release builds, unlike the raw `ty` pointer).
  // Fall back to `ty` only for synthetic C test structs that leave
  // m_typeIdentity zeroed.
  uint64_t type_tag = ty->m_typeIdentity != 0 ? (uint64_t)ty->m_typeIdentity
                                              : (uint64_t)(uintptr_t)ty;
  h = sk_hash_u64(h, type_tag);

  return h;
}

#define HASH_INLINE_STACK_CAPACITY 64

uint64_t SKIP_hash(void* obj) {
  sk_value_t inline_buf[HASH_INLINE_STACK_CAPACITY];
  sk_stack_t st_holder;
  sk_stack_t* st = &st_holder;
  uint64_t h = SK_HASH_SEED;

  sk_stack_init_inline(st, inline_buf, HASH_INLINE_STACK_CAPACITY);
  sk_stack_push(st, &obj, 0);

  while (st->head > 0) {
    sk_value_t delayed = sk_stack_pop(st);
    void* toHash = *delayed.value;
    uint64_t obj_hash = sk_hash_obj(st, toHash);
    h = sk_hash_u64(h, obj_hash);
  }

  sk_stack_free(st);

  return h;
}
