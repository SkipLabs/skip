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
 *
 * In no-file (anonymous) mode we also record the address of each LLVM global
 * slot holding a constant pointer (`mconst_slots`) so that a deferred call to
 * `sk_open_persistent_heap` can rebind all constant globals to the persistent
 * mapping without re-running constant initializers.
 */
/*****************************************************************************/
#include <stdio.h>
#include <stdlib.h>

#include "runtime.h"

#define MCONSTS_INIT_SIZE 1024

// pconsts = persistent consts (the array is in the persistent heap).
extern void*** pconsts;
extern size_t* pconsts_len;
size_t pconsts_count = 0;

// mconsts = malloced consts (the array is allocated with malloc).
void** mconsts = NULL;
void*** mconst_slots = NULL;
size_t mconsts_count = 0;
size_t mconsts_size = 0;

int unsafe_new_const_mode = 0;

void SKIP_unsafe_enable_new_const_mode(void) {
  unsafe_new_const_mode = 1;
}

void SKIP_unsafe_disable_new_const_mode(void) {
  unsafe_new_const_mode = 0;
}

static char* sk_new_const_slot(char* cst, void** slot) {
  if ((*pconsts) != NULL) {
    if (pconsts_len != NULL && pconsts_count >= *pconsts_len) {
      fprintf(stderr,
              "Error: persistent mapping constants count mismatch "
              "(file has %zu)\n",
              *pconsts_len);
      exit(ERROR_MAPPING_MEMORY);
    }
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
    mconst_slots = (void***)sk_malloc(MCONSTS_INIT_SIZE * sizeof(void**));
    memset(mconst_slots, 0, MCONSTS_INIT_SIZE * sizeof(void**));
    mconsts_size = MCONSTS_INIT_SIZE;
  }

  if (mconsts_count >= mconsts_size) {
    size_t new_size = mconsts_size * 2;
    void** new_mconsts = (void**)sk_malloc(new_size * sizeof(void*));
    void*** new_slots = (void***)sk_malloc(new_size * sizeof(void**));
    memcpy(new_mconsts, mconsts, mconsts_size * sizeof(void*));
    memcpy(new_slots, mconst_slots, mconsts_size * sizeof(void**));
    memset(new_slots + mconsts_size, 0,
           (new_size - mconsts_size) * sizeof(void**));
    sk_free_size(mconsts, mconsts_size * sizeof(void*));
    sk_free_size(mconst_slots, mconsts_size * sizeof(void**));
    mconsts = new_mconsts;
    mconst_slots = new_slots;
    mconsts_size = new_size;
  }

  sk_global_lock();
  char* pcst = SKIP_intern_shared(cst);
  mconsts[mconsts_count] = pcst;
  mconst_slots[mconsts_count] = slot;
  mconsts_count++;
  sk_global_unlock();

  return pcst;
}

char* sk_new_const(char* cst) {
  return sk_new_const_slot(cst, NULL);
}

void* SKIP_intern_const(void* obj, void** slot) {
  return sk_new_const_slot((char*)obj, slot);
}

void SKIP_register_const_slot(void** slot) {
  if (mconst_slots == NULL || slot == NULL) return;
  void* val = *slot;
  for (size_t i = mconsts_count; i > 0; i--) {
    if (mconst_slots[i - 1] == NULL && mconsts[i - 1] == val) {
      mconst_slots[i - 1] = slot;
      return;
    }
  }
}

static void sk_free_mconsts(void) {
  if (mconsts != NULL) {
    sk_free_size(mconsts, mconsts_size * sizeof(void*));
    mconsts = NULL;
  }
  if (mconst_slots != NULL) {
    sk_free_size(mconst_slots, mconsts_size * sizeof(void**));
    mconst_slots = NULL;
  }
  mconsts_count = 0;
  mconsts_size = 0;
}

/*****************************************************************************/
/* Called after the consts initialization is over.
 * If it's the first initialization (the persistent heap started from scratch)
 * we copy over the data that was in mconsts into pconsts.
 * In no-file mode we retain mconsts/mconst_slots in case the process later
 * opens a persistent heap via sk_open_persistent_heap().
 */
