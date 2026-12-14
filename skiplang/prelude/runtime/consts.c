/*****************************************************************************/
/* File dealing with constants initialization.
 *
 * During the initialization phase, an array keeping track of all constants
 * is allocated with malloc until we know how many constants there are.
 * We then transfer the array into a persistent array (or name-keyed const_tab
 * on SKIP64).
 *
 * For all the subsequent process initializations (the ones that start from an
 * existing file), we check if the constant has changed; if it hasn't we keep
 * the data that was in the persistent heap. Under cross-binary hot reload,
 * changed or newly added constants are interned according to the reload mode.
 *
 * In no-file (anonymous) mode we also record the address of each LLVM global
 * slot holding a constant pointer (`mconst_bindings`) along with optional
 * 128-bit name hashes (`mconst_has_name`, `mconst_hash_lo`, `mconst_hash_hi`)
 * so that a deferred call to `sk_open_persistent_heap` can rebind all constant
 * globals to the persistent mapping without re-running constant initializers.
 */
/*****************************************************************************/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"

#define MCONSTS_INIT_SIZE 1024

// pconsts = persistent consts (the positional array in the persistent heap).
extern void*** pconsts;
size_t pconsts_count = 0;

// mconsts = malloced consts (recorded during anonymous/initial startup).
typedef struct {
  void** slot;
  size_t mconst_idx;
} sk_const_slot_binding_t;

void** mconsts = NULL;
uint8_t* mconst_has_slot = NULL;
uint8_t* mconst_has_name = NULL;
uint64_t* mconst_hash_lo = NULL;
uint64_t* mconst_hash_hi = NULL;
size_t mconsts_count = 0;
size_t mconsts_size = 0;

static sk_const_slot_binding_t* mconst_bindings = NULL;
static size_t mconst_bindings_count = 0;
static size_t mconst_bindings_cap = 0;

int unsafe_new_const_mode = 0;

void SKIP_unsafe_enable_new_const_mode(void) {
  unsafe_new_const_mode = 1;
}

void SKIP_unsafe_disable_new_const_mode(void) {
  unsafe_new_const_mode = 0;
}

#ifdef SKIP64
#include <pthread.h>
#include <unistd.h>

static void** sk_divergent_consts = NULL;
static size_t sk_divergent_consts_len = 0;
static size_t sk_divergent_consts_cap = 0;
static int sk_divergent_released = 0;
static pid_t sk_divergent_owner_pid = 0;
static pthread_mutex_t sk_divergent_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t sk_divergent_hooks_once = PTHREAD_ONCE_INIT;

// Lock ordering invariant: sk_divergent_mutex is NEVER acquired while holding
// sk_global_lock(). Callers always release sk_global_lock() before calling
// sk_track_divergent_const(), and atfork handlers never acquire
// sk_global_lock(). The parent retains ownership of its divergent-const
// refcounts; child processes clear their inherited list without freeing so
// fork+exec / system / popen never leak shared refcounts in state.db.
static void sk_divergent_atfork_prepare(void) {
  pthread_mutex_lock(&sk_divergent_mutex);
}

static void sk_divergent_atfork_parent(void) {
  pthread_mutex_unlock(&sk_divergent_mutex);
}

static void sk_divergent_atfork_child(void) {
  sk_divergent_consts = NULL;
  sk_divergent_consts_len = 0;
  sk_divergent_consts_cap = 0;
  sk_divergent_released = 0;
  sk_divergent_owner_pid = getpid();
  pthread_mutex_unlock(&sk_divergent_mutex);
}

