// Standalone unit test for the SKIP64 bounded warm obstack page pool:
// - Reuses PAGE_SIZE pages across region enter/exit without re-allocating
// - Enforces SK_OBSTACK_POOL_CAP (32 pages / 256 MiB)
// - Frees large pages (> PAGE_SIZE) directly without pooling
// - Releases all pooled pages on SKIP_Obstack_trim_pool()
// - Thread-safe under concurrent region churn and trimming
// - Fork-safe under concurrent pool contention (pthread_atfork)
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../obstack.c"

static size_t g_malloc_calls = 0;
static size_t g_page_malloc_calls = 0;
static size_t g_page_free_calls = 0;
static size_t g_large_free_calls = 0;
static size_t g_live_bytes = 0;

void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  __atomic_fetch_add(&g_malloc_calls, 1, __ATOMIC_RELAXED);
  if (size == PAGE_SIZE) {
    __atomic_fetch_add(&g_page_malloc_calls, 1, __ATOMIC_RELAXED);
  }
  __atomic_fetch_add(&g_live_bytes, size, __ATOMIC_RELAXED);
  return p;
}

void sk_free_size(void* value, size_t size) {
  if (size == PAGE_SIZE) {
    __atomic_fetch_add(&g_page_free_calls, 1, __ATOMIC_RELAXED);
  } else if (size > PAGE_SIZE) {
    __atomic_fetch_add(&g_large_free_calls, 1, __ATOMIC_RELAXED);
  }
  size_t prev = __atomic_fetch_sub(&g_live_bytes, size, __ATOMIC_RELAXED);
  assert(prev >= size);
  free(value);
}

void* SKIP_copy_with_pages(void* obj, size_t nbr_pages, sk_cell_t* pages) {
  (void)obj;
  (void)nbr_pages;
  (void)pages;
  abort();
}
SKIP_gc_type_t* get_gc_type(char* obj) {
  (void)obj;
  abort();
}
uint32_t SKIP_is_string(char* obj) {
  (void)obj;
  abort();
}
sk_string_t* get_sk_string(char* obj) {
  (void)obj;
  abort();
}
void sk_stack_init(sk_stack_t* st, size_t cap) {
  (void)st;
  (void)cap;
  abort();
}
void sk_stack_free(sk_stack_t* st) {
  (void)st;
  abort();
}
void sk_stack_push(sk_stack_t* st, void** value, void** slot) {
  (void)st;
  (void)value;
  (void)slot;
  abort();
}
sk_value_t sk_stack_pop(sk_stack_t* st) {
  (void)st;
  abort();
}

__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t code) {
  (void)code;
  abort();
}

