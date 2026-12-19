// Runtime test for the lazy global bounded thread pool in parallel_map.cpp and
// multi-level GC ancestor-heap chain + save/restore in gc_heap.c:
// 1. Lazy start (`sk_parallel_pool_is_started() == 0` before first workers > 1)
// 2. Depth-1 GC object & string transfer with distinct worker IDs
// 3. Depth-2 nested parallel_map reading depth-0 + depth-1 objects across
//    explicit moving/major GC collections (`SKIP_gc_collect`)
// 4. Depth-3 nested parallel_map under saturated pool (zero deadlock)
// 5. Dynamic work stealing around a slow straggler item
// 6. Exception unwinding (`skip::SkipException`) across nested depth-2 workers
// 7. Depth overflow guard (`> SK_GC_MAX_ANCESTOR_HEAPS` -> ERROR_CONTEXT_CHECK)
#include <assert.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "../runtime64_support.h"

extern "C" {
void* SKIP_skstore_parallel_map(void* job, int64_t count,
                                int64_t requested_workers, bool retain_arenas);
int64_t SKIP_parallel_map_worker_id(void);
void SKIP_gc_enable(void);
void SKIP_gc_collect(void);
void SKIP_gc_write_barrier(void* owner, void* val);
char* SKIP_gc_alloc_scan(size_t size);
char* SKIP_gc_alloc_noscan(size_t size);

// Minimal stubs required by the runtime C translation units.
void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}
void sk_free_size(void* p, size_t size) {
  (void)size;
  free(p);
}
void sk_intern_set_gc_owns_hook(int (*hook)(const void*)) {
  (void)hook;
}
static std::atomic<int> g_expect_cruntime_code{0};
struct CRuntimeThrow {
  int32_t code;
};
void SKIP_throw_cruntime(int32_t code) {
  if (g_expect_cruntime_code.load(std::memory_order_acquire) != 0) {
    throw CRuntimeThrow{code};
  }
  fprintf(stderr, "Unexpected SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void* SKIP_getExn(void) {
  return NULL;
}
void SKIP_invalid_utf8(void) {
  abort();
}
void* sk_get_exception_type(void*) {
  return sk_string_create("TestExn", 7);
}
void* sk_get_exception_message(void* exc) {
  return exc;
}
void sk_string_check_c_safe(char*) {}
}  // extern "C"

namespace skip {
namespace stacktrace {
void recordActiveTrace(void*, const RawBacktrace&) {}
void clearActiveTracesInRange(const void*, const void*) {}
}  // namespace stacktrace
}  // namespace skip

