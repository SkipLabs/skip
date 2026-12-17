#include "rapidhash.h"
#include "runtime.h"

extern void sk_stack_grow(sk_stack_t* st);

static inline void sk_hash_stack_push(sk_stack_t* st, void** value,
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

static inline sk_value_t sk_hash_stack_pop(sk_stack_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static inline uint64_t sk_hash_u64(uint64_t state, uint64_t value) {
  return sk_rapid_mix(state ^ sk_rapid_secret[0], value ^ sk_rapid_secret[1]);
}

static inline uint64_t sk_hash_word(uint64_t state, const void* p) {
  uintptr_t w;
  memcpy(&w, p, sizeof(uintptr_t));
  return sk_hash_u64(state, (uint64_t)w);
}

/*****************************************************************************/
/* Hashing of SKIP objects. */
/*****************************************************************************/

static uint64_t sk_hash_string(char* obj) {
  size_t size = get_sk_string(obj)->size;  // don't need to hash nul terminator
  return sk_rapidhash_bytes(obj, size, SK_HASH_SEED);
}

static inline uint64_t sk_hash_chunk(sk_stack_t* st, uint64_t h, char* ohead,
                                     size_t chunk_words, uint64_t ref_bits,
                                     uint64_t full_mask) {
  if (ref_bits == full_mask) {
    void** wptr = (void**)ohead;
    for (size_t w = 0; w < chunk_words; w++) {
      if (wptr[w] != NULL) {
        h = sk_hash_u64(h, UINT64_C(1));
        sk_hash_stack_push(st, &wptr[w], &wptr[w]);
      } else {
        h = sk_hash_u64(h, UINT64_C(0));
      }
    }
    return h;
  }
  if (ref_bits == 0) {
    for (size_t w = 0; w < chunk_words; w++) {
      h = sk_hash_word(h, ohead + w * sizeof(void*));
    }
    return h;
  }
  size_t cur = 0;
  uint64_t mask = ref_bits;
  while (mask != 0) {
    size_t bit = (size_t)__builtin_ctzll(mask);
    mask &= mask - 1;
    while (cur < bit) {
      h = sk_hash_word(h, ohead + cur * sizeof(void*));
      cur++;
    }
    void** ptr = (void**)(ohead + bit * sizeof(void*));
    if (*ptr != NULL) {
      // Mix a distinct non-NULL marker so ref-slot presence/position
      // is preserved when NULL and non-NULL slots are swapped (e.g.
      // Foo(None(), Some(x)) vs Foo(Some(x), None())).
      h = sk_hash_u64(h, UINT64_C(1));
      sk_hash_stack_push(st, ptr, ptr);
    } else {
      h = sk_hash_u64(h, UINT64_C(0));
    }
    cur = bit + 1;
  }
  while (cur < chunk_words) {
    h = sk_hash_word(h, ohead + cur * sizeof(void*));
    cur++;
  }
  return h;
}

static uint64_t sk_hash_obj(sk_stack_t* st, char* obj) {
  uintptr_t u = (uintptr_t)obj;
  if (sk_is_tagged_int(obj) || u < 64 || u >= (uintptr_t)-64) {
    return (uint64_t)u;
  }

  // Check if we are dealing with a string
  if (SKIP_is_string(obj)) {
    return sk_hash_string(obj);
  }

  uint64_t h = SK_HASH_SEED;
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t step = (size_t)ty->m_userByteSize;
  size_t memsize = step * len;

  if ((ty->m_refsHintMask & 1) == 0) {
    h = sk_rapidhash_bytes(obj, memsize, h);
  } else {
    size_t words = step / sizeof(void*);
    const SkipInt* ref_mask = ty->m_refMask;
    char* ohead = obj;
    char* end = obj + memsize;

    if (__builtin_expect(words > 0 && words <= 64, 1)) {
      uint64_t full_mask =
          words == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << words) - 1);
      uint64_t ref_bits = ref_mask[0] & full_mask;
      while (ohead < end) {
        h = sk_hash_chunk(st, h, ohead, words, ref_bits, full_mask);
        ohead += step;
      }
    } else if (words > 64) {
      while (ohead < end) {
        size_t rem_words = words;
        size_t mask_slot = 0;
        char* co = ohead;
        while (rem_words > 0) {
          size_t chunk = rem_words < 64 ? rem_words : 64;
          uint64_t full_mask =
              chunk == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << chunk) - 1);
          uint64_t ref_bits = ref_mask[mask_slot] & full_mask;
          h = sk_hash_chunk(st, h, co, chunk, ref_bits, full_mask);
          co += chunk * sizeof(void*);
          rem_words -= chunk;
          mask_slot++;
        }
        ohead += step;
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
  char* root = (char*)obj;
  uintptr_t ru = (uintptr_t)root;
  if (sk_is_tagged_int(root) || ru < 64 || ru >= (uintptr_t)-64) {
    return sk_hash_u64(SK_HASH_SEED, (uint64_t)ru);
  }
  if (SKIP_is_string(root)) {
    return sk_hash_u64(SK_HASH_SEED, sk_hash_string(root));
  }

  sk_value_t inline_buf[HASH_INLINE_STACK_CAPACITY];
  sk_stack_t st_holder;
  sk_stack_t* st = &st_holder;

  sk_stack_init_inline(st, inline_buf, HASH_INLINE_STACK_CAPACITY);
  uint64_t h = sk_hash_u64(SK_HASH_SEED, sk_hash_obj(st, root));

  while (st->head > 0) {
    sk_value_t delayed = sk_hash_stack_pop(st);
    void* toHash = *delayed.value;
    uint64_t obj_hash = sk_hash_obj(st, toHash);
    h = sk_hash_u64(h, obj_hash);
  }

  sk_stack_free(st);

  return h;
}

typedef struct {
  uint64_t lo;
  uint64_t hi;
} sk_hash128_t;

static inline void sk_hash128_mix_u64(sk_hash128_t* h, uint64_t value) {
  uint64_t a = h->lo ^ value ^ sk_rapid_secret[0];
  uint64_t b = h->hi ^ sk_rapid_secret[1];
  sk_rapid_mum(&a, &b);
  h->lo = a ^ sk_rapid_secret[2];
  h->hi = b ^ value;
}

static inline void sk_hash128_mix_word(sk_hash128_t* h, const void* p) {
  uintptr_t w;
  memcpy(&w, p, sizeof(uintptr_t));
  sk_hash128_mix_u64(h, (uint64_t)w);
}

static inline void sk_hash128_chunk(sk_stack_t* st, sk_hash128_t* h,
                                    char* ohead, size_t chunk_words,
                                    uint64_t ref_bits, uint64_t full_mask) {
  if (ref_bits == full_mask) {
    void** wptr = (void**)ohead;
    for (size_t w = 0; w < chunk_words; w++) {
      if (wptr[w] != NULL) {
        sk_hash128_mix_u64(h, UINT64_C(1));
        sk_hash_stack_push(st, &wptr[w], &wptr[w]);
      } else {
        sk_hash128_mix_u64(h, UINT64_C(0));
      }
    }
    return;
  }
  if (ref_bits == 0) {
    for (size_t w = 0; w < chunk_words; w++) {
      sk_hash128_mix_word(h, ohead + w * sizeof(void*));
    }
    return;
  }
  size_t cur = 0;
  uint64_t mask = ref_bits;
  while (mask != 0) {
    size_t bit = (size_t)__builtin_ctzll(mask);
    mask &= mask - 1;
    while (cur < bit) {
      sk_hash128_mix_word(h, ohead + cur * sizeof(void*));
      cur++;
    }
    void** ptr = (void**)(ohead + bit * sizeof(void*));
    if (*ptr != NULL) {
      sk_hash128_mix_u64(h, UINT64_C(1));
      sk_hash_stack_push(st, ptr, ptr);
    } else {
      sk_hash128_mix_u64(h, UINT64_C(0));
    }
    cur = bit + 1;
  }
  while (cur < chunk_words) {
    sk_hash128_mix_word(h, ohead + cur * sizeof(void*));
    cur++;
  }
}

static inline sk_hash128_t sk_hash_imm_128(uintptr_t u) {
  sk_hash128_t h = {SK_HASH_SEED, SK_HASH_SEED ^ sk_rapid_secret[2]};
  sk_hash128_mix_u64(&h, (uint64_t)u);
  return h;
}

static inline sk_hash128_t sk_hash_string_128(char* obj) {
  size_t size = get_sk_string(obj)->size;
  sk_hash128_t h;
  h.lo = sk_rapidhash_bytes(obj, size, SK_HASH_SEED);
  h.hi = sk_rapidhash_bytes(obj, size, SK_HASH_SEED ^ sk_rapid_secret[2]);
  return h;
}

static sk_hash128_t sk_hash_obj_128(sk_stack_t* st, char* obj) {
  uintptr_t u = (uintptr_t)obj;
  if (sk_is_tagged_int(obj) || u < 64 || u >= (uintptr_t)-64) {
    return sk_hash_imm_128(u);
  }

  if (SKIP_is_string(obj)) {
    return sk_hash_string_128(obj);
  }

  sk_hash128_t h = {SK_HASH_SEED, SK_HASH_SEED ^ sk_rapid_secret[2]};
  SKIP_gc_type_t* ty = get_gc_type(obj);

  size_t len = skip_object_len(ty, obj);
  size_t step = (size_t)ty->m_userByteSize;
  size_t memsize = step * len;

  if ((ty->m_refsHintMask & 1) == 0) {
    h.lo = sk_rapidhash_bytes(obj, memsize, h.lo);
    h.hi = sk_rapidhash_bytes(obj, memsize, h.hi);
  } else {
    size_t words = step / sizeof(void*);
    const SkipInt* ref_mask = ty->m_refMask;
    char* ohead = obj;
    char* end = obj + memsize;

    if (__builtin_expect(words > 0 && words <= 64, 1)) {
      uint64_t full_mask =
          words == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << words) - 1);
      uint64_t ref_bits = ref_mask[0] & full_mask;
      while (ohead < end) {
        sk_hash128_chunk(st, &h, ohead, words, ref_bits, full_mask);
        ohead += step;
      }
    } else if (words > 64) {
      while (ohead < end) {
        size_t rem_words = words;
        size_t mask_slot = 0;
        char* co = ohead;
        while (rem_words > 0) {
          size_t chunk = rem_words < 64 ? rem_words : 64;
          uint64_t full_mask =
              chunk == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << chunk) - 1);
          uint64_t ref_bits = ref_mask[mask_slot] & full_mask;
          sk_hash128_chunk(st, &h, co, chunk, ref_bits, full_mask);
          co += chunk * sizeof(void*);
          rem_words -= chunk;
          mask_slot++;
        }
        ohead += step;
      }
    }
  }

  sk_hash128_mix_u64(&h, (uint64_t)len);
  uint64_t type_tag = ty->m_typeIdentity != 0 ? (uint64_t)ty->m_typeIdentity
                                              : (uint64_t)(uintptr_t)ty;
  sk_hash128_mix_u64(&h, type_tag);
  return h;
}

