#include "runtime.h"

extern void sk_stack_grow(sk_stack_t* st);

/*****************************************************************************/
/* Native equality implementation.
 * => May return true when two objects are equal.
 * => Always returns false when two objects are not equal.
 *
 * This function cannot be used to replace equality in general. Because it may
 * return false when two objects are actually equal.
 *
 * When does this happen?
 * Consider the following object:
 * class MyObj(Int16, String)
 *
 * Now let's imagine that the layout is done in such a way that the Int16 is
 * "padded" with 16 bits. These 16 bits may contain random garbage (this is
 * only true in embedded32 mode, in normal and embedded64 mode that space is
 * actually filled with zeros, but still). If we want our algorithm to work,
 * we need to take into account the fact that because of padding, two objects
 * can be considered different, when they are in fact equal.
 *
 * Because this function is used to decide if we need to invalide a cache or
 * not: this ends not being a problem. We might recompute a little bit too
 * much on the rare occasions where this padding problem occurs ... which is
 * ok!
 */
/*****************************************************************************/

#define SK_EQ_INLINE_STACK_CAPACITY 64
#define SK_EQ_VISITED_THRESHOLD 256
#define SK_EQ_VISITED_INIT_CAP 1024
#ifdef SKIP64
#define SK_EQ_VISITED_MAX_CAP 262144
#else
#define SK_EQ_VISITED_MAX_CAP 65536
#endif

static inline void sk_eq_stack_push(sk_stack_t* st, void** value, void** slot) {
  size_t head = st->head;
  st->values[head].value = value;
  st->values[head].slot = slot;
  head++;
  st->head = head;
  if (__builtin_expect(head >= st->capacity, 0)) {
    sk_stack_grow(st);
  }
}

static inline sk_value_t sk_eq_stack_pop(sk_stack_t* st) {
  size_t head = st->head - 1;
  st->head = head;
  return st->values[head];
}

static inline int sk_eq_is_sentinel(const void* p) {
  uintptr_t u = (uintptr_t)p;
  return sk_is_tagged_int(p) || u < 64 || u >= (uintptr_t)-64;
}

static inline SkipInt sk_eq_strings(char* obj1, char* obj2) {
  sk_string_t* s1 = get_sk_string(obj1);
  sk_string_t* s2 = get_sk_string(obj2);
  if (s1->hash != s2->hash || s1->size != s2->size) {
    return 1;
  }
  if (s1->size == 0) {
    return 0;
  }
  return memcmp(obj1, obj2, s1->size) != 0 ? 1 : 0;
}

typedef struct {
  void* a;
  void* b;
} sk_eq_pair_t;

typedef struct {
  sk_eq_pair_t* entries;
  size_t cap;
  size_t len;
} sk_eq_visited_t;

static inline size_t sk_eq_pair_hash(const void* a, const void* b) {
  uint64_t x = (uint64_t)(uintptr_t)a;
  uint64_t y = (uint64_t)(uintptr_t)b;
  x ^= y * UINT64_C(0x9e3779b97f4a7c15);
  x ^= x >> 33;
  x *= UINT64_C(0xff51afd7ed558ccd);
  x ^= x >> 33;
  return (size_t)x;
}

static void sk_eq_visited_grow(sk_eq_visited_t* v) {
  size_t ncap = v->cap == 0 ? SK_EQ_VISITED_INIT_CAP : v->cap * 2;
  sk_eq_pair_t* ne = (sk_eq_pair_t*)sk_malloc(ncap * sizeof(sk_eq_pair_t));
  memset(ne, 0, ncap * sizeof(sk_eq_pair_t));
  size_t mask = ncap - 1;
  for (size_t i = 0; i < v->cap; i++) {
    if (v->entries[i].a != NULL) {
      size_t idx = sk_eq_pair_hash(v->entries[i].a, v->entries[i].b) & mask;
      while (ne[idx].a != NULL) {
        idx = (idx + 1) & mask;
      }
      ne[idx] = v->entries[i];
    }
  }
  if (v->entries != NULL) {
    sk_free_size(v->entries, v->cap * sizeof(sk_eq_pair_t));
  }
  v->entries = ne;
  v->cap = ncap;
}

// Returns 1 if {a, b} was already seen, 0 otherwise (and records it if under
// the bounded capacity limit). Canonicalizes (a, b) by pointer order since
// equality is symmetric, deduplicating flipped pairs (a, b) and (b, a).
static int sk_eq_visited_seen_or_add(sk_eq_visited_t* v, void* a, void* b) {
  if ((uintptr_t)a > (uintptr_t)b) {
    void* tmp = a;
    a = b;
    b = tmp;
  }
  if (v->cap == 0) {
    sk_eq_visited_grow(v);
  } else if ((v->len + 1) * 10 >= v->cap * 7 &&
             v->cap < SK_EQ_VISITED_MAX_CAP) {
    sk_eq_visited_grow(v);
  }
  size_t mask = v->cap - 1;
  size_t idx = sk_eq_pair_hash(a, b) & mask;
  while (v->entries[idx].a != NULL) {
    if (v->entries[idx].a == a && v->entries[idx].b == b) {
      return 1;
    }
    idx = (idx + 1) & mask;
  }
  if ((v->len + 1) * 10 < v->cap * 7) {
    v->entries[idx].a = a;
    v->entries[idx].b = b;
    v->len++;
  }
  return 0;
}

