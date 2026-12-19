// Kept in a separate archive member so bootstrap LLVM without the Skip-side
// worker bridge can link the core runtime without pulling in these references.
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include "runtime64_support.h"

extern "C" {
void* sk_parallel_map_evaluate(void*, int64_t, int64_t);
void* sk_parallel_map_results_create(int64_t);
void* sk_parallel_map_result_get(void*, int64_t);
void sk_parallel_map_result_set(void*, int64_t, void*);
void* SKIP_detach_Obstack(void);
void* SKIP_transfer_Obstack(void*, void*);
void SKIP_adopt_Obstack(void*);
void SKIP_release_Obstack(void*);
}

namespace {

constexpr int64_t kDefaultMaxWorkers = 8;
constexpr int64_t kHardMaxWorkers = 64;
constexpr int64_t kMaxBatchCount = 256;

thread_local int parallel_map_depth = 0;
// 1-based fork-local participant slot index (0 outside parallel_map).
thread_local int64_t parallel_map_worker_id = 0;

std::atomic<bool> g_pool_started{false};

struct MutexLock {
  pthread_mutex_t* mu;
  explicit MutexLock(pthread_mutex_t& m) : mu(&m) {
    pthread_mutex_lock(mu);
  }
  ~MutexLock() {
    pthread_mutex_unlock(mu);
  }
  MutexLock(const MutexLock&) = delete;
  MutexLock& operator=(const MutexLock&) = delete;
};

struct ChunkResult {
  int64_t start;
  int64_t end;
  void* results;
};

struct Participant {
  void* gc_heap = nullptr;
  void* arena = nullptr;
  void* merged_results = nullptr;
  std::vector<ChunkResult> chunks;
  std::exception_ptr error;
  bool used = false;

  ~Participant() {
    if (gc_heap != nullptr) SKIP_gc_worker_release(gc_heap);
    if (arena != nullptr) SKIP_release_Obstack(arena);
  }
};

struct ForkGroup {
  void* job = nullptr;
  int64_t count = 0;
  int64_t chunk_size = 1;
  int64_t max_participants = 1;
  int64_t first_helper_slot = 1;
  bool use_worker_gc = true;
  bool use_shadow_stack = false;
  const void* ancestors[SK_GC_MAX_ANCESTOR_HEAPS] = {};
  int ancestor_count = 0;

  std::atomic<int64_t> next_idx{0};
  std::atomic<int64_t> next_slot{1};
  std::atomic<bool> has_error{false};

  std::vector<Participant> slots;
  std::vector<std::pair<int64_t, int64_t>> initial_slices;

  // Protected by pool().mu.
  uint64_t fork_generation = 0;
  int64_t reserved_helpers = 0;
  int64_t reserved_claimed = 0;
  int64_t active_helpers = 0;
  bool closed = false;
  pthread_cond_t done_cv;