// Minimal Skip-layout GC-managed objects:
// - PairNode: { void* left; void* right; int64_t tag; } (2 scan refs + int64)
// - PtrArray: Skip array of void* (kSkipGcKindArray, m_userByteSize = 8)
namespace {

struct TestGcType {
  SKIP_gc_type_t hdr;
  SkipInt mask[1];
};

static TestGcType g_pair_ty = {
    {/* m_refsHintMask */ 1, /* m_kind */ kSkipGcKindClass,
     /* m_tilesPerMask */ 0, /* m_hasName */ 0,
     /* m_uninternedMetadataByteSize */ 0,
     /* m_unused_internedMetadataByteSize */ 0, /* m_userByteSize */ 24,
     /* m_typeIdentity */ 1, /* m_refMask */ {}},
    {0x3},
};
static void* g_pair_vtable[2] = {nullptr, &g_pair_ty};

static TestGcType g_ptr_array_ty = {
    {/* m_refsHintMask */ 1, /* m_kind */ kSkipGcKindArray,
     /* m_tilesPerMask */ 0, /* m_hasName */ 0,
     /* m_uninternedMetadataByteSize */ 0,
     /* m_unused_internedMetadataByteSize */ 0, /* m_userByteSize */ 8,
     /* m_typeIdentity */ 2, /* m_refMask */ {}},
    {0x1},
};
static void* g_ptr_array_vtable[2] = {nullptr, &g_ptr_array_ty};

struct PairNode {
  void* left;
  void* right;
  int64_t tag;
};

void* alloc_pair_from(void* const* left_slot, void* const* right_slot,
                      int64_t tag) {
  char* raw = SKIP_gc_alloc_scan(sizeof(void*) + sizeof(PairNode));
  *reinterpret_cast<void**>(raw) = g_pair_vtable;
  auto* node = reinterpret_cast<PairNode*>(raw + sizeof(void*));
  node->left = left_slot != nullptr ? *left_slot : nullptr;
  node->right = right_slot != nullptr ? *right_slot : nullptr;
  node->tag = tag;
  return node;
}

void* alloc_ptr_array(int64_t count) {
  size_t header = offsetof(sk_array_t, data);
  char* raw = SKIP_gc_alloc_scan(header + static_cast<size_t>(count) * 8);
  auto* hdr = reinterpret_cast<sk_array_t*>(raw);
  hdr->length = static_cast<uint32_t>(count);
  hdr->vtable = g_ptr_array_vtable;
  void** elems = reinterpret_cast<void**>(raw + header);
  for (int64_t i = 0; i < count; i++) elems[i] = nullptr;
  return elems;
}

void* make_gc_string(const char* s) {
  return sk_string_create(s, static_cast<uint32_t>(strlen(s)));
}

int64_t string_eq(void* sk_str, const char* expected) {
  auto* hdr = get_sk_string(reinterpret_cast<char*>(sk_str));
  size_t len = strlen(expected);
  return hdr->size == len && memcmp(sk_str, expected, len) == 0;
}

enum class JobKind {
  Depth1Tag,
  Depth2Outer,
  Depth2Inner,
  Depth3Level1,
  Depth3Level2,
  Depth3Level3,
  Straggler,
  NestedThrowOuter,
  NestedThrowInner,
  DepthOverflow,
  ForkInWorker,
  ForkInNestedOuter,
  ForkInNestedInner,
  IndirectYoungRef,
  AdjacentHeavy,
};

static bool g_collect_in_results_create = false;

struct StragglerSync {
  std::mutex mu;
  std::condition_variable cv;
  int64_t fast_done = 0;
  bool slow_finished = false;
  int64_t target = 20;
};

struct AdjacentBarrier {
  std::mutex mu;
  std::condition_variable cv;
  int arrived = 0;
};

struct TestJob {
  JobKind kind;
  void* grandparent_str = nullptr;
  void* parent_str = nullptr;
  int64_t outer_idx = 0;
  int64_t mid_idx = 0;
  int64_t workers = 4;
  int depth_remaining = 0;
  StragglerSync* straggler = nullptr;
  AdjacentBarrier* barrier = nullptr;
};

}  // namespace