static void sk_release_divergent_consts(void) {
  pthread_mutex_lock(&sk_divergent_mutex);
  if (sk_divergent_released || sk_divergent_consts == NULL ||
      sk_divergent_consts_len == 0) {
    pthread_mutex_unlock(&sk_divergent_mutex);
    return;
  }
  // Never acquire sk_global_lock() if exit() ran while this thread already
  // holds the non-recursive global lock, or in a process that does not own
  // these refs, and use non-blocking trylock so exit() cannot deadlock against
  // another thread holding the global lock.
  if (sk_is_nofile_mode() || sk_thread_holds_global_lock() ||
      getpid() != sk_divergent_owner_pid) {
    pthread_mutex_unlock(&sk_divergent_mutex);
    return;
  }
  if (!sk_global_trylock()) {
    pthread_mutex_unlock(&sk_divergent_mutex);
    return;
  }
  sk_divergent_released = 1;
  for (size_t i = 0; i < sk_divergent_consts_len; i++) {
    if (sk_divergent_consts[i] != NULL) {
      sk_free_root(sk_divergent_consts[i]);
    }
  }
  free(sk_divergent_consts);
  sk_divergent_consts = NULL;
  sk_divergent_consts_len = 0;
  sk_divergent_consts_cap = 0;
  sk_global_unlock();
  pthread_mutex_unlock(&sk_divergent_mutex);
}

static void sk_divergent_register_hooks(void) {
  pthread_atfork(sk_divergent_atfork_prepare, sk_divergent_atfork_parent,
                 sk_divergent_atfork_child);
  atexit(sk_release_divergent_consts);
}

// Must be called WITHOUT holding sk_global_lock().
static void sk_track_divergent_const(void* icst) {
  pthread_once(&sk_divergent_hooks_once, sk_divergent_register_hooks);
  pthread_mutex_lock(&sk_divergent_mutex);
  if (sk_divergent_released) {
    pthread_mutex_unlock(&sk_divergent_mutex);
    return;
  }
  pid_t cur_pid = getpid();
  if (sk_divergent_consts_len == 0) {
    sk_divergent_owner_pid = cur_pid;
  } else if (cur_pid != sk_divergent_owner_pid) {
    sk_divergent_consts = NULL;
    sk_divergent_consts_len = 0;
    sk_divergent_consts_cap = 0;
    sk_divergent_owner_pid = cur_pid;
  }
  if (sk_divergent_consts_len == sk_divergent_consts_cap) {
    size_t ncap =
        sk_divergent_consts_cap == 0 ? 16 : sk_divergent_consts_cap * 2;
    void** narr = (void**)realloc(sk_divergent_consts, ncap * sizeof(void*));
    if (narr == NULL) {
      pthread_mutex_unlock(&sk_divergent_mutex);
      return;
    }
    sk_divergent_consts = narr;
    sk_divergent_consts_cap = ncap;
  }
  sk_divergent_consts[sk_divergent_consts_len++] = icst;
  pthread_mutex_unlock(&sk_divergent_mutex);
}
#endif