  ForkGroup() {
    pthread_cond_init(&done_cv, nullptr);
  }
  ~ForkGroup() {
    pthread_cond_destroy(&done_cv);
  }
};

struct PoolConfig {
  int64_t default_workers;
  int64_t cap_workers;
};

PoolConfig read_pool_config() {
  if (const char* env = getenv("SKSTORE_WORKERS")) {
    char* end = nullptr;
    long v = strtol(env, &end, 10);
    if (end != env && *end == '\0' && v >= 1 && v <= kHardMaxWorkers) {
      return {static_cast<int64_t>(v), static_cast<int64_t>(v)};
    }
  }
  long hw = 1;
#ifdef _SC_NPROCESSORS_ONLN
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  if (n > 1) hw = n;
#endif
  int64_t def = std::min<int64_t>(hw, kDefaultMaxWorkers);
  return {def, kHardMaxWorkers};
}

struct ChunkRootFrame {
  sk_gc_frame_t* prev;
  uint32_t count;
  uint32_t reserved;
  void* roots[kMaxBatchCount + 1];
};

void execute_slot_work(ForkGroup* fg, int64_t slot_idx, int64_t init_start,
                       int64_t init_end) {
  auto& slot = fg->slots[slot_idx];
  slot.used = true;

  // Root every completed chunk's result array so a GC (minor moving or major
  // mark-sweep) triggered during a later chunk keeps earlier chunks alive.
  // Only push a shadow-stack frame when the caller already uses shadow stacks;
  // binaries relying on conservative native stack scanning must keep
  // `sk_gc_stack_top == NULL`.
  ChunkRootFrame root_frame;
  root_frame.prev = nullptr;
  root_frame.count = 0;
  root_frame.reserved = 0;
  bool pushed_frame = false;
  if (fg->use_shadow_stack) {
    SKIP_gc_push_frame(reinterpret_cast<sk_gc_frame_t*>(&root_frame), 0);
    pushed_frame = true;
  }

  auto run_chunk = [&](int64_t s, int64_t e) {
    if (s >= e) return;
    void* res = sk_parallel_map_evaluate(fg->job, s, e);
    size_t idx = slot.chunks.size();
    slot.chunks.push_back({s, e, res});
    if (fg->use_worker_gc) {
      root_frame.roots[idx] = res;
      if (pushed_frame) {
        root_frame.count = static_cast<uint32_t>(idx + 1);
      }
    }
  };

  try {
    // Pre-reserve chunk storage before invoking `sk_parallel_map_evaluate` so
    // `slot.chunks.push_back` cannot throw `std::bad_alloc` after a worker has
    // returned outcomes owning detached telemetry handles.
    int64_t max_chunks =
        fg->count > 0 ? (fg->count + fg->chunk_size - 1) / fg->chunk_size : 0;
    if (max_chunks > kMaxBatchCount) max_chunks = kMaxBatchCount;
    if (max_chunks > 0) {
      slot.chunks.reserve(static_cast<size_t>(max_chunks));
    }
    if (init_start < init_end &&
        !fg->has_error.load(std::memory_order_acquire)) {
      run_chunk(init_start, init_end);
    }
    while (!fg->has_error.load(std::memory_order_acquire)) {
      int64_t s =
          fg->next_idx.fetch_add(fg->chunk_size, std::memory_order_acq_rel);
      if (s >= fg->count) break;
      int64_t e = std::min(s + fg->chunk_size, fg->count);
      run_chunk(s, e);
    }

    // Merge all chunks of this slot into a single result array inside the
    // worker heap so the parent calls `SKIP_gc_worker_transfer` /
    // `SKIP_transfer_Obstack` exactly once per detached heap.
    if (!slot.chunks.empty()) {
      if (slot.chunks.size() == 1) {
        slot.merged_results =
            pushed_frame ? root_frame.roots[0] : slot.chunks[0].results;
      } else {
        int64_t total = 0;
        for (const auto& c : slot.chunks) total += (c.end - c.start);
        size_t merged_slot = slot.chunks.size();
        void* merged = sk_parallel_map_results_create(total);
        if (fg->use_worker_gc) {
          root_frame.roots[merged_slot] = merged;
          if (pushed_frame) {
            root_frame.count = static_cast<uint32_t>(merged_slot + 1);
          }
        }
        int64_t dst = 0;
        for (size_t ci = 0; ci < slot.chunks.size(); ci++) {
          void* src_arr =
              pushed_frame ? root_frame.roots[ci] : slot.chunks[ci].results;
          void* dst_arr = pushed_frame ? root_frame.roots[merged_slot] : merged;
          int64_t len = slot.chunks[ci].end - slot.chunks[ci].start;
          for (int64_t k = 0; k < len; k++) {
            sk_parallel_map_result_set(dst_arr, dst++,
                                       sk_parallel_map_result_get(src_arr, k));
          }
        }
        slot.merged_results =
            pushed_frame ? root_frame.roots[merged_slot] : merged;
      }
    }
  } catch (...) {
    slot.error = std::current_exception();
    fg->has_error.store(true, std::memory_order_release);
  }

  if (pushed_frame) {
    SKIP_gc_pop_frame(reinterpret_cast<sk_gc_frame_t*>(&root_frame));
  } else if (fg->use_worker_gc) {
    // Keep `root_frame.roots` live on the native C stack through the end of
    // all chunks so conservative stack scanning roots earlier chunks when no
    // shadow stack is active.
    asm volatile("" : : "r"(root_frame.roots) : "memory");
  }
}

struct ThreadPool {
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
  pthread_t threads[kHardMaxWorkers] = {};
  int64_t thread_count = 0;
  std::vector<ForkGroup*> active_forks;
  int64_t idle_count = 0;
  int64_t pending_reserved = 0;
  bool shutdown = false;
  bool config_loaded = false;
  PoolConfig config = {1, kHardMaxWorkers};
};

// Immortal heap-allocated singleton: never runs ~ThreadPool() during exit(),
// avoiding UAF on `active_forks` if exit() runs while worker threads are alive.
// After `fork()`, `pool_atfork_child()` unlocks the inherited mutexes in
// reverse lock order (`g_pool_meta_mu` -> `p->mu`) and flags
// `g_pool_reset_pending` without allocating or re-initializing locked/waited
// POSIX primitives; the child lazily constructs a fresh `ThreadPool` under
// `g_pool_meta_mu` on its next `pool()` access.
pthread_mutex_t g_pool_meta_mu = PTHREAD_MUTEX_INITIALIZER;
std::atomic<ThreadPool*> g_pool_ptr{nullptr};
std::atomic<bool> g_pool_reset_pending{false};
std::atomic<uint64_t> g_fork_generation{0};
pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;

void pool_atfork_prepare() {
  pthread_mutex_lock(&g_pool_meta_mu);
  ThreadPool* ptr = g_pool_ptr.load(std::memory_order_acquire);
  if (ptr != nullptr && !g_pool_reset_pending.load(std::memory_order_acquire)) {
    pthread_mutex_lock(&ptr->mu);
  }
}

void pool_atfork_parent() {
  ThreadPool* ptr = g_pool_ptr.load(std::memory_order_acquire);
  if (ptr != nullptr && !g_pool_reset_pending.load(std::memory_order_acquire)) {
    pthread_mutex_unlock(&ptr->mu);
  }
  pthread_mutex_unlock(&g_pool_meta_mu);
}

void pool_atfork_child() {
  // Worker threads do not survive `fork()`. Unlock the inherited mutexes
  // cleanly in reverse lock order (no UB re-initializing locked primitives or
  // a condvar with vanished waiters) and defer constructing a clean ThreadPool
  // until the child next uses it.
  ThreadPool* ptr = g_pool_ptr.load(std::memory_order_acquire);
  if (ptr != nullptr && !g_pool_reset_pending.load(std::memory_order_acquire)) {
    pthread_mutex_unlock(&ptr->mu);
  }
  g_pool_reset_pending.store(true, std::memory_order_release);
  g_fork_generation.fetch_add(1, std::memory_order_release);
  g_pool_started.store(false, std::memory_order_release);
  pthread_mutex_unlock(&g_pool_meta_mu);
}

void pool_shutdown() {
  if (pthread_mutex_trylock(&g_pool_meta_mu) != 0) {
    return;
  }
  ThreadPool* ptr = g_pool_ptr.load(std::memory_order_acquire);
  if (ptr == nullptr || g_pool_reset_pending.load(std::memory_order_acquire)) {
    pthread_mutex_unlock(&g_pool_meta_mu);
    return;
  }
  ThreadPool& p = *ptr;
  if (pthread_mutex_trylock(&p.mu) != 0) {
    // A parallel call is active during `exit()` (e.g., OOM/abort); skip
    // joining to avoid deadlocking and let process teardown reap threads.
    pthread_mutex_unlock(&g_pool_meta_mu);
    return;
  }
  if (!p.active_forks.empty()) {
    pthread_mutex_unlock(&p.mu);
    pthread_mutex_unlock(&g_pool_meta_mu);
    return;
  }
  p.shutdown = true;
  int64_t n = p.thread_count;
  pthread_t to_join[kHardMaxWorkers];
  for (int64_t i = 0; i < n; i++) {
    to_join[i] = p.threads[i];
  }
  p.thread_count = 0;
  if (n > 0) {
    pthread_cond_broadcast(&p.cv);
  }
  pthread_mutex_unlock(&p.mu);
  pthread_mutex_unlock(&g_pool_meta_mu);

  for (int64_t i = 0; i < n; i++) {
    (void)pthread_join(to_join[i], nullptr);
  }
}

void pool_init_once() {
  g_pool_ptr.store(new ThreadPool(), std::memory_order_release);
  (void)pthread_atfork(pool_atfork_prepare, pool_atfork_parent,
                       pool_atfork_child);
  (void)atexit(pool_shutdown);
}

ThreadPool& pool() {
  pthread_once(&g_pool_once, pool_init_once);
  if (__builtin_expect(g_pool_reset_pending.load(std::memory_order_acquire),
                       0)) {
    MutexLock meta_lock(g_pool_meta_mu);
    if (g_pool_reset_pending.load(std::memory_order_relaxed)) {
      ThreadPool* old = g_pool_ptr.load(std::memory_order_relaxed);
      ThreadPool* fresh = new ThreadPool();
      if (old != nullptr && old->config_loaded) {
        fresh->config = old->config;
        fresh->config_loaded = true;
      }
      g_pool_ptr.store(fresh, std::memory_order_release);
      g_pool_reset_pending.store(false, std::memory_order_release);
    }
  }
  return *g_pool_ptr.load(std::memory_order_acquire);
}

ForkGroup* pick_fork_locked(ThreadPool& p, int64_t* out_slot) {
  // Prefer the most recent (innermost) active fork so nested parallelism
  // completes promptly.
  for (size_t i = p.active_forks.size(); i > 0; i--) {
    ForkGroup* fg = p.active_forks[i - 1];
    if (fg->closed) continue;
    // 1. Always drain reserved slots first so `wait_and_unregister` makes
    // guaranteed progress even if `has_error` was set concurrently.
    if (fg->reserved_claimed < fg->reserved_helpers) {
      *out_slot = fg->first_helper_slot + fg->reserved_claimed;
      fg->reserved_claimed++;
      p.pending_reserved--;
      fg->active_helpers++;
      return fg;
    }
    if (fg->has_error.load(std::memory_order_acquire)) continue;
    // 2. Otherwise opportunistically join if unclaimed work and a slot remain.
    if (fg->next_idx.load(std::memory_order_acquire) < fg->count) {
      int64_t s = fg->next_slot.load(std::memory_order_relaxed);
      if (s < fg->max_participants &&
          fg->next_slot.compare_exchange_strong(s, s + 1,
                                                std::memory_order_acq_rel)) {
        *out_slot = s;
        fg->active_helpers++;
        return fg;
      }
    }
  }
  return nullptr;
}

struct WorkerScopeGuard {
  int prev_depth;
  int64_t prev_id;

