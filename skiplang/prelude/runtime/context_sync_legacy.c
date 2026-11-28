#include "runtime.h"

#ifdef SKIP64
// Legacy struct-returning context-sync entrypoints in their own object file so
// archive linking only pulls them in when a binary compiled with pre-#1389
// stage0 bootstrap IR references `SKIP_context_sync` /
// `SKIP_context_sync_no_lock`, without pulling in or conflicting with the new
// `SKIP_context_sync_v2` / `SKIP_context_sync_no_lock_v2` symbols.
// Remove after the next bootstrap bump.

sk_contexts_with_actions_t SKIP_context_sync_no_lock(
    uint64_t txTime, Contexts old_contexts, Context delta, char* synchronizer,
    uint32_t sync, char* lockF, Fork fork) {
  char* rtmp = NULL;
  Contexts contexts = sk_context_sync_prepare(txTime, old_contexts, delta,
                                              synchronizer, lockF, fork, &rtmp);
  sk_contexts_with_actions_t res =
      SKIP_check_fork_context(contexts, fork, rtmp);
  res.contexts =
      sk_context_sync_commit(contexts, old_contexts, res.contexts, sync);
  return res;
}

sk_contexts_with_actions_t SKIP_context_sync(uint64_t txTime,
                                             Contexts old_contexts,
                                             Context delta, char* synchronizer,
                                             uint32_t sync, char* lockF,
                                             Fork fork) {
  sk_global_lock();
  sk_contexts_with_actions_t new_root = SKIP_context_sync_no_lock(
      txTime, old_contexts, delta, synchronizer, sync, lockF, fork);
  sk_global_unlock();
  SKIP_call_after_unlock(synchronizer, delta);
  return new_root;
}
#endif