static void reset_counters(void) {
  SKIP_Obstack_trim_pool();
  assert(__atomic_load_n(&g_live_bytes, __ATOMIC_SEQ_CST) == 0);
  __atomic_store_n(&g_malloc_calls, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&g_page_malloc_calls, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&g_page_free_calls, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n(&g_large_free_calls, 0, __ATOMIC_SEQ_CST);
}

static void test_page_reuse(void) {
  reset_counters();
  void* first_ptr = NULL;
  for (int i = 0; i < 64; i++) {
    sk_saved_obstack_t* saved = SKIP_new_Obstack();
    char* p = SKIP_Obstack_alloc(64);
    memset(p, i & 0xFF, 64);
    if (i == 0) {
      first_ptr = p;
    } else {
      assert(p == first_ptr);
    }
    SKIP_destroy_Obstack(saved);
  }
  assert(g_page_malloc_calls == 1);
  assert(g_page_free_calls == 0);
  assert(sk_page_pool_count == 1);
  assert(g_live_bytes == PAGE_SIZE);

  SKIP_Obstack_trim_pool();
  assert(sk_page_pool_count == 0);
  assert(g_page_free_calls == 1);
  assert(g_live_bytes == 0);
}

static void test_cap_enforcement(void) {
  reset_counters();
  const size_t overflow = 8;
  const size_t total = SK_OBSTACK_POOL_CAP + overflow;

  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  // SKIP_new_Obstack already allocated 1 page; add (total - 1) more.
  for (size_t i = 1; i < total; i++) {
    sk_new_page();
    char* p = SKIP_Obstack_alloc(32);
    memset(p, 0xAB, 32);
  }
  assert(g_page_malloc_calls == total);
  SKIP_destroy_Obstack(saved);

  // Exactly SK_OBSTACK_POOL_CAP pages stay warm; excess pages are freed.
  assert(sk_page_pool_count == SK_OBSTACK_POOL_CAP);
  assert(g_page_free_calls == overflow);
  assert(g_live_bytes == SK_OBSTACK_POOL_CAP * PAGE_SIZE);

  // Re-allocating SK_OBSTACK_POOL_CAP pages must hit the warm pool with zero
  // fresh sk_malloc calls.
  size_t mallocs_before = g_page_malloc_calls;
  saved = SKIP_new_Obstack();
  for (size_t i = 1; i < SK_OBSTACK_POOL_CAP; i++) {
    sk_new_page();
  }
  assert(g_page_malloc_calls == mallocs_before);
  assert(sk_page_pool_count == 0);

  // One more page forces a fresh sk_malloc.
  sk_new_page();
  assert(g_page_malloc_calls == mallocs_before + 1);

  SKIP_destroy_Obstack(saved);
  assert(sk_page_pool_count == SK_OBSTACK_POOL_CAP);
  assert(g_page_free_calls == overflow + 1);

  SKIP_Obstack_trim_pool();
  assert(sk_page_pool_count == 0);
  assert(g_live_bytes == 0);
}

static void test_large_page_bypass(void) {
  reset_counters();
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  char* large = SKIP_Obstack_alloc(PAGE_SIZE + 4096);
  large[0] = 0x5A;
  large[PAGE_SIZE + 4095] = 0x5A;
  SKIP_destroy_Obstack(saved);

  // The large page was freed immediately; only the normal page was pooled.
  assert(g_large_free_calls == 1);
  assert(sk_page_pool_count == 1);
  assert(g_live_bytes == PAGE_SIZE);

  SKIP_Obstack_trim_pool();
  assert(sk_page_pool_count == 0);
  assert(g_live_bytes == 0);
}

typedef struct {
  int tid;
  size_t pages_requested;
} worker_arg_t;

static void* pool_worker(void* raw) {
  worker_arg_t* arg = (worker_arg_t*)raw;
  size_t requested = 0;
  for (int iter = 0; iter < 24; iter++) {
    sk_saved_obstack_t* saved = SKIP_new_Obstack();
    requested++;
    size_t extra_pages = (size_t)((iter + arg->tid) % 3);
    for (size_t p = 0; p < extra_pages; p++) {
      sk_new_page();
      requested++;
      char* buf = SKIP_Obstack_alloc(128);
      memset(buf, (iter + arg->tid) & 0xFF, 128);
      assert((unsigned char)buf[0] == ((iter + arg->tid) & 0xFF));
      assert((unsigned char)buf[127] == ((iter + arg->tid) & 0xFF));
    }
    if ((iter % 8) == (arg->tid % 8)) {
      char* big = SKIP_Obstack_alloc(PAGE_SIZE + 512);
      big[0] = (char)arg->tid;
      big[PAGE_SIZE + 511] = (char)iter;
      assert(big[0] == (char)arg->tid);
      assert(big[PAGE_SIZE + 511] == (char)iter);
    }
    SKIP_destroy_Obstack(saved);
    if (arg->tid == 0 && (iter % 6) == 5) {
      SKIP_Obstack_trim_pool();
    }
  }
  arg->pages_requested = requested;
  return NULL;
}

static void test_multithreaded_pool(void) {
  reset_counters();
  enum { NTHREADS = 8 };
  pthread_t threads[NTHREADS];
  worker_arg_t args[NTHREADS];
  for (int i = 0; i < NTHREADS; i++) {
    args[i] = (worker_arg_t){.tid = i, .pages_requested = 0};
    assert(pthread_create(&threads[i], NULL, pool_worker, &args[i]) == 0);
  }
  size_t total_requested = 0;
  for (int i = 0; i < NTHREADS; i++) {
    assert(pthread_join(threads[i], NULL) == 0);
    total_requested += args[i].pages_requested;
  }
  assert(sk_page_pool_count <= SK_OBSTACK_POOL_CAP);
  assert(g_page_malloc_calls < total_requested);

  SKIP_Obstack_trim_pool();
  assert(sk_page_pool_count == 0);
  assert(g_live_bytes == 0);
}

static int g_fork_stop = 0;

static void* fork_churn_worker(void* raw) {
  int tid = *(int*)raw;
  size_t iter = 0;
  while (!__atomic_load_n(&g_fork_stop, __ATOMIC_ACQUIRE)) {
    sk_saved_obstack_t* saved = SKIP_new_Obstack();
    char* p = SKIP_Obstack_alloc(64);
    p[0] = (char)(tid ^ (int)iter);
    SKIP_destroy_Obstack(saved);
    if (tid == 0 && (iter % 16) == 15) {
      SKIP_Obstack_trim_pool();
    }
    iter++;
  }
  return NULL;
}

static void test_fork_under_contention(void) {
  reset_counters();
  __atomic_store_n(&g_fork_stop, 0, __ATOMIC_RELEASE);

  enum { NTHREADS = 4, NFORKS = 24 };
  pthread_t threads[NTHREADS];
  int tids[NTHREADS];
  for (int i = 0; i < NTHREADS; i++) {
    tids[i] = i;
    assert(pthread_create(&threads[i], NULL, fork_churn_worker, &tids[i]) == 0);
  }

  for (int i = 0; i < NFORKS; i++) {
    // Exercise the pool on the parent thread too so atfork is registered before
    // the first fork even if workers have not started yet.
    sk_saved_obstack_t* psaved = SKIP_new_Obstack();
    (void)SKIP_Obstack_alloc(32);
    SKIP_destroy_Obstack(psaved);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      // Guard against deadlock hanging the test if sk_page_pool_lock were ever
      // inherited locked in the child.
      alarm(10);
      sk_saved_obstack_t* csaved = SKIP_new_Obstack();
      char* buf = SKIP_Obstack_alloc(128);
      memset(buf, 0x5C, 128);
      sk_new_page();
      char* buf2 = SKIP_Obstack_alloc(64);
      memset(buf2, 0x3A, 64);
      SKIP_destroy_Obstack(csaved);
      SKIP_Obstack_trim_pool();
      _exit(0);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }

  __atomic_store_n(&g_fork_stop, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < NTHREADS; i++) {
    assert(pthread_join(threads[i], NULL) == 0);
  }
  assert(sk_page_pool_count <= SK_OBSTACK_POOL_CAP);

  SKIP_Obstack_trim_pool();
  assert(sk_page_pool_count == 0);
  assert(g_live_bytes == 0);
}

int main(void) {
  test_page_reuse();
  test_cap_enforcement();
  test_large_page_bypass();
  test_multithreaded_pool();
  test_fork_under_contention();
  puts("obstack pool native: OK");
  return 0;
}