  explicit WorkerScopeGuard(int64_t slot_idx)
      : prev_depth(parallel_map_depth), prev_id(parallel_map_worker_id) {
    parallel_map_depth = prev_depth + 1;
    // Fork-local 1-based participant slot ID (1..max_participants).
    parallel_map_worker_id = slot_idx + 1;
  }
  ~WorkerScopeGuard() {
    sk_gc_set_ancestor_heaps(nullptr, 0);
    parallel_map_depth = prev_depth;
    parallel_map_worker_id = prev_id;
  }
  WorkerScopeGuard(const WorkerScopeGuard&) = delete;
  WorkerScopeGuard& operator=(const WorkerScopeGuard&) = delete;
};

void run_helper(ForkGroup* fg, int64_t slot_idx) {
  WorkerScopeGuard scope(slot_idx);

  bool worker_enabled = false;
  auto& slot = fg->slots[slot_idx];
  try {
    if (fg->use_worker_gc) {
      sk_gc_set_ancestor_heaps(fg->ancestors, fg->ancestor_count);
      SKIP_gc_worker_enable();
    } else {
      sk_gc_set_ancestor_heaps(nullptr, 0);
      SKIP_new_Obstack();
    }
    worker_enabled = true;

    const auto& init_slice = fg->initial_slices[slot_idx];
    execute_slot_work(fg, slot_idx, init_slice.first, init_slice.second);
  } catch (...) {
    if (!slot.error) {
      slot.error = std::current_exception();
      fg->has_error.store(true, std::memory_order_release);
    }
  }

  // If a `fork()` happened during this worker callback and the child returned
  // instead of exec/_exit, terminate immediately before detaching or returning
  // to the abandoned pre-fork ThreadPool (avoiding UAF / double-free / hang).
  if (g_fork_generation.load(std::memory_order_acquire) !=
      fg->fork_generation) {
    _exit(ERROR_CONTEXT_CHECK);
  }

  if (worker_enabled) {
    try {
      if (fg->use_worker_gc) {
        slot.gc_heap = SKIP_gc_worker_detach();
      } else {
        slot.arena = SKIP_detach_Obstack();
      }
    } catch (...) {
      if (!slot.error) {
        slot.error = std::current_exception();
        fg->has_error.store(true, std::memory_order_release);
      }
    }
    // Clear this worker thread's thread-local active trace ring so no stale
    // pointers outlive the detached worker heap/arena across pooled runs.
    skip::stacktrace::clearActiveTracesInRange(
        reinterpret_cast<const void*>(uintptr_t{0}),
        reinterpret_cast<const void*>(UINTPTR_MAX));
  }
}

void* worker_thread_main(void* arg) {
  ThreadPool& p = *static_cast<ThreadPool*>(arg);
  const uint64_t gen = g_fork_generation.load(std::memory_order_acquire);
  // Caller already incremented `idle_count` for this thread before spawning.
  pthread_mutex_lock(&p.mu);
  for (;;) {
    ForkGroup* fg = nullptr;
    int64_t slot_idx = -1;
    while (!p.shutdown) {
      fg = pick_fork_locked(p, &slot_idx);
      if (fg != nullptr) break;
      pthread_cond_wait(&p.cv, &p.mu);
    }
    if (fg == nullptr) {
      p.idle_count--;
      break;
    }
    p.idle_count--;
    pthread_mutex_unlock(&p.mu);

    run_helper(fg, slot_idx);

    if (g_fork_generation.load(std::memory_order_acquire) != gen) {
      _exit(ERROR_CONTEXT_CHECK);
    }

    pthread_mutex_lock(&p.mu);
    fg->active_helpers--;
    if (fg->active_helpers == 0 &&
        fg->reserved_claimed == fg->reserved_helpers) {
      pthread_cond_signal(&fg->done_cv);
    }
    p.idle_count++;
  }
  pthread_mutex_unlock(&p.mu);
  return nullptr;
}

void ensure_threads_locked(ThreadPool& p, int64_t needed_helpers) {
  if (needed_helpers <= p.thread_count) return;
  if (needed_helpers > kHardMaxWorkers) needed_helpers = kHardMaxWorkers;
  int64_t to_spawn = needed_helpers - p.thread_count;
  // Count newly spawned threads as idle immediately under `p.mu` so the
  // first fork can reserve slices for them without spinning or flaking.
  p.idle_count += to_spawn;
  for (int64_t i = 0; i < to_spawn; i++) {
    int rc = pthread_create(&p.threads[p.thread_count], nullptr,
                            worker_thread_main, &p);
    if (rc != 0) {
      p.idle_count -= (to_spawn - i);
      break;
    }
    p.thread_count++;
    g_pool_started.store(true, std::memory_order_release);
  }
}

int64_t resolve_workers(int64_t requested, int64_t count) {
  ThreadPool& p = pool();
  PoolConfig cfg;
  {
    MutexLock lock(p.mu);
    if (p.shutdown) return 1;
    if (!p.config_loaded) {
      p.config = read_pool_config();
      p.config_loaded = true;
    }
    cfg = p.config;
  }

  int64_t w = requested == 0 ? cfg.default_workers : requested;
  w = std::min(w, cfg.cap_workers);
  w = std::min(w, count);
  return w;
}

bool submit_fork(ForkGroup* fg, int64_t needed_helpers, bool caller_runs_slot0,
                 int64_t init_chunk) {
  ThreadPool& p = pool();
  MutexLock lock(p.mu);
  if (p.shutdown) return false;
  ensure_threads_locked(p, needed_helpers);

  if (!caller_runs_slot0 && p.thread_count == 0) {
    // All pthread_create calls failed on a top-level fork: fall back to serial
    // evaluation on the caller thread instead of returning uncomputed NULLs.
    return false;
  }

  int64_t avail_idle = std::max<int64_t>(0, p.idle_count - p.pending_reserved);
  int64_t reserved = std::min(needed_helpers, avail_idle);
  if (!caller_runs_slot0) {
    // Top-level calls (`parallel_map_depth == 0`) delegate all slices to pool
    // workers so the caller's main heap remains untouched as an immutable
    // ancestor; reserve at least 1 helper (up to `thread_count`) to guarantee
    // progress even if other concurrent top-level callers exist.
    reserved = std::min(needed_helpers, p.thread_count);
  }

  int64_t cursor = 0;
  fg->fork_generation = g_fork_generation.load(std::memory_order_acquire);
  fg->reserved_helpers = reserved;
  fg->reserved_claimed = 0;
  fg->first_helper_slot = caller_runs_slot0 ? 1 : 0;
  fg->next_slot.store(fg->first_helper_slot + reserved,
                      std::memory_order_relaxed);

  if (caller_runs_slot0) {
    int64_t s = cursor;
    int64_t e = std::min(s + init_chunk, fg->count);
    fg->initial_slices[0] = {s, e};
    cursor = e;
  }
  for (int64_t i = 0; i < reserved; i++) {
    int64_t slot = fg->first_helper_slot + i;
    int64_t s = cursor;
    int64_t e = std::min(s + init_chunk, fg->count);
    fg->initial_slices[slot] = {s, e};
    cursor = e;
  }
  fg->next_idx.store(cursor, std::memory_order_release);

  // Push before updating `pending_reserved` so a std::bad_alloc leaves pool
  // accounting intact while `lock` cleanly releases `p.mu`.
  p.active_forks.push_back(fg);
  p.pending_reserved += reserved;
  pthread_cond_broadcast(&p.cv);
  return true;
}

void wait_and_unregister(ForkGroup* fg) {
  if (g_fork_generation.load(std::memory_order_acquire) !=
      fg->fork_generation) {
    // A `fork()` occurred while this ForkGroup was active; terminate the child
    // immediately before unwinding or destroying inherited ForkGroup state
    // (sibling workers vanished mid-flight and the pre-fork pool is abandoned).
    _exit(ERROR_CONTEXT_CHECK);
  }
  ThreadPool& p = pool();
  MutexLock lock(p.mu);
  while (fg->reserved_claimed < fg->reserved_helpers ||
         fg->active_helpers > 0) {
    if (g_fork_generation.load(std::memory_order_acquire) !=
        fg->fork_generation) {
      _exit(ERROR_CONTEXT_CHECK);
    }
    pthread_cond_wait(&fg->done_cv, &p.mu);
  }
  fg->closed = true;
  auto it = std::find(p.active_forks.begin(), p.active_forks.end(), fg);
  if (it != p.active_forks.end()) {
    p.active_forks.erase(it);
  }
}

struct SavedGcGuard {
  void* saved_gc = nullptr;
  const void* const* prev_ancestors = nullptr;
  int prev_ancestor_count = 0;

