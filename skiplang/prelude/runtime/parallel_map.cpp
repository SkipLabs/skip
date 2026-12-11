// Kept in a separate archive member so bootstrap LLVM without the Skip-side
// worker bridge can link the core runtime without pulling in these references.
#include <pthread.h>
#include <signal.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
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
constexpr uint32_t kParallelMapMaxWorkers = 64;

thread_local bool in_parallel_map = false;
thread_local int64_t parallel_map_worker_id = 0;

struct ParallelMapWorker {
  void* arena = nullptr;
  void* gc_heap = nullptr;
  void* results = nullptr;
  std::exception_ptr error;
  int64_t start = 0;
  int64_t end = 0;
  ~ParallelMapWorker() {
    if (gc_heap != nullptr) SKIP_gc_worker_release(gc_heap);
    if (arena != nullptr) SKIP_release_Obstack(arena);
  }
};

struct ParallelMapTask {
  ParallelMapWorker* workers;
  void* job;
  const void* parent_gc;
  bool use_worker_gc;

  ParallelMapTask(ParallelMapWorker* workers_ = nullptr, void* job_ = nullptr,
                  const void* parent_gc_ = nullptr, bool use_worker_gc_ = false)
      : workers(workers_),
        job(job_),
        parent_gc(parent_gc_),
        use_worker_gc(use_worker_gc_) {}
};

static void run_parallel_map_slice(ParallelMapWorker& worker, void* job,
                                   uint32_t worker_index, const void* parent_gc,
                                   bool use_worker_gc) {
  in_parallel_map = true;
  parallel_map_worker_id = static_cast<int64_t>(worker_index) + 1;
  sk_gc_set_parent_heap(parent_gc);
  if (use_worker_gc) {
    SKIP_gc_worker_enable();
  } else {
    SKIP_new_Obstack();
  }
  try {
    worker.results = sk_parallel_map_evaluate(job, worker.start, worker.end);
  } catch (...) {
    worker.error = std::current_exception();
  }
  if (use_worker_gc) {
    worker.gc_heap = SKIP_gc_worker_detach();
  } else {
    worker.arena = SKIP_detach_Obstack();
  }
  sk_gc_set_parent_heap(nullptr);
  in_parallel_map = false;
  parallel_map_worker_id = 0;
}

struct ParallelMapPool {
  pthread_mutex_t dispatch_mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t work_cv = PTHREAD_COND_INITIALIZER;
  pthread_cond_t done_cv = PTHREAD_COND_INITIALIZER;
  pthread_t threads[kParallelMapMaxWorkers]{};
  uint64_t worker_init_gen[kParallelMapMaxWorkers]{};
  uint32_t worker_count = 0;
  uint64_t generation = 0;
  uint32_t active_workers = 0;
  uint32_t remaining = 0;
  ParallelMapTask task{};
  bool shutting_down = false;
  bool atexit_done = false;
};

ParallelMapPool g_pm_pool;
pthread_once_t g_pm_sync_once = PTHREAD_ONCE_INIT;

void* pm_pool_worker_main(void* arg) {
  const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
  pthread_mutex_lock(&g_pm_pool.mu);
  uint64_t seen_gen = g_pm_pool.worker_init_gen[id];
  for (;;) {
    while (!g_pm_pool.shutting_down && g_pm_pool.generation == seen_gen) {
      pthread_cond_wait(&g_pm_pool.work_cv, &g_pm_pool.mu);
    }
    if (g_pm_pool.shutting_down) {
      pthread_mutex_unlock(&g_pm_pool.mu);
      break;
    }
    seen_gen = g_pm_pool.generation;
    if (id >= g_pm_pool.active_workers) {
      continue;
    }
    const ParallelMapTask task = g_pm_pool.task;
    pthread_mutex_unlock(&g_pm_pool.mu);

    run_parallel_map_slice(task.workers[id], task.job, id, task.parent_gc,
                           task.use_worker_gc);

    pthread_mutex_lock(&g_pm_pool.mu);
    if (--g_pm_pool.remaining == 0) {
      pthread_cond_signal(&g_pm_pool.done_cv);
    }
  }
  return nullptr;
}

void pm_pool_atfork_prepare() {
  pthread_mutex_lock(&g_pm_pool.dispatch_mu);
  pthread_mutex_lock(&g_pm_pool.mu);
}

void pm_pool_atfork_parent() {
  pthread_mutex_unlock(&g_pm_pool.mu);
  pthread_mutex_unlock(&g_pm_pool.dispatch_mu);
}

