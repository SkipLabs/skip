#include "runtime.h"

// Context-sync entrypoints live in their own object file so archive linking
// only pulls them (and their Skip `@export` dependencies
// `SKIP_check_fork_context_v2`, `SKIP_contexts_with_actions_get_contexts`,
// `SKIP_contexts_with_actions_with_contexts`) into binaries compiled against
// the current prelude, not into pre-#1389 stage0 bootstrap binaries.

ContextsWithActions SKIP_context_sync_no_lock_v2(
    uint64_t txTime, Contexts old_contexts, Context delta, char* synchronizer,
    uint32_t sync, char* lockF, Fork fork) {
#ifdef SKIP32
  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[7];
    } body;
  } gcf;
  gcf.body.roots[0] = old_contexts;
  gcf.body.roots[1] = delta;
  gcf.body.roots[2] = synchronizer;
  gcf.body.roots[3] = lockF;
  gcf.body.roots[4] = fork;
  gcf.body.roots[5] = NULL;
  gcf.body.roots[6] = NULL;
  sk_runtime_gc_push_frame(&gcf.hdr, 7);
#endif
  char* rtmp = NULL;
  Contexts contexts = sk_context_sync_prepare(txTime, old_contexts, delta,
                                              synchronizer, lockF, fork, &rtmp);
#ifdef SKIP32
  gcf.body.roots[5] = rtmp;
#endif
  ContextsWithActions res = SKIP_check_fork_context_v2(contexts, fork, rtmp);
#ifdef SKIP32
  gcf.body.roots[6] = res;
#endif
  Contexts new_contexts = sk_context_sync_commit(
      contexts, old_contexts, SKIP_contexts_with_actions_get_contexts(res),
      sync);
  ContextsWithActions out =
      SKIP_contexts_with_actions_with_contexts(res, new_contexts);
#ifdef SKIP32
  sk_runtime_gc_pop_frame(&gcf.hdr);
#endif
  return out;
}

ContextsWithActions SKIP_context_sync_v2(uint64_t txTime, Contexts old_contexts,
                                         Context delta, char* synchronizer,
                                         uint32_t sync, char* lockF,
                                         Fork fork) {
#ifdef SKIP32
  union {
    sk_gc_frame_t hdr;
    struct {
      sk_gc_frame_t* prev;
      uint32_t count;
      uint32_t reserved;
      void* roots[3];
    } body;
  } gcf;
  gcf.body.roots[0] = synchronizer;
  gcf.body.roots[1] = delta;
  gcf.body.roots[2] = NULL;
  sk_runtime_gc_push_frame(&gcf.hdr, 3);
#endif
  sk_global_lock();
  ContextsWithActions new_root = SKIP_context_sync_no_lock_v2(
      txTime, old_contexts, delta, synchronizer, sync, lockF, fork);
#ifdef SKIP32
  gcf.body.roots[2] = new_root;
#endif
  sk_global_unlock();
  SKIP_call_after_unlock(synchronizer, delta);
#ifdef SKIP32
  sk_runtime_gc_pop_frame(&gcf.hdr);
#endif
  return new_root;
}