extern "C" {

void* sk_parallel_map_results_create(int64_t count) {
  if (g_collect_in_results_create) {
    // Allocate a few objects then trigger a minor GC, simulating an allocation
    // of the results array hitting the nursery threshold while detached worker
    // heaps still hold raw pointers into the caller's nursery.
    SKIP_gc_collect_minor();
  }
  return alloc_ptr_array(count);
}

void* sk_parallel_map_result_get(void* results, int64_t index) {
  return reinterpret_cast<void**>(results)[index];
}

void sk_parallel_map_result_set(void* results, int64_t index, void* value) {
  reinterpret_cast<void**>(results)[index] = value;
  SKIP_gc_write_barrier(results, value);
}

static inline void array_set_wb(void* arr, int64_t idx, void* val) {
  reinterpret_cast<void**>(arr)[idx] = val;
  SKIP_gc_write_barrier(arr, val);
}

struct TestRootFrame3 {
  sk_gc_frame_t* prev = nullptr;
  uint32_t count = 0;
  uint32_t reserved = 0;
  void* roots[3] = {nullptr, nullptr, nullptr};

  TestRootFrame3() {
    SKIP_gc_push_frame(reinterpret_cast<sk_gc_frame_t*>(this), 3);
  }
  ~TestRootFrame3() {
    SKIP_gc_pop_frame(reinterpret_cast<sk_gc_frame_t*>(this));
  }
};

void* sk_parallel_map_evaluate(void* job_ptr, int64_t start, int64_t end) {
  TestRootFrame3 rf;
  auto* job = reinterpret_cast<TestJob*>(job_ptr);
  int64_t n = end - start;
  rf.roots[0] = alloc_ptr_array(n);

  for (int64_t k = 0; k < n; k++) {
    int64_t idx = start + k;
    switch (job->kind) {
      case JobKind::Depth1Tag: {
        char buf[64];
        snprintf(buf, sizeof(buf), "row-%" PRId64, idx);
        rf.roots[1] = make_gc_string(buf);
        void* pair = alloc_pair_from(&rf.roots[1], &job->grandparent_str,
                                     SKIP_parallel_map_worker_id());
        array_set_wb(rf.roots[0], k, pair);
        rf.roots[1] = nullptr;
        break;
      }

      case JobKind::Depth2Outer: {
        char pbuf[64];
        snprintf(pbuf, sizeof(pbuf), "parent-%" PRId64, idx);
        rf.roots[1] = make_gc_string(pbuf);
        // Allocate scratch garbage to exercise depth-1 worker GC.
        for (int g = 0; g < 16; g++) {
          (void)make_gc_string("depth1-scratch-garbage-0123456789");
        }
        TestJob inner;
        inner.kind = JobKind::Depth2Inner;
        inner.grandparent_str = job->grandparent_str;
        inner.parent_str = rf.roots[1];
        inner.outer_idx = idx;
        rf.roots[2] = SKIP_skstore_parallel_map(&inner, 8, 4, false);
        // Verify grandparent & parent strings survived nested parallel_map.
        assert(string_eq(job->grandparent_str, "grandparent-root"));
        assert(string_eq(rf.roots[1], pbuf));
        void* pair = alloc_pair_from(&rf.roots[1], &rf.roots[2], idx);
        array_set_wb(rf.roots[0], k, pair);
        rf.roots[1] = nullptr;
        rf.roots[2] = nullptr;
        break;
      }

      case JobKind::Depth2Inner: {
        // Trigger GC inside depth-2 worker while reading BOTH depth-0 and
        // depth-1 ancestor strings (both must report owns_ptr == 2).
        for (int g = 0; g < 32; g++) {
          (void)make_gc_string(
              "depth2-scratch-payload-abcdefghijklmnopqrstuvwxyz");
        }
        if (idx % 4 == 0) {
          SKIP_gc_collect();
        }
        assert(string_eq(job->grandparent_str, "grandparent-root"));
        char expected_parent[64];
        snprintf(expected_parent, sizeof(expected_parent), "parent-%" PRId64,
                 job->outer_idx);
        assert(string_eq(job->parent_str, expected_parent));

        char cbuf[64];
        snprintf(cbuf, sizeof(cbuf), "leaf-%" PRId64 "-%" PRId64,
                 job->outer_idx, idx);
        rf.roots[1] = make_gc_string(cbuf);
        void* pair = alloc_pair_from(&rf.roots[1], &job->grandparent_str,
                                     job->outer_idx * 100 + idx);
        array_set_wb(rf.roots[0], k, pair);
        rf.roots[1] = nullptr;
        break;
      }

      case JobKind::Depth3Level1: {
        TestJob mid;
        mid.kind = JobKind::Depth3Level2;
        mid.grandparent_str = job->grandparent_str;
        mid.outer_idx = idx;
        rf.roots[1] = SKIP_skstore_parallel_map(&mid, 4, 4, false);
        void* pair = alloc_pair_from(&rf.roots[1], &job->grandparent_str, idx);
        array_set_wb(rf.roots[0], k, pair);
        rf.roots[1] = nullptr;
        break;
      }

      case JobKind::Depth3Level2: {
        TestJob leaf;
        leaf.kind = JobKind::Depth3Level3;
        leaf.grandparent_str = job->grandparent_str;
        leaf.outer_idx = job->outer_idx;
        leaf.mid_idx = idx;
        rf.roots[1] = SKIP_skstore_parallel_map(&leaf, 4, 4, false);
        void* pair = alloc_pair_from(&rf.roots[1], &job->grandparent_str, idx);
        array_set_wb(rf.roots[0], k, pair);
        rf.roots[1] = nullptr;
        break;
      }

      case JobKind::Depth3Level3: {
        assert(string_eq(job->grandparent_str, "grandparent-root"));
        int64_t code = job->outer_idx * 100 + job->mid_idx * 10 + idx;
        void* pair = alloc_pair_from(&job->grandparent_str, nullptr, code);
        array_set_wb(rf.roots[0], k, pair);
        break;
      }

      case JobKind::Straggler: {
        StragglerSync* sync = job->straggler;
        if (idx == 0) {
          std::unique_lock<std::mutex> lk(sync->mu);
          bool reached = sync->cv.wait_for(lk, std::chrono::seconds(5), [&] {
            return sync->fast_done >= sync->target;
          });
          if (!reached) abort();
          sync->slow_finished = true;
        } else {
          std::lock_guard<std::mutex> lk(sync->mu);
          if (!sync->slow_finished) {
            sync->fast_done++;
            if (sync->fast_done >= sync->target) {
              sync->cv.notify_all();
            }
          }
        }
        void* pair = alloc_pair_from(nullptr, nullptr, idx);
        array_set_wb(rf.roots[0], k, pair);
        break;
      }

      case JobKind::AdjacentHeavy: {
        // Every call must be a 1-item chunk (chunk_size == 1), and adjacent
        // heavy items 0 & 1 must land on distinct workers concurrently.
        if (n != 1) abort();
        if (idx == 0 || idx == 1) {
          AdjacentBarrier* b = job->barrier;
          std::unique_lock<std::mutex> lk(b->mu);
          b->arrived++;
          b->cv.notify_all();
          bool ok = b->cv.wait_for(lk, std::chrono::seconds(5),
                                   [&] { return b->arrived >= 2; });
          if (!ok) abort();
        }
        void* pair = alloc_pair_from(nullptr, nullptr, idx);
        array_set_wb(rf.roots[0], k, pair);
        break;
      }

      case JobKind::NestedThrowOuter: {
        TestJob inner;
        inner.kind = JobKind::NestedThrowInner;
        inner.outer_idx = idx;
        void* r = SKIP_skstore_parallel_map(&inner, 8, 4, false);
        array_set_wb(rf.roots[0], k, r);
        break;
      }

      case JobKind::NestedThrowInner: {
        if (job->outer_idx == 2 && idx == 5) {
          void* msg = make_gc_string("boom-from-depth-2");
          throw skip::SkipException(msg);
        }
        void* pair = alloc_pair_from(nullptr, nullptr, idx);
        array_set_wb(rf.roots[0], k, pair);
        break;
      }

      case JobKind::DepthOverflow: {
        if (job->depth_remaining > 0) {
          TestJob next = *job;
          next.depth_remaining = job->depth_remaining - 1;
          void* r = SKIP_skstore_parallel_map(&next, 2, 2, false);
          array_set_wb(rf.roots[0], k, r);
        } else {
          void* pair = alloc_pair_from(nullptr, nullptr, idx);
          array_set_wb(rf.roots[0], k, pair);
        }
        break;
      }

      case JobKind::ForkInWorker: {
        if (idx == 0) {
          pid_t pid = fork();
          if (pid < 0) abort();
          if (pid > 0) {
            int status = 0;
            if (waitpid(pid, &status, 0) != pid) abort();
            if (!WIFEXITED(status) ||
                WEXITSTATUS(status) != ERROR_CONTEXT_CHECK) {
              abort();
            }
          }
          // Child intentionally returns instead of calling exec/_exit to
          // verify run_helper / worker_thread_main terminates cleanly with
          // _exit(ERROR_CONTEXT_CHECK).
        }
        void* pair = alloc_pair_from(nullptr, nullptr, idx);
        array_set_wb(rf.roots[0], k, pair);
        break;
      }

      case JobKind::ForkInNestedOuter: {
        TestJob inner;
        inner.kind = JobKind::ForkInNestedInner;
        inner.outer_idx = idx;
        void* r = SKIP_skstore_parallel_map(&inner, 4, 4, false);
        array_set_wb(rf.roots[0], k, r);
        break;
      }

      case JobKind::IndirectYoungRef: {
        // Read an indirectly reachable young caller object (not directly pinned
        // on the caller stack) and store a pointer to it inside a worker
        // object.
        auto* outer = reinterpret_cast<PairNode*>(job->grandparent_str);
        for (int64_t i = start; i < end; i++) {
          void* leaf = outer->left;
          void* p = alloc_pair_from(&leaf, nullptr, i);
          array_set_wb(rf.roots[0], i - start, p);
        }
        return rf.roots[0];
      }
      case JobKind::ForkInNestedInner: {
        if (job->outer_idx == 0 && idx == 0) {
          pid_t pid = fork();
          if (pid < 0) abort();
          if (pid > 0) {
            int status = 0;
            if (waitpid(pid, &status, 0) != pid) abort();
            if (!WIFEXITED(status) ||
                WEXITSTATUS(status) != ERROR_CONTEXT_CHECK) {
              abort();
            }
          }
          // Child intentionally returns from nested slot 0 to verify
          // caller_runs_slot0 / wait_and_unregister exits cleanly.
        }
        void* pair = alloc_pair_from(nullptr, nullptr, idx);
        array_set_wb(rf.roots[0], k, pair);
        break;
      }
    }
  }
  return rf.roots[0];
}

}  // extern "C"

