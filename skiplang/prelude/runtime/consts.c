/*****************************************************************************/
/* File dealing with constants initialization.
 *
 * During the initialization phase, an array keeping track of all constants
 * is allocated with malloc. Until we know how many constants there are.
 * We then transfer the array into a persistent array.
 *
 * For all the subsequent process initializations (the ones that start from an
 * existing file), we check if the constant has changed, if it hasn't we keep
 * the data that was in the persistent heap.
 * If not, we update the array with the new interned value (and free the old
 * one).
 */
/*****************************************************************************/
#include <stdio.h>
#include <stdlib.h>

#include "runtime.h"

#define MCONSTS_INIT_SIZE 1024

// pconsts = persistent consts (the array is in the persistent heap).
extern void*** pconsts;
size_t pconsts_count = 0;

// mconsts = malloced consts (the array is allocated with malloc).
void** mconsts = NULL;
size_t mconsts_count = 0;
size_t mconsts_size = 0;

int unsafe_new_const_mode = 0;

void SKIP_unsafe_enable_new_const_mode() {
  unsafe_new_const_mode = 1;
}

void SKIP_unsafe_disable_new_const_mode() {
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

char* sk_new_const(char* cst) {
  if ((*pconsts) != NULL) {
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

  if (mconsts == NULL) {
    mconsts = (void**)sk_malloc(MCONSTS_INIT_SIZE * sizeof(void*));
    mconsts_size = MCONSTS_INIT_SIZE;
  }

  if (mconsts_count >= mconsts_size) {
    size_t new_size = mconsts_size * 2;
    void** new_mconsts = (void**)sk_malloc(new_size * sizeof(void*));
    memcpy(new_mconsts, mconsts, mconsts_size * sizeof(void*));
    sk_free_size(mconsts, mconsts_size * sizeof(void*));
    mconsts = new_mconsts;
    mconsts_size = new_size;
  }

  sk_global_lock();
  char* pcst = SKIP_intern_shared(cst);
  mconsts[mconsts_count] = pcst;
  mconsts_count++;
  sk_global_unlock();

  return pcst;
}

/*****************************************************************************/
/* Called after the consts initialization is over.
 * If it's the first initialization (the persistent heap started from scratch)
 * we copy over the data that was in mconsts into pconsts.
 * Otherwise, we do nothing.
 */
/*****************************************************************************/

void sk_persist_consts() {
  if ((*pconsts) == NULL) {
    sk_global_lock();
    *pconsts = (void**)sk_palloc(mconsts_count * sizeof(void*));
    if (mconsts_count > 0 && mconsts != NULL) {
      memcpy(*pconsts, mconsts, mconsts_count * sizeof(void*));
    }
#ifdef SKIP64
    sk_set_pconsts_len(mconsts_count);
#endif
    if (mconsts != NULL) {
      sk_free_size(mconsts, mconsts_size * sizeof(void*));
      mconsts = NULL;
      mconsts_size = 0;
    }
    sk_global_unlock();
  }
#ifdef SKIP64
  sk_finish_persistent_init();
#endif
}

#ifdef SKIP64
char* sk_new_named_const(char* cst, uint64_t name_hash_lo,
                         uint64_t name_hash_hi) {
  if (sk_is_nofile_mode()) {
    return sk_new_const(cst);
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
#endif