/*****************************************************************************/

void sk_persist_consts(void) {
  if ((*pconsts) != NULL) return;
  sk_global_lock();
  *pconsts = (void**)sk_palloc(mconsts_count * sizeof(void*));
  if (pconsts_len != NULL) {
    *pconsts_len = mconsts_count;
  }
  if (mconsts_count > 0) {
    memcpy(*pconsts, mconsts, mconsts_count * sizeof(void*));
  }
  if (!sk_is_nofile_mode()) {
    sk_free_mconsts();
  }
  sk_global_unlock();
}

/*****************************************************************************/
/* Rebinds startup constants after a deferred switch from anonymous mode to a
 * persistent mapping (`sk_open_persistent_heap`).
 */
/*****************************************************************************/

void sk_rebind_consts_for_persistent_heap(int is_create) {
  if (mconsts == NULL) {
    if (is_create) {
      if ((*pconsts) == NULL) {
        sk_global_lock();
        *pconsts = (void**)sk_palloc(0);
        if (pconsts_len != NULL) {
          *pconsts_len = 0;
        }
        sk_global_unlock();
      }
      return;
    }
    sk_global_lock();
    if (pconsts_len != NULL && *pconsts_len != 0) {
      size_t expected = *pconsts_len;
      sk_global_unlock();
      fprintf(stderr,
              "Error: persistent mapping constants count mismatch "
              "(file has %zu, process has 0)\n",
              expected);
      exit(ERROR_MAPPING_MEMORY);
    }
    sk_global_unlock();
    return;
  }

  if (is_create) {
    sk_global_lock();
    *pconsts = (void**)sk_palloc(mconsts_count * sizeof(void*));
    if (pconsts_len != NULL) {
      *pconsts_len = mconsts_count;
    }
    sk_ro_fwd_t ro_fwd = {NULL, 0, 0};
    for (size_t i = 0; i < mconsts_count; i++) {
      void* new_ptr = sk_intern_shared_with_ro_fwd(mconsts[i], &ro_fwd);
      (*pconsts)[i] = new_ptr;
      if (mconst_slots != NULL && mconst_slots[i] != NULL) {
        *(mconst_slots[i]) = new_ptr;
      }
    }
    sk_ro_fwd_free(&ro_fwd);
    sk_free_mconsts();
    sk_global_unlock();
    return;
  }

  sk_global_lock();
  if ((*pconsts) == NULL) {
    if (mconsts_count > 0) {
      sk_global_unlock();
      fprintf(stderr, "Error: persistent mapping is missing constants table\n");
      exit(ERROR_MAPPING_MEMORY);
    }
    sk_free_mconsts();
    sk_global_unlock();
    return;
  }

  if (pconsts_len != NULL && *pconsts_len != mconsts_count) {
    size_t expected = *pconsts_len;
    sk_global_unlock();
    fprintf(stderr,
            "Error: persistent mapping constants count mismatch "
            "(file has %zu, process has %zu)\n",
            expected, mconsts_count);
    exit(ERROR_MAPPING_MEMORY);
  }

  // Pass 1: validate every constant before mutating any global slot so a
  // diverging constant never leaves half-rebound state.
  if (!unsafe_new_const_mode) {
    for (size_t i = 0; i < mconsts_count; i++) {
      void* pcst = (*pconsts)[i];
      if (SKIP_isEq(pcst, mconsts[i]) != 0) {
        sk_global_unlock();
        fprintf(stderr, "Cannot have a changing constant in persistent mode\n");
        exit(ERROR_CHANGING_CONST);
      }
    }
  }

  // Pass 2: rebind all matching global slots atomically under sk_global_lock.
  for (size_t i = 0; i < mconsts_count; i++) {
    void* pcst = (*pconsts)[i];
    if (unsafe_new_const_mode && SKIP_isEq(pcst, mconsts[i]) != 0) {
      continue;
    }
    if (mconst_slots != NULL && mconst_slots[i] != NULL) {
      *(mconst_slots[i]) = pcst;
    }
  }
  pconsts_count = mconsts_count;
  sk_free_mconsts();
  sk_global_unlock();
}