int main() {
  // Ignore ambient SKSTORE_WORKERS=1 (or invalid values) while preserving
  // explicit SKSTORE_WORKERS >= 2 runs (e.g. run.sh testing SKSTORE_WORKERS=2).
  if (const char* env_w = getenv("SKSTORE_WORKERS")) {
    char* end = nullptr;
    long v = strtol(env_w, &end, 10);
    if (end == env_w || *end != '\0' || v < 2) {
      unsetenv("SKSTORE_WORKERS");
    }
  }

  SKIP_gc_enable();

  TestRootFrame3 main_rf;
  main_rf.roots[0] = make_gc_string("grandparent-root");

  // 1. Lazy startup: pool must NOT be started before first workers > 1 call.
  assert(sk_parallel_pool_is_started() == 0);
  {
    TestJob j0{JobKind::Depth1Tag, main_rf.roots[0]};
    void* r_empty = SKIP_skstore_parallel_map(&j0, 0, 4, false);
    assert(r_empty != nullptr);
    assert(sk_parallel_pool_is_started() == 0);

    j0.grandparent_str = main_rf.roots[0];
    void* r_serial = SKIP_skstore_parallel_map(&j0, 4, 1, false);
    assert(r_serial != nullptr);
    assert(sk_parallel_pool_is_started() == 0);
  }

  // 2. Depth-1 parallel_map with 4 workers -> starts pool, up to 4 distinct
  // IDs.
  {
    const char* env_w = getenv("SKSTORE_WORKERS");
    int64_t expected_ids = 4;
    if (env_w != nullptr) {
      long v = strtol(env_w, nullptr, 10);
      if (v >= 1 && v < expected_ids) expected_ids = v;
    }
    TestJob j1{JobKind::Depth1Tag, main_rf.roots[0]};
    main_rf.roots[1] = SKIP_skstore_parallel_map(&j1, 128, 4, false);
    assert(sk_parallel_pool_is_started() == 1);
    assert(SKIP_parallel_map_worker_id() == 0);

    std::set<int64_t> ids;
    for (int64_t i = 0; i < 128; i++) {
      auto* pair = reinterpret_cast<PairNode*>(
          sk_parallel_map_result_get(main_rf.roots[1], i));
      char expected[64];
      snprintf(expected, sizeof(expected), "row-%" PRId64, i);
      assert(string_eq(pair->left, expected));
      assert(string_eq(pair->right, "grandparent-root"));
      assert(pair->tag >= 1 && pair->tag <= expected_ids);
      ids.insert(pair->tag);
    }
    assert(static_cast<int64_t>(ids.size()) == expected_ids);
    main_rf.roots[1] = nullptr;
  }

  // 3. Depth-2 nested parallel_map reading depth-0 + depth-1 strings with GC.
  {
    TestJob j2{JobKind::Depth2Outer, main_rf.roots[0]};
    main_rf.roots[1] = SKIP_skstore_parallel_map(&j2, 8, 4, false);
    SKIP_gc_collect();
    void* res = main_rf.roots[1];
    for (int64_t o = 0; o < 8; o++) {
      auto* outer =
          reinterpret_cast<PairNode*>(sk_parallel_map_result_get(res, o));
      char exp_parent[64];
      snprintf(exp_parent, sizeof(exp_parent), "parent-%" PRId64, o);
      assert(string_eq(outer->left, exp_parent));
      assert(outer->tag == o);
      for (int64_t c = 0; c < 8; c++) {
        auto* leaf = reinterpret_cast<PairNode*>(
            sk_parallel_map_result_get(outer->right, c));
        char exp_leaf[64];
        snprintf(exp_leaf, sizeof(exp_leaf), "leaf-%" PRId64 "-%" PRId64, o, c);
        assert(string_eq(leaf->left, exp_leaf));
        assert(string_eq(leaf->right, "grandparent-root"));
        assert(leaf->tag == o * 100 + c);
      }
    }
    main_rf.roots[1] = nullptr;
  }

  // 4. Depth-3 nested parallel_map under saturated pool (4x4x4 = 64 leaves).
  {
    TestJob j3{JobKind::Depth3Level1, main_rf.roots[0]};
    main_rf.roots[1] = SKIP_skstore_parallel_map(&j3, 4, 4, false);
    for (int64_t o = 0; o < 4; o++) {
      auto* l1 = reinterpret_cast<PairNode*>(
          sk_parallel_map_result_get(main_rf.roots[1], o));
      assert(l1->tag == o);
      for (int64_t m = 0; m < 4; m++) {
        auto* l2 = reinterpret_cast<PairNode*>(
            sk_parallel_map_result_get(l1->left, m));
        assert(l2->tag == m);
        for (int64_t c = 0; c < 4; c++) {
          auto* l3 = reinterpret_cast<PairNode*>(
              sk_parallel_map_result_get(l2->left, c));
          assert(string_eq(l3->left, "grandparent-root"));
          assert(l3->tag == o * 100 + m * 10 + c);
        }
      }
    }
    main_rf.roots[1] = nullptr;
  }

  // 5. Dynamic work stealing around a deterministically blocked straggler on
  //    item 0: item 0 blocks until helpers have stolen >= 20 fast items (well
  //    beyond the 3 initial 1-item helper slices).
#ifndef MEMORY_CHECK
  {
    StragglerSync sync;
    sync.target = 20;
    TestJob js{JobKind::Straggler, main_rf.roots[0]};
    js.straggler = &sync;
    main_rf.roots[1] = SKIP_skstore_parallel_map(&js, 32, 4, false);
    for (int64_t i = 0; i < 32; i++) {
      auto* p = reinterpret_cast<PairNode*>(
          sk_parallel_map_result_get(main_rf.roots[1], i));
      assert(p->tag == i);
    }
    assert(sync.fast_done >= sync.target);
    main_rf.roots[1] = nullptr;
  }
#endif

  // 6. Exception unwinding across nested depth-2 workers + healthy reuse after.
  {
    TestJob je{JobKind::NestedThrowOuter, main_rf.roots[0]};
    bool caught = false;
    try {
      (void)SKIP_skstore_parallel_map(&je, 4, 4, false);
    } catch (const skip::SkipException& ex) {
      assert(string_eq(ex.m_skipException, "boom-from-depth-2"));
      caught = true;
    }
    assert(caught);
    assert(SKIP_parallel_map_worker_id() == 0);

    // Pool and main GC heap must remain completely healthy after unwind.
    SKIP_gc_collect();
    assert(string_eq(main_rf.roots[0], "grandparent-root"));
    TestJob j_after{JobKind::Depth1Tag, main_rf.roots[0]};
    main_rf.roots[1] = SKIP_skstore_parallel_map(&j_after, 16, 4, false);
    for (int64_t i = 0; i < 16; i++) {
      auto* p = reinterpret_cast<PairNode*>(
          sk_parallel_map_result_get(main_rf.roots[1], i));
      assert(string_eq(p->right, "grandparent-root"));
    }
    main_rf.roots[1] = nullptr;
  }

  // 7. Depth overflow guard (> SK_GC_MAX_ANCESTOR_HEAPS ->
  // ERROR_CONTEXT_CHECK).
  {
    TestJob jd{JobKind::DepthOverflow, main_rf.roots[0]};
    jd.depth_remaining = SK_GC_MAX_ANCESTOR_HEAPS + 1;
    g_expect_cruntime_code.store(ERROR_CONTEXT_CHECK,
                                 std::memory_order_release);
    bool caught_overflow = false;
    try {
      (void)SKIP_skstore_parallel_map(&jd, 2, 2, false);
    } catch (const CRuntimeThrow& err) {
      assert(err.code == ERROR_CONTEXT_CHECK);
      caught_overflow = true;
    }
    g_expect_cruntime_code.store(0, std::memory_order_release);
    assert(caught_overflow);
  }

  // 8. fork() safety after pool startup: child resets pool cleanly via
  //    pthread_atfork, supports concurrent multi-threaded first parallel_map
  //    calls without racing on the lazy reset, and exits without deadlocking.
  {
    assert(sk_parallel_pool_is_started() == 1);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      assert(sk_parallel_pool_is_started() == 0);
      std::atomic<int> ready{0};
      std::atomic<bool> go{false};
      auto run_child_thread = [&]() {
        SKIP_gc_enable();
        TestRootFrame3 trf;
        trf.roots[0] = make_gc_string("grandparent-root");
        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
        }
        TestJob jc{JobKind::Depth2Outer, trf.roots[0]};
        trf.roots[1] = SKIP_skstore_parallel_map(&jc, 4, 4, false);
        assert(sk_parallel_pool_is_started() == 1);
        auto* outer0 = reinterpret_cast<PairNode*>(
            sk_parallel_map_result_get(trf.roots[1], 0));
        assert(string_eq(outer0->left, "parent-0"));
      };
      std::thread t1(run_child_thread);
      std::thread t2(run_child_thread);
      while (ready.load(std::memory_order_acquire) < 2) {
      }
      go.store(true, std::memory_order_release);
      t1.join();
      t2.join();
      exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }

  // 9. fork() inside an active parallel_map worker or nested slot 0: when the
  //    child returns instead of calling exec/_exit, it terminates immediately
  //    with _exit(ERROR_CONTEXT_CHECK) without UAF, double-free, or hang, and
  //    the parent completes normally.