static void sk_eq_visited_free(sk_eq_visited_t* v) {
  if (v->entries != NULL) {
    sk_free_size(v->entries, v->cap * sizeof(sk_eq_pair_t));
    v->entries = NULL;
    v->cap = 0;
    v->len = 0;
  }
}

#ifdef SKIP64
static int sk_gc_types_layout_compatible(const SKIP_gc_type_t* ty1,
                                         const SKIP_gc_type_t* ty2) {
  if (ty1->m_kind != ty2->m_kind ||
      ty1->m_userByteSize != ty2->m_userByteSize ||
      (ty1->m_refsHintMask & 1) != (ty2->m_refsHintMask & 1)) {
    return 0;
  }
  if ((ty1->m_refsHintMask & 1) != 0) {
    size_t words = (size_t)ty1->m_userByteSize / sizeof(void*);
    size_t mask_words = (words + 63) / 64;
    if (mask_words > 0 && memcmp(ty1->m_refMask, ty2->m_refMask,
                                 mask_words * sizeof(SkipInt)) != 0) {
      return 0;
    }
  }
  return 1;
}
#endif

SkipInt SKIP_native_eq_obj(sk_stack_t* st, char* obj1, char* obj2) {
  if (obj1 == obj2) return 0;
  uintptr_t u1 = (uintptr_t)obj1;
  uintptr_t u2 = (uintptr_t)obj2;
  if (__builtin_expect(sk_is_tagged_int(obj1) || sk_is_tagged_int(obj2) ||
                           (uintptr_t)(u1 + SK_SENTINEL_BOUND) <
                               (2 * SK_SENTINEL_BOUND) ||
                           (uintptr_t)(u2 + SK_SENTINEL_BOUND) <
                               (2 * SK_SENTINEL_BOUND),
                       0)) {
    return 1;
  }

  SKIP_gc_type_t* ty1 = get_gc_type(obj1);
  SKIP_gc_type_t* ty2 = get_gc_type(obj2);

  if (ty1 != ty2) {
#ifdef SKIP64
    if (!sk_palloc_closures_code_equal(ty1, ty2) ||
        !sk_gc_types_layout_compatible(ty1, ty2)) {
      return 1;
    }
#else
    return 1;
#endif
  }

  size_t len1 = skip_object_len(ty1, obj1);
  size_t len2 = skip_object_len(ty1, obj2);

  if (len1 != len2) {
    return 1;
  }

  size_t step = (size_t)ty1->m_userByteSize;
  size_t memsize = step * len1;

  if ((ty1->m_refsHintMask & 1) == 0) {
    return (SkipInt)memcmp(obj1, obj2, memsize);
  }

  size_t words = step / sizeof(void*);
  const SkipInt* ref_mask = ty1->m_refMask;
  char* ohead1 = obj1;
  char* ohead2 = obj2;
  char* end = obj1 + memsize;

  if (__builtin_expect(words > 0 && words <= 64, 1)) {
    uint64_t full_mask =
        words == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << words) - 1);
    uint64_t ref_bits = ref_mask[0] & full_mask;
    uint64_t scalar_bits = full_mask & ~ref_bits;

    if (scalar_bits == 0) {
      while (ohead1 < end) {
        void** w1 = (void**)ohead1;
        void** w2 = (void**)ohead2;
        for (size_t w = 0; w < words; w++) {
          void* ptr1 = w1[w];
          void* ptr2 = w2[w];
          if (ptr1 != ptr2) {
            sk_eq_stack_push(st, ptr1, ptr2);
          }
        }
        ohead1 += step;
        ohead2 += step;
      }
    } else {
      while (ohead1 < end) {
        void** w1 = (void**)ohead1;
        void** w2 = (void**)ohead2;
        uint64_t sm = scalar_bits;
        while (sm != 0) {
          unsigned int bit = (unsigned int)__builtin_ctzll(sm);
          sm &= sm - 1;
          if (w1[bit] != w2[bit]) {
            return 1;
          }
        }
        uint64_t rm = ref_bits;
        while (rm != 0) {
          unsigned int bit = (unsigned int)__builtin_ctzll(rm);
          rm &= rm - 1;
          void* ptr1 = w1[bit];
          void* ptr2 = w2[bit];
          if (ptr1 != ptr2) {
            sk_eq_stack_push(st, ptr1, ptr2);
          }
        }
        ohead1 += step;
        ohead2 += step;
      }
    }
  } else if (words > 64) {
    while (ohead1 < end) {
      size_t rem_words = words;
      size_t mask_slot = 0;
      char* c1 = ohead1;
      char* c2 = ohead2;
      while (rem_words > 0) {
        size_t chunk = rem_words < 64 ? rem_words : 64;
        uint64_t full_mask =
            chunk == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << chunk) - 1);
        uint64_t ref_bits = ref_mask[mask_slot] & full_mask;
        uint64_t scalar_bits = full_mask & ~ref_bits;
        void** w1 = (void**)c1;
        void** w2 = (void**)c2;

        uint64_t sm = scalar_bits;
        while (sm != 0) {
          unsigned int bit = (unsigned int)__builtin_ctzll(sm);
          sm &= sm - 1;
          if (w1[bit] != w2[bit]) {
            return 1;
          }
        }
        uint64_t rm = ref_bits;
        while (rm != 0) {
          unsigned int bit = (unsigned int)__builtin_ctzll(rm);
          rm &= rm - 1;
          void* ptr1 = w1[bit];
          void* ptr2 = w2[bit];
          if (ptr1 != ptr2) {
            sk_eq_stack_push(st, ptr1, ptr2);
          }
        }

        c1 += chunk * sizeof(void*);
        c2 += chunk * sizeof(void*);
        rem_words -= chunk;
        mask_slot++;
      }
      ohead1 += step;
      ohead2 += step;
    }
  }

  return 0;
}