static void sk_mconsts_ensure_cap(void) {
  if (mconsts == NULL) {
    mconsts = (void**)sk_malloc(MCONSTS_INIT_SIZE * sizeof(void*));
    mconst_has_slot = (uint8_t*)sk_malloc(MCONSTS_INIT_SIZE * sizeof(uint8_t));
    mconst_has_name = (uint8_t*)sk_malloc(MCONSTS_INIT_SIZE * sizeof(uint8_t));
    mconst_hash_lo = (uint64_t*)sk_malloc(MCONSTS_INIT_SIZE * sizeof(uint64_t));
    mconst_hash_hi = (uint64_t*)sk_malloc(MCONSTS_INIT_SIZE * sizeof(uint64_t));
    memset(mconst_has_slot, 0, MCONSTS_INIT_SIZE * sizeof(uint8_t));
    memset(mconst_has_name, 0, MCONSTS_INIT_SIZE * sizeof(uint8_t));
    memset(mconst_hash_lo, 0, MCONSTS_INIT_SIZE * sizeof(uint64_t));
    memset(mconst_hash_hi, 0, MCONSTS_INIT_SIZE * sizeof(uint64_t));
    mconsts_size = MCONSTS_INIT_SIZE;
    return;
  }

  if (mconsts_count >= mconsts_size) {
    size_t new_size = mconsts_size * 2;
    void** new_mconsts = (void**)sk_malloc(new_size * sizeof(void*));
    uint8_t* new_has_slot = (uint8_t*)sk_malloc(new_size * sizeof(uint8_t));
    uint8_t* new_has_name = (uint8_t*)sk_malloc(new_size * sizeof(uint8_t));
    uint64_t* new_lo = (uint64_t*)sk_malloc(new_size * sizeof(uint64_t));
    uint64_t* new_hi = (uint64_t*)sk_malloc(new_size * sizeof(uint64_t));
    memcpy(new_mconsts, mconsts, mconsts_size * sizeof(void*));
    memcpy(new_has_slot, mconst_has_slot, mconsts_size * sizeof(uint8_t));
    memcpy(new_has_name, mconst_has_name, mconsts_size * sizeof(uint8_t));
    memcpy(new_lo, mconst_hash_lo, mconsts_size * sizeof(uint64_t));
    memcpy(new_hi, mconst_hash_hi, mconsts_size * sizeof(uint64_t));
    memset(new_has_slot + mconsts_size, 0,
           (new_size - mconsts_size) * sizeof(uint8_t));
    memset(new_has_name + mconsts_size, 0,
           (new_size - mconsts_size) * sizeof(uint8_t));
    memset(new_lo + mconsts_size, 0,
           (new_size - mconsts_size) * sizeof(uint64_t));
    memset(new_hi + mconsts_size, 0,
           (new_size - mconsts_size) * sizeof(uint64_t));
    sk_free_size(mconsts, mconsts_size * sizeof(void*));
    sk_free_size(mconst_has_slot, mconsts_size * sizeof(uint8_t));
    sk_free_size(mconst_has_name, mconsts_size * sizeof(uint8_t));
    sk_free_size(mconst_hash_lo, mconsts_size * sizeof(uint64_t));
    sk_free_size(mconst_hash_hi, mconsts_size * sizeof(uint64_t));
    mconsts = new_mconsts;
    mconst_has_slot = new_has_slot;
    mconst_has_name = new_has_name;
    mconst_hash_lo = new_lo;
    mconst_hash_hi = new_hi;
    mconsts_size = new_size;
  }
}

static void sk_add_const_slot_binding(void** slot, size_t mconst_idx) {
  if (slot == NULL) return;
  if (mconst_bindings_count >= mconst_bindings_cap) {
    size_t new_cap =
        mconst_bindings_cap == 0 ? MCONSTS_INIT_SIZE : mconst_bindings_cap * 2;
    sk_const_slot_binding_t* new_arr = (sk_const_slot_binding_t*)sk_malloc(
        new_cap * sizeof(sk_const_slot_binding_t));
    if (mconst_bindings != NULL) {
      memcpy(new_arr, mconst_bindings,
             mconst_bindings_count * sizeof(sk_const_slot_binding_t));
      sk_free_size(mconst_bindings,
                   mconst_bindings_cap * sizeof(sk_const_slot_binding_t));
    }
    mconst_bindings = new_arr;
    mconst_bindings_cap = new_cap;
  }
  mconst_bindings[mconst_bindings_count].slot = slot;
  mconst_bindings[mconst_bindings_count].mconst_idx = mconst_idx;
  mconst_bindings_count++;
  mconst_has_slot[mconst_idx] = 1;
}

static char* sk_record_mconst(char* cst, void** slot, uint8_t has_name,
                              uint64_t hash_lo, uint64_t hash_hi) {
  sk_global_lock();
  sk_mconsts_ensure_cap();
  char* pcst = SKIP_intern_shared(cst);
  size_t idx = mconsts_count++;
  mconsts[idx] = pcst;
  mconst_has_slot[idx] = 0;
  mconst_has_name[idx] = has_name;
  mconst_hash_lo[idx] = hash_lo;
  mconst_hash_hi[idx] = hash_hi;
  if (slot != NULL) {
    sk_add_const_slot_binding(slot, idx);
  }
  sk_global_unlock();
  return pcst;
}