#ifndef MEMORY_CHECK
  {
    TestJob jfw{JobKind::ForkInWorker, main_rf.roots[0]};
    main_rf.roots[1] = SKIP_skstore_parallel_map(&jfw, 8, 4, false);
    for (int64_t i = 0; i < 8; i++) {
      auto* p = reinterpret_cast<PairNode*>(
          sk_parallel_map_result_get(main_rf.roots[1], i));
      assert(p->tag == i);
    }
    main_rf.roots[1] = nullptr;

    TestJob jfn{JobKind::ForkInNestedOuter, main_rf.roots[0]};
    main_rf.roots[1] = SKIP_skstore_parallel_map(&jfn, 4, 4, false);
    for (int64_t o = 0; o < 4; o++) {
      void* inner = sk_parallel_map_result_get(main_rf.roots[1], o);
      for (int64_t i = 0; i < 4; i++) {
        auto* p =
            reinterpret_cast<PairNode*>(sk_parallel_map_result_get(inner, i));
        assert(p->tag == i);
      }
    }
    main_rf.roots[1] = nullptr;
  }

  // 10. 1-item dynamic chunking on large batches (count = 128, workers = 4):
  //     adjacent heavy items 0 and 1 rendezvous on distinct workers instead
  //     of being glued into a multi-item static chunk.
  {
    const char* env_w = getenv("SKSTORE_WORKERS");
    bool multi_worker = true;
    if (env_w != nullptr) {
      long v = strtol(env_w, nullptr, 10);
      if (v == 1) multi_worker = false;
    }
    if (multi_worker) {
      AdjacentBarrier barrier;
      TestJob ja{JobKind::AdjacentHeavy, main_rf.roots[0]};
      ja.barrier = &barrier;
      main_rf.roots[1] = SKIP_skstore_parallel_map(&ja, 128, 4, false);
      if (barrier.arrived != 2) abort();
      for (int64_t i = 0; i < 128; i++) {
        auto* p = reinterpret_cast<PairNode*>(
            sk_parallel_map_result_get(main_rf.roots[1], i));
        if (p->tag != i) abort();
      }
      main_rf.roots[1] = nullptr;
    }
  }
