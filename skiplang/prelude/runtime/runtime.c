#include "runtime.h"

#ifdef SKIP64
#include <unistd.h>
#endif

/*****************************************************************************/
/* Operations on the runtime representation of skip values. */
/*****************************************************************************/

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

SKIP_gc_type_t* get_gc_type(char* skip_object) {
  void** vtable_ptr = container_of(skip_object, sk_class_inst_t, data)->vtable;
  // the gc_type of each object is stored in slot 1 of the vtable,
  // see createVTableBuilders in vtable.sk
  SKIP_gc_type_t** slot1 = (SKIP_gc_type_t**)(vtable_ptr + 1);
  return *slot1;
}

/*****************************************************************************/
/* Primitives that are not used in embedded mode. */
/*****************************************************************************/

void SKIP_Regex_initialize() {}

void SKIP_print_stack_trace() {
  todo("Not implemented", "SKIP_print_stack_trace");
}
void SKIP_print_last_exception_stack_trace_and_exit(void*) {
  todo("Not implemented", "SKIP_print_last_exception_stack_trace_and_exit");
}
static size_t sk_cstrlen(const char* s) {
  if (s == NULL) return 0;
  size_t len = 0;
  while (s[len] != '\0') {
    len++;
  }
  return len;
}

// Weak fallbacks for stage0 bootstrap binaries and standalone C runtime tests
// that do not link Exception.sk's strong `@cpp_export` definitions.
__attribute__((weak, noreturn)) void SKIP_throw_UnreachableMethodCall(
    char* msg) {
#ifdef SKIP64
  fprintf(stderr, "Unreachable method call: %.*s\n",
          (int)SKIP_String_byteSize(msg), msg);
#else
  (void)msg;
#endif
  SKIP_throw_cruntime(ERROR_TODO);
}

__attribute__((weak, noreturn)) void SKIP_throw_UnreachableWithExplanation(
    char* why) {
#ifdef SKIP64
  fprintf(stderr, "Unreachable: %.*s\n", (int)SKIP_String_byteSize(why), why);
#else
  (void)why;
#endif
  SKIP_throw_cruntime(ERROR_TODO);
}

__attribute__((noreturn)) void SKIP_unreachableMethodCall(const char* msg,
                                                          void* obj) {
  (void)obj;
  const char* s = msg != NULL ? msg : "";
  SKIP_throw_UnreachableMethodCall(sk_string_create(s, sk_cstrlen(s)));
}

__attribute__((noreturn)) void SKIP_unreachableWithExplanation(
    const char* explanation) {
  const char* s = explanation != NULL ? explanation : "";
  SKIP_throw_UnreachableWithExplanation(sk_string_create(s, sk_cstrlen(s)));
}

void SKIP_Obstack_vectorUnsafeSet(char** arr, char* x) {
  *arr = x;
}

void SKIP_Obstack_collect(char*, char**, SkipInt) {}

/*****************************************************************************/
/* Global context synchronization. */
/*****************************************************************************/

void SKIP_contexts_init(Contexts obj) {
  sk_global_lock();
  Contexts contexts = SKIP_intern_shared(obj);
  sk_contexts_set_unsafe(contexts);
  sk_global_unlock();
}

uint32_t SKIP_contexts_ensure_init(Contexts obj, uint32_t sync) {
  sk_global_lock();
  Contexts existing = SKIP_contexts_get_unsafe();
  uint32_t initialized = 0;
  if (existing == NULL) {
    Contexts contexts = SKIP_intern_shared(obj);
    sk_commit(contexts, sync);
    initialized = 1;
  } else {
    sk_free_root(existing);
  }
  sk_global_unlock();
  return initialized;
}

void SKIP_contexts_replace_unsafe(Contexts new_contexts, uint32_t sync) {
  Contexts contexts = SKIP_contexts_get_unsafe();
  sk_commit(SKIP_intern_shared(new_contexts), sync);
  // free current reference
  sk_free_root(contexts);
  // free global reference
  sk_free_root(contexts);
}

void SKIP_unsafe_contexts_incr_ref_count(Contexts obj) {
  sk_incr_ref_count(obj);
}