SkipUInt128 SKIP_hash128(void* obj) {
  sk_hash128_t h = {SK_HASH_SEED, SK_HASH_SEED ^ sk_rapid_secret[2]};
  char* root = (char*)obj;

  uintptr_t ru = (uintptr_t)root;
  if (sk_is_tagged_int(root) || ru < 64 || ru >= (uintptr_t)-64) {
    sk_hash128_t obj_hash = sk_hash_imm_128(ru);
    sk_hash128_mix_u64(&h, obj_hash.lo);
    sk_hash128_mix_u64(&h, obj_hash.hi);
  } else if (SKIP_is_string(root)) {
    sk_hash128_t obj_hash = sk_hash_string_128(root);
    sk_hash128_mix_u64(&h, obj_hash.lo);
    sk_hash128_mix_u64(&h, obj_hash.hi);
  } else {
    sk_value_t inline_buf[HASH_INLINE_STACK_CAPACITY];
    sk_stack_t st_holder;
    sk_stack_t* st = &st_holder;

    sk_stack_init_inline(st, inline_buf, HASH_INLINE_STACK_CAPACITY);
    sk_hash128_t root_hash = sk_hash_obj_128(st, root);
    sk_hash128_mix_u64(&h, root_hash.lo);
    sk_hash128_mix_u64(&h, root_hash.hi);

    while (st->head > 0) {
      sk_value_t delayed = sk_hash_stack_pop(st);
      void* toHash = *delayed.value;
      sk_hash128_t obj_hash = sk_hash_obj_128(st, toHash);
      sk_hash128_mix_u64(&h, obj_hash.lo);
      sk_hash128_mix_u64(&h, obj_hash.hi);
    }

    sk_stack_free(st);
  }

  // Final cross-mix so every input bit avalanches across both 64-bit halves.
  uint64_t a = h.lo ^ sk_rapid_secret[0];
  uint64_t b = h.hi ^ sk_rapid_secret[1];
  sk_rapid_mum(&a, &b);
  return ((SkipUInt128)b << 64) | (SkipUInt128)a;
}