#endif

  // 10. Caller nursery pinning during sk_parallel_map_results_create +
  //     worker transfer: if allocating the results array triggers a minor GC
  //     while detached worker heaps hold raw pointers to an indirectly
  //     reachable young caller object, pin_all must keep that object in place
  //     (no UAF / stale pre-move pointer).
  {
    // Allocate outer container and promote it out of the nursery so its block
    // is separate from the fresh young leaf we allocate next.
    main_rf.roots[1] = alloc_pair_from(nullptr, nullptr, 1);
    SKIP_gc_collect();

    // Allocate a fresh young leaf in a new nursery block and link it ONLY
    // indirectly through outer->left (no direct root-frame or C-stack slot
    // retains the leaf pointer across SKIP_skstore_parallel_map).
    {
      auto alloc_indirect_leaf = [](void* outer_ptr) __attribute__((noinline)) {
        void* str = make_gc_string("young-indirect-leaf");
        void* leaf = alloc_pair_from(&str, nullptr, 0x123456);
        auto* outer = reinterpret_cast<PairNode*>(outer_ptr);
        outer->left = leaf;
        SKIP_gc_write_barrier(outer, leaf);
      };
      alloc_indirect_leaf(main_rf.roots[1]);
    }
    // Overwrite stack slots below current SP so conservative stack scan cannot
    // accidentally pin the young leaf's block.
    {
      auto scrub_stack = []() __attribute__((noinline)) {
        volatile char buf[4096];
        for (size_t i = 0; i < sizeof(buf); i++) buf[i] = 0;
      };
      scrub_stack();
    }

    TestJob jy{JobKind::IndirectYoungRef, main_rf.roots[1]};
    g_collect_in_results_create = true;
    main_rf.roots[2] = SKIP_skstore_parallel_map(&jy, 8, 4, false);
    g_collect_in_results_create = false;

    auto* outer = reinterpret_cast<PairNode*>(main_rf.roots[1]);
    auto* expected_leaf = reinterpret_cast<PairNode*>(outer->left);
    assert(expected_leaf != nullptr);
    assert(expected_leaf->tag == 0x123456);
    assert(string_eq(expected_leaf->left, "young-indirect-leaf"));

    for (int64_t i = 0; i < 8; i++) {
      auto* item = reinterpret_cast<PairNode*>(
          sk_parallel_map_result_get(main_rf.roots[2], i));
      assert(item != nullptr);
      assert(item->tag == i);
      // Must point to the exact live leaf, NOT a stale evacuated address!
      assert(item->left == expected_leaf);
    }
    main_rf.roots[1] = nullptr;
    main_rf.roots[2] = nullptr;
  }

  // 11. SKIP_gc_worker_release notifies sk_gc_trace_free_range_hook for freed
  //     detached worker blocks so nested caller_runs_slot0 exceptions cannot
  //     leave stale entries in the caller thread's active-backtrace ring.
  {
    static std::atomic<int> g_trace_free_hits{0};
    auto on_free_range = [](const void* start, const void* end) {
      if (start != nullptr && end > start) {
        g_trace_free_hits.fetch_add(1, std::memory_order_relaxed);
      }
    };
    g_trace_free_hits.store(0, std::memory_order_relaxed);
    sk_gc_set_trace_hooks(nullptr, on_free_range, nullptr);
    TestJob jrel{JobKind::Depth2Outer, main_rf.roots[0]};
    main_rf.roots[1] = SKIP_skstore_parallel_map(&jrel, 4, 4, false);
    sk_gc_set_trace_hooks(nullptr, nullptr, nullptr);
    assert(g_trace_free_hits.load(std::memory_order_relaxed) > 0);
    main_rf.roots[1] = nullptr;
  }

  printf("parallel thread pool checks: OK\n");
  return 0;
}