static char* sk_new_const_slot(char* cst, void** slot) {
  if ((*pconsts) != NULL) {
    if (sk_is_nofile_mode()) {
      // After sk_persist_consts() in anonymous mode (e.g., user calls to
      // System.intern before Runtime.openPersistentHeap), intern directly
      // without indexing *pconsts or polluting startup mconsts.
      sk_global_lock();
      char* icst = SKIP_intern_shared(cst);
      sk_global_unlock();
      return icst;
    }
#ifdef SKIP64
    size_t plen = sk_get_pconsts_len();
    if (!sk_is_nofile_mode() && pconsts_count >= plen) {
      if (!sk_is_cross_binary_reload() && !unsafe_new_const_mode) {
        fprintf(stderr,
                "Cannot have an out-of-bounds constant in persistent mode\n");
        SKIP_throw_cruntime(ERROR_CHANGING_CONST);
      }
      sk_global_lock();
      char* icst = SKIP_intern_shared(cst);
      int track_divergent = 0;
      if (sk_is_cross_binary_reload() == 2 && sk_has_exclusive_data_lock()) {
        // Persist newly added positional constants in exclusive cross-binary
        // reload mode so subsequent restarts of the new binary (mode 0) find
        // them in *pconsts instead of hitting ERROR_CHANGING_CONST.
        sk_invalidate_reload_journal();
        size_t new_len = pconsts_count + 1;
        void** old_arr = *pconsts;
        void** new_arr = (void**)sk_palloc(new_len * sizeof(void*));
        if (plen > 0 && old_arr != NULL) {
          memcpy(new_arr, old_arr, plen * sizeof(void*));
        }
        if (pconsts_count > plen) {
          memset(new_arr + plen, 0, (pconsts_count - plen) * sizeof(void*));
        }
        new_arr[pconsts_count] = icst;
        *pconsts = new_arr;
        sk_set_pconsts_len(new_len);
        if (old_arr != NULL) {
          sk_pfree_size(old_arr, plen * sizeof(void*));
        }
      } else {
        track_divergent = 1;
      }
      sk_global_unlock();
      if (track_divergent) {
        sk_track_divergent_const(icst);
      }
      pconsts_count++;
      return icst;
    }
#endif
    void* pcst = (*pconsts)[pconsts_count];
    if (SKIP_isEq(pcst, cst) == 0) {
      pconsts_count++;
      return pcst;
    }
#ifdef SKIP64
    if (!sk_is_nofile_mode()) {
      if (unsafe_new_const_mode) {
        return cst;
      }
      if (sk_is_cross_binary_reload()) {
        sk_global_lock();
        char* icst = SKIP_intern_shared(cst);
        int track_divergent = 0;
        if (sk_is_cross_binary_reload() == 2 && sk_has_exclusive_data_lock()) {
          sk_invalidate_reload_journal();
          if ((*pconsts)[pconsts_count] != NULL) {
            sk_free_root((*pconsts)[pconsts_count]);
          }
          (*pconsts)[pconsts_count] = icst;
        } else {
          track_divergent = 1;
        }
        sk_global_unlock();
        if (track_divergent) {
          sk_track_divergent_const(icst);
        }
        pconsts_count++;
        return icst;
      }
      fprintf(stderr, "Cannot have a changing constant in persistent mode\n");
      SKIP_throw_cruntime(ERROR_CHANGING_CONST);
    }
#endif
    sk_global_lock();
    char* icst = SKIP_intern_shared(cst);
    sk_free_root((*pconsts)[pconsts_count]);
    (*pconsts)[pconsts_count] = icst;
    sk_global_unlock();
    pconsts_count++;
    return icst;
  }

  return sk_record_mconst(cst, slot, 0, 0, 0);
}

char* sk_new_const(char* cst) {
  return sk_new_const_slot(cst, NULL);
}

void* SKIP_intern_const(void* obj, void** slot) {
  return sk_new_const_slot((char*)obj, slot);
}