  void restore() {
    if (saved_gc != nullptr) {
      void* s = saved_gc;
      saved_gc = nullptr;
      SKIP_gc_worker_restore(s);
      sk_gc_set_ancestor_heaps(prev_ancestors, prev_ancestor_count);
    }
  }
  ~SavedGcGuard() {
    restore();
  }
};

struct ForkGroupGuard {
  ForkGroup* fg;
  bool submitted = false;

  explicit ForkGroupGuard(ForkGroup* g) : fg(g) {}
  void wait() {
    if (submitted) {
      submitted = false;
      wait_and_unregister(fg);
    }
  }
  ~ForkGroupGuard() {
    wait();
  }
};

struct RootFrame2 {
  sk_gc_frame_t* prev;
  uint32_t count;
  uint32_t reserved;
  void* roots[2];
};

struct RootFrameGuard {
  RootFrame2 frame;
  bool active = false;

  RootFrameGuard() {
    frame.prev = nullptr;
    frame.count = 0;
    frame.reserved = 0;
    frame.roots[0] = nullptr;
    frame.roots[1] = nullptr;
    if (SKIP_gc_get_frame() != nullptr) {
      SKIP_gc_push_frame(reinterpret_cast<sk_gc_frame_t*>(&frame), 2);
      active = true;
    }
  }
  ~RootFrameGuard() {
    if (active) {
      SKIP_gc_pop_frame(reinterpret_cast<sk_gc_frame_t*>(&frame));
    }
  }
};

}  // namespace

