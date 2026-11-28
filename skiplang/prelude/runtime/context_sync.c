#include "runtime.h"

// Context-sync entrypoints live in their own object file so archive linking
// only pulls them (and their Skip `@export` dependencies
// `SKIP_check_fork_context_v2`, `SKIP_contexts_with_actions_get_contexts`,
// `SKIP_contexts_with_actions_with_contexts`) into binaries compiled against
// the current prelude, not into pre-#1389 stage0 bootstrap binaries.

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