void SKIP_unsafe_free(Contexts contexts) {
  sk_global_lock();
  sk_free_root(contexts);
  sk_global_unlock();
}

void SKIP_global_lock() {
#ifdef SKIP64
  sk_global_lock();
#endif
}

#ifdef SKIP64
extern int sk_is_locked;
#endif

uint32_t SKIP_global_has_lock() {
#ifdef SKIP64
  return (uint32_t)sk_is_locked;
#endif
#ifdef SKIP32
  return 1;
#endif
}

void SKIP_global_unlock() {
#ifdef SKIP64
  sk_global_unlock();
#endif
}

static void (*sk_runtime_gc_push_frame_hook)(sk_gc_frame_t*, uint32_t) = NULL;
static void (*sk_runtime_gc_pop_frame_hook)(sk_gc_frame_t*) = NULL;

void sk_runtime_set_gc_frame_hooks(void (*push_fn)(sk_gc_frame_t*, uint32_t),
                                   void (*pop_fn)(sk_gc_frame_t*)) {
  sk_runtime_gc_push_frame_hook = push_fn;
  sk_runtime_gc_pop_frame_hook = pop_fn;
}

void sk_runtime_gc_push_frame(sk_gc_frame_t* frame, uint32_t count) {
  if (sk_runtime_gc_push_frame_hook != NULL) {
    sk_runtime_gc_push_frame_hook(frame, count);
  }
}

void sk_runtime_gc_pop_frame(sk_gc_frame_t* frame) {
  if (sk_runtime_gc_pop_frame_hook != NULL) {
    sk_runtime_gc_pop_frame_hook(frame);
  }
}

Contexts sk_context_sync_prepare(uint64_t txTime, Contexts old_contexts,
                                 Context delta, char* synchronizer, char* lockF,
                                 Fork fork, char** out_rtmp) {
#ifdef SKIP32
  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[6];
    } body;
  } gcf;
  gcf.body.roots[0] = old_contexts;
  gcf.body.roots[1] = delta;
  gcf.body.roots[2] = synchronizer;
  gcf.body.roots[3] = lockF;
  gcf.body.roots[4] = fork;
  gcf.body.roots[5] = NULL;
  sk_runtime_gc_push_frame(&gcf.hdr, 6);
#endif
  Contexts contexts = SKIP_contexts_get_unsafe();
  if (contexts == NULL) {
#ifdef SKIP32
    sk_runtime_gc_pop_frame(&gcf.hdr);
#endif
#ifdef SKIP64
    fprintf(stderr, "Internal error: you forgot to initialize the context");
#endif
    SKIP_throw_cruntime(ERROR_CONTEXT_NOT_INITIALIZED);
  }
  Context root = SKIP_get_fork_context(contexts, fork);
#ifdef SKIP32
  gcf.body.roots[5] = root;
#endif
  Context old_root = SKIP_get_fork_context(old_contexts, fork);

  if (root == delta || old_root == delta) {
#ifdef SKIP32
    sk_runtime_gc_pop_frame(&gcf.hdr);
#endif
// INVALID use of sync, the root should be different
#ifdef SKIP64
    fprintf(stderr, "Internal error: tried to sync with the same context");
#endif
    SKIP_throw_cruntime(ERROR_SYNC_SAME_CONTEXT);
  }
  *out_rtmp = SKIP_resolve_context(txTime, root, delta, synchronizer, lockF);
#ifdef SKIP32
  sk_runtime_gc_pop_frame(&gcf.hdr);
#endif
  return contexts;
}

Contexts sk_context_sync_commit(Contexts contexts, Contexts old_contexts,
                                Contexts resolved_contexts, uint32_t sync) {
  Contexts new_contexts = SKIP_intern_shared(resolved_contexts);
  sk_commit(new_contexts, sync);
  sk_free_root(old_contexts);
  // free current reference
  sk_free_root(contexts);
  // free global reference
  sk_free_root(contexts);
  sk_free_external_pointers();
#ifdef CTX_TABLE
  sk_print_ctx_table();
#endif
  sk_incr_ref_count(new_contexts);
  return new_contexts;
}

int64_t SKIP_Unsafe_Ptr__toInt(char* ptr) {
  return (int64_t)ptr;
}