SkipInt SKIP_native_eq_helper(sk_stack_t* st, char* obj1, char* obj2) {
  if (obj1 == obj2) {
    return 0;
  }

  uintptr_t u1 = (uintptr_t)obj1;
  uintptr_t u2 = (uintptr_t)obj2;
  if (__builtin_expect(sk_is_tagged_int(obj1) || sk_is_tagged_int(obj2) ||
                           (uintptr_t)(u1 + SK_SENTINEL_BOUND) <
                               (2 * SK_SENTINEL_BOUND) ||
                           (uintptr_t)(u2 + SK_SENTINEL_BOUND) <
                               (2 * SK_SENTINEL_BOUND),
                       0)) {
    return 1;
  }

  uint32_t isString1 = SKIP_is_string(obj1);
  uint32_t isString2 = SKIP_is_string(obj2);

  if (isString1 && isString2) {
    return sk_eq_strings(obj1, obj2);
  }

  if (isString1 || isString2) {
    return 1;
  }

  return SKIP_native_eq_obj(st, obj1, obj2);
}

SkipInt SKIP_isEq(char* obj1, char* obj2) {
  if (obj1 == obj2) {
    return 0;
  }

  if (obj1 == NULL || obj2 == NULL || sk_eq_is_sentinel(obj1) ||
      sk_eq_is_sentinel(obj2)) {
    return 1;
  }

  uint32_t isString1 = SKIP_is_string(obj1);
  uint32_t isString2 = SKIP_is_string(obj2);

  if (isString1 || isString2) {
    if (!isString1 || !isString2) {
      return 1;
    }
    return sk_eq_strings(obj1, obj2);
  }

  sk_value_t inline_buf[SK_EQ_INLINE_STACK_CAPACITY];
  sk_stack_t st_holder;
  sk_stack_t* st = &st_holder;
  sk_stack_init_inline(st, inline_buf, SK_EQ_INLINE_STACK_CAPACITY);

  SkipInt cmp = SKIP_native_eq_obj(st, obj1, obj2);
  if (cmp != 0) {
    sk_stack_free(st);
    return !!cmp;
  }

  sk_eq_visited_t visited = {NULL, 0, 0};
  size_t popped = 0;

  while (st->head > 0) {
    sk_value_t delayed = sk_eq_stack_pop(st);
    char* cur1 = (char*)delayed.value;
    char* cur2 = (char*)delayed.slot;
    if (cur1 == cur2) {
      continue;
    }
    if (cur1 == NULL || cur2 == NULL || sk_eq_is_sentinel(cur1) ||
        sk_eq_is_sentinel(cur2)) {
      sk_eq_visited_free(&visited);
      sk_stack_free(st);
      return 1;
    }
    popped++;
    if (__builtin_expect(popped > SK_EQ_VISITED_THRESHOLD, 0)) {
      if (sk_eq_visited_seen_or_add(&visited, cur1, cur2)) {
        continue;
      }
    }
    cmp = SKIP_native_eq_helper(st, cur1, cur2);
    if (cmp != 0) {
      sk_eq_visited_free(&visited);
      sk_stack_free(st);
      return !!cmp;
    }
  }

  sk_eq_visited_free(&visited);
  sk_stack_free(st);
  return 0;
}

uint32_t SKIP_physEq(char* obj1, char* obj2) {
  return (obj1 == obj2);
}