void pm_pool_atfork_child() {
  (void)pthread_mutex_init(&g_pm_pool.mu, nullptr);
  (void)pthread_cond_init(&g_pm_pool.work_cv, nullptr);
  (void)pthread_cond_init(&g_pm_pool.done_cv, nullptr);
  g_pm_pool.worker_count = 0;
  g_pm_pool.generation = 0;
  g_pm_pool.active_workers = 0;
  g_pm_pool.remaining = 0;
  g_pm_pool.task = ParallelMapTask{};
  g_pm_pool.shutting_down = false;
  g_pm_pool.atexit_done = false;
  (void)pthread_mutex_init(&g_pm_pool.dispatch_mu, nullptr);
}

void pm_pool_shutdown() {
  if (pthread_mutex_trylock(&g_pm_pool.dispatch_mu) != 0) {
    // `exit()` called while a `parallel_map` batch is active; skip joining so
    // process teardown cannot deadlock.
    return;
  }
  pthread_mutex_lock(&g_pm_pool.mu);
  g_pm_pool.atexit_done = true;
  g_pm_pool.shutting_down = true;
  const uint32_t n = g_pm_pool.worker_count;
  if (n > 0) {
    pthread_cond_broadcast(&g_pm_pool.work_cv);
  }
  pthread_mutex_unlock(&g_pm_pool.mu);

  for (uint32_t i = 0; i < n; i++) {
    (void)pthread_join(g_pm_pool.threads[i], nullptr);
  }

  pthread_mutex_lock(&g_pm_pool.mu);
  g_pm_pool.worker_count = 0;
  g_pm_pool.shutting_down = false;
  pthread_mutex_unlock(&g_pm_pool.mu);
  pthread_mutex_unlock(&g_pm_pool.dispatch_mu);
}

void pm_pool_sync_init() {
  (void)pthread_atfork(pm_pool_atfork_prepare, pm_pool_atfork_parent,
                       pm_pool_atfork_child);
  (void)atexit(pm_pool_shutdown);
}

// Lazily grow the persistent worker pool up to `needed` threads while holding
// `g_pm_pool.mu`. Masks asynchronous signals so parked workers never intercept
// process-directed signals meant for application threads.
uint32_t pm_pool_ensure_workers_locked(uint32_t needed) {
  if (needed > kParallelMapMaxWorkers) needed = kParallelMapMaxWorkers;
  if (g_pm_pool.worker_count < needed) {
    sigset_t block_set;
    sigset_t saved_set;
    sigfillset(&block_set);
    sigdelset(&block_set, SIGSEGV);
    sigdelset(&block_set, SIGBUS);
    sigdelset(&block_set, SIGFPE);
    sigdelset(&block_set, SIGILL);
    sigdelset(&block_set, SIGABRT);
#ifdef SIGTRAP
    sigdelset(&block_set, SIGTRAP);
#endif
#ifdef SIGSYS
    sigdelset(&block_set, SIGSYS);
#endif
    const bool mask_ok =
        (pthread_sigmask(SIG_SETMASK, &block_set, &saved_set) == 0);
    while (g_pm_pool.worker_count < needed) {
      const uint32_t id = g_pm_pool.worker_count;
      g_pm_pool.worker_init_gen[id] = g_pm_pool.generation;
      if (pthread_create(&g_pm_pool.threads[id], nullptr, pm_pool_worker_main,
                         reinterpret_cast<void*>(static_cast<uintptr_t>(id))) !=
          0) {
        break;
      }
      g_pm_pool.worker_count++;
    }
    if (mask_ok) {
      (void)pthread_sigmask(SIG_SETMASK, &saved_set, nullptr);
    }
  }
  return g_pm_pool.worker_count < needed ? g_pm_pool.worker_count : needed;
}

struct ParallelMapThreads {
  std::vector<std::thread> threads;
  ~ParallelMapThreads() {
    for (auto& thread : threads)
      if (thread.joinable()) thread.join();
  }
};

void dispatch_ephemeral(std::vector<ParallelMapWorker>& state, void* job,
                        const void* parent_gc, bool use_worker_gc) {
  ParallelMapThreads pool;
  pool.threads.reserve(state.size());
  for (size_t i = 0; i < state.size(); i++) {
    auto& worker = state[i];
    pool.threads.emplace_back([&worker, job, i, parent_gc, use_worker_gc]() {
      run_parallel_map_slice(worker, job, static_cast<uint32_t>(i), parent_gc,
                             use_worker_gc);
    });
  }
  for (auto& thread : pool.threads) thread.join();
}
}  // namespace