void SKIP_register_const_slot(void** slot) {
  if (slot == NULL) return;
  sk_global_lock();
  if (mconsts == NULL || mconsts_count == 0) {
    sk_global_unlock();
    return;
  }
  void* val = *slot;
  size_t fallback_idx = mconsts_count;
  for (size_t i = mconsts_count; i > 0; i--) {
    if (mconsts[i - 1] == val) {
      if (!mconst_has_slot[i - 1]) {
        sk_add_const_slot_binding(slot, i - 1);
        sk_global_unlock();
        return;
      }
      if (fallback_idx == mconsts_count) {
        fallback_idx = i - 1;
      }
    }
  }
  if (fallback_idx < mconsts_count) {
    sk_add_const_slot_binding(slot, fallback_idx);
  }
  sk_global_unlock();
}

static void sk_free_mconsts(void) {
  if (mconsts != NULL) {
    sk_free_size(mconsts, mconsts_size * sizeof(void*));
    mconsts = NULL;
  }
  if (mconst_has_slot != NULL) {
    sk_free_size(mconst_has_slot, mconsts_size * sizeof(uint8_t));
    mconst_has_slot = NULL;
  }
  if (mconst_has_name != NULL) {
    sk_free_size(mconst_has_name, mconsts_size * sizeof(uint8_t));
    mconst_has_name = NULL;
  }
  if (mconst_hash_lo != NULL) {
    sk_free_size(mconst_hash_lo, mconsts_size * sizeof(uint64_t));
    mconst_hash_lo = NULL;
  }
  if (mconst_hash_hi != NULL) {
    sk_free_size(mconst_hash_hi, mconsts_size * sizeof(uint64_t));
    mconst_hash_hi = NULL;
  }
  if (mconst_bindings != NULL) {
    sk_free_size(mconst_bindings,
                 mconst_bindings_cap * sizeof(sk_const_slot_binding_t));
    mconst_bindings = NULL;
  }
  mconsts_count = 0;
  mconsts_size = 0;
  mconst_bindings_count = 0;
  mconst_bindings_cap = 0;
}

/*****************************************************************************/
/* Called after the consts initialization is over.
 * If it's the first initialization (the persistent heap started from scratch)
 * we copy over the positional data that was in mconsts into pconsts.
 * In no-file mode we retain mconsts/mconst_bindings/name hashes in case the
 * process later opens a persistent heap via sk_open_persistent_heap().
 */
/*****************************************************************************/

void sk_persist_consts(void) {
  if ((*pconsts) == NULL) {
    sk_global_lock();
    size_t pos_count = 0;
    for (size_t i = 0; i < mconsts_count; i++) {
      if (mconst_has_name == NULL || !mconst_has_name[i]) {
        pos_count++;
      }
    }
    *pconsts = (void**)sk_palloc(pos_count * sizeof(void*));
    size_t pos_idx = 0;
    for (size_t i = 0; i < mconsts_count; i++) {
      if (mconst_has_name == NULL || !mconst_has_name[i]) {
        (*pconsts)[pos_idx++] = mconsts[i];
      }
    }
#ifdef SKIP64
    sk_set_pconsts_len(pos_count);
#endif
    pconsts_count = pos_count;
    if (!sk_is_nofile_mode()) {
      sk_free_mconsts();
    }
    sk_global_unlock();
  }
#ifdef SKIP64
  sk_finish_persistent_init();
#endif
}

#ifdef SKIP64
/*****************************************************************************/
/* Rebinds startup constants after a deferred switch from anonymous mode to a
 * persistent mapping (`sk_open_persistent_heap`). Supports both positional
 * constants (`*pconsts`) and name-keyed constants (`const_tab`), including
 * cross-binary hot reload semantics.
 */
/*****************************************************************************/