extern "C" int sk_parallel_pool_is_started(void) {
  return g_pool_started.load(std::memory_order_acquire) ? 1 : 0;
}

extern "C" void* SKIP_skstore_parallel_map(void* job, int64_t count,
                                           int64_t requested_workers,
                                           bool retain_arenas) {
  if (count < 0 || count > kMaxBatchCount || requested_workers < 0 ||
      requested_workers > kHardMaxWorkers) {
    SKIP_throw_cruntime(ERROR_CONTEXT_CHECK);
  }
  if (count == 0) {
    return sk_parallel_map_evaluate(job, 0, 0);
  }

  const bool profile = getenv("SKSTORE_PARALLEL_PROFILE") != nullptr;
  const auto started = std::chrono::steady_clock::now();

  const bool use_worker_gc = sk_gc_get_current_heap() != nullptr;
  const bool use_shadow_stack =
      use_worker_gc && (SKIP_gc_get_frame() != nullptr);

  // Legacy obstack-only callers (no GC) fall back to serial when nested.
  if (!use_worker_gc && parallel_map_depth > 0) {
    return sk_parallel_map_evaluate(job, 0, count);
  }

  int64_t workers = resolve_workers(requested_workers, count);
#ifdef MEMORY_CHECK
  // The diagnostic malloc registry is process-global and unsynchronized.
  workers = 1;
#endif
  if (workers <= 1) {
    return sk_parallel_map_evaluate(job, 0, count);
  }

  // Enforce ancestor-chain bound before touching GC state.
  const void* prev_ancestors[SK_GC_MAX_ANCESTOR_HEAPS] = {};
  int prev_ancestor_count = 0;
  if (use_worker_gc) {
    prev_ancestor_count =
        sk_gc_get_ancestor_heaps(prev_ancestors, SK_GC_MAX_ANCESTOR_HEAPS);
    if (prev_ancestor_count >= SK_GC_MAX_ANCESTOR_HEAPS) {
      SKIP_throw_cruntime(ERROR_CONTEXT_CHECK);
    }
  }

  // Dynamic chunk size: always 1 so two heavy items are never glued into the
  // same static chunk on one worker thread. Since `count <= kMaxBatchCount`
  // (256), `fetch_add(1)` incurs at most 256 atomic increments total and
  // immediately dispatches the top `workers` items (e.g. heaviest-first LPT)
  // across distinct threads.
  const int64_t chunk_size = 1;

  ForkGroup fg;
  fg.job = job;
  fg.count = count;
  fg.chunk_size = chunk_size;
  fg.max_participants = workers;
  fg.use_worker_gc = use_worker_gc;
  fg.use_shadow_stack = use_shadow_stack;
  fg.slots.resize(workers);
  fg.initial_slices.assign(workers, {0, 0});

  // Declaration order matters: `fg_guard` destroys BEFORE `saved_gc_guard`
  // and `fg`, guaranteeing all helpers detach before `saved_gc` or `fg` is
  // restored/destroyed even if an exception unwinds mid-setup.
  SavedGcGuard saved_gc_guard;
  saved_gc_guard.prev_ancestors = prev_ancestors;
  saved_gc_guard.prev_ancestor_count = prev_ancestor_count;

  const bool caller_runs_slot0 = use_worker_gc && (parallel_map_depth > 0);
  const int64_t needed_helpers = caller_runs_slot0 ? (workers - 1) : workers;
  if (caller_runs_slot0) {
    saved_gc_guard.saved_gc = SKIP_gc_worker_save();
    for (int i = 0; i < prev_ancestor_count; i++) {
      fg.ancestors[i] = prev_ancestors[i];
    }
    fg.ancestors[prev_ancestor_count] =
        SKIP_gc_worker_saved_heap(saved_gc_guard.saved_gc);
    fg.ancestor_count = prev_ancestor_count + 1;
  } else if (use_worker_gc) {
    for (int i = 0; i < prev_ancestor_count; i++) {
      fg.ancestors[i] = prev_ancestors[i];
    }
    fg.ancestors[prev_ancestor_count] = sk_gc_get_current_heap();
    fg.ancestor_count = prev_ancestor_count + 1;
  }

  ForkGroupGuard fg_guard(&fg);
  if (!submit_fork(&fg, needed_helpers, caller_runs_slot0, chunk_size)) {
    saved_gc_guard.restore();
    return sk_parallel_map_evaluate(job, 0, count);
  }
  fg_guard.submitted = true;

  if (caller_runs_slot0) {
    WorkerScopeGuard scope(0);

    bool slot0_enabled = false;
    try {
      sk_gc_set_ancestor_heaps(fg.ancestors, fg.ancestor_count);
      SKIP_gc_worker_enable();
      slot0_enabled = true;

      const auto& init_slice = fg.initial_slices[0];
      execute_slot_work(&fg, 0, init_slice.first, init_slice.second);
    } catch (...) {
      if (!fg.slots[0].error) {
        fg.slots[0].error = std::current_exception();
        fg.has_error.store(true, std::memory_order_release);
      }
    }

    if (g_fork_generation.load(std::memory_order_acquire) !=
        fg.fork_generation) {
      _exit(ERROR_CONTEXT_CHECK);
    }

    if (slot0_enabled) {
      try {
        fg.slots[0].gc_heap = SKIP_gc_worker_detach();
      } catch (...) {
        if (!fg.slots[0].error) {
          fg.slots[0].error = std::current_exception();
          fg.has_error.store(true, std::memory_order_release);
        }
      }
    }
  }

  // Wait for ALL helpers to detach BEFORE restoring `saved_gc` so
  // `fg.ancestors[prev_ancestor_count]` remains live and immutable until every
  // helper stops reading it.
  fg_guard.wait();
  saved_gc_guard.restore();

  const auto computed = std::chrono::steady_clock::now();

  for (auto& slot : fg.slots) {
    if (slot.error) {
      try {
        std::rethrow_exception(slot.error);
      } catch (const skip::SkipException& error) {
        void* transferred_exn = error.m_skipException;
        if (use_worker_gc) {
          if (slot.gc_heap != nullptr) {
            transferred_exn =
                SKIP_gc_worker_transfer(slot.gc_heap, error.m_skipException);
          }
        } else if (slot.arena != nullptr) {
          transferred_exn =
              SKIP_transfer_Obstack(slot.arena, error.m_skipException);
        }
        SKIP_gc_set_exn_root(transferred_exn);
        if (error.m_trace.count > 0) {
          skip::stacktrace::recordActiveTrace(transferred_exn, error.m_trace);
        }
        throw skip::SkipException(transferred_exn, error.m_trace);
      }
    }
  }

  // Keep caller nursery blocks pinned (in-place promotion) from before
  // sk_parallel_map_results_create until every detached worker heap has been
  // transferred: detached worker heaps may hold raw pointers into the caller's
  // nursery (unreachable via caller stack roots) that would dangle if minor GC
  // evacuated them before SKIP_gc_worker_transfer completes.
  struct PinAllGuard {
    bool active;
    explicit PinAllGuard(bool enable) : active(enable) {
      if (active) SKIP_gc_pin_all_push();
    }
    ~PinAllGuard() {
      if (active) SKIP_gc_pin_all_pop();
    }
  } pin_guard(use_worker_gc);

  RootFrameGuard root_guard;
  void* results = sk_parallel_map_results_create(count);
  root_guard.frame.roots[0] = results;

  int64_t used_participants = 0;
  int64_t completed_items = 0;
  for (auto& slot : fg.slots) {
    if (!slot.used || slot.chunks.empty()) continue;
    used_participants++;

    void* transferred = slot.merged_results;
    if (use_worker_gc) {
      if (slot.gc_heap != nullptr) {
        if (retain_arenas && SKIP_gc_worker_should_adopt(slot.gc_heap)) {
          SKIP_gc_worker_adopt(slot.gc_heap);
        } else {
          transferred =
              SKIP_gc_worker_transfer(slot.gc_heap, slot.merged_results);
        }
        SKIP_gc_worker_release(slot.gc_heap);
        slot.gc_heap = nullptr;
      }
    } else if (slot.arena != nullptr) {
      if (retain_arenas) {
        SKIP_adopt_Obstack(slot.arena);
      } else {
        transferred = SKIP_transfer_Obstack(slot.arena, slot.merged_results);
      }
    }
    root_guard.frame.roots[1] = transferred;
    int64_t src_idx = 0;
    for (const auto& chunk : slot.chunks) {
      for (int64_t i = chunk.start; i < chunk.end; i++) {
        sk_parallel_map_result_set(
            root_guard.frame.roots[0], i,
            sk_parallel_map_result_get(root_guard.frame.roots[1], src_idx++));
        completed_items++;
      }
    }
    root_guard.frame.roots[1] = nullptr;
  }
  if (completed_items != count) {
    fprintf(stderr,
            "Error: parallel_map produced %lld/%lld items without error\n",
            (long long)completed_items, (long long)count);
    abort();
  }

  results = root_guard.frame.roots[0];

  if (profile) {
    const auto done = std::chrono::steady_clock::now();
    fprintf(
        stderr,
        "PARALLEL_MAP rows=%lld workers=%lld depth=%d compute_ms=%.3f "
        "transfer_ms=%.3f retain=%d\n",
        (long long)count, (long long)used_participants, parallel_map_depth,
        std::chrono::duration<double, std::milli>(computed - started).count(),
        std::chrono::duration<double, std::milli>(done - computed).count(),
        (int)retain_arenas);
  }
  return results;
}

// Diagnostics used by the allocator/thread regression tests.
// Returns the 1-based participant slot index within the innermost active
// parallel_map fork (0 outside parallel_map).
extern "C" int64_t SKIP_parallel_map_worker_id() {
  return parallel_map_worker_id;
}
extern "C" bool SKIP_parallel_map_native() {
  return true;
}
