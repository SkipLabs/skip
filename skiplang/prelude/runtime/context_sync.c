#include "runtime.h"

// Legacy stage0 bootstrap compatibility only (native 64-bit): compiled strictly
// as a standalone archive member (`context_sync.o`) in `libskip_runtime64.a`
// (excluded from `CFILES`, `libskip_runtime64_c_lto.o`, and Wasm32 bitcode so
// `Makefile` and `Skargo.toml` stay identical). Provide weak fallback
// definitions for `SKIP_resolve_context` and `SKIP_call_after_unlock` so
// `stage0` bootstrap binaries resolve to their strong Skip `@export`
// definitions while current binaries never pull this object. Remove this file
// after the next bootstrap bump.

#ifdef SKIP64
#include <stdlib.h>

__attribute__((weak)) Context SKIP_resolve_context(uint64_t txTime,
                                                   Context context, Context obj,
                                                   char* synchronizer,
                                                   char* lockedF) {
  (void)txTime;
  (void)context;
  (void)obj;
  (void)synchronizer;
  (void)lockedF;
  fprintf(stderr,
          "Internal error: legacy SKIP_resolve_context called without strong "
          "definition\n");
  abort();
}

__attribute__((weak)) void SKIP_call_after_unlock(char* synchronizer,
                                                  Context ctx) {
  (void)synchronizer;
  (void)ctx;
  fprintf(stderr,
          "Internal error: legacy SKIP_call_after_unlock called without strong "
          "definition\n");
  abort();
}

ContextsWithActions SKIP_check_fork_context_v2(Contexts, Fork, Context);
Contexts SKIP_contexts_with_actions_get_contexts(ContextsWithActions);
ContextsWithActions SKIP_contexts_with_actions_with_contexts(
    ContextsWithActions, Contexts);

static Contexts sk_context_sync_prepare(uint64_t txTime, Contexts old_contexts,
                                        Context delta, char* synchronizer,
                                        char* lockF, Fork fork,
                                        char** out_rtmp) {
  Contexts contexts = SKIP_contexts_get_unsafe();
  if (contexts == NULL) {
    fprintf(stderr, "Internal error: you forgot to initialize the context\n");
    SKIP_throw_cruntime(ERROR_CONTEXT_NOT_INITIALIZED);
  }
  Context root = SKIP_get_fork_context(contexts, fork);
  Context old_root = SKIP_get_fork_context(old_contexts, fork);

  if (root == delta || old_root == delta) {
    fprintf(stderr, "Internal error: tried to sync with the same context\n");
    SKIP_throw_cruntime(ERROR_SYNC_SAME_CONTEXT);
  }
  *out_rtmp = SKIP_resolve_context(txTime, root, delta, synchronizer, lockF);
  return contexts;
}

ContextsWithActions SKIP_context_sync_no_lock_v2(
    uint64_t txTime, Contexts old_contexts, Context delta, char* synchronizer,
    uint32_t sync, char* lockF, Fork fork) {
  char* rtmp = NULL;
  Contexts contexts = sk_context_sync_prepare(txTime, old_contexts, delta,
                                              synchronizer, lockF, fork, &rtmp);
  ContextsWithActions res = SKIP_check_fork_context_v2(contexts, fork, rtmp);
  Contexts new_contexts = sk_context_sync_commit(
      contexts, old_contexts, SKIP_contexts_with_actions_get_contexts(res),
      sync);
  return SKIP_contexts_with_actions_with_contexts(res, new_contexts);
}

ContextsWithActions SKIP_context_sync_v2(uint64_t txTime, Contexts old_contexts,
                                         Context delta, char* synchronizer,
                                         uint32_t sync, char* lockF,
                                         Fork fork) {
  sk_global_lock();
  ContextsWithActions new_root = SKIP_context_sync_no_lock_v2(
      txTime, old_contexts, delta, synchronizer, sync, lockF, fork);
  sk_global_unlock();
  SKIP_call_after_unlock(synchronizer, delta);
  return new_root;
}

#endif