void sk_rebind_consts_for_persistent_heap(int is_create) {
  if (mconsts == NULL || mconsts_count == 0) {
    if (is_create) {
      if ((*pconsts) == NULL) {
        sk_global_lock();
        *pconsts = (void**)sk_palloc(0);
        sk_set_pconsts_len(0);
        sk_global_unlock();
      }
      pconsts_count = 0;
      sk_free_mconsts();
      return;
    }
    sk_global_lock();
    size_t plen = sk_get_pconsts_len();
    if (plen != 0 && !sk_is_cross_binary_reload() && !unsafe_new_const_mode) {
      sk_global_unlock();
      sk_abort_persistent_init();
      fprintf(stderr,
              "Error: persistent mapping constants count mismatch "
              "(file has %zu, process has 0)\n",
              plen);
      exit(ERROR_MAPPING_MEMORY);
    }
    sk_free_mconsts();
    sk_global_unlock();
    return;
  }

  size_t pos_count = 0;
  for (size_t i = 0; i < mconsts_count; i++) {
    if (!mconst_has_name[i]) pos_count++;
  }

  if (is_create) {
    sk_global_lock();
    *pconsts = (void**)sk_palloc(pos_count * sizeof(void*));
    sk_set_pconsts_len(pos_count);
    sk_ro_fwd_t ro_fwd = {NULL, 0, 0};
    size_t pos_idx = 0;
    for (size_t i = 0; i < mconsts_count; i++) {
      void* new_ptr = sk_intern_shared_with_ro_fwd(mconsts[i], &ro_fwd);
      if (mconst_has_name[i]) {
        sk_const_tab_put(mconst_hash_lo[i], mconst_hash_hi[i], new_ptr);
      } else {
        (*pconsts)[pos_idx++] = new_ptr;
      }
      mconsts[i] = new_ptr;
    }
    for (size_t b = 0; b < mconst_bindings_count; b++) {
      void* rebound = mconsts[mconst_bindings[b].mconst_idx];
      if (rebound != NULL) {
        *(mconst_bindings[b].slot) = rebound;
      }
    }
    sk_ro_fwd_free(&ro_fwd);
    pconsts_count = pos_count;
    sk_free_mconsts();
    sk_global_unlock();
    return;
  }

  sk_global_lock();
  size_t plen = sk_get_pconsts_len();
  int reload_mode = sk_is_cross_binary_reload();
  uint32_t cur_build = sk_current_build_hash();

  if (pos_count > 0 && (*pconsts) == NULL && !reload_mode) {
    sk_global_unlock();
    sk_abort_persistent_init();
    fprintf(stderr, "Error: persistent mapping is missing constants table\n");
    exit(ERROR_MAPPING_MEMORY);
  }

  if (!reload_mode && !unsafe_new_const_mode && plen != pos_count) {
    sk_global_unlock();
    sk_abort_persistent_init();
    fprintf(stderr,
            "Error: persistent mapping constants count mismatch "
            "(file has %zu, process has %zu)\n",
            plen, pos_count);
    exit(ERROR_MAPPING_MEMORY);
  }

  // Pass 1: validate every constant before mutating any global slot or
  // persistent table so a diverging constant never leaves half-rebound state.
  if (!unsafe_new_const_mode) {
    size_t pos_idx = 0;
    for (size_t i = 0; i < mconsts_count; i++) {
      if (mconst_has_name[i]) {
        int found = 0;
        uint32_t existing_writer = 0;
        void* existing = sk_const_tab_lookup_with_writer(
            mconst_hash_lo[i], mconst_hash_hi[i], &found, &existing_writer);
        if (found && SKIP_isEq(existing, mconsts[i]) != 0) {
          int stale_writer = (existing_writer != 0 && cur_build != 0 &&
                              existing_writer != cur_build);
          if (!reload_mode && !stale_writer) {
            sk_global_unlock();
            sk_abort_persistent_init();
            fprintf(stderr,
                    "Cannot have a changing constant in persistent mode\n");
            exit(ERROR_CHANGING_CONST);
          }
        }
      } else {
        if (pos_idx < plen && (*pconsts) != NULL) {
          void* pcst = (*pconsts)[pos_idx];
          if (SKIP_isEq(pcst, mconsts[i]) != 0 && !reload_mode) {
            sk_global_unlock();
            sk_abort_persistent_init();
            fprintf(stderr,
                    "Cannot have a changing constant in persistent mode\n");
            exit(ERROR_CHANGING_CONST);
          }
        } else if (!reload_mode) {
          sk_global_unlock();
          sk_abort_persistent_init();
          fprintf(stderr,
                  "Cannot have an out-of-bounds constant in persistent mode\n");
          exit(ERROR_CHANGING_CONST);
        }
        pos_idx++;
      }
    }
  }

  // Collect any process-local divergent constants to register AFTER releasing
  // sk_global_lock() (respecting lock ordering with sk_divergent_mutex).
  void** pending_divergent = NULL;
  size_t pending_div_len = 0;
  size_t pending_div_cap = 0;

  sk_ro_fwd_t ro_fwd = {NULL, 0, 0};
  size_t pos_idx = 0;
  for (size_t i = 0; i < mconsts_count; i++) {
    void* rebound = NULL;
    if (mconst_has_name[i]) {
      int found = 0;
      uint32_t existing_writer = 0;
      void* existing = sk_const_tab_lookup_with_writer(
          mconst_hash_lo[i], mconst_hash_hi[i], &found, &existing_writer);
      if (found) {
        if (SKIP_isEq(existing, mconsts[i]) == 0) {
          rebound = existing;
        } else {
          int stale_writer = (existing_writer != 0 && cur_build != 0 &&
                              existing_writer != cur_build);
          void* icst = sk_intern_shared_with_ro_fwd(mconsts[i], &ro_fwd);
          if ((reload_mode == 2 || stale_writer) &&
              sk_has_exclusive_data_lock()) {
            sk_const_tab_put(mconst_hash_lo[i], mconst_hash_hi[i], icst);
            sk_free_root(existing);
          } else {
            if (pending_div_len == pending_div_cap) {
              size_t ncap = pending_div_cap == 0 ? 16 : pending_div_cap * 2;
              void** narr =
                  (void**)realloc(pending_divergent, ncap * sizeof(void*));
              if (narr != NULL) {
                pending_divergent = narr;
                pending_div_cap = ncap;
              }
            }
            if (pending_div_len < pending_div_cap) {
              pending_divergent[pending_div_len++] = icst;
            }
          }
          rebound = icst;
        }
      } else {
        void* icst = sk_intern_shared_with_ro_fwd(mconsts[i], &ro_fwd);
        sk_const_tab_put(mconst_hash_lo[i], mconst_hash_hi[i], icst);
        rebound = icst;
      }
    } else {
      if (pos_idx < plen && (*pconsts) != NULL) {
        void* pcst = (*pconsts)[pos_idx];
        if (SKIP_isEq(pcst, mconsts[i]) == 0) {
          rebound = pcst;
        } else if (unsafe_new_const_mode && !reload_mode) {
          rebound = NULL;  // leave slot pointing to process-local value
        } else {
          void* icst = sk_intern_shared_with_ro_fwd(mconsts[i], &ro_fwd);
          if (reload_mode == 2 && sk_has_exclusive_data_lock()) {
            sk_invalidate_reload_journal();
            if ((*pconsts)[pos_idx] != NULL) {
              sk_free_root((*pconsts)[pos_idx]);
            }
            (*pconsts)[pos_idx] = icst;
          } else {
            if (pending_div_len == pending_div_cap) {
              size_t ncap = pending_div_cap == 0 ? 16 : pending_div_cap * 2;
              void** narr =
                  (void**)realloc(pending_divergent, ncap * sizeof(void*));
              if (narr != NULL) {
                pending_divergent = narr;
                pending_div_cap = ncap;
              }
            }
            if (pending_div_len < pending_div_cap) {
              pending_divergent[pending_div_len++] = icst;
            }
          }
          rebound = icst;
        }
      } else {
        void* icst = sk_intern_shared_with_ro_fwd(mconsts[i], &ro_fwd);
        if (reload_mode == 2 && sk_has_exclusive_data_lock()) {
          sk_invalidate_reload_journal();
          size_t new_len = pos_idx + 1;
          void** old_arr = *pconsts;
          void** new_arr = (void**)sk_palloc(new_len * sizeof(void*));
          if (plen > 0 && old_arr != NULL) {
            memcpy(new_arr, old_arr, plen * sizeof(void*));
          }
          if (pos_idx > plen) {
            memset(new_arr + plen, 0, (pos_idx - plen) * sizeof(void*));
          }
          new_arr[pos_idx] = icst;
          *pconsts = new_arr;
          sk_set_pconsts_len(new_len);
          if (old_arr != NULL) {
            sk_pfree_size(old_arr, plen * sizeof(void*));
          }
          plen = new_len;
        } else {
          if (pending_div_len == pending_div_cap) {
            size_t ncap = pending_div_cap == 0 ? 16 : pending_div_cap * 2;
            void** narr =
                (void**)realloc(pending_divergent, ncap * sizeof(void*));
            if (narr != NULL) {
              pending_divergent = narr;
              pending_div_cap = ncap;
            }
          }
          if (pending_div_len < pending_div_cap) {
            pending_divergent[pending_div_len++] = icst;
          }
        }
        rebound = icst;
      }
      pos_idx++;
    }

    mconsts[i] = rebound;
  }

  for (size_t b = 0; b < mconst_bindings_count; b++) {
    void* rebound = mconsts[mconst_bindings[b].mconst_idx];
    if (rebound != NULL) {
      *(mconst_bindings[b].slot) = rebound;
    }
  }

  sk_ro_fwd_free(&ro_fwd);
  pconsts_count = pos_count;
  sk_free_mconsts();
  sk_global_unlock();

  for (size_t i = 0; i < pending_div_len; i++) {
    sk_track_divergent_const(pending_divergent[i]);
  }
  free(pending_divergent);
}