extern "C" void* SKIP_skstore_parallel_map(void* job, int64_t count,
                                           int64_t requested_workers,
                                           bool retain_arenas) {
  if (in_parallel_map || count < 0 || count > 256 || requested_workers < 0 ||
      requested_workers > 64) {
    SKIP_throw_cruntime(ERROR_CONTEXT_CHECK);
  }
  const bool profile = getenv("SKSTORE_PARALLEL_PROFILE") != nullptr;
  const auto started = std::chrono::steady_clock::now();
  int64_t workers = requested_workers;
  if (workers == 0) {
    workers = std::max<unsigned>(1, std::thread::hardware_concurrency());
  }
#ifdef MEMORY_CHECK
  // The diagnostic malloc registry is process-global and unsynchronized.
  workers = 1;
#endif
  workers = std::min(workers, count);
  if (workers <= 1) return sk_parallel_map_evaluate(job, 0, count);

  const void* parent_gc = sk_gc_get_current_heap();
  const bool use_worker_gc = parent_gc != nullptr;

  std::vector<ParallelMapWorker> state(static_cast<size_t>(workers));
  pthread_once(&g_pm_sync_once, pm_pool_sync_init);
  bool used_pool = false;
  if (pthread_mutex_trylock(&g_pm_pool.dispatch_mu) == 0) {
    pthread_mutex_lock(&g_pm_pool.mu);
    if (!g_pm_pool.atexit_done && !g_pm_pool.shutting_down) {
      const uint32_t run_workers =
          pm_pool_ensure_workers_locked(static_cast<uint32_t>(workers));
      if (run_workers <= 1) {
        pthread_mutex_unlock(&g_pm_pool.mu);
        pthread_mutex_unlock(&g_pm_pool.dispatch_mu);
        return sk_parallel_map_evaluate(job, 0, count);
      }
      workers = static_cast<int64_t>(run_workers);
      for (uint32_t i = 0; i < run_workers; i++) {
        state[i].start = count * i / workers;
        state[i].end = count * (i + 1) / workers;
      }
      g_pm_pool.task =
          ParallelMapTask{state.data(), job, parent_gc, use_worker_gc};
      g_pm_pool.active_workers = run_workers;
      g_pm_pool.remaining = run_workers;
      g_pm_pool.generation++;
      pthread_cond_broadcast(&g_pm_pool.work_cv);
      while (g_pm_pool.remaining > 0) {
        pthread_cond_wait(&g_pm_pool.done_cv, &g_pm_pool.mu);
      }
      g_pm_pool.task = ParallelMapTask{};
      g_pm_pool.active_workers = 0;
      used_pool = true;
    }
    pthread_mutex_unlock(&g_pm_pool.mu);
    pthread_mutex_unlock(&g_pm_pool.dispatch_mu);
  }
  if (used_pool) {
    state.resize(static_cast<size_t>(workers));
  } else {
    for (int64_t i = 0; i < workers; i++) {
      state[i].start = count * i / workers;
      state[i].end = count * (i + 1) / workers;
    }
    dispatch_ephemeral(state, job, parent_gc, use_worker_gc);
  }
  const auto computed = std::chrono::steady_clock::now();
  for (auto& worker : state) {
    // Skip exceptions are normally captured into a frozen outcome by the
    // bridge. This handles unexpected native failures before publishing any
    // result.
    if (worker.error) {
      try {
        std::rethrow_exception(worker.error);
      } catch (const skip::SkipException& error) {
        // Preserve a Skip exception even if allocation while constructing the
        // normal outcome caused it to escape the Skip-side catch boundary.
        void* transferred_exn =
            use_worker_gc
                ? SKIP_gc_worker_transfer(worker.gc_heap, error.m_skipException)
                : SKIP_transfer_Obstack(worker.arena, error.m_skipException);
        SKIP_gc_set_exn_root(transferred_exn);
        throw skip::SkipException(transferred_exn);
      }
    }
  }
  void* results = sk_parallel_map_results_create(count);
  for (auto& worker : state) {
    void* transferred;
    if (use_worker_gc) {
      if (retain_arenas) {
        SKIP_gc_worker_adopt(worker.gc_heap);
        transferred = worker.results;
      } else {
        transferred = SKIP_gc_worker_transfer(worker.gc_heap, worker.results);
      }
    } else if (retain_arenas) {
      SKIP_adopt_Obstack(worker.arena);
      transferred = worker.results;
    } else {
      transferred = SKIP_transfer_Obstack(worker.arena, worker.results);
    }
    for (int64_t i = worker.start; i < worker.end; i++) {
      sk_parallel_map_result_set(
          results, i,
          sk_parallel_map_result_get(transferred, i - worker.start));
    }
  }
  if (profile) {
    const auto done = std::chrono::steady_clock::now();
    fprintf(
        stderr,
        "PARALLEL_MAP rows=%lld workers=%lld compute_ms=%.3f transfer_ms=%.3f "
        "retain=%d\n",
        (long long)count, (long long)workers,
        std::chrono::duration<double, std::milli>(computed - started).count(),
        std::chrono::duration<double, std::milli>(done - computed).count(),
        (int)retain_arenas);
  }
  return results;
}

// Diagnostics used by the allocator/thread regression tests.
extern "C" int64_t SKIP_parallel_map_worker_id() {
  return parallel_map_worker_id;
}
extern "C" bool SKIP_parallel_map_native() {
  return true;
}