void* SKIP_Unsafe_array_ptr(char* arr, SkipInt byte_offset) {
  return arr + byte_offset;
}

int64_t SKIP_Unsafe_array_byte_size(char* arr) {
  SKIP_gc_type_t* ty = get_gc_type(arr);
  size_t len = skip_array_len(arr);

  return ty->m_userByteSize * len;
}

uint8_t SKIP_Unsafe_array_get_byte(uint8_t* arr, SkipInt index) {
  return arr[index];
}

void SKIP_Unsafe_array_set_byte(uint8_t* arr, SkipInt index, uint8_t value) {
  arr[index] = value;
}

// Bounded structural byte-size estimator (native 64-bit & Wasm32).
// Walks up to 512 unique objects using stack-only buffers (zero allocation) so
// LazyDir can enforce a byte budget without user-supplied size callbacks.
extern SKIP_gc_type_t* epointer_ty;

SkipInt SKIP_estimate_bytes(char* root) {
  if (root == NULL) return 0;
  char* work[512];
  uintptr_t visited[1024];
  memset(visited, 0, sizeof(visited));
  size_t sp = 0;
  size_t seen = 0;
  work[sp++] = root;
  SkipInt total = 0;

  while (sp > 0 && seen < 512) {
    char* obj = work[--sp];
    if (obj == NULL || sk_is_tagged_int(obj)) continue;
    uintptr_t key = (uintptr_t)obj;
    // Ignore sentinel values (e.g. FastOption.SentinelOption = -2, -4, ...).
    if (key < 64 || key >= (uintptr_t)-64) continue;

    // Open-addressed visited check (capacity 1024).
    size_t idx = ((key >> 3) ^ (key >> 13)) & 1023;
    int dup = 0;
    while (visited[idx] != 0) {
      if (visited[idx] == key) {
        dup = 1;
        break;
      }
      idx = (idx + 1) & 1023;
    }
    if (dup) continue;
    visited[idx] = key;
    seen++;

    if (SKIP_is_string(obj)) {
      total += (SkipInt)(sk_string_header_size + get_sk_string(obj)->size + 1);
      continue;
    }
    SKIP_gc_type_t* ty = get_gc_type(obj);
    if (ty == NULL) continue;
    size_t len = skip_object_len(ty, obj);
    size_t left = uninterned_metadata_byte_size(ty);
    size_t elem_sz = (size_t)ty->m_userByteSize;
    total += (SkipInt)(left + elem_sz * len);

    if (ty != epointer_ty && (ty->m_refsHintMask & 1) != 0) {
      size_t words = elem_sz / sizeof(void*);
      const size_t mask_bits = sizeof(ty->m_refMask[0]) * 8;
      for (size_t e = 0; e < len && sp < 512; e++) {
        char* elem = obj + e * elem_sz;
        for (size_t w = 0; w < words && sp < 512; w++) {
          if ((ty->m_refMask[w / mask_bits] >> (w % mask_bits)) & 1) {
            char* child = *(char**)(elem + w * sizeof(void*));
            if (child != NULL) work[sp++] = child;
          }
        }
      }
    }
  }
  return total;
}

typedef struct {
  uintptr_t key;
  uint32_t state;  // 0 = empty, 1 = in-progress, 2 = done
  uint32_t depth;
  uint8_t digest[32];
} sk_b3_memo_entry_t;

typedef struct {
  sk_b3_memo_entry_t* entries;
  size_t cap;
  size_t len;
} sk_b3_memo_t;

static size_t sk_b3_memo_hash(uintptr_t k) {
  uint64_t x = (uint64_t)k;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  return (size_t)x;
}

static void sk_b3_memo_grow(sk_b3_memo_t* m) {
  size_t ncap = m->cap == 0 ? 64 : m->cap * 2;
  sk_b3_memo_entry_t* ne =
      (sk_b3_memo_entry_t*)sk_malloc(ncap * sizeof(sk_b3_memo_entry_t));
  memset(ne, 0, ncap * sizeof(sk_b3_memo_entry_t));
  size_t mask = ncap - 1;
  for (size_t i = 0; i < m->cap; i++) {
    if (m->entries[i].state != 0) {
      size_t idx = sk_b3_memo_hash(m->entries[i].key) & mask;
      while (ne[idx].state != 0) idx = (idx + 1) & mask;
      ne[idx] = m->entries[i];
    }
  }
  if (m->entries != NULL) {
    sk_free_size(m->entries, m->cap * sizeof(sk_b3_memo_entry_t));
  }
  m->entries = ne;
  m->cap = ncap;
}