char* sk_new_named_const_slot(char* cst, void** slot, uint64_t name_hash_lo,
                              uint64_t name_hash_hi) {
  if (sk_is_nofile_mode()) {
    return sk_record_mconst(cst, slot, 1, name_hash_lo, name_hash_hi);
  }

  sk_global_lock();
  int found = 0;
  uint32_t existing_writer = 0;
  void* existing = sk_const_tab_lookup_with_writer(name_hash_lo, name_hash_hi,
                                                   &found, &existing_writer);
  if (found) {
    if (SKIP_isEq(existing, cst) == 0) {
      sk_global_unlock();
      return (char*)existing;
    }
    uint32_t cur_build = sk_current_build_hash();
    int stale_writer = (existing_writer != 0 && cur_build != 0 &&
                        existing_writer != cur_build);
    if (!sk_is_cross_binary_reload() && !stale_writer &&
        !unsafe_new_const_mode) {
      sk_global_unlock();
      fprintf(stderr, "Cannot have a changing constant in persistent mode\n");
      SKIP_throw_cruntime(ERROR_CHANGING_CONST);
    }
    char* icst = SKIP_intern_shared(cst);
    int track_divergent = 0;
    // Only replace the shared table entry and free `existing` when we already
    // hold LOCK_EX on the data file (never promote LOCK_SH -> LOCK_EX|LOCK_NB,
    // which drops LOCK_SH on EAGAIN).
    if ((sk_is_cross_binary_reload() == 2 || stale_writer) &&
        sk_has_exclusive_data_lock()) {
      sk_const_tab_put(name_hash_lo, name_hash_hi, icst);
      sk_free_root(existing);
    } else {
      // Concurrent binary (mode 1) or caller no longer holding LOCK_EX: keep
      // `existing` intact for other processes and release our process-local
      // ref on exit so state.db does not leak if nothing persisted a ref.
      track_divergent = 1;
    }
    sk_global_unlock();
    if (track_divergent) {
      sk_track_divergent_const(icst);
    }
    return icst;
  }

  char* pcst = SKIP_intern_shared(cst);
  sk_const_tab_put(name_hash_lo, name_hash_hi, pcst);
  sk_global_unlock();
  return pcst;
}

char* sk_new_named_const(char* cst, uint64_t name_hash_lo,
                         uint64_t name_hash_hi) {
  return sk_new_named_const_slot(cst, NULL, name_hash_lo, name_hash_hi);
}
#endif