static sk_b3_memo_entry_t* sk_b3_memo_find(sk_b3_memo_t* m, uintptr_t key) {
  if (m->cap == 0) return NULL;
  size_t mask = m->cap - 1;
  size_t idx = sk_b3_memo_hash(key) & mask;
  while (m->entries[idx].state != 0) {
    if (m->entries[idx].key == key) return &m->entries[idx];
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static sk_b3_memo_entry_t* sk_b3_memo_insert(sk_b3_memo_t* m, uintptr_t key,
                                             uint32_t depth) {
  if ((m->len + 1) * 10 >= m->cap * 7) {
    sk_b3_memo_grow(m);
  }
  size_t mask = m->cap - 1;
  size_t idx = sk_b3_memo_hash(key) & mask;
  while (m->entries[idx].state != 0) {
    if (m->entries[idx].key == key) {
      m->entries[idx].state = 1;
      m->entries[idx].depth = depth;
      return &m->entries[idx];
    }
    idx = (idx + 1) & mask;
  }
  m->entries[idx].key = key;
  m->entries[idx].state = 1;
  m->entries[idx].depth = depth;
  m->len++;
  return &m->entries[idx];
}

typedef struct {
  char* obj;
  SKIP_gc_type_t* ty;
  size_t len;
  size_t elem;
  size_t word;
  int has_cycle;
  sk_blake3_stream_t st;
} sk_b3_frame_t;

// Canonical structural 256-bit BLAKE3 digest (64-char hex String).
// Deterministic, pointer-address-independent, O(|V|+|E|) on shared DAGs via
// structural digest memoization, cycle-safe, and portable across 64-bit/Wasm32.
char* SKIP_canonical_blake3(char* root) {
  sk_blake3_stream_t root_st;
  sk_blake3_stream_init(&root_st);

  sk_b3_memo_t memo = {NULL, 0, 0};
  size_t cap = 64;
  size_t sp = 0;
  sk_b3_frame_t* frames =
      (sk_b3_frame_t*)sk_malloc(cap * sizeof(sk_b3_frame_t));

  char* cur = root;
  int have_cur = 1;

  while (have_cur || sp > 0) {
    sk_blake3_stream_t* dst_st = sp > 0 ? &frames[sp - 1].st : &root_st;
    if (have_cur) {
      have_cur = 0;
      if (cur == NULL) {
        uint8_t tag = 0x00;
        sk_blake3_stream_update(dst_st, &tag, 1);
        continue;
      }
      if (sk_is_tagged_int(cur)) {
        uint8_t buf[9];
        buf[0] = 0x09;
        uint64_t v = (uint64_t)(uintptr_t)cur;
        memcpy(buf + 1, &v, 8);
        sk_blake3_stream_update(dst_st, buf, 9);
        continue;
      }
      uintptr_t key = (uintptr_t)cur;
      if (key < 64 || key >= (uintptr_t)-64) {
        uint8_t buf[9];
        buf[0] = 0x04;
        uint64_t v = (uint64_t)(int64_t)(intptr_t)key;
        memcpy(buf + 1, &v, 8);
        sk_blake3_stream_update(dst_st, buf, 9);
        continue;
      }
      if (SKIP_is_string(cur)) {
        sk_string_t* str = get_sk_string(cur);
        uint8_t hdr[5];
        hdr[0] = 0x01;
        uint32_t sz = str->size;
        memcpy(hdr + 1, &sz, 4);
        sk_blake3_stream_update(dst_st, hdr, 5);
        if (sz > 0) {
          sk_blake3_stream_update(dst_st, str->data, sz);
        }
        continue;
      }
      SKIP_gc_type_t* ty = get_gc_type(cur);
      if (ty == NULL) {
        uint8_t tag = 0x08;
        sk_blake3_stream_update(dst_st, &tag, 1);
        continue;
      }
      if (ty == epointer_ty) {
        uint8_t hdr[25];
        hdr[0] = 0x05;
        uint64_t tid = (uint64_t)ty->m_typeIdentity;
        uint32_t ep_val = sk_get_external_pointer_value(cur);
        uint32_t ep_magic = sk_get_magic_number(cur);
        char* ep_dtor = sk_get_external_pointer_destructor(cur);
        uint64_t dtor_tid = 0;
        uintptr_t du = (uintptr_t)ep_dtor;
        if (ep_dtor != NULL && !sk_is_tagged_int(ep_dtor) && du >= 64 &&
            du < (uintptr_t)-64 && !SKIP_is_string(ep_dtor)) {
          SKIP_gc_type_t* dty = get_gc_type(ep_dtor);
          if (dty != NULL) {
            dtor_tid = (uint64_t)dty->m_typeIdentity;
          }
        }
        memcpy(hdr + 1, &tid, 8);
        memcpy(hdr + 9, &ep_val, 4);
        memcpy(hdr + 13, &ep_magic, 4);
        memcpy(hdr + 17, &dtor_tid, 8);
        sk_blake3_stream_update(dst_st, hdr, 25);
        continue;
      }
      size_t len = skip_object_len(ty, cur);
      if ((ty->m_refsHintMask & 1) == 0) {
        uint8_t hdr[17];
        hdr[0] = ty_is_array(ty) ? 0x02 : 0x03;
        uint64_t tid = (uint64_t)ty->m_typeIdentity;
        uint32_t l32 = (uint32_t)len;
        uint32_t usz = (uint32_t)ty->m_userByteSize;
        memcpy(hdr + 1, &tid, 8);
        memcpy(hdr + 9, &l32, 4);
        memcpy(hdr + 13, &usz, 4);
        sk_blake3_stream_update(dst_st, hdr, 17);
        size_t total_bytes = (size_t)ty->m_userByteSize * len;
        if (total_bytes > 0) {
          sk_blake3_stream_update(dst_st, cur, total_bytes);
        }
        continue;
      }

      // Reference-bearing object: check structural digest memo / cycle guard.
      // Only strictly acyclic subgraphs are cached in state 2; cyclic frames
      // transition to state 3 so they are re-traversed from each entry point
      // (preserving canonicality and avoiding collisions on cyclic graphs).
      sk_b3_memo_entry_t* hit = sk_b3_memo_find(&memo, key);
      if (hit != NULL && hit->state != 3) {
        if (hit->state == 2) {
          uint8_t buf[33];
          buf[0] = 0x06;
          memcpy(buf + 1, hit->digest, 32);
          sk_blake3_stream_update(dst_st, buf, 33);
        } else {
          if (sp > 0) frames[sp - 1].has_cycle = 1;
          uint8_t buf[5];
          buf[0] = 0x07;
          uint32_t rel = (uint32_t)(sp - (size_t)hit->depth);
          memcpy(buf + 1, &rel, 4);
          sk_blake3_stream_update(dst_st, buf, 5);
        }
        continue;
      }
      sk_b3_memo_insert(&memo, key, (uint32_t)sp);

      if (sp == cap) {
        size_t ncap = cap * 2;
        sk_b3_frame_t* nf =
            (sk_b3_frame_t*)sk_malloc(ncap * sizeof(sk_b3_frame_t));
        memcpy(nf, frames, sp * sizeof(sk_b3_frame_t));
        sk_free_size(frames, cap * sizeof(sk_b3_frame_t));
        frames = nf;
        cap = ncap;
      }
      sk_b3_frame_t* nf = &frames[sp++];
      nf->obj = cur;
      nf->ty = ty;
      nf->len = len;
      nf->elem = 0;
      nf->word = 0;
      nf->has_cycle = 0;
      sk_blake3_stream_init(&nf->st);
      uint8_t hdr[17];
      hdr[0] = ty_is_array(ty) ? 0x02 : 0x03;
      uint64_t tid = (uint64_t)ty->m_typeIdentity;
      uint32_t l32 = (uint32_t)len;
      uint32_t usz = (uint32_t)ty->m_userByteSize;
      memcpy(hdr + 1, &tid, 8);
      memcpy(hdr + 9, &l32, 4);
      memcpy(hdr + 13, &usz, 4);
      sk_blake3_stream_update(&nf->st, hdr, 17);
      continue;
    }

    sk_b3_frame_t* f = &frames[sp - 1];
    size_t elem_sz = (size_t)f->ty->m_userByteSize;
    size_t words = elem_sz / sizeof(void*);
    const size_t mask_bits = sizeof(f->ty->m_refMask[0]) * 8;

    int descended = 0;
    while (f->elem < f->len) {
      char* elem_ptr = f->obj + f->elem * elem_sz;
      while (f->word < words) {
        size_t w = f->word++;
        if ((f->ty->m_refMask[w / mask_bits] >> (w % mask_bits)) & 1) {
          uint8_t rtag = 0xFE;
          sk_blake3_stream_update(&f->st, &rtag, 1);
          cur = *(char**)(elem_ptr + w * sizeof(void*));
          have_cur = 1;
          descended = 1;
          break;
        } else {
          sk_blake3_stream_update(&f->st, elem_ptr + w * sizeof(void*),
                                  sizeof(void*));
        }
      }
      if (descended) break;
      size_t tail = elem_sz - words * sizeof(void*);
      if (tail > 0) {
        sk_blake3_stream_update(&f->st, elem_ptr + words * sizeof(void*), tail);
      }
      f->elem++;
      f->word = 0;
    }
    if (!descended) {
      uint8_t end_tag = 0xFF;
      sk_blake3_stream_update(&f->st, &end_tag, 1);
      uint8_t sub_digest[32];
      sk_blake3_stream_finalize256(&f->st, sub_digest);
      int cyclic = f->has_cycle;
      sk_b3_memo_entry_t* entry = sk_b3_memo_find(&memo, (uintptr_t)f->obj);
      if (entry != NULL) {
        if (cyclic) {
          entry->state = 3;
        } else {
          memcpy(entry->digest, sub_digest, 32);
          entry->state = 2;
        }
      }
      sp--;
      if (cyclic && sp > 0) {
        frames[sp - 1].has_cycle = 1;
      }
      sk_blake3_stream_t* parent_st = sp > 0 ? &frames[sp - 1].st : &root_st;
      uint8_t buf[33];
      buf[0] = 0x06;
      memcpy(buf + 1, sub_digest, 32);
      sk_blake3_stream_update(parent_st, buf, 33);
    }
  }

  sk_free_size(frames, cap * sizeof(sk_b3_frame_t));
  if (memo.entries != NULL) {
    sk_free_size(memo.entries, memo.cap * sizeof(sk_b3_memo_entry_t));
  }

  uint8_t digest[32];
  sk_blake3_stream_finalize256(&root_st, digest);
  static const char hex_chars[16] = "0123456789abcdef";
  char hex[64];
  for (size_t i = 0; i < 32; i++) {
    hex[2 * i] = hex_chars[(digest[i] >> 4) & 0xF];
    hex[2 * i + 1] = hex_chars[digest[i] & 0xF];
  }
  return sk_string_create(hex, 64);
}

// Process-local lazy cache for SKStore hot-path environment flags:
// bit 0 = initialized, bit 1 = SKSTORE_PROFILE,
// bit 2 = SKSTORE_DELTA_LAZY_RETENTION, bit 3 = SKSTORE_PARALLEL_PROFILE.
// Stored in process-local static memory (never persisted in state.db),
// populated lazily on first use (after SKIP_initializeSkip / Wasm host
// linking), and invalidated by Environ.set_var / Environ.remove_var.
static uint32_t sk_skstore_env_flags = 0;

uint32_t SKIP_skstore_get_env_flags(void) {
  return __atomic_load_n(&sk_skstore_env_flags, __ATOMIC_RELAXED);
}

void SKIP_skstore_set_env_flags(uint32_t flags) {
  __atomic_store_n(&sk_skstore_env_flags, flags | 1u, __ATOMIC_RELAXED);
}

void SKIP_skstore_invalidate_env_flags(void) {
  __atomic_store_n(&sk_skstore_env_flags, 0u, __ATOMIC_RELAXED);
}
