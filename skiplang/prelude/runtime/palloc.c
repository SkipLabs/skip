#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

/*****************************************************************************/
/* Persistent memory storage. */
/*****************************************************************************/

#ifdef __ELF__
#include <elf.h>
#endif
#include <errno.h>
#include <fcntl.h>
#ifdef __linux__
#include <linux/falloc.h>
#include <sys/syscall.h>
#endif
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <dlfcn.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <spawn.h>
#endif

#include "alloc_size_classes.h"
#include "rapidhash.h"
#include "runtime.h"

// The default maximum mapping capacity: a persistent file grows on demand up
// to this bound (see sk_grow_mapping). The bound costs nothing up front —
// files start at INITIAL_CAPACITY and grow sparsely — so it can stay large.
// SKIP_CAPACITY / --capacity lower or raise the bound per workload.
#define DEFAULT_CAPACITY (1024L * 1024L * 1024L * 64L)
// A persistent file starts this small (or at the requested capacity when it
// is smaller) and grows on demand, so starting a process commits little
// disk up front. The anonymous heap has no file, so it is mapped at the full
// capacity up front; MAP_NORESERVE keeps that sparse.
#define INITIAL_CAPACITY (1024L * 1024L * 64L)
#ifdef __APPLE__
// macOS refuses fixed mappings below 0x7000000000 with EPERM.
#define BOTTOM_ADDR ((void*)0x0000010000000000)
#define BLOBS_BOTTOM_ADDR ((void*)0x0000020000000000)
#define VTABLE_ARENA_ADDR ((void*)0x0000030000000000)
#else
#define BOTTOM_ADDR ((void*)0x0000001000000000)
#define BLOBS_BOTTOM_ADDR ((void*)0x0000010000000000)
#define VTABLE_ARENA_ADDR ((void*)0x0000020000000000)
#endif
#define VTABLE_ARENA_SIZE ((size_t)256 * 1024 * 1024)
#define BLOBS_INITIAL_CAPACITY (1024L * 1024L * 4L)
#define FTABLE_SIZE 512
_Static_assert(sizeof(void*) == 8, "palloc.c requires 64-bit pointers");
_Static_assert(SK_ALLOC_SLOT_COUNT <= FTABLE_SIZE,
               "persistent free table too small");

// Homogeneous 64 KiB segment allocator for persistent pools (both pointer
// graph and binary blobs). Chunks <= 16 KiB live in homogeneous 64 KiB
// segments; when a segment's live_count reaches 0, its tail pages are returned
// to the OS (MADV_DONTNEED + FALLOC_FL_PUNCH_HOLE) and the segment is reused
// by any size class. Chunks > 16 KiB occupy 64 KiB-aligned extents with no
// inline header and are punched/reused on free.
#define SK_SEG_SIZE ((size_t)65536)
#define SK_SEG_MASK (SK_SEG_SIZE - 1)
#define SK_SEG_HDR_SIZE ((size_t)64)
#define SK_SEG_SMALL_MAX ((size_t)16384)
#define SK_SMALL_SLOT_COUNT 88
#define SK_OS_PAGE_SIZE ((size_t)4096)

#define SK_SEG_FLAG_STR_POOL ((uint16_t)1u)
#define SK_PARTIAL_BUCKETS 4

typedef struct sk_seg {
  uint16_t slot;
  // 0 = not in partial list; 1..SK_PARTIAL_BUCKETS = in fill bucket (val - 1).
  uint16_t in_partial;
  uint32_t live_count;
  uint32_t bump_off;
  uint16_t flags;
  uint16_t cap;
  void* free_list;
  struct sk_seg* prev;
  struct sk_seg* next;
  // Cached fill-bucket thresholds for single-compare alloc/free hot paths:
  //   alloc boundary iff live_count >= hi_thresh (catches promote AND full)
  //   free  boundary iff live_count <  lo_thresh (catches empty, demote, full)
  uint16_t hi_thresh;
  uint16_t lo_thresh;
  uint32_t reserved0;
  uint64_t reserved[2];
} sk_seg_t;
_Static_assert(sizeof(sk_seg_t) == SK_SEG_HDR_SIZE,
               "sk_seg_t must be 64 bytes");

typedef struct sk_partial_lists {
  // Cached head of the highest non-empty fill bucket per slot for O(1)
  // single-load allocation without scanning `buckets[slot][3..0]`.
  sk_seg_t* active[SK_SMALL_SLOT_COUNT];
  // Fill-ratio buckets per small size class so allocation prefers fuller
  // segments and sparse segments naturally drain to FALLOC_FL_PUNCH_HOLE in
  // O(1): 0 = [0%, 25%), 1 = [25%, 50%), 2 = [50%, 75%), 3 = [75%, 100%).
  sk_seg_t* buckets[SK_SMALL_SLOT_COUNT][SK_PARTIAL_BUCKETS];
} sk_partial_lists_t;

typedef struct sk_pool {
  sk_partial_lists_t partial;
  void* large_free[FTABLE_SIZE];
  sk_seg_t* free_segs;
  uint64_t free_seg_count;
  uint64_t large_free_bytes;
  uint64_t large_free_count;
  uint64_t punched_bytes;
  uint64_t compact_unreclaimable_segs;
} sk_pool_t;

/*****************************************************************************/
/* Persistent constants. */
/*****************************************************************************/

void*** pconsts = NULL;

/*****************************************************************************/
/* Database capacity. */
/*****************************************************************************/

size_t* capacity = NULL;

// Backing fd of the active persistent mapping (-1 in anonymous mode). The
// virtual address range spans the full *capacity at BOTTOM_ADDR up front,
// while the file's logical size starts at INITIAL_CAPACITY (or *capacity if
// smaller) and grows via ftruncate on demand; ginfo->end tracks the current
// file-backed limit.
static int sk_data_fd = -1;
static int sk_blobs_fd = -1;
static void* sk_mapped_data_base = NULL;
static size_t sk_mapped_data_size = 0;
static void* sk_mapped_blobs_base = NULL;
static size_t sk_mapped_blobs_size = 0;

// Bounds of the initial anonymous graph and blobs heaps retained read-only
// after a deferred `sk_open_persistent_heap()` call so live stack/GC/obstack
// references survive while `intern.c` deep-copies them before persisting.
char* sk_bootstrap_heap_start = NULL;
char* sk_bootstrap_heap_end = NULL;
char* sk_bootstrap_blobs_start = NULL;
char* sk_bootstrap_blobs_end = NULL;
static void* sk_anon_mapping_base = NULL;
static size_t sk_anon_mapping_size = 0;
static void* sk_anon_blobs_base = NULL;
static size_t sk_anon_blobs_size = 0;
static uintptr_t sk_bootstrap_va_start = 0;
static size_t sk_bootstrap_va_len = 0;
static uintptr_t sk_bootstrap_blobs_va_start = 0;
static size_t sk_bootstrap_blobs_va_len = 0;
#ifdef __APPLE__
static char** sk_saved_argv = NULL;
#endif

/*****************************************************************************/
/* Gensym. */
/*****************************************************************************/

uint64_t* gid;

uint64_t SKIP_genSym(uint64_t largerThan) {
  if (largerThan > 1024L * 1024L * 1024L) {
    fprintf(stderr, "ID too large: %" PRIu64 "\n", largerThan);
    exit(2);
  }

  uint64_t cur = __atomic_load_n(gid, __ATOMIC_RELAXED);
  for (;;) {
    uint64_t result = largerThan >= cur ? largerThan + 1 : cur;
    uint64_t next = result + 1;
    if (__atomic_compare_exchange_n(gid, &cur, next, 1, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
      return result;
    }
  }
}

/*****************************************************************************/
/* The global information structure. */
/*****************************************************************************/

typedef struct ginfo {
  sk_pool_t pool;
  Contexts contexts;
  char* head;
  char* end;
  char* fileName;
  size_t total_palloc_size;
} ginfo_t;

ginfo_t* ginfo = NULL;

typedef struct binfo {
  sk_pool_t pool;
  // Dedicated partial-segment lists for interned strings (`str_tab`). Sharing
  // `pool.free_segs` / `pool.large_free` lets emptied 64 KiB string segments be
  // reused by ephemeral `noscan` blobs (and vice versa), while keeping pinned
  // interned strings out of `pool.partial` so they never trap ephemeral blobs
  // or inflate `sk_pool_reclaimable_segs(&binfo->pool)`.
  sk_partial_lists_t str_partial;
  char* head;
  char* end;
  size_t total_palloc_size;
  char** str_tab;
  size_t str_tab_cap;
  size_t str_tab_len;
  size_t str_tab_bytes;
} binfo_t;

static binfo_t* binfo = NULL;
static char* blobs_base = NULL;
static size_t* blobs_capacity = NULL;

/*****************************************************************************/
/* Global locking. */
/*****************************************************************************/

pthread_mutexattr_t* gmutex_attr;
pthread_mutex_t* gmutex = (void*)1234;

// This is only used for debugging purposes
int sk_is_locked = 0;
// sk_is_locked is process-wide; this says whether the calling thread holds the
// global lock (available on all platforms so helpers never bypass or deadlock).
static __thread int sk_thread_has_lock = 0;

int sk_thread_holds_global_lock(void) {
  return sk_thread_has_lock;
}

void sk_check_has_lock() {
  if ((ginfo->fileName != NULL) && !sk_thread_has_lock) {
    fprintf(stderr, "INTERNAL ERROR: unsafe operation\n");
    SKIP_throw_cruntime(ERROR_INTERNAL_LOCK);
  }
}

static void sk_sync_vtable_arena_locked(void);

static char* sk_open_heap_path = NULL;

static void sk_set_open_heap_path(const char* fileName) {
  free(sk_open_heap_path);
  sk_open_heap_path = NULL;
  if (fileName != NULL) {
    size_t len = strlen(fileName) + 1;
    sk_open_heap_path = (char*)malloc(len);
    if (sk_open_heap_path != NULL) {
      memcpy(sk_open_heap_path, fileName, len);
    }
  }
}

#ifdef __APPLE__
// macOS has no robust process-shared mutexes: a process dying while holding
// the global lock would block every other user of the file forever. Instead,
// every user flocks a sidecar "<file>.lock", which the kernel releases when
// its holder dies. It cannot be the mapping itself, whose flock is the users'
// lease (see sk_load_mapping). An flock belongs to the open file description,
// shared by all threads, so a process-local mutex serializes threads first.
static int sk_global_lock_fd = -1;
static pid_t sk_global_lock_pid = -1;
static char* sk_global_lock_path = NULL;
static pthread_mutex_t sk_global_thread_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t sk_global_lock_atfork_once = PTHREAD_ONCE_INIT;

static int sk_flock(int fd, int operation);

static void sk_global_lock_atfork_child(void) {
  pthread_mutex_init(&sk_global_thread_lock, NULL);
  if (sk_global_lock_fd >= 0) {
    close(sk_global_lock_fd);
    sk_global_lock_fd = -1;
  }
  sk_is_locked = 0;
  sk_thread_has_lock = 0;
  sk_global_lock_pid = 0;
}

static void sk_global_lock_register_atfork(void) {
  (void)pthread_atfork(NULL, NULL, sk_global_lock_atfork_child);
}

static void sk_global_lock_reopen_if_forked(void) {
  pid_t cur_pid = getpid();
  if (sk_global_lock_fd >= 0 && sk_global_lock_pid == cur_pid) {
    return;
  }
  if (sk_global_lock_path == NULL) {
    return;
  }
  if (sk_global_lock_fd >= 0) {
    close(sk_global_lock_fd);
    sk_global_lock_fd = -1;
  }
  sk_global_lock_fd =
      open(sk_global_lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (sk_global_lock_fd >= 0) {
    sk_global_lock_pid = cur_pid;
  }
}

// The mutex in the mapping is unused on macOS.
void sk_global_lock_init() {}

static void sk_global_lock_open(const char* fileName) {
  pthread_once(&sk_global_lock_atfork_once, sk_global_lock_register_atfork);
  pid_t cur_pid = getpid();
  size_t length = strlen(fileName);
  char* lockName = malloc(length + sizeof(".lock"));
  if (lockName == NULL) {
    perror("malloc");
    exit(ERROR_LOCKING);
  }
  memcpy(lockName, fileName, length);
  memcpy(lockName + length, ".lock", sizeof(".lock"));
  if (sk_global_lock_pid == cur_pid && sk_thread_has_lock) {
    if (sk_global_lock_fd >= 0 && sk_global_lock_path != NULL &&
        strcmp(sk_global_lock_path, lockName) == 0) {
      free(lockName);
      return;
    }
    fprintf(stderr,
            "Internal error: switching persistent lock file while locked\n");
    free(lockName);
    exit(ERROR_LOCKING);
  }
  pthread_mutex_lock(&sk_global_thread_lock);
  if (sk_global_lock_fd >= 0 && sk_global_lock_pid == cur_pid &&
      sk_global_lock_path != NULL &&
      strcmp(sk_global_lock_path, lockName) == 0) {
    pthread_mutex_unlock(&sk_global_thread_lock);
    free(lockName);
    return;
  }
  if (sk_global_lock_pid != cur_pid) {
    sk_is_locked = 0;
    sk_thread_has_lock = 0;
  } else if (sk_is_locked) {
    pthread_mutex_unlock(&sk_global_thread_lock);
    fprintf(stderr,
            "Internal error: switching persistent lock file while locked\n");
    free(lockName);
    exit(ERROR_LOCKING);
  }
  if (sk_global_lock_fd >= 0) {
    close(sk_global_lock_fd);
    sk_global_lock_fd = -1;
  }
  sk_global_lock_fd = open(lockName, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (sk_global_lock_fd == -1) {
    pthread_mutex_unlock(&sk_global_thread_lock);
    perror("ERROR: could not open persistent lock file");
    free(lockName);
    exit(ERROR_LOCKING);
  }
  sk_global_lock_pid = cur_pid;
  free(sk_global_lock_path);
  sk_global_lock_path = lockName;
  pthread_mutex_unlock(&sk_global_thread_lock);
}

void sk_global_lock() {
  if (ginfo == NULL || ginfo->fileName == NULL) {
    return;
  }

  if (pthread_mutex_lock(&sk_global_thread_lock) != 0) {
    perror("Internal error: locking failed");
    exit(ERROR_LOCKING);
  }
  sk_global_lock_reopen_if_forked();
  if (sk_global_lock_fd < 0 || sk_flock(sk_global_lock_fd, LOCK_EX) != 0) {
    pthread_mutex_unlock(&sk_global_thread_lock);
    perror("Internal error: locking failed");
    exit(ERROR_LOCKING);
  }
  sk_is_locked = 1;
  sk_thread_has_lock = 1;
  sk_sync_vtable_arena_locked();
}

int sk_global_trylock(void) {
  if (ginfo == NULL || ginfo->fileName == NULL) {
    return 1;
  }
  if (sk_global_lock_fd < 0 && sk_global_lock_path == NULL) {
    return 0;
  }
  if (pthread_mutex_trylock(&sk_global_thread_lock) != 0) {
    return 0;
  }
  sk_global_lock_reopen_if_forked();
  if (sk_global_lock_fd < 0 ||
      sk_flock(sk_global_lock_fd, LOCK_EX | LOCK_NB) != 0) {
    pthread_mutex_unlock(&sk_global_thread_lock);
    return 0;
  }
  sk_is_locked = 1;
  sk_thread_has_lock = 1;
  sk_sync_vtable_arena_locked();
  return 1;
}

void sk_global_unlock() {
  if (ginfo == NULL || ginfo->fileName == NULL) {
    return;
  }

  sk_is_locked = 0;
  sk_thread_has_lock = 0;
  if (sk_global_lock_fd < 0 || sk_global_lock_pid != getpid() ||
      sk_flock(sk_global_lock_fd, LOCK_UN) != 0 ||
      pthread_mutex_unlock(&sk_global_thread_lock) != 0) {
    perror("Internal error: global unlocking failed");
    exit(ERROR_LOCKING);
  }
}

#else  // __APPLE__

void sk_global_lock_init() {
  memset(gmutex, 0, sizeof(*gmutex));
  pthread_mutexattr_init(gmutex_attr);
  pthread_mutexattr_setpshared(gmutex_attr, PTHREAD_PROCESS_SHARED);
#ifndef __APPLE__
  pthread_mutexattr_setrobust(gmutex_attr, PTHREAD_MUTEX_ROBUST);
#endif
  pthread_mutex_init(gmutex, gmutex_attr);
}

void sk_global_lock() {
  if (ginfo == NULL || ginfo->fileName == NULL) {
    return;
  }

  int code = pthread_mutex_lock(gmutex);

  if (code == 0) {
    sk_is_locked = 1;
    sk_thread_has_lock = 1;
    sk_sync_vtable_arena_locked();
    return;
  }

#ifndef __APPLE__
  if (code == EOWNERDEAD) {
    if (pthread_mutex_consistent(gmutex) != 0) {
      perror("Internal error: mutex recovery failed");
      exit(ERROR_LOCKING);
    }
    sk_is_locked = 1;
    sk_thread_has_lock = 1;
    sk_sync_vtable_arena_locked();
    return;
  }
#endif

  perror("Internal error: locking failed");
  exit(ERROR_LOCKING);
}

int sk_global_trylock(void) {
  if (ginfo == NULL || ginfo->fileName == NULL) {
    return 1;
  }
  int code = pthread_mutex_trylock(gmutex);
  if (code == 0) {
    sk_is_locked = 1;
    sk_thread_has_lock = 1;
    sk_sync_vtable_arena_locked();
    return 1;
  }
#ifndef __APPLE__
  if (code == EOWNERDEAD) {
    if (pthread_mutex_consistent(gmutex) != 0) {
      (void)pthread_mutex_unlock(gmutex);
      return 0;
    }
    sk_is_locked = 1;
    sk_thread_has_lock = 1;
    sk_sync_vtable_arena_locked();
    return 1;
  }
#endif
  return 0;
}

void sk_global_unlock() {
  if (ginfo == NULL || ginfo->fileName == NULL) {
    return;
  }

  sk_is_locked = 0;
  sk_thread_has_lock = 0;
  int code = pthread_mutex_unlock(gmutex);

  if (code == 0) {
    return;
  }

  perror("Internal error: global unlocking failed");
  exit(ERROR_LOCKING);
}
#endif  // __APPLE__

/*****************************************************************************/
/* Mutexes/Condition variables. */
/*****************************************************************************/

static SKIP_gc_type_t* sk_mutex_ty = NULL;
static SKIP_gc_type_t* sk_cond_ty = NULL;

void SKIP_palloc_register_pinned_types(void* mutex_sample, void* cond_sample) {
  if (sk_mutex_ty == NULL && mutex_sample != NULL) {
    sk_mutex_ty = get_gc_type((char*)mutex_sample);
  }
  if (sk_cond_ty == NULL && cond_sample != NULL) {
    sk_cond_ty = get_gc_type((char*)cond_sample);
  }
}

#ifdef __APPLE__
// Darwin's pthread_mutex_t (64 bytes) does not fit in a Skip Mutex object, so
// the object holds a pointer to a mutex in the persistent heap, which
// SKIP_unfreeze_lock follows. The mutex lives as long as the heap.
void SKIP_mutex_init(pthread_mutex_t** handle) {
  int was_locked = sk_thread_has_lock;
  if (!was_locked) {
    sk_global_lock();
  }
  pthread_mutex_t* lock = sk_palloc(sizeof(pthread_mutex_t));
  if (!was_locked) {
    sk_global_unlock();
  }
  *handle = lock;
#else
void SKIP_mutex_init(pthread_mutex_t* lock) {
  if (sizeof(pthread_mutex_t) > 48) {
    fprintf(stderr, "Internal error: mutex object too large for this arch\n");
  }
#endif
  pthread_mutexattr_t mutex_attr_holder;
  pthread_mutexattr_t* mutex_attr = &mutex_attr_holder;
  pthread_mutexattr_init(mutex_attr);
  pthread_mutexattr_setpshared(mutex_attr, PTHREAD_PROCESS_SHARED);
#ifndef __APPLE__
  pthread_mutexattr_setrobust(mutex_attr, PTHREAD_MUTEX_ROBUST);
#endif
  pthread_mutex_init(lock, mutex_attr);
}

void SKIP_mutex_lock(pthread_mutex_t* lock) {
  int code = pthread_mutex_lock(lock);

  if (code == 0) {
    return;
  }

#ifndef __APPLE__
  if (code == EOWNERDEAD) {
    pthread_mutex_consistent(lock);
    return;
  }
#endif

  fprintf(stderr, "Internal error: locking failed\n");
  exit(ERROR_LOCKING);
}

void SKIP_mutex_unlock(pthread_mutex_t* lock) {
  int code = pthread_mutex_unlock(lock);

  if (code == 0) {
    return;
  }

  fprintf(stderr, "Internal error: unlocking failed, %d\n", code);
  exit(ERROR_LOCKING);
}

void SKIP_cond_init(pthread_cond_t* cond) {
#ifdef __APPLE__
  _Static_assert(sizeof(pthread_cond_t) <= 48,
                 "pthread_cond_t must fit in a Skip Condition object");
#else
  if (sizeof(pthread_mutex_t) > 48) {
    fprintf(stderr, "Internal error: mutex object too large for this arch\n");
  }
#endif
  pthread_condattr_t cond_attr_value;
  pthread_condattr_t* cond_attr = &cond_attr_value;
  pthread_condattr_init(cond_attr);
  pthread_condattr_setpshared(cond_attr, PTHREAD_PROCESS_SHARED);
  pthread_cond_init(cond, cond_attr);
}

void* SKIP_freeze_lock(void* x) {
  if (sk_mutex_ty == NULL && x != NULL) {
    sk_mutex_ty = get_gc_type((char*)x);
  }
  return x;
}

void* SKIP_unfreeze_lock(void* x) {
#ifdef __APPLE__
  return *(void**)x;
#else
  return x;
#endif
}

void* SKIP_freeze_cond(void* x) {
  if (sk_cond_ty == NULL && x != NULL) {
    sk_cond_ty = get_gc_type((char*)x);
  }
  return x;
}

void* SKIP_unfreeze_cond(void* x) {
  return x;
}

void SKIP_cond_wait(pthread_cond_t* x, pthread_mutex_t* y) {
  pthread_cond_wait(x, y);
}

int32_t SKIP_cond_timedwait(pthread_cond_t* x, pthread_mutex_t* y,
                            uint32_t secs) {
  struct timeval tv;
  struct timespec ts;
  gettimeofday(&tv, NULL);
  ts.tv_sec = tv.tv_sec + secs;
  ts.tv_nsec = 0;
  return (int32_t)pthread_cond_timedwait(x, y, &ts);
}

int32_t SKIP_cond_broadcast(void* c) {
  return (int32_t)pthread_cond_broadcast(c);
}

/*****************************************************************************/
/* Debugging support for contexts. Set CTX_TABLE to 1 to use. */
/*****************************************************************************/

#ifdef CTX_TABLE
char* ctx_table[CTX_TABLE_CAPACITY];
size_t ctx_table_size = 0;

int sk_find_ctx(char* context) {
  int i;
  for (i = 0; i < ctx_table_size; i++) {
    if (context == ctx_table[i]) {
      return i;
    }
  }
  return -1;
}

void sk_remove_ctx(char* context) {
  int i = sk_find_ctx(context);
  if (i >= 0) {
    ctx_table[i] = ctx_table[--ctx_table_size];
  }
}

void sk_clean_ctx_table() {
  int i = 0;
  int j = 0;
  for (; j < ctx_table_size; j++) {
    int rcount = sk_get_ref_count(ctx_table[j]);
    if (rcount < 0) {
      fprintf(stderr, "Error: CTX_TABLE found negative ref count");
      exit(ERROR_CONTEXT_CHECK);
    }
    if (rcount == 0) {
      continue;
    }
    if (i != j) {
      ctx_table[i] = ctx_table[j];
    }
    i++;
  }
  ctx_table_size = i;
}

void sk_print_ctx_table() {
  int i = 0;
  fprintf(stderr, "---- CTX TABLE BEGIN -----\n");
  for (; i < ctx_table_size; i++) {
    fprintf(stderr, "%p, REF_COUNT: %lu\n", ctx_table[i],
            sk_get_ref_count(ctx_table[i]));
  }
  fprintf(stderr, "---- CTX TABLE END -------\n");
}

void sk_add_ctx(char* context) {
  int i = sk_find_ctx(context);
  if (i < 0) {
    if (ctx_table_size >= CTX_TABLE_CAPACITY) {
      fprintf(stderr, "Error: CTX_TABLE reached maximum capacity");
      exit(ERROR_CONTEXT_CHECK);
    }
    ctx_table[ctx_table_size] = context;
    ctx_table_size++;
  }
}

#endif

/*****************************************************************************/
/* Global context access primitives. */
/*****************************************************************************/

Contexts SKIP_contexts_get_unsafe() {
  Contexts contexts = ginfo->contexts;

  if (contexts != NULL) {
    sk_incr_ref_count(contexts);
  }

  return contexts;
}

uint32_t SKIP_has_context(Fork fork) {
  sk_global_lock();
  Contexts contexts = ginfo->contexts;
  uint32_t result =
      contexts != NULL ? SKIP_has_fork_context(contexts, fork) : 0;
  sk_global_unlock();
  return result;
}

SkipInt SKIP_context_ref_count() {
  char* context = ginfo->contexts;

  if (context == NULL) {
    return (SkipInt)0;
  } else {
    return sk_get_ref_count(context);
  }
}

Contexts SKIP_contexts_get() {
  sk_global_lock();
  Contexts context = SKIP_contexts_get_unsafe();
  sk_global_unlock();

  return context;
}

void sk_contexts_set_unsafe(Contexts obj) {
  ginfo->contexts = obj;
#ifdef CTX_TABLE
  sk_add_ctx(obj);
#endif
}

void sk_contexts_set(Contexts obj) {
  sk_global_lock();
  ginfo->contexts = obj;
  sk_global_unlock();
}

/*****************************************************************************/
/* File name parser (from the command line arguments). */
/*****************************************************************************/

static char* parse_args(int argc, char** argv, int* is_init) {
  // FIXME
  if (argc > 0 && strcmp(argv[0], "skargo") == 0) {
    return NULL;
  }

  int i;
  int idx = -1;

  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--data") == 0 || strcmp(argv[i], "--init") == 0) {
      if (strcmp(argv[i], "--init") == 0) {
        *is_init = 1;
      }
      if (i + 1 >= argc) {
        fprintf(stderr, "Error: --data/--init expects a file name");
        exit(ERROR_ARG_PARSE);
      }
      if (idx != -1) {
        fprintf(stderr, "Error: incompatible --data/--init options");
        exit(ERROR_ARG_PARSE);
      }
      idx = i + 1;
    }
  }

  if (idx == -1) {
    return NULL;
  } else {
    return argv[idx];
  }
}

// Parse a byte count, optionally suffixed with K/M/G (case-insensitive,
// multipliers 1024, 1024^2, 1024^3). On malformed input or size_t overflow,
// writes to stderr citing `source` and exits with code 2.
static size_t parse_capacity_value(const char* str, const char* source) {
  if (str[0] < '0' || str[0] > '9') {
    fprintf(stderr,
            "%s expects an integer (optionally suffixed with K, M, or G)\n",
            source);
    exit(2);
  }
  size_t value = 0;
  int j = 0;
  while (str[j] >= '0' && str[j] <= '9') {
    size_t digit = (size_t)(str[j] - '0');
    if (value > (SIZE_MAX - digit) / 10) {
      fprintf(stderr, "%s: value out of range\n", source);
      exit(2);
    }
    value = value * 10 + digit;
    j++;
  }
  size_t multiplier = 1;
  if (str[j] != 0) {
    char c = str[j];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c == 'K') {
      multiplier = 1024L;
    } else if (c == 'M') {
      multiplier = 1024L * 1024L;
    } else if (c == 'G') {
      multiplier = 1024L * 1024L * 1024L;
    } else {
      fprintf(stderr,
              "%s expects an integer (optionally suffixed with K, M, or G)\n",
              source);
      exit(2);
    }
    if (str[j + 1] != 0) {
      fprintf(stderr,
              "%s expects an integer (optionally suffixed with K, M, or G)\n",
              source);
      exit(2);
    }
  }
  if (multiplier > 1 && value > SIZE_MAX / multiplier) {
    fprintf(stderr, "%s: value out of range\n", source);
    exit(2);
  }
  return value * multiplier;
}

size_t parse_capacity(int argc, char** argv) {
  int i;

  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--capacity") == 0) {
      if (i + 1 < argc) {
        // Preserve the existing quirk: `--capacity -<something>` silently
        // falls back to the default.
        if (argv[i + 1][0] == '-') {
          return DEFAULT_CAPACITY;
        }
        return parse_capacity_value(argv[i + 1], "--capacity");
      }
    }
  }

  const char* env = getenv("SKIP_CAPACITY");
  if (env != NULL && env[0] != '\0') {
    return parse_capacity_value(env, "SKIP_CAPACITY");
  }

  return DEFAULT_CAPACITY;
}

/*****************************************************************************/
/* Staging/commit. */
/*****************************************************************************/

void sk_commit(Contexts new_root, uint32_t sync) {
  if (ginfo->fileName == NULL) {
    sk_contexts_set_unsafe(new_root);
    return;
  }

  // First flush the allocated prefixes in both the binary blob mapping and
  // the pointer graph mapping so all newly written persistent objects hit disk
  // before the root pointer is updated.
  size_t used_len = (size_t)(ginfo->head - (char*)BOTTOM_ADDR);
  size_t root_len =
      (size_t)((char*)(&ginfo->contexts + 1) - (char*)BOTTOM_ADDR);
  __sync_synchronize();
  if (sync) {
    if (binfo != NULL && blobs_base != NULL) {
      size_t blobs_used = (size_t)(binfo->head - blobs_base);
      msync(blobs_base, blobs_used, MS_SYNC);
    }
    msync(BOTTOM_ADDR, used_len, MS_SYNC);
  }
  sk_contexts_set_unsafe(new_root);
  if (sync) {
    msync(BOTTOM_ADDR, root_len, MS_SYNC);
  }
}

/*****************************************************************************/
/* Disk-persisted state, a.k.a. file mapping. */
/*****************************************************************************/

typedef struct file_mapping file_mapping_t;

// A persistent heap holds absolute pointers into the executable that wrote it
// (vtables, type descriptors, constants), so only that exact executable may
// reopen it (or an upgraded binary validated via the persistent type catalog
// and vtable arena). The header records both the image's GNU build-id / Mach-O
// LC_UUID (#1606) and its runtime `image_base`.
#define SK_MAPPING_MAGIC 0x37504d4e504b53ULL  // "SKPNMP7" (little-endian)
#define SK_BLOBS_MAGIC 0x35424c42504b53ULL    // "SKPBLB5" (little-endian)
#define SK_BUILD_ID_MAX 64
#define SK_JOURNAL_FLAG_VALID (1u << 0)

typedef struct {
  uint64_t magic;
  file_mapping_t* bottom_addr;
  uint64_t db_nonce;
  uint64_t image_base;
  uint64_t runtime_abi_hash;
  uint32_t build_id_size;
  uint32_t reload_in_progress;
  unsigned char build_id[SK_BUILD_ID_MAX];
  // Rollback journal written before reload_in_progress = 1 so a first_user
  // reopening after a crash during reload can cleanly undo the partial append.
  uint32_t journal_type_count;
  uint32_t journal_vtable_arena_head;
  uint32_t journal_build_id_size;
  uint32_t journal_flags;
  uint64_t journal_image_base;
  unsigned char journal_build_id[SK_BUILD_ID_MAX];
} file_mapping_header_t;

typedef struct blob_mapping {
  uint64_t magic;
  uint64_t db_nonce;
  uint64_t runtime_abi_hash;
  void* bottom_addr;
  size_t capacity;
  binfo_t binfo_data;
} blob_mapping_t;

struct file_mapping {
  file_mapping_header_t header;
  pthread_mutexattr_t gmutex_attr;
  pthread_mutex_t gmutex;
  ginfo_t ginfo_data;
  uint64_t gid;
  size_t capacity;
  void** pconsts;
  size_t pconsts_len;
  // Append-only persistent type registry (lives in dedicated 64 KiB extents
  // in .blobs). Every class registered in this state.db has an immutable
  // [arena_offset, arena_offset + slot_capacity) slot inside VTABLE_ARENA_ADDR.
  sk_persisted_type_desc_t* type_entries;
  uint32_t type_count;
  uint32_t type_cap;
  size_t type_entries_bytes;
  // Immutable append-only 64 KiB extents holding saved SKIP_gc_type_t copies
  // (never moved or freed so sentinel vtables remain valid across growths and
  // across concurrent processes).
  uint8_t* type_gctype_cur;
  size_t type_gctype_off;
  size_t type_gctype_cur_cap;
  size_t type_gctype_total_bytes;
  uint32_t vtable_arena_head;
  uint32_t live_external_pointers;
  // Name-keyed persistent constants table (lives in dedicated 64 KiB extent
  // in .blobs).
  sk_const_entry_t* const_tab;
  size_t const_tab_cap;
  size_t const_tab_len;
  size_t const_tab_bytes;
  char persistent_fileName[1];
};
_Static_assert(sizeof(blob_mapping_t) <= SK_SEG_SIZE,
               "blob_mapping_t must fit in first 64 KiB segment");
_Static_assert(sizeof(file_mapping_t) <= SK_SEG_SIZE,
               "file_mapping_t must fit in first 64 KiB segment");

/*****************************************************************************/
/* File locks on persistent mappings. */
/*****************************************************************************/

// A blocking flock can fail with EINTR when a signal handler installed without
// SA_RESTART runs while waiting; retry instead of treating that as an error.
static int sk_flock(int fd, int operation) {
  int rv;
  while ((rv = flock(fd, operation)) != 0 && errno == EINTR) {
  }
  return rv;
}

// Serializes the LOCK_EX|LOCK_NB first-user probe against the non-atomic
// flock(LOCK_EX) -> flock(LOCK_SH) downgrade window. On Linux, F_OFD_SETLKW
// is independent of flock(2); on macOS/BSD (where fcntl F_SETLKW conflicts
// with flock(2) on the same vnode), we use a dedicated `<file>.txlock`
// sidecar with flock(2).
static pthread_mutex_t sk_transition_thread_lock = PTHREAD_MUTEX_INITIALIZER;

#if defined(F_OFD_SETLKW) && !defined(__APPLE__)
static void sk_data_transition_open(const char* fileName) {
  (void)fileName;
}

static void sk_data_transition_lock(int fd) {
  pthread_mutex_lock(&sk_transition_thread_lock);
  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start = 0;
  fl.l_len = 1;
  int rv;
  while ((rv = fcntl(fd, F_OFD_SETLKW, &fl)) != 0 && errno == EINTR) {
  }
  if (rv != 0) {
    pthread_mutex_unlock(&sk_transition_thread_lock);
    perror("ERROR: could not lock persistent lease transition");
    exit(ERROR_LOCKING);
  }
}

static void sk_data_transition_unlock(int fd) {
  struct flock fl;
  memset(&fl, 0, sizeof(fl));
  fl.l_type = F_UNLCK;
  fl.l_whence = SEEK_SET;
  fl.l_start = 0;
  fl.l_len = 1;
  int rv;
  while ((rv = fcntl(fd, F_OFD_SETLK, &fl)) != 0 && errno == EINTR) {
  }
  if (rv != 0) {
    perror("ERROR: could not unlock persistent lease transition");
    exit(ERROR_LOCKING);
  }
  pthread_mutex_unlock(&sk_transition_thread_lock);
}
#else
static int sk_transition_lock_fd = -1;
static pid_t sk_transition_lock_pid = -1;
static char* sk_transition_lock_path = NULL;
static pthread_once_t sk_transition_lock_atfork_once = PTHREAD_ONCE_INIT;

static void sk_transition_lock_atfork_child(void) {
  pthread_mutex_init(&sk_transition_thread_lock, NULL);
  if (sk_transition_lock_fd >= 0) {
    close(sk_transition_lock_fd);
    sk_transition_lock_fd = -1;
  }
  sk_transition_lock_pid = 0;
}

static void sk_transition_lock_register_atfork(void) {
  (void)pthread_atfork(NULL, NULL, sk_transition_lock_atfork_child);
}

static void sk_data_transition_open(const char* fileName) {
  if (fileName == NULL) return;
  pthread_once(&sk_transition_lock_atfork_once,
               sk_transition_lock_register_atfork);
  pid_t cur_pid = getpid();
  size_t length = strlen(fileName);
  char* lockName = malloc(length + sizeof(".txlock"));
  if (lockName == NULL) {
    perror("malloc");
    exit(ERROR_LOCKING);
  }
  memcpy(lockName, fileName, length);
  memcpy(lockName + length, ".txlock", sizeof(".txlock"));
  pthread_mutex_lock(&sk_transition_thread_lock);
  if (sk_transition_lock_fd >= 0 && sk_transition_lock_pid == cur_pid &&
      sk_transition_lock_path != NULL &&
      strcmp(sk_transition_lock_path, lockName) == 0) {
    pthread_mutex_unlock(&sk_transition_thread_lock);
    free(lockName);
    return;
  }
  if (sk_transition_lock_fd >= 0) {
    close(sk_transition_lock_fd);
    sk_transition_lock_fd = -1;
  }
  sk_transition_lock_fd = open(lockName, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (sk_transition_lock_fd == -1) {
    pthread_mutex_unlock(&sk_transition_thread_lock);
    perror("ERROR: could not open persistent transition lock file");
    free(lockName);
    exit(ERROR_LOCKING);
  }
  sk_transition_lock_pid = cur_pid;
  free(sk_transition_lock_path);
  sk_transition_lock_path = lockName;
  pthread_mutex_unlock(&sk_transition_thread_lock);
}

static void sk_data_transition_lock(int fd) {
  (void)fd;
  pthread_mutex_lock(&sk_transition_thread_lock);
  pid_t cur_pid = getpid();
  if (sk_transition_lock_pid != cur_pid && sk_transition_lock_path != NULL) {
    if (sk_transition_lock_fd >= 0) {
      close(sk_transition_lock_fd);
      sk_transition_lock_fd = -1;
    }
    sk_transition_lock_fd =
        open(sk_transition_lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (sk_transition_lock_fd >= 0) {
      sk_transition_lock_pid = cur_pid;
    }
  }
  if (sk_transition_lock_fd < 0 ||
      sk_flock(sk_transition_lock_fd, LOCK_EX) != 0) {
    pthread_mutex_unlock(&sk_transition_thread_lock);
    perror("ERROR: could not lock persistent lease transition");
    exit(ERROR_LOCKING);
  }
}

static void sk_data_transition_unlock(int fd) {
  (void)fd;
  if (sk_transition_lock_fd < 0 || sk_transition_lock_pid != getpid() ||
      sk_flock(sk_transition_lock_fd, LOCK_UN) != 0) {
    perror("ERROR: could not unlock persistent lease transition");
    exit(ERROR_LOCKING);
  }
  pthread_mutex_unlock(&sk_transition_thread_lock);
}
#endif

static uint64_t sk_abi_fnv(uint64_t h, uint64_t v) {
  h ^= v;
  return h * UINT64_C(1099511628211);
}

// Deterministic fingerprint of the runtime's persistent heap ABI, platform,
// fixed mapping addresses, and persisted struct layouts. Verified on every
// open even when cross-binary hot reload bypasses the exact build-id match.
static uint64_t sk_runtime_abi_hash(void) {
  uint64_t h = UINT64_C(14695981039346656037);
#if defined(__linux__)
  h = sk_abi_fnv(h, 1);
#elif defined(__APPLE__)
  h = sk_abi_fnv(h, 2);
#else
  h = sk_abi_fnv(h, 3);
#endif
#if defined(__x86_64__)
  h = sk_abi_fnv(h, 1);
#elif defined(__aarch64__)
  h = sk_abi_fnv(h, 2);
#else
  h = sk_abi_fnv(h, 3);
#endif
#ifdef __BYTE_ORDER__
  h = sk_abi_fnv(h, (uint64_t)__BYTE_ORDER__);
#endif
  h = sk_abi_fnv(h, sizeof(void*));
  h = sk_abi_fnv(h, sizeof(size_t));
  h = sk_abi_fnv(h, sizeof(ginfo_t));
  h = sk_abi_fnv(h, offsetof(ginfo_t, contexts));
  h = sk_abi_fnv(h, offsetof(ginfo_t, head));
  h = sk_abi_fnv(h, offsetof(ginfo_t, end));
  h = sk_abi_fnv(h, sizeof(binfo_t));
  h = sk_abi_fnv(h, offsetof(binfo_t, head));
  h = sk_abi_fnv(h, offsetof(binfo_t, str_tab));
  h = sk_abi_fnv(h, sizeof(sk_pool_t));
  h = sk_abi_fnv(h, sizeof(sk_seg_t));
  h = sk_abi_fnv(h, SK_SEG_HDR_SIZE);
  h = sk_abi_fnv(h, SK_PARTIAL_BUCKETS);
  h = sk_abi_fnv(h, sizeof(file_mapping_header_t));
  h = sk_abi_fnv(h, offsetof(file_mapping_header_t, journal_type_count));
  h = sk_abi_fnv(h, offsetof(file_mapping_header_t, journal_vtable_arena_head));
  h = sk_abi_fnv(h, offsetof(file_mapping_header_t, journal_flags));
  h = sk_abi_fnv(h, sizeof(file_mapping_t));
  h = sk_abi_fnv(h, offsetof(file_mapping_t, type_count));
  h = sk_abi_fnv(h, offsetof(file_mapping_t, pconsts_len));
  h = sk_abi_fnv(h, offsetof(file_mapping_t, const_tab));
  h = sk_abi_fnv(h, sizeof(blob_mapping_t));
  h = sk_abi_fnv(h, sizeof(sk_persisted_type_desc_t));
  h = sk_abi_fnv(h, sizeof(sk_const_entry_t));
  h = sk_abi_fnv(h, sizeof(SKIP_gc_type_t));
  h = sk_abi_fnv(h, SK_SMALL_SLOT_COUNT);
  h = sk_abi_fnv(h, SK_SEG_SIZE);
  h = sk_abi_fnv(h, FTABLE_SIZE);
  h = sk_abi_fnv(h, (uint64_t)(uintptr_t)BOTTOM_ADDR);
  h = sk_abi_fnv(h, (uint64_t)(uintptr_t)BLOBS_BOTTOM_ADDR);
  h = sk_abi_fnv(h, (uint64_t)(uintptr_t)VTABLE_ARENA_ADDR);
  return h == 0 ? 1 : h;
}

static uint32_t sk_cached_build_hash = 0;

static uint32_t sk_compute_build_hash(const unsigned char* bid, uint32_t sz) {
  if (bid == NULL || sz == 0) return 0;
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < sz; i++) {
    h ^= (uint32_t)bid[i];
    h *= 16777619u;
  }
  return h == 0 ? 1u : h;
}

uint32_t sk_current_build_hash(void) {
  return sk_cached_build_hash;
}

/*****************************************************************************/
/* Identity of the running executable. */
/*****************************************************************************/

#ifdef __ELF__
// Defined by the linker at the start of the ELF image containing this code
// (main executable or shared library). Weak, so a link without it yields NULL.
extern const Elf64_Ehdr __ehdr_start
    __attribute__((weak, visibility("hidden")));

static uint64_t sk_read_image_base(void) {
  return (uint64_t)(uintptr_t)&__ehdr_start;
}

// Copies the NT_GNU_BUILD_ID note of the object containing this code into
// `out` and returns its size, or 0 when it has none.
static uint32_t sk_read_build_id(unsigned char* out, uint32_t max) {
  const Elf64_Ehdr* eh = &__ehdr_start;
  if (eh == NULL || memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) {
    return 0;
  }
  const Elf64_Phdr* ph = (const Elf64_Phdr*)((const char*)eh + eh->e_phoff);
  // The ELF header is mapped by the load segment at file offset 0; its
  // address gives the load bias (0 for the non-PIE executables skc links).
  uintptr_t bias = 0;
  int found = 0;
  for (int i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type == PT_LOAD && ph[i].p_offset == 0) {
      bias = (uintptr_t)eh - ph[i].p_vaddr;
      found = 1;
      break;
    }
  }
  if (!found) {
    return 0;
  }
  for (int i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type != PT_NOTE) {
      continue;
    }
    const char* note = (const char*)(bias + ph[i].p_vaddr);
    const char* end = note + ph[i].p_memsz;
    while (note + sizeof(Elf64_Nhdr) <= end) {
      const Elf64_Nhdr* nhdr = (const Elf64_Nhdr*)note;
      const char* name = note + sizeof(*nhdr);
      const unsigned char* desc =
          (const unsigned char*)(name + ((nhdr->n_namesz + 3) & ~3u));
      if (nhdr->n_type == NT_GNU_BUILD_ID && nhdr->n_namesz == 4 &&
          memcmp(name, "GNU", 4) == 0) {
        if (nhdr->n_descsz == 0 || nhdr->n_descsz > max) {
          return 0;
        }
        memcpy(out, desc, nhdr->n_descsz);
        return nhdr->n_descsz;
      }
      note = (const char*)desc + ((nhdr->n_descsz + 3) & ~3u);
    }
  }
  return 0;
}
#elif defined(__APPLE__)
// Returns the load base of the Mach-O image containing this code (main
// executable or `.dylib`), falling back to image 0 if dladdr fails.
// Mach-O has no GNU build-id; ld64 always records an LC_UUID derived from the
// linked contents, which plays the same role. Use dladdr() on our own function
// address so dynamic libraries (.dylib) identify themselves rather than the
// host executable (e.g. node or python).
static uint64_t sk_read_image_base(void) {
  Dl_info info;
  if (dladdr((const void*)&sk_read_image_base, &info) != 0 &&
      info.dli_fbase != NULL) {
    return (uint64_t)(uintptr_t)info.dli_fbase;
  }
  return (uint64_t)(uintptr_t)_dyld_get_image_header(0);
}

static uint32_t sk_read_build_id(unsigned char* out, uint32_t max) {
  const struct mach_header_64* mh =
      (const struct mach_header_64*)(uintptr_t)sk_read_image_base();
  if (mh == NULL || mh->magic != MH_MAGIC_64) {
    return 0;
  }
  const struct load_command* lc = (const struct load_command*)(mh + 1);
  for (uint32_t i = 0; i < mh->ncmds; i++) {
    if (lc->cmd == LC_UUID) {
      const struct uuid_command* uc = (const struct uuid_command*)lc;
      if (sizeof(uc->uuid) > max) {
        return 0;
      }
      memcpy(out, uc->uuid, sizeof(uc->uuid));
      return sizeof(uc->uuid);
    }
    lc = (const struct load_command*)((const char*)lc + lc->cmdsize);
  }
  return 0;
}
#else
static uint64_t sk_read_image_base(void) {
  return 0;
}

static uint32_t sk_read_build_id(unsigned char* out, uint32_t max) {
  (void)out;
  (void)max;
  return 0;
}
#endif

// Fills `header` with this image's identity and runtime load base. A persistent
// heap cannot be checked without one, so refuse to create or load it.
static void sk_mapping_identity(file_mapping_header_t* header) {
  memset(header, 0, sizeof(*header));
  header->magic = SK_MAPPING_MAGIC;
  header->image_base = sk_read_image_base();
  header->runtime_abi_hash = sk_runtime_abi_hash();
  header->build_id_size = sk_read_build_id(header->build_id, SK_BUILD_ID_MAX);
  if (header->build_id_size == 0) {
    fprintf(stderr,
            "Error: this executable has no GNU build-id, which persistent "
            "files require (link with -Wl,--build-id)\n");
    exit(ERROR_MAPPING_VERSION);
  }
  sk_cached_build_hash =
      sk_compute_build_hash(header->build_id, header->build_id_size);
}

/*****************************************************************************/
/* Growing the mapping on demand. */
/*****************************************************************************/

// Grows the backing file so that `size` more bytes fit strictly before
// ginfo->end (sk_palloc checks `head + size >= end`), doubling the size each
// time, never past the *capacity bound. Because every process already mapped
// [BOTTOM_ADDR, BOTTOM_ADDR + *capacity) with MAP_SHARED | MAP_FIXED, growing
// the file via ftruncate immediately makes the newly backed pages accessible
// at the same addresses in all processes with no remap or per-lock sync.
// Returns 1 when the file was extended, 0 when the bound is reached. The
// anonymous heap has no file and is mapped at its full capacity up front
// (sparse, with MAP_NORESERVE), so there is nothing to grow there.
static int sk_grow_mapping(size_t size) {
  if (ginfo->fileName == NULL) return 0;
  char* base = (char*)BOTTOM_ADDR;
  size_t cap = *capacity;
  size_t current = (size_t)(ginfo->end - base);
  if (current >= cap) return 0;
  size_t used = (size_t)(ginfo->head - base);
  if (size >= SIZE_MAX - used) return 0;
  size_t needed = used + size + 1;
  if (needed > cap) return 0;
  size_t target = (current <= cap / 2) ? current * 2 : cap;
  if (target < needed) target = needed;
  if (target > cap) target = cap;
  if (ftruncate(sk_data_fd, (off_t)target + 1) != 0) {
    perror("ERROR: could not grow persistent mapping");
    exit(ERROR_FILE_IO);
  }
  ginfo->end = base + target;
  return 1;
}

static uint64_t sk_generate_nonce(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  uint64_t x = ((uint64_t)tv.tv_sec << 20) ^ (uint64_t)tv.tv_usec ^
               ((uint64_t)getpid() << 32) ^ (uintptr_t)&tv;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x == 0 ? 1 : x;
}

static char* sk_blobs_path(const char* fileName) {
  size_t len = strlen(fileName);
  char* out = (char*)malloc(len + 7);
  if (out == NULL) {
    fprintf(stderr, "Error: out of memory allocating blobs path\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  memcpy(out, fileName, len);
  memcpy(out + len, ".blobs", 7);
  return out;
}

static int sk_grow_blob_mapping(size_t size) {
  if (ginfo->fileName == NULL || binfo == NULL || sk_blobs_fd < 0) return 0;
  char* base = blobs_base;
  size_t cap = *blobs_capacity;
  size_t current = (size_t)(binfo->end - base);
  if (current >= cap) return 0;
  size_t used = (size_t)(binfo->head - base);
  if (size >= SIZE_MAX - used) return 0;
  size_t needed = used + size + 1;
  if (needed > cap) return 0;
  size_t target = (current <= cap / 2) ? current * 2 : cap;
  if (target < needed) target = needed;
  if (target > cap) target = cap;
  if (ftruncate(sk_blobs_fd, (off_t)target + 1) != 0) {
    perror("ERROR: could not grow persistent blobs mapping");
    exit(ERROR_FILE_IO);
  }
  binfo->end = base + target;
  return 1;
}

static int sk_ranges_overlap(uintptr_t a_start, size_t a_len, uintptr_t b_start,
                             size_t b_len) {
  if (a_len == 0 || b_len == 0) return 0;
  uintptr_t a_end =
      (a_len > UINTPTR_MAX - a_start) ? UINTPTR_MAX : a_start + a_len;
  uintptr_t b_end =
      (b_len > UINTPTR_MAX - b_start) ? UINTPTR_MAX : b_start + b_len;
  return a_start < b_end && b_start < a_end;
}

static void sk_check_no_bootstrap_overlap(void* target_addr, size_t map_size) {
  uintptr_t t = (uintptr_t)target_addr;
  if (sk_ranges_overlap(t, map_size, sk_bootstrap_va_start,
                        sk_bootstrap_va_len) ||
      sk_ranges_overlap(t, map_size, sk_bootstrap_blobs_va_start,
                        sk_bootstrap_blobs_va_len)) {
    fprintf(stderr,
            "Error: persistent mapping at %p (%zu bytes) overlaps retained "
            "anonymous bootstrap heap\n",
            target_addr, map_size);
    exit(ERROR_MAPPING_FAILED);
  }
}

static void* sk_mmap_fixed_shared(void* target_addr, size_t map_size, int prot,
                                  int fd, void** prev_base, size_t* prev_size,
                                  const char* err_label) {
  sk_check_no_bootstrap_overlap(target_addr, map_size);
  if (prev_base != NULL && *prev_base != NULL && *prev_size > 0) {
    (void)munmap(*prev_base, *prev_size);
    *prev_base = NULL;
    *prev_size = 0;
  }
#ifdef MAP_FIXED_NOREPLACE
  void* p = mmap(target_addr, map_size, prot, MAP_SHARED | MAP_FIXED_NOREPLACE,
                 fd, 0);
#else
  void* p = mmap(target_addr, map_size, prot, MAP_SHARED, fd, 0);
#endif
  if (p == MAP_FAILED) {
    perror(err_label);
    exit(ERROR_MAPPING_FAILED);
  }
  if (p != target_addr) {
    munmap(p, map_size);
    fprintf(stderr,
            "%s: target address %p (%zu bytes) collided with an existing "
            "process mapping (got %p)\n",
            err_label, target_addr, map_size, p);
    exit(ERROR_MAPPING_FAILED);
  }
  if (prev_base != NULL && prev_size != NULL) {
    *prev_base = p;
    *prev_size = map_size;
  }
  return p;
}

static void sk_create_blob_mapping(const char* fileName, size_t icapacity,
                                   uint64_t nonce) {
  blob_mapping_t* bmap;
  int bfd = -1;
  int prot = PROT_READ | PROT_WRITE;
  size_t initial =
      icapacity < BLOBS_INITIAL_CAPACITY ? icapacity : BLOBS_INITIAL_CAPACITY;
  if (fileName == NULL) {
    initial = icapacity;
    bmap = (blob_mapping_t*)mmap(NULL, initial, prot,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                                 -1, 0);
    if (bmap != MAP_FAILED) {
      sk_anon_blobs_base = bmap;
      sk_anon_blobs_size = initial;
    }
  } else {
    char* bpath = sk_blobs_path(fileName);
    bfd = open(bpath, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    free(bpath);
    if (bfd == -1) {
      perror("ERROR: could not create persistent blobs mapping");
      exit(ERROR_FILE_IO);
    }
    if (sk_flock(bfd, LOCK_EX | LOCK_NB) != 0) {
      perror("ERROR: persistent blobs mapping is already in use");
      close(bfd);
      exit(ERROR_LOCKING);
    }
    if (ftruncate(bfd, (off_t)initial + 1) != 0) {
      perror("ERROR: could not size persistent blobs mapping");
      exit(ERROR_FILE_IO);
    }
    bmap = (blob_mapping_t*)sk_mmap_fixed_shared(
        BLOBS_BOTTOM_ADDR, icapacity, prot, bfd, &sk_mapped_blobs_base,
        &sk_mapped_blobs_size, "ERROR (BLOBS MAP FAILED)");
    if (sk_flock(bfd, LOCK_SH) != 0) {
      perror("ERROR: could not share persistent blobs lock");
      exit(ERROR_LOCKING);
    }
  }
  if (bmap == MAP_FAILED) {
    perror("ERROR (BLOBS MAP FAILED)");
    exit(ERROR_MAPPING_FAILED);
  }
  if (sk_blobs_fd >= 0) {
    close(sk_blobs_fd);
  }
  sk_blobs_fd = bfd;

  bmap->magic = SK_BLOBS_MAGIC;
  bmap->db_nonce = nonce;
  bmap->runtime_abi_hash = sk_runtime_abi_hash();
  bmap->bottom_addr = bmap;
  bmap->capacity = icapacity;

  binfo = &bmap->binfo_data;
  blobs_base = (char*)bmap;
  blobs_capacity = &bmap->capacity;
  memset(binfo, 0, sizeof(*binfo));

  char* head = (char*)(bmap + 1);
  head = (char*)(((uintptr_t)head + SK_SEG_MASK) & ~SK_SEG_MASK);
  char* end = (char*)bmap + initial;
  if (head >= end) {
    fprintf(stderr, "Could not initialize blobs memory\n");
    exit(ERROR_MAPPING_MEMORY);
  }
  binfo->head = head;
  binfo->end = end;
}

static void sk_load_blob_mapping(const char* fileName, uint64_t expected_nonce,
                                 int first_user) {
  char* bpath = sk_blobs_path(fileName);
  int bfd = open(bpath, O_RDWR | O_CLOEXEC, 0600);
  if (bfd == -1) {
    fprintf(stderr,
            "Error: could not open persistent blobs file %s (delete %s and "
            "rerun with --init)\n",
            bpath, fileName);
    free(bpath);
    exit(ERROR_MAPPING_VERSION);
  }
  if (sk_flock(bfd, LOCK_SH) != 0) {
    perror("ERROR: could not lock persistent blobs file");
    free(bpath);
    close(bfd);
    exit(ERROR_LOCKING);
  }
  blob_mapping_t bmeta;
  ssize_t bytes = read(bfd, &bmeta, sizeof(bmeta));
  off_t raw_size = lseek(bfd, 0, SEEK_END);
  if (bytes != (ssize_t)sizeof(bmeta) || bmeta.magic != SK_BLOBS_MAGIC ||
      bmeta.db_nonce != expected_nonce ||
      bmeta.runtime_abi_hash != sk_runtime_abi_hash() ||
      bmeta.bottom_addr != (void*)BLOBS_BOTTOM_ADDR || raw_size <= 1 ||
      (size_t)(raw_size - 1) < sizeof(bmeta)) {
    fprintf(stderr,
            "Error: mismatched or truncated blobs file %s; delete %s and "
            "rerun with --init\n",
            bpath, fileName);
    free(bpath);
    close(bfd);
    exit(ERROR_MAPPING_VERSION);
  }
  free(bpath);
  size_t fsize = (size_t)(raw_size - 1);
  size_t map_size = bmeta.capacity > fsize ? bmeta.capacity : fsize;
  blob_mapping_t* bmap = (blob_mapping_t*)sk_mmap_fixed_shared(
      bmeta.bottom_addr, map_size, PROT_READ | PROT_WRITE, bfd,
      &sk_mapped_blobs_base, &sk_mapped_blobs_size, "ERROR (BLOBS MAP FAILED)");
  if (sk_blobs_fd >= 0) {
    close(sk_blobs_fd);
  }
  sk_blobs_fd = bfd;
  binfo = &bmap->binfo_data;
  blobs_base = (char*)bmap;
  blobs_capacity = &bmap->capacity;
  if (first_user && binfo->end < (char*)bmap + fsize) {
    binfo->end = (char*)bmap + fsize;
  }
}

/*****************************************************************************/
/* Creates a new file mapping. */
/*****************************************************************************/

static void sk_vtable_arena_init_on_create(file_mapping_t* mapping);
static void sk_vtable_arena_init_nofile(void);
static void sk_vtable_arena_init_on_load(file_mapping_t* mapping,
                                         const char* fileName,
                                         const file_mapping_header_t* identity,
                                         int same_build_id, int first_user);

static int sk_defer_lock_downgrade = 0;
static int sk_holding_ex_data_lock = 0;
static int sk_reload_tx_open = 0;

void sk_defer_shared_lock_downgrade(int enable) {
  sk_defer_lock_downgrade = enable ? 1 : 0;
}

int sk_has_exclusive_data_lock(void) {
  return sk_holding_ex_data_lock;
}

void sk_unlock_data_to_shared(void) {
  if (!sk_holding_ex_data_lock || sk_data_fd < 0) return;
  sk_data_transition_lock(sk_data_fd);
  if (sk_flock(sk_data_fd, LOCK_SH) != 0) {
    sk_data_transition_unlock(sk_data_fd);
    perror("ERROR: could not share persistent mapping lock");
    exit(ERROR_LOCKING);
  }
  sk_holding_ex_data_lock = 0;
  sk_data_transition_unlock(sk_data_fd);
}

static int sk_journal_bounds_valid(const file_mapping_t* m) {
  return m->header.journal_type_count <= m->type_count &&
         m->header.journal_type_count <= m->type_cap &&
         m->header.journal_vtable_arena_head <= VTABLE_ARENA_SIZE &&
         m->header.journal_build_id_size <= SK_BUILD_ID_MAX;
}

static void sk_apply_journal_rollback(file_mapping_t* m) {
  __atomic_store_n(&m->type_count, m->header.journal_type_count,
                   __ATOMIC_RELEASE);
  m->vtable_arena_head = m->header.journal_vtable_arena_head;
  m->header.build_id_size = m->header.journal_build_id_size;
  memcpy(m->header.build_id, m->header.journal_build_id,
         sizeof(m->header.build_id));
  m->header.image_base = m->header.journal_image_base;
  __sync_synchronize();
  msync(BOTTOM_ADDR, sizeof(file_mapping_t), MS_SYNC);
  m->header.reload_in_progress = 0;
  m->header.journal_flags = 0;
  __sync_synchronize();
  msync(BOTTOM_ADDR, SK_OS_PAGE_SIZE, MS_SYNC);
}

void sk_invalidate_reload_journal(void) {
  if (!sk_reload_tx_open || ginfo == NULL || ginfo->fileName == NULL) return;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  if ((m->header.journal_flags & SK_JOURNAL_FLAG_VALID) != 0) {
    m->header.journal_flags &= ~SK_JOURNAL_FLAG_VALID;
    __sync_synchronize();
    msync(BOTTOM_ADDR, SK_OS_PAGE_SIZE, MS_SYNC);
  }
}

void sk_finish_persistent_init(void) {
  sk_defer_lock_downgrade = 0;
  if (sk_reload_tx_open && ginfo != NULL && ginfo->fileName != NULL) {
    file_mapping_t* m =
        (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
    __sync_synchronize();
    if (binfo != NULL && blobs_base != NULL && binfo->head > blobs_base) {
      size_t blobs_used = (size_t)(binfo->head - blobs_base);
      msync(blobs_base, blobs_used, MS_SYNC);
    }
    if (ginfo->head > (char*)BOTTOM_ADDR) {
      size_t data_used = (size_t)(ginfo->head - (char*)BOTTOM_ADDR);
      msync(BOTTOM_ADDR, data_used, MS_SYNC);
    }
    m->header.reload_in_progress = 0;
    m->header.journal_flags = 0;
    __sync_synchronize();
    msync(BOTTOM_ADDR, SK_OS_PAGE_SIZE, MS_SYNC);
    sk_reload_tx_open = 0;
  }
  if (sk_holding_ex_data_lock) {
    sk_unlock_data_to_shared();
  }
}

void sk_abort_persistent_init(void) {
  sk_defer_lock_downgrade = 0;
  if (sk_reload_tx_open && ginfo != NULL && ginfo->fileName != NULL) {
    file_mapping_t* m =
        (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
    if ((m->header.journal_flags & SK_JOURNAL_FLAG_VALID) != 0 &&
        sk_journal_bounds_valid(m)) {
      sk_apply_journal_rollback(m);
    } else {
      // Constant table or initial creation was already mutated: keep
      // reload_in_progress = 1 with journal_flags = 0 so the half-migrated
      // database is never silently committed.
      m->header.journal_flags = 0;
      __sync_synchronize();
      msync(BOTTOM_ADDR, SK_OS_PAGE_SIZE, MS_SYNC);
    }
    sk_reload_tx_open = 0;
  }
  if (sk_holding_ex_data_lock) {
    sk_unlock_data_to_shared();
  }
}

void sk_set_pconsts_len(size_t len) {
  if (ginfo == NULL) return;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  m->pconsts_len = len;
}

size_t sk_get_pconsts_len(void) {
  if (ginfo == NULL) return 0;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  return m->pconsts_len;
}

static void sk_create_mapping_with_fd(char* fileName, size_t icapacity,
                                      int existing_fd) {
  file_mapping_t* mapping;
  file_mapping_header_t identity;
  memset(&identity, 0, sizeof(identity));
  int fd = existing_fd;
  int prot = PROT_READ | PROT_WRITE;
  // The capacity is the upper bound. A persistent file is truncated to
  // INITIAL_CAPACITY (or icapacity when smaller) and grown on demand via
  // ftruncate (sk_grow_mapping), while the virtual mapping spans the full
  // icapacity up front: POSIX MAP_SHARED allows mapping past EOF, so pages
  // become accessible across all processes as soon as ftruncate extends the
  // file, with no remap or per-lock sync needed. The anonymous heap has no
  // file, so it is mapped at the full capacity up front; MAP_NORESERVE keeps
  // that sparse (without it, heuristic overcommit refuses a private writable
  // mapping larger than RAM plus swap).
  size_t initial = icapacity < INITIAL_CAPACITY ? icapacity : INITIAL_CAPACITY;
  if (fileName == NULL) {
    initial = icapacity;
    mapping = mmap(NULL, initial, prot,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapping != MAP_FAILED) {
      sk_anon_mapping_base = mapping;
      sk_anon_mapping_size = initial;
    }
  } else {
    size_t max_file_cap =
        (size_t)((uintptr_t)BLOBS_BOTTOM_ADDR - (uintptr_t)BOTTOM_ADDR);
    if (icapacity > max_file_cap) {
      fprintf(stderr,
              "Error: requested persistent capacity (%zu) exceeds maximum "
              "non-overlapping range (%zu)\n",
              icapacity, max_file_cap);
      if (fd >= 0) close(fd);
      exit(ERROR_MAPPING_MEMORY);
    }
    sk_mapping_identity(&identity);
    if (fd < 0) {
      fd = open(fileName, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (fd == -1) {
        // perror may change errno (glibc sets EINVAL when stderr is not a tty).
        int open_errno = errno;
        perror("ERROR: could not create persistent mapping");
        exit(open_errno == EEXIST ? ERROR_MAPPING_EXISTS : ERROR_FILE_IO);
      }
      if (sk_flock(fd, LOCK_EX) != 0) {
        perror("ERROR: could not lock persistent mapping");
        exit(ERROR_LOCKING);
      }
    }
    if (ftruncate(fd, (off_t)initial + 1) != 0) {
      perror("ERROR: could not size persistent mapping");
      exit(ERROR_FILE_IO);
    }
    mapping = (file_mapping_t*)sk_mmap_fixed_shared(
        BOTTOM_ADDR, icapacity, prot, fd, &sk_mapped_data_base,
        &sk_mapped_data_size, "ERROR (MAP FAILED)");
  }

  if (mapping == MAP_FAILED) {
    perror("ERROR (MAP FAILED)");
    exit(ERROR_MAPPING_FAILED);
  }

  if (sk_data_fd >= 0) {
    close(sk_data_fd);
  }
  sk_data_fd = fd;

  mapping->header = identity;
  mapping->header.bottom_addr = mapping;
  uint64_t nonce = sk_generate_nonce();
  mapping->header.db_nonce = nonce;
  sk_create_blob_mapping(fileName, icapacity, nonce);

  gmutex_attr = &mapping->gmutex_attr;
  gmutex = &mapping->gmutex;
  ginfo = &mapping->ginfo_data;
  gid = &mapping->gid;
  capacity = &mapping->capacity;
  pconsts = &mapping->pconsts;

  size_t fileName_length = (fileName != NULL) ? strlen(fileName) + 1 : 0;
  char* persistent_fileName = mapping->persistent_fileName;

  char* head = persistent_fileName + fileName_length;
  // Align head to SK_SEG_SIZE (64 KiB) BEFORE bounds-checking against `end`,
  // so every segment header is found by masking low 16 bits and head <= end.
  head = (char*)(((uintptr_t)head + SK_SEG_MASK) & ~SK_SEG_MASK);
  char* end = (char*)mapping + initial;

  if (head >= end) {
    fprintf(stderr, "Could not initialize memory\n");
    exit(ERROR_MAPPING_MEMORY);
  }

  if (fileName != NULL) {
    memcpy(persistent_fileName, fileName, fileName_length);
  } else {
    persistent_fileName = "";
  }

  memset(&ginfo->pool, 0, sizeof(ginfo->pool));
  ginfo->total_palloc_size = 0;

  ginfo->head = head;
  ginfo->end = end;
  ginfo->fileName = (fileName != NULL) ? persistent_fileName : NULL;
  sk_set_open_heap_path(fileName);
  ginfo->contexts = NULL;
  *gid = 1;
  *capacity = icapacity;  // the upper bound; the mapping grows up to this
  *pconsts = NULL;
  mapping->pconsts_len = 0;
  mapping->type_entries = NULL;
  mapping->type_count = 0;
  mapping->type_cap = 0;
  mapping->type_entries_bytes = 0;
  mapping->type_gctype_cur = NULL;
  mapping->type_gctype_off = 0;
  mapping->type_gctype_cur_cap = 0;
  mapping->type_gctype_total_bytes = 0;
  mapping->vtable_arena_head = 0;
  mapping->live_external_pointers = 0;
  mapping->const_tab = NULL;
  mapping->const_tab_cap = 0;
  mapping->const_tab_len = 0;
  mapping->const_tab_bytes = 0;

  if (ginfo->fileName != NULL) {
    sk_holding_ex_data_lock = 1;
    mapping->header.reload_in_progress = 1;
    mapping->header.journal_flags = 0;
    __sync_synchronize();
    sk_reload_tx_open = 1;
    sk_data_transition_open(fileName);
#ifdef __APPLE__
    sk_global_lock_open(fileName);
#endif
    sk_global_lock_init();
    sk_vtable_arena_init_on_create(mapping);
    if (!sk_defer_lock_downgrade) {
      // Flush initialized metadata, clear reload_in_progress, and keep fd open
      // with a shared lock until exit. A later process can acquire an
      // exclusive lock only after all users of this mapping have exited.
      sk_finish_persistent_init();
    }
  } else {
    sk_holding_ex_data_lock = 0;
    sk_reload_tx_open = 0;
    sk_vtable_arena_init_nofile();
  }
}

void sk_create_mapping(char* fileName, size_t icapacity) {
  sk_create_mapping_with_fd(fileName, icapacity, -1);
}

void sk_load_mapping(char* fileName);

static int sk_open_or_create_mapping(char* fileName, size_t icapacity) {
  for (int attempt = 0; attempt < 64; attempt++) {
    int fd = open(fileName, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd == -1) {
      perror("ERROR: could not open or create persistent mapping");
      exit(ERROR_FILE_IO);
    }
    if (sk_flock(fd, LOCK_EX | LOCK_NB) == 0) {
      off_t sz = lseek(fd, 0, SEEK_END);
      if (sz == 0) {
        sk_create_mapping_with_fd(fileName, icapacity, fd);
        return 1;
      }
      if (sz < 0) {
        perror("ERROR: could not stat persistent mapping");
        close(fd);
        exit(ERROR_FILE_IO);
      }
      close(fd);
      sk_load_mapping(fileName);
      return 0;
    }
    if (errno != EWOULDBLOCK) {
      perror("ERROR: could not lock persistent mapping");
      close(fd);
      exit(ERROR_LOCKING);
    }
    if (sk_flock(fd, LOCK_SH) != 0) {
      perror("ERROR: could not lock persistent mapping");
      close(fd);
      exit(ERROR_LOCKING);
    }
    off_t sz = lseek(fd, 0, SEEK_END);
    close(fd);
    if (sz > 0) {
      sk_load_mapping(fileName);
      return 0;
    }
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 1000000;
    nanosleep(&ts, NULL);
  }
  fprintf(stderr, "Error: timed out waiting for persistent mapping %s\n",
          fileName);
  exit(ERROR_LOCKING);
}

/*****************************************************************************/
/* Loads an existing mapping. */
/*****************************************************************************/

void sk_load_mapping(char* fileName) {
  int fd = open(fileName, O_RDWR | O_CLOEXEC, 0600);

  if (fd == -1) {
    fprintf(stderr, "Error: could not open file (did you run --init?)\n");
    exit(ERROR_FILE_IO);
  }

  // A mutex stored in the file can retain an owner from a previous process
  // namespace. The first user in this runtime epoch resets it under an
  // exclusive file lock. Other live users hold a shared lock until exit.
  // Serialize the EX|NB probe against any concurrent EX->SH downgrade.
  sk_data_transition_open(fileName);
  sk_data_transition_lock(fd);
  int first_user = sk_flock(fd, LOCK_EX | LOCK_NB) == 0;
  int probe_errno = errno;
  sk_data_transition_unlock(fd);
  if (!first_user) {
    if (probe_errno != EWOULDBLOCK || sk_flock(fd, LOCK_SH) != 0) {
      perror("ERROR: could not lock persistent mapping");
      exit(ERROR_LOCKING);
    }
  }

  file_mapping_t meta;
  lseek(fd, 0L, SEEK_SET);
  ssize_t bytes = read(fd, &meta, sizeof(meta));

  if (bytes < (ssize_t)sizeof(file_mapping_header_t)) {
    fprintf(stderr, "Error: could not read header\n");
    exit(ERROR_MAPPING_MEMORY);
  }

  file_mapping_header_t identity;
  sk_mapping_identity(&identity);
  if (meta.header.magic != SK_MAPPING_MAGIC ||
      meta.header.runtime_abi_hash != identity.runtime_abi_hash ||
      meta.header.bottom_addr != (file_mapping_t*)BOTTOM_ADDR) {
    fprintf(stderr,
            "Error: wrong file format or incompatible runtime ABI for %s; "
            "delete it and rerun with --init\n",
            fileName);
    exit(ERROR_MAPPING_VERSION);
  }

  int needs_journal_rollback = 0;
  if (meta.header.reload_in_progress != 0) {
    if (!first_user ||
        (meta.header.journal_flags & SK_JOURNAL_FLAG_VALID) == 0) {
      fprintf(stderr,
              "Error: interrupted initialization or reload in %s; delete it "
              "and rerun with --init\n",
              fileName);
      exit(ERROR_MAPPING_VERSION);
    }
    needs_journal_rollback = 1;
  }

  off_t raw_size = lseek(fd, 0, SEEK_END);
  if (bytes != (ssize_t)sizeof(meta) || raw_size <= 1 ||
      (size_t)(raw_size - 1) < sizeof(meta)) {
    fprintf(stderr, "Error: persistent mapping file is truncated\n");
    exit(ERROR_MAPPING_MEMORY);
  }

  const unsigned char* eff_bid = needs_journal_rollback
                                     ? meta.header.journal_build_id
                                     : meta.header.build_id;
  uint32_t eff_bid_size = needs_journal_rollback
                              ? meta.header.journal_build_id_size
                              : meta.header.build_id_size;
  uint64_t eff_image_base = needs_journal_rollback
                                ? meta.header.journal_image_base
                                : meta.header.image_base;
  uint32_t eff_type_count =
      needs_journal_rollback ? meta.header.journal_type_count : meta.type_count;

  int same_build_id =
      (eff_bid_size == identity.build_id_size &&
       memcmp(eff_bid, identity.build_id, identity.build_id_size) == 0);

  // Legacy mappings written without a type registry require an exact build-id
  // AND image_base match (pointers in state.db refer directly into the binary).
  if (eff_type_count == 0) {
    if (!same_build_id || eff_image_base != identity.image_base) {
      fprintf(stderr,
              "Error: wrong file format: %s was written by a different "
              "executable (build-id or load address mismatch); delete it and "
              "rerun with --init\n",
              fileName);
      exit(ERROR_MAPPING_VERSION);
    }
  }

  size_t fsize = (size_t)(raw_size - 1);
  size_t map_size = meta.capacity > fsize ? meta.capacity : fsize;
  int prot = PROT_READ | PROT_WRITE;
  file_mapping_t* mapping = (file_mapping_t*)sk_mmap_fixed_shared(
      meta.header.bottom_addr, map_size, prot, fd, &sk_mapped_data_base,
      &sk_mapped_data_size, "ERROR (MAP FAILED)");

  if (sk_data_fd >= 0) {
    close(sk_data_fd);
  }
  sk_data_fd = fd;
  sk_holding_ex_data_lock = first_user ? 1 : 0;

  gmutex = &mapping->gmutex;
  gmutex_attr = &mapping->gmutex_attr;
  ginfo = &mapping->ginfo_data;
  sk_set_open_heap_path(fileName);
  gid = &mapping->gid;
  capacity = &mapping->capacity;
  pconsts = &mapping->pconsts;
  sk_load_blob_mapping(fileName, meta.header.db_nonce, first_user);
#ifdef __APPLE__
  sk_global_lock_open(fileName);
#endif
  if (first_user) {
    if (ginfo->end < (char*)mapping + fsize) {
      ginfo->end = (char*)mapping + fsize;
    }
    if (needs_journal_rollback) {
      if (!sk_journal_bounds_valid(mapping)) {
        fprintf(stderr,
                "Error: corrupt reload rollback journal in %s; delete it and "
                "rerun with --init\n",
                fileName);
        exit(ERROR_MAPPING_VERSION);
      }
      sk_apply_journal_rollback(mapping);
    }
  }
  uint32_t tcount = __atomic_load_n(&mapping->type_count, __ATOMIC_ACQUIRE);
  if (tcount > 0) {
    sk_vtable_arena_init_on_load(mapping, fileName, &identity, same_build_id,
                                 first_user);
  } else if (first_user) {
    sk_global_lock_init();
  }
  if (first_user && !sk_defer_lock_downgrade) {
    sk_finish_persistent_init();
  }
}

/*****************************************************************************/
/* Detects pointers that come from the binary. */
/*****************************************************************************/

int obstack_intervals_contains(void*);

static int sk_is_blob_ptr(void* ptr) {
  uintptr_t p = (uintptr_t)ptr;
  return binfo != NULL && (uintptr_t)binfo <= p && p < (uintptr_t)binfo->end;
}

int sk_is_static(void* ptr) {
  if (sk_is_tagged_int(ptr)) return 1;
  uintptr_t p = (uintptr_t)ptr;
  int in_graph =
      (ginfo != NULL && (uintptr_t)ginfo <= p && p < (uintptr_t)ginfo->end);
  return !(in_graph || sk_is_blob_ptr(ptr));
}

/*****************************************************************************/
/* Homogeneous 64 KiB segment allocator with OS page reclamation. */
/*****************************************************************************/

static size_t sk_os_page_size(void) {
  static size_t cached = 0;
  if (cached == 0) {
    long ps = sysconf(_SC_PAGESIZE);
    cached = (ps > (long)SK_OS_PAGE_SIZE) ? (size_t)ps : SK_OS_PAGE_SIZE;
  }
  return cached;
}

static size_t sk_reclaim_tail_pages(void* base_addr, int fd, void* extent,
                                    size_t bytes) {
  size_t os_page = sk_os_page_size();
  if (bytes <= os_page) return 0;
  char* tail = (char*)extent + os_page;
  size_t tail_len = bytes - os_page;
  int reclaimed = 0;
#ifdef __APPLE__
  if (fd < 0) {
    if (madvise(tail, tail_len, MADV_FREE) == 0) reclaimed = 1;
  } else {
    if (madvise(tail, tail_len, MADV_DONTNEED) == 0) reclaimed = 1;
  }
#else
  if (madvise(tail, tail_len, MADV_DONTNEED) == 0) reclaimed = 1;
#endif
#if defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE) && \
    defined(SYS_fallocate)
  if (fd >= 0 && base_addr != NULL) {
    off_t off = (off_t)(tail - (char*)base_addr);
    if (syscall(SYS_fallocate, fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                off, (off_t)tail_len) == 0) {
      reclaimed = 1;
    }
  }
#else
  (void)base_addr;
  (void)fd;
#endif
  return reclaimed ? tail_len : 0;
}

static void sk_pool_unpunch_bytes(sk_pool_t* pool, size_t extent_bytes) {
  size_t os_page = sk_os_page_size();
  if (extent_bytes <= os_page) return;
  uint64_t tail = (uint64_t)(extent_bytes - os_page);
  pool->punched_bytes =
      pool->punched_bytes > tail ? (pool->punched_bytes - tail) : 0;
}

static inline unsigned sk_seg_bucket(uint32_t live_count, uint16_t cap) {
  size_t x = (size_t)live_count * SK_PARTIAL_BUCKETS;
  size_t c = (size_t)cap;
  if (x >= c * 3) return 3;
  if (x >= c * 2) return 2;
  if (x >= c) return 1;
  return 0;
}

static inline void sk_seg_set_bucket_bounds(sk_seg_t* seg, unsigned bucket) {
  uint32_t c = seg->cap;
  // Exact integer thresholds matching `sk_seg_bucket`:
  //   t_k = ceil(k * c / 4) = (k * c + 3) / 4, so `lc >= t_k` <-> `4*lc >=
  //   k*c`.
  switch (bucket) {
    case 0:
      seg->lo_thresh = 1;
      seg->hi_thresh = (uint16_t)((c + 3u) >> 2);
      break;
    case 1:
      seg->lo_thresh = (uint16_t)((c + 3u) >> 2);
      seg->hi_thresh = (uint16_t)((2u * c + 3u) >> 2);
      break;
    case 2:
      seg->lo_thresh = (uint16_t)((2u * c + 3u) >> 2);
      seg->hi_thresh = (uint16_t)((3u * c + 3u) >> 2);
      break;
    default:
      seg->lo_thresh = (uint16_t)((3u * c + 3u) >> 2);
      seg->hi_thresh = (uint16_t)c;
      break;
  }
}

static inline void sk_partial_refresh_active(sk_partial_lists_t* partial,
                                             slot_t slot) {
  sk_seg_t* top = partial->buckets[slot][3];
  if (top == NULL) top = partial->buckets[slot][2];
  if (top == NULL) top = partial->buckets[slot][1];
  if (top == NULL) top = partial->buckets[slot][0];
  partial->active[slot] = top;
}

static void sk_partial_push(sk_partial_lists_t* partial, slot_t slot,
                            unsigned bucket, sk_seg_t* seg) {
  sk_seg_t* head = partial->buckets[slot][bucket];
  seg->prev = NULL;
  seg->next = head;
  if (head != NULL) head->prev = seg;
  partial->buckets[slot][bucket] = seg;
  uint16_t tag = (uint16_t)(bucket + 1);
  seg->in_partial = tag;
  sk_seg_set_bucket_bounds(seg, bucket);
  sk_seg_t* cur = partial->active[slot];
  if (cur == NULL || tag >= cur->in_partial) {
    partial->active[slot] = seg;
  }
}

static void sk_partial_unlink(sk_partial_lists_t* partial, slot_t slot,
                              sk_seg_t* seg) {
  if (!seg->in_partial) return;
  unsigned bucket = (unsigned)(seg->in_partial - 1);
  sk_seg_t* next = seg->next;
  if (seg->prev != NULL) {
    seg->prev->next = next;
  } else {
    partial->buckets[slot][bucket] = next;
  }
  if (next != NULL) {
    next->prev = seg->prev;
  }
  seg->prev = NULL;
  seg->next = NULL;
  seg->in_partial = 0;
  // Full/detached segment: any subsequent free has live_count < cap, hitting
  // the free boundary path immediately.
  seg->lo_thresh = seg->cap;
  seg->hi_thresh = seg->cap;
  if (partial->active[slot] == seg) {
    if (next != NULL) {
      partial->active[slot] = next;
    } else {
      sk_partial_refresh_active(partial, slot);
    }
  }
}

static void* sk_pool_bump_segs(char** head_ptr, char** end_ptr,
                               int (*grow_fn)(size_t), size_t bytes,
                               const char* oom_msg) {
  if (*head_ptr >= *end_ptr || bytes >= (size_t)(*end_ptr - *head_ptr)) {
    if (!grow_fn(bytes) || *head_ptr >= *end_ptr ||
        bytes >= (size_t)(*end_ptr - *head_ptr)) {
      fprintf(stderr, "%s", oom_msg);
      exit(ERROR_OUT_OF_MEMORY);
    }
  }
  void* res = *head_ptr;
  *head_ptr += bytes;
  return res;
}

__attribute__((noinline)) static void sk_pool_alloc_boundary(
    sk_partial_lists_t* partial, slot_t slot, sk_seg_t* seg) {
  if (seg->live_count >= seg->cap) {
    sk_partial_unlink(partial, slot, seg);
    return;
  }
  unsigned nb = sk_seg_bucket(seg->live_count, seg->cap);
  if ((uint16_t)(nb + 1) != seg->in_partial) {
    sk_partial_unlink(partial, slot, seg);
    sk_partial_push(partial, slot, nb, seg);
  }
}

__attribute__((noinline)) static void* sk_pool_alloc_new_seg(
    sk_pool_t* pool, sk_partial_lists_t* partial, uint16_t seg_flags,
    char** head_ptr, char** end_ptr, int (*grow_fn)(size_t), slot_t slot,
    size_t chunk_sz, const char* oom_msg) {
  sk_seg_t* seg;
  if (pool->free_segs != NULL) {
    seg = pool->free_segs;
    pool->free_segs = seg->next;
    pool->free_seg_count--;
    sk_pool_unpunch_bytes(pool, SK_SEG_SIZE);
  } else {
    seg = (sk_seg_t*)sk_pool_bump_segs(head_ptr, end_ptr, grow_fn, SK_SEG_SIZE,
                                       oom_msg);
  }
  seg->slot = (uint16_t)slot;
  seg->in_partial = 0;
  seg->live_count = 1;
  seg->bump_off = (uint32_t)(SK_SEG_HDR_SIZE + chunk_sz);
  seg->flags = seg_flags;
  seg->cap = (uint16_t)((SK_SEG_SIZE - SK_SEG_HDR_SIZE) / chunk_sz);
  seg->free_list = NULL;
  seg->prev = NULL;
  seg->next = NULL;
  seg->lo_thresh = seg->cap;
  seg->hi_thresh = seg->cap;
  if (seg->bump_off + chunk_sz <= SK_SEG_SIZE) {
    sk_partial_push(partial, slot, sk_seg_bucket(1, seg->cap), seg);
  }
  return (char*)seg + SK_SEG_HDR_SIZE;
}

__attribute__((noinline)) static void* sk_pool_alloc_large(
    sk_pool_t* pool, char** head_ptr, char** end_ptr, int (*grow_fn)(size_t),
    slot_t slot, size_t chunk_sz, const char* oom_msg) {
  // Large chunk (> 16 KiB): 64 KiB-aligned extent with zero inline header.
  size_t ext_bytes = (chunk_sz + SK_SEG_MASK) & ~SK_SEG_MASK;
  if (ext_bytes == SK_SEG_SIZE && pool->free_segs != NULL) {
    sk_seg_t* seg = pool->free_segs;
    pool->free_segs = seg->next;
    pool->free_seg_count--;
    sk_pool_unpunch_bytes(pool, SK_SEG_SIZE);
    return seg;
  }
  void** lptr = pool->large_free[slot];
  if (lptr != NULL) {
    pool->large_free[slot] = *lptr;
    pool->large_free_count--;
    pool->large_free_bytes -= ext_bytes;
    sk_pool_unpunch_bytes(pool, ext_bytes);
    return lptr;
  }
  return sk_pool_bump_segs(head_ptr, end_ptr, grow_fn, ext_bytes, oom_msg);
}

__attribute__((always_inline)) static inline void* sk_pool_alloc_in(
    sk_pool_t* pool, sk_partial_lists_t* partial, uint16_t seg_flags,
    char** head_ptr, char** end_ptr, int (*grow_fn)(size_t), size_t size,
    size_t* out_slot_size, const char* oom_msg) {
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);
  if (out_slot_size != NULL) *out_slot_size = chunk_sz;

  if (__builtin_expect(chunk_sz <= SK_SEG_SMALL_MAX, 1)) {
    sk_seg_t* seg = partial->active[slot];
    if (__builtin_expect(seg != NULL, 1)) {
      void* ptr;
      if (seg->free_list != NULL) {
        ptr = seg->free_list;
        seg->free_list = *(void**)ptr;
      } else {
        ptr = (char*)seg + seg->bump_off;
        seg->bump_off += (uint32_t)chunk_sz;
      }
      if (__builtin_expect(++seg->live_count >= seg->hi_thresh, 0)) {
        sk_pool_alloc_boundary(partial, slot, seg);
      }
      return ptr;
    }
    return sk_pool_alloc_new_seg(pool, partial, seg_flags, head_ptr, end_ptr,
                                 grow_fn, slot, chunk_sz, oom_msg);
  }

  return sk_pool_alloc_large(pool, head_ptr, end_ptr, grow_fn, slot, chunk_sz,
                             oom_msg);
}

__attribute__((always_inline)) static inline void* sk_pool_alloc(
    sk_pool_t* pool, char** head_ptr, char** end_ptr, int (*grow_fn)(size_t),
    size_t size, size_t* out_slot_size, const char* oom_msg) {
  return sk_pool_alloc_in(pool, &pool->partial, 0, head_ptr, end_ptr, grow_fn,
                          size, out_slot_size, oom_msg);
}

__attribute__((noinline)) static void sk_pool_free_boundary(
    sk_pool_t* pool, sk_partial_lists_t* partial, void* base_addr, int fd,
    slot_t slot, sk_seg_t* seg) {
  if (seg->live_count == 0) {
    sk_partial_unlink(partial, slot, seg);
    if (partial == &pool->partial && pool->compact_unreclaimable_segs > 0) {
      pool->compact_unreclaimable_segs--;
    }
    pool->punched_bytes +=
        sk_reclaim_tail_pages(base_addr, fd, seg, SK_SEG_SIZE);
    seg->next = pool->free_segs;
    seg->prev = NULL;
    pool->free_segs = seg;
    pool->free_seg_count++;
    return;
  }
  unsigned nb = sk_seg_bucket(seg->live_count, seg->cap);
  if (!seg->in_partial) {
    sk_partial_push(partial, slot, nb, seg);
  } else if ((uint16_t)(nb + 1) != seg->in_partial) {
    sk_partial_unlink(partial, slot, seg);
    sk_partial_push(partial, slot, nb, seg);
  }
}

__attribute__((noinline)) static void sk_pool_free_large(sk_pool_t* pool,
                                                         void* base_addr,
                                                         int fd, void* chunk,
                                                         slot_t slot,
                                                         size_t chunk_sz) {
  size_t ext_bytes = (chunk_sz + SK_SEG_MASK) & ~SK_SEG_MASK;
  pool->punched_bytes += sk_reclaim_tail_pages(base_addr, fd, chunk, ext_bytes);
  if (ext_bytes == SK_SEG_SIZE) {
    sk_seg_t* seg = (sk_seg_t*)chunk;
    seg->next = pool->free_segs;
    seg->prev = NULL;
    pool->free_segs = seg;
    pool->free_seg_count++;
  } else {
    *(void**)chunk = pool->large_free[slot];
    pool->large_free[slot] = chunk;
    pool->large_free_count++;
    pool->large_free_bytes += ext_bytes;
  }
}

__attribute__((always_inline)) static inline void sk_pool_free_in(
    sk_pool_t* pool, sk_partial_lists_t* partial, void* base_addr, int fd,
    void* chunk, size_t size, size_t* out_slot_size) {
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);
  if (out_slot_size != NULL) *out_slot_size = chunk_sz;

  if (__builtin_expect(chunk_sz <= SK_SEG_SMALL_MAX, 1)) {
    sk_seg_t* seg = (sk_seg_t*)((uintptr_t)chunk & ~SK_SEG_MASK);
    *(void**)chunk = seg->free_list;
    seg->free_list = chunk;
    if (__builtin_expect(--seg->live_count < seg->lo_thresh, 0)) {
      sk_pool_free_boundary(pool, partial, base_addr, fd, slot, seg);
    }
    return;
  }

  sk_pool_free_large(pool, base_addr, fd, chunk, slot, chunk_sz);
}

__attribute__((always_inline)) static inline void sk_pool_free(
    sk_pool_t* pool, void* base_addr, int fd, void* chunk, size_t size,
    size_t* out_slot_size) {
  sk_pool_free_in(pool, &pool->partial, base_addr, fd, chunk, size,
                  out_slot_size);
}

/*****************************************************************************/
/* No file initialization (the memory is not backed by a file). */
/*****************************************************************************/

#ifdef __APPLE__
// A persistent heap holds absolute pointers into the executable, so it must
// be loaded at the same address in every run. arm64 macOS cannot link
// non-PIE executables, so when ASLR slid the executable, re-execute it in
// place with ASLR disabled (the private posix_spawn flag lldb uses). The
// environment variable stops a loop if the kernel ignores the flag; it is
// removed so that subprocesses (e.g. skc run by skargo) re-execute too.
#define SK_POSIX_SPAWN_DISABLE_ASLR 0x0100
#define SK_NO_ASLR_ENV "SKIP_RUNTIME_NO_ASLR"

extern char** environ;

static void sk_disable_aslr(char** argv) {
  int relaunched = getenv(SK_NO_ASLR_ENV) != NULL;
  if (relaunched) {
    unsetenv(SK_NO_ASLR_ENV);
  }
  if (_dyld_get_image_vmaddr_slide(0) == 0) {
    return;
  }
  if (relaunched) {
    fprintf(stderr,
            "Error: could not disable ASLR, which persistent files require\n");
    exit(ERROR_MAPPING_FAILED);
  }

  char path[PATH_MAX];
  uint32_t size = sizeof(path);
  if (_NSGetExecutablePath(path, &size) != 0) {
    fprintf(stderr, "Error: executable path too long\n");
    exit(ERROR_MAPPING_FAILED);
  }
  posix_spawnattr_t attr;
  int rv = posix_spawnattr_init(&attr);
  if (rv == 0) {
    rv = posix_spawnattr_setflags(
        &attr, POSIX_SPAWN_SETEXEC | SK_POSIX_SPAWN_DISABLE_ASLR);
  }
  if (rv == 0 && setenv(SK_NO_ASLR_ENV, "1", 1) != 0) {
    rv = errno;
  }
  if (rv == 0) {
    // Only returns on failure.
    rv = posix_spawn(NULL, path, NULL, &attr, argv, environ);
  }
  fprintf(stderr, "Error: could not re-execute %s without ASLR: %s\n", path,
          strerror(rv));
  exit(ERROR_MAPPING_FAILED);
}
#endif  // __APPLE__

void SKIP_ensure_no_aslr(void) {
#ifdef __APPLE__
  if (sk_saved_argv != NULL) {
    sk_disable_aslr(sk_saved_argv);
  }
#endif
}

int sk_is_nofile_mode(void) {
  return (ginfo == NULL || ginfo->fileName == NULL);
}

uint32_t SKIP_is_nofile_mode(void) {
  return (uint32_t)sk_is_nofile_mode();
}

char* SKIP_persistent_heap_path(void) {
  if (ginfo == NULL || ginfo->fileName == NULL) {
    return sk_string_create("", 0);
  }
  const char* path =
      sk_open_heap_path != NULL ? sk_open_heap_path : ginfo->fileName;
  return sk_string_create(path, (uint32_t)strlen(path));
}

/*****************************************************************************/
/* Memory initialization. */
/*****************************************************************************/

extern SKIP_gc_type_t* epointer_ty;

void SKIP_memory_init(int argc, char** argv) {
#ifdef __APPLE__
  sk_saved_argv = argv;
#endif
  int is_create = 0;
  char* fileName = NULL;
  int cli_enabled = !SKIP_disable_runtime_cli_args();
  if (cli_enabled) {
    fileName = parse_args(argc, argv, &is_create);
  }

#ifdef __APPLE__
  if (fileName != NULL) {
    sk_disable_aslr(argv);
  }
#endif

  if (is_create || fileName == NULL) {
    size_t capacity =
        cli_enabled ? parse_capacity(argc, argv) : parse_capacity(0, NULL);
    sk_create_mapping(fileName, capacity);
  } else {
    sk_load_mapping(fileName);
  }

#ifdef __APPLE__
  if (fileName != NULL && sk_global_lock_fd < 0) {
    sk_global_lock_open(fileName);
  }
#endif

  char* obj = sk_get_external_pointer();
  epointer_ty = get_gc_type(obj);
}

// Release the unused virtual address tail [base + kept_len, base + total_size)
// of an initial anonymous mapping so deferred persistent opening does not leak
// ~128 GiB of virtual address space, and return the page-aligned retained size.
static size_t sk_trim_anon_tail(void* base, char* head, size_t total_size) {
  if (base == NULL || total_size == 0 || head <= (char*)base) return 0;
  long page_size = sysconf(_SC_PAGESIZE);
  size_t ps = page_size > 0 ? (size_t)page_size : 4096;
  size_t used = (size_t)(head - (char*)base);
  size_t kept = (used + ps - 1) & ~(ps - 1);
  if (kept > total_size) kept = total_size;
  if (kept < total_size) {
    (void)munmap((char*)base + kept, total_size - kept);
  }
  return kept;
}

#ifdef SKIP64
__attribute__((weak)) int sk_parallel_pool_is_started(void) {
  return 0;
}
#endif

void sk_open_persistent_heap(const char* fileName, int is_create,
                             size_t icapacity) {
  if (fileName == NULL || fileName[0] == '\0') {
    fprintf(stderr, "Error: persistent heap path must not be empty\n");
    exit(ERROR_ARG_PARSE);
  }
  if (!sk_is_nofile_mode()) {
    fprintf(stderr, "Error: persistent heap is already open\n");
    exit(ERROR_MAPPING_FAILED);
  }
#ifdef SKIP64
  if (sk_parallel_pool_is_started()) {
    fprintf(stderr,
            "Error: cannot open persistent heap after starting parallel "
            "worker threads\n");
    exit(ERROR_MAPPING_FAILED);
  }
#endif
  if (ginfo != NULL && ginfo->contexts != NULL) {
    fprintf(
        stderr,
        "Error: cannot open persistent heap after SKStore context creation\n");
    exit(ERROR_MAPPING_FAILED);
  }
  if (sk_external_pointers != NULL) {
    fprintf(stderr,
            "Error: cannot open persistent heap after creating external "
            "pointers\n");
    exit(ERROR_MAPPING_FAILED);
  }

#ifdef __APPLE__
  if (sk_saved_argv != NULL) {
    sk_disable_aslr(sk_saved_argv);
  }
#endif

  void* old_base = sk_anon_mapping_base;
  size_t old_size = sk_anon_mapping_size;
  char* old_start = (char*)ginfo;
  char* old_head = ginfo != NULL ? ginfo->head : NULL;
  void* old_blobs_base = sk_anon_blobs_base;
  size_t old_blobs_size = sk_anon_blobs_size;
  char* old_blobs_start = (char*)binfo;
  char* old_blobs_head = binfo != NULL ? binfo->head : NULL;

  // Trim unused VA tails BEFORE mapping the file at fixed addresses so we
  // neither leak ~128 GiB of VA nor falsely collide with MAP_FIXED ranges.
  size_t old_kept = sk_trim_anon_tail(old_base, old_head, old_size);
  if (old_kept > 0 && ginfo != NULL) {
    ginfo->end = (char*)old_base + old_kept;
    sk_bootstrap_va_start = (uintptr_t)old_base;
    sk_bootstrap_va_len = old_kept;
  }
  size_t old_blobs_kept =
      sk_trim_anon_tail(old_blobs_base, old_blobs_head, old_blobs_size);
  if (old_blobs_kept > 0 && binfo != NULL) {
    binfo->end = (char*)old_blobs_base + old_blobs_kept;
    sk_bootstrap_blobs_va_start = (uintptr_t)old_blobs_base;
    sk_bootstrap_blobs_va_len = old_blobs_kept;
  }

  // Keep LOCK_EX held across sk_rebind_consts_for_persistent_heap so a
  // cross-binary reload can update const_tab / *pconsts atomically before
  // committing the reload journal and downgrading to LOCK_SH.
  sk_defer_shared_lock_downgrade(1);
  int did_create = 0;
  if (is_create == 2) {
    size_t cap = icapacity > 0 ? icapacity : parse_capacity(0, NULL);
    did_create = sk_open_or_create_mapping((char*)fileName, cap);
  } else if (is_create) {
    size_t cap = icapacity > 0 ? icapacity : parse_capacity(0, NULL);
    sk_create_mapping((char*)fileName, cap);
    did_create = 1;
  } else {
    sk_load_mapping((char*)fileName);
  }

#ifdef __APPLE__
  sk_global_lock_open(fileName);
#endif

  // Retain both initial anonymous heaps (graph + blobs) read-only so any live
  // local/GC references created before this call remain valid, while intern.c
  // deep-copies any pointer into either range before persisting it.
  sk_bootstrap_heap_start = old_start;
  sk_bootstrap_heap_end = old_head;
  sk_bootstrap_blobs_start = old_blobs_start;
  sk_bootstrap_blobs_end = old_blobs_head;
  if (old_kept > 0) {
    (void)mprotect(old_base, old_kept, PROT_READ);
  }
  if (old_blobs_kept > 0) {
    (void)mprotect(old_blobs_base, old_blobs_kept, PROT_READ);
  }

  sk_rebind_consts_for_persistent_heap(did_create);
  sk_finish_persistent_init();
}

void SKIP_open_persistent_heap(char* path_obj, uint32_t is_create,
                               int64_t capacity) {
  sk_string_check_c_safe(path_obj);
  if (capacity < 0) {
    fprintf(stderr, "Error: persistent heap capacity must be non-negative\n");
    exit(ERROR_ARG_PARSE);
  }
  if (capacity > 0 && is_create == 0) {
    fprintf(stderr,
            "Error: persistent heap capacity is only valid when creating a "
            "new file\n");
    exit(ERROR_ARG_PARSE);
  }
  size_t cap = capacity > 0 ? (size_t)capacity : 0;
  sk_open_persistent_heap(path_obj, (int)is_create, cap);
}

/*****************************************************************************/
/* Persistent alloc/free primitives. */
/*****************************************************************************/

void SKIP_print_persistent_size() {
  size_t total =
      ginfo->total_palloc_size + (binfo != NULL ? binfo->total_palloc_size : 0);
  printf("%ld\n", total);
}

static inline void* sk_palloc_blob_raw(size_t size, size_t* out_slot_size) {
  return sk_pool_alloc(&binfo->pool, &binfo->head, &binfo->end,
                       sk_grow_blob_mapping, size, out_slot_size,
                       "Error: out of persistent blobs memory.\n");
}

static inline void sk_pfree_blob_raw(void* chunk, size_t size) {
  sk_pool_free(&binfo->pool, blobs_base, sk_blobs_fd, chunk, size, NULL);
}

/*****************************************************************************/
/* Vtable arena, append-only type registry, and name-keyed constants table. */
/*****************************************************************************/

// Weak hidden defaults overridden by the compiler's support unit when linked
// into a Skip executable or shared library (.so / .dylib). Hidden visibility
// ensures multiple Skip shared libraries in one process never collide.
__attribute__((weak, visibility("hidden")))
const sk_runtime_type_desc_t* const SKIP_type_catalog_entries = NULL;
__attribute__((weak, visibility("hidden")))
const uint64_t SKIP_type_catalog_count = 0;

typedef struct {
  const sk_runtime_type_desc_t* entries;
  const uint64_t* code_hashes;
  uint64_t count;
} sk_type_catalog_shard_t;

// Sharded type catalog: `support` emits a fixed table of pointers to per-shard
// descriptors so editing one closure only recompiles its small shard object.
__attribute__((weak, visibility("hidden")))
const sk_type_catalog_shard_t* const* const SKIP_type_catalog_shards = NULL;
__attribute__((weak, visibility("hidden")))
const uint64_t SKIP_type_catalog_shard_count = 0;

static pthread_mutex_t sk_merged_catalog_lock = PTHREAD_MUTEX_INITIALIZER;
static sk_runtime_type_desc_t* sk_merged_catalog_entries = NULL;
static size_t sk_merged_catalog_count = 0;
static int sk_merged_catalog_ready = 0;

static const sk_runtime_type_desc_t* sk_registered_catalog_entries = NULL;
static size_t sk_registered_catalog_count = 0;
static int sk_registered_catalog_set = 0;

static int sk_vtable_arena_enabled = 0;
static int sk_vtable_arena_mapped = 0;
static uint32_t sk_local_type_count = 0;
// 0 = same binary, 1 = cross-binary concurrent, 2 = cross-binary exclusive.
static int sk_cross_binary_reload_mode = 0;

typedef struct {
  void** rodata_vt;
  void** arena_vt;
} sk_vt_map_entry_t;

static sk_vt_map_entry_t* sk_vt_map = NULL;
static size_t sk_vt_map_cap = 0;
static size_t sk_vt_map_len = 0;

// Local map from current binary's .rodata singleton/empty-array address ->
// 1-based persisted type registry index so SKIP_intern_shared reuses one
// canonical .blobs copy per singleton class across the lifetime of state.db.
typedef struct {
  void* rodata_singleton;
  uint32_t persisted_idx_plus1;
} sk_singleton_map_entry_t;

static sk_singleton_map_entry_t* sk_singleton_map = NULL;
static size_t sk_singleton_map_cap = 0;
static size_t sk_singleton_map_len = 0;

// Local map from current binary's closure SKIP_gc_type_t* -> (layout_hash,
// transitive_code_hash) so native_eq treats two closures with identical
// capture layout and identical transitive code as equal even if their
// compiler-generated ::ClosureN suffixes shifted across a hot reload.
typedef struct {
  const SKIP_gc_type_t* gctype;
  uint64_t layout_hash;
  uint64_t transitive_code_hash;
} sk_closure_gc_entry_t;

static sk_closure_gc_entry_t* sk_closure_gc_map = NULL;
static size_t sk_closure_gc_map_cap = 0;
static size_t sk_closure_gc_map_len = 0;

static size_t sk_vt_ptr_hash(const void* p);

static void sk_closure_gc_map_reset(void) {
  free(sk_closure_gc_map);
  sk_closure_gc_map = NULL;
  sk_closure_gc_map_cap = 0;
  sk_closure_gc_map_len = 0;
}

static void sk_closure_gc_map_put(const SKIP_gc_type_t* gctype,
                                  uint64_t layout_hash,
                                  uint64_t transitive_code_hash) {
  if (gctype == NULL || transitive_code_hash == 0) return;
  if (sk_closure_gc_map == NULL ||
      (sk_closure_gc_map_len + 1) * 10 >= sk_closure_gc_map_cap * 6) {
    size_t ncap = sk_closure_gc_map_cap == 0 ? 512 : sk_closure_gc_map_cap * 2;
    sk_closure_gc_entry_t* nt =
        (sk_closure_gc_entry_t*)calloc(ncap, sizeof(sk_closure_gc_entry_t));
    if (nt == NULL) {
      fprintf(stderr, "Error: out of memory allocating closure gc map\n");
      exit(ERROR_OUT_OF_MEMORY);
    }
    size_t mask = ncap - 1;
    for (size_t i = 0; i < sk_closure_gc_map_cap; i++) {
      if (sk_closure_gc_map[i].gctype != NULL) {
        size_t idx = sk_vt_ptr_hash(sk_closure_gc_map[i].gctype) & mask;
        while (nt[idx].gctype != NULL) idx = (idx + 1) & mask;
        nt[idx] = sk_closure_gc_map[i];
      }
    }
    free(sk_closure_gc_map);
    sk_closure_gc_map = nt;
    sk_closure_gc_map_cap = ncap;
  }
  size_t mask = sk_closure_gc_map_cap - 1;
  size_t idx = sk_vt_ptr_hash(gctype) & mask;
  while (sk_closure_gc_map[idx].gctype != NULL) {
    if (sk_closure_gc_map[idx].gctype == gctype) return;
    idx = (idx + 1) & mask;
  }
  sk_closure_gc_map[idx].gctype = gctype;
  sk_closure_gc_map[idx].layout_hash = layout_hash;
  sk_closure_gc_map[idx].transitive_code_hash = transitive_code_hash;
  sk_closure_gc_map_len++;
}

static const sk_closure_gc_entry_t* sk_closure_gc_map_find(
    const SKIP_gc_type_t* gctype) {
  if (gctype == NULL || sk_closure_gc_map == NULL ||
      sk_closure_gc_map_cap == 0) {
    return NULL;
  }
  size_t mask = sk_closure_gc_map_cap - 1;
  size_t idx = sk_vt_ptr_hash(gctype) & mask;
  while (sk_closure_gc_map[idx].gctype != NULL) {
    if (sk_closure_gc_map[idx].gctype == gctype) {
      return &sk_closure_gc_map[idx];
    }
    idx = (idx + 1) & mask;
  }
  return NULL;
}

int sk_palloc_closures_code_equal(const SKIP_gc_type_t* ty1,
                                  const SKIP_gc_type_t* ty2) {
  const sk_closure_gc_entry_t* e1 = sk_closure_gc_map_find(ty1);
  if (e1 == NULL) return 0;
  const sk_closure_gc_entry_t* e2 = sk_closure_gc_map_find(ty2);
  if (e2 == NULL) return 0;
  return e1->layout_hash == e2->layout_hash &&
         e1->transitive_code_hash == e2->transitive_code_hash;
}

static void sk_register_closure_gc_entries(
    const sk_runtime_type_desc_t* entries, size_t count) {
  sk_closure_gc_map_reset();
  for (size_t i = 0; i < count; i++) {
    if ((entries[i].flags & SK_TYPE_FLAG_CLOSURE) == 0) continue;
    if (entries[i].vtable_addr == NULL || entries[i].transitive_code_hash == 0)
      continue;
    const SKIP_gc_type_t* ty =
        (const SKIP_gc_type_t*)((void**)entries[i].vtable_addr)[1];
    sk_closure_gc_map_put(ty, entries[i].layout_hash,
                          entries[i].transitive_code_hash);
  }
}

static uint64_t sk_empty_ancestors[1] = {0};

__attribute__((noreturn)) static void sk_stale_closure_trap(void) {
  fprintf(stderr,
          "Error: attempted to invoke a stale closure or removed class method "
          "from a previous binary before hot-reload replacement\n");
  exit(ERROR_MAPPING_SCHEMA_MISMATCH);
}

void SKIP_register_type_catalog(const sk_runtime_type_desc_t* entries,
                                size_t count) {
  sk_registered_catalog_entries = entries;
  sk_registered_catalog_count = count;
  sk_registered_catalog_set = 1;
}

static void sk_active_type_catalog(const sk_runtime_type_desc_t** out_entries,
                                   size_t* out_count) {
  // Dynamic hot-reload registrations take precedence via
  // `SKIP_register_type_catalog` (`sk_registered_catalog_set == 1`), so the
  // static shard merge below is only used for immutable link-time shards of
  // the current binary and is safely memoized once per process.
  if (sk_registered_catalog_set) {
    *out_entries = sk_registered_catalog_entries;
    *out_count = sk_registered_catalog_count;
    return;
  }
  if (SKIP_type_catalog_shards != NULL && SKIP_type_catalog_shard_count > 0) {
    if (!__atomic_load_n(&sk_merged_catalog_ready, __ATOMIC_ACQUIRE)) {
      pthread_mutex_lock(&sk_merged_catalog_lock);
      if (!sk_merged_catalog_ready) {
        size_t total = 0;
        for (uint64_t i = 0; i < SKIP_type_catalog_shard_count; i++) {
          const sk_type_catalog_shard_t* s = SKIP_type_catalog_shards[i];
          if (s != NULL && s->count > 0 && s->entries != NULL) {
            if (s->count > SIZE_MAX - total) {
              fprintf(stderr, "Error: type catalog size overflow\n");
              exit(1);
            }
            total += (size_t)s->count;
          }
        }
        if (total > 0) {
          if (total > SIZE_MAX / sizeof(sk_runtime_type_desc_t)) {
            fprintf(stderr, "Error: type catalog byte size overflow\n");
            exit(1);
          }
          sk_runtime_type_desc_t* buf = (sk_runtime_type_desc_t*)malloc(
              total * sizeof(sk_runtime_type_desc_t));
          if (buf == NULL) {
            fprintf(stderr,
                    "Error: out of memory merging type catalog (%zu entries)\n",
                    total);
            exit(1);
          }
          size_t pos = 0;
          for (uint64_t i = 0; i < SKIP_type_catalog_shard_count; i++) {
            const sk_type_catalog_shard_t* s = SKIP_type_catalog_shards[i];
            if (s != NULL && s->count > 0 && s->entries != NULL) {
              memcpy(buf + pos, s->entries,
                     (size_t)s->count * sizeof(sk_runtime_type_desc_t));
              if (s->code_hashes != NULL) {
                for (uint64_t j = 0; j < s->count; j++) {
                  buf[pos + j].transitive_code_hash = s->code_hashes[j];
                }
              }
              pos += (size_t)s->count;
            }
          }
          sk_merged_catalog_entries = buf;
          sk_merged_catalog_count = pos;
        }
        __atomic_store_n(&sk_merged_catalog_ready, 1, __ATOMIC_RELEASE);
      }
      pthread_mutex_unlock(&sk_merged_catalog_lock);
    }
    *out_entries = sk_merged_catalog_entries;
    *out_count = sk_merged_catalog_count;
    return;
  }
  *out_entries = SKIP_type_catalog_entries;
  *out_count = (size_t)SKIP_type_catalog_count;
}

int sk_vtable_arena_active(void) {
  return sk_vtable_arena_enabled;
}

int sk_is_vtable_arena_ptr(const void* ptr) {
  uintptr_t p = (uintptr_t)ptr;
  uintptr_t base = (uintptr_t)VTABLE_ARENA_ADDR;
  return sk_vtable_arena_mapped && p >= base && (p - base) < VTABLE_ARENA_SIZE;
}

int sk_is_cross_binary_reload(void) {
  return sk_cross_binary_reload_mode;
}

void sk_track_external_pointer_interned(void) {
  if (ginfo == NULL || ginfo->fileName == NULL) return;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  __atomic_add_fetch(&m->live_external_pointers, 1, __ATOMIC_RELAXED);
}

void sk_track_external_pointer_freed(void) {
  if (ginfo == NULL || ginfo->fileName == NULL) return;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  uint32_t cur = __atomic_load_n(&m->live_external_pointers, __ATOMIC_RELAXED);
  while (cur > 0) {
    if (__atomic_compare_exchange_n(&m->live_external_pointers, &cur, cur - 1,
                                    1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      break;
    }
  }
}

static size_t sk_vt_ptr_hash(const void* p) {
  uint64_t x = (uint64_t)(uintptr_t)p;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  return (size_t)x;
}

static void sk_vt_map_reset(void) {
  free(sk_vt_map);
  sk_vt_map = NULL;
  sk_vt_map_cap = 0;
  sk_vt_map_len = 0;
  free(sk_singleton_map);
  sk_singleton_map = NULL;
  sk_singleton_map_cap = 0;
  sk_singleton_map_len = 0;
}

static void sk_singleton_map_put(void* rodata_singleton,
                                 uint32_t persisted_idx) {
  if (rodata_singleton == NULL) return;
  if (sk_singleton_map == NULL ||
      (sk_singleton_map_len + 1) * 10 >= sk_singleton_map_cap * 6) {
    size_t ncap = sk_singleton_map_cap == 0 ? 512 : sk_singleton_map_cap * 2;
    sk_singleton_map_entry_t* nt = (sk_singleton_map_entry_t*)calloc(
        ncap, sizeof(sk_singleton_map_entry_t));
    if (nt == NULL) {
      fprintf(stderr, "Error: out of memory allocating singleton map\n");
      exit(ERROR_OUT_OF_MEMORY);
    }
    size_t mask = ncap - 1;
    if (sk_singleton_map != NULL) {
      for (size_t i = 0; i < sk_singleton_map_cap; i++) {
        if (sk_singleton_map[i].rodata_singleton != NULL) {
          size_t idx =
              sk_vt_ptr_hash(sk_singleton_map[i].rodata_singleton) & mask;
          while (nt[idx].rodata_singleton != NULL) idx = (idx + 1) & mask;
          nt[idx] = sk_singleton_map[i];
        }
      }
      free(sk_singleton_map);
    }
    sk_singleton_map = nt;
    sk_singleton_map_cap = ncap;
  }
  size_t mask = sk_singleton_map_cap - 1;
  size_t idx = sk_vt_ptr_hash(rodata_singleton) & mask;
  while (sk_singleton_map[idx].rodata_singleton != NULL) {
    if (sk_singleton_map[idx].rodata_singleton == rodata_singleton) {
      return;
    }
    idx = (idx + 1) & mask;
  }
  sk_singleton_map[idx].rodata_singleton = rodata_singleton;
  sk_singleton_map[idx].persisted_idx_plus1 = persisted_idx + 1;
  sk_singleton_map_len++;
}

int sk_singleton_lookup(void* rodata_obj, void** out_canon, uint32_t* out_idx) {
  if (rodata_obj == NULL || sk_singleton_map == NULL ||
      sk_singleton_map_cap == 0 || ginfo == NULL) {
    return 0;
  }
  size_t mask = sk_singleton_map_cap - 1;
  size_t idx = sk_vt_ptr_hash(rodata_obj) & mask;
  while (sk_singleton_map[idx].rodata_singleton != NULL) {
    if (sk_singleton_map[idx].rodata_singleton == rodata_obj) {
      uint32_t pidx = sk_singleton_map[idx].persisted_idx_plus1 - 1;
      file_mapping_t* m =
          (file_mapping_t*)((char*)ginfo -
                            offsetof(file_mapping_t, ginfo_data));
      *out_idx = pidx;
      *out_canon = m->type_entries[pidx].canonical_singleton;
      return 1;
    }
    idx = (idx + 1) & mask;
  }
  return 0;
}

void sk_singleton_store(uint32_t idx, void* canon) {
  if (ginfo == NULL || canon == NULL) return;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  if (idx >= m->type_count) return;
  if (m->type_entries[idx].canonical_singleton == NULL) {
    // Pin the canonical singleton in the type registry with +1 refcount so it
    // survives temporary refcount drops across transactions and reloads.
    sk_incr_ref_count(canon);
    m->type_entries[idx].canonical_singleton = canon;
  }
}

static void sk_vt_map_put(void** rodata_vt, void** arena_vt) {
  if (rodata_vt == NULL || arena_vt == NULL) return;
  if (sk_vt_map == NULL || (sk_vt_map_len + 1) * 10 >= sk_vt_map_cap * 6) {
    size_t ncap = sk_vt_map_cap == 0 ? 1024 : sk_vt_map_cap * 2;
    sk_vt_map_entry_t* nt =
        (sk_vt_map_entry_t*)calloc(ncap, sizeof(sk_vt_map_entry_t));
    if (nt == NULL) {
      fprintf(stderr, "Error: out of memory allocating vtable map\n");
      exit(ERROR_OUT_OF_MEMORY);
    }
    size_t mask = ncap - 1;
    if (sk_vt_map != NULL) {
      for (size_t i = 0; i < sk_vt_map_cap; i++) {
        if (sk_vt_map[i].rodata_vt != NULL) {
          size_t idx = sk_vt_ptr_hash(sk_vt_map[i].rodata_vt) & mask;
          while (nt[idx].rodata_vt != NULL) idx = (idx + 1) & mask;
          nt[idx] = sk_vt_map[i];
        }
      }
      free(sk_vt_map);
    }
    sk_vt_map = nt;
    sk_vt_map_cap = ncap;
  }
  size_t mask = sk_vt_map_cap - 1;
  size_t idx = sk_vt_ptr_hash(rodata_vt) & mask;
  while (sk_vt_map[idx].rodata_vt != NULL) {
    if (sk_vt_map[idx].rodata_vt == rodata_vt) {
      // Keep first mapping when ICF folded two identical vtables.
      return;
    }
    idx = (idx + 1) & mask;
  }
  sk_vt_map[idx].rodata_vt = rodata_vt;
  sk_vt_map[idx].arena_vt = arena_vt;
  sk_vt_map_len++;
}

void** sk_vtable_to_arena(void** vtable) {
  if (vtable == NULL || sk_is_vtable_arena_ptr(vtable)) {
    return vtable;
  }
  if (!sk_vtable_arena_enabled) {
    return vtable;
  }
  if (sk_vt_map == NULL || sk_vt_map_cap == 0) {
    fprintf(stderr,
            "Error: persistent vtable arena is active without an initialized "
            "vtable map; refusing to persist raw binary pointer %p\n",
            (void*)vtable);
    exit(ERROR_MAPPING_VERSION);
  }
  size_t mask = sk_vt_map_cap - 1;
  size_t idx = sk_vt_ptr_hash(vtable) & mask;
  while (sk_vt_map[idx].rodata_vt != NULL) {
    if (sk_vt_map[idx].rodata_vt == vtable) {
      return sk_vt_map[idx].arena_vt;
    }
    idx = (idx + 1) & mask;
  }
  fprintf(stderr,
          "Error: vtable %p is missing from the persistent type catalog; "
          "refusing to persist raw binary pointer into state.db\n",
          (void*)vtable);
  exit(ERROR_MAPPING_VERSION);
}

static void sk_map_vtable_arena(void) {
  if (sk_vtable_arena_mapped) return;
#ifdef MAP_FIXED_NOREPLACE
  void* p = mmap(
      VTABLE_ARENA_ADDR, VTABLE_ARENA_SIZE, PROT_READ | PROT_WRITE,
      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);
#else
  void* p = mmap(VTABLE_ARENA_ADDR, VTABLE_ARENA_SIZE, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
#endif
  if (p == MAP_FAILED) {
    perror("ERROR (VTABLE ARENA MAP FAILED)");
    exit(ERROR_MAPPING_FAILED);
  }
  if (p != VTABLE_ARENA_ADDR) {
    munmap(p, VTABLE_ARENA_SIZE);
    fprintf(stderr,
            "ERROR: VTABLE_ARENA_ADDR (%p) collided with an existing process "
            "mapping\n",
            VTABLE_ARENA_ADDR);
    exit(ERROR_MAPPING_FAILED);
  }
  sk_vtable_arena_mapped = 1;
}

static size_t sk_gctype_byte_size(const SKIP_gc_type_t* ty) {
  size_t mask_words = 0;
  if ((ty->m_refsHintMask & 1) != 0) {
    size_t words = (size_t)ty->m_userByteSize / sizeof(void*);
    mask_words = (words + 63) / 64;
  }
  size_t base = sizeof(SKIP_gc_type_t) + mask_words * sizeof(SkipInt);
  if (ty->m_hasName) {
    const char* name = (const char*)ty + base;
    base += strlen(name) + 1;
  }
  return base;
}

static uint32_t sk_vtable_slot_capacity(uint32_t vtable_slots) {
  size_t vtable_bytes = ((size_t)4 + vtable_slots) * sizeof(void*);
  // Reserve ~2x headroom (minimum 256 B) so future binary upgrades can add
  // virtual methods to a class without relocating its arena slot.
  size_t target = vtable_bytes * 2;
  uint32_t cap = 256;
  while ((size_t)cap < target && cap < (1u << 20)) {
    cap <<= 1;
  }
  return cap;
}

static void* sk_alloc_blob_extent(size_t ext_bytes) {
  ext_bytes = (ext_bytes + SK_SEG_MASK) & ~SK_SEG_MASK;
  if (ext_bytes == SK_SEG_SIZE && binfo->pool.free_segs != NULL) {
    sk_seg_t* seg = binfo->pool.free_segs;
    binfo->pool.free_segs = seg->next;
    binfo->pool.free_seg_count--;
    sk_pool_unpunch_bytes(&binfo->pool, SK_SEG_SIZE);
    return seg;
  }
  return sk_pool_bump_segs(&binfo->head, &binfo->end, sk_grow_blob_mapping,
                           ext_bytes,
                           "Error: out of persistent blobs memory.\n");
}

static void sk_free_blob_extent(void* ptr, size_t ext_bytes) {
  if (ptr == NULL || ext_bytes == 0 || binfo == NULL) return;
  char* cur = (char*)ptr;
  for (size_t off = 0; off < ext_bytes; off += SK_SEG_SIZE) {
    sk_seg_t* seg = (sk_seg_t*)(cur + off);
    binfo->pool.punched_bytes +=
        sk_reclaim_tail_pages(blobs_base, sk_blobs_fd, seg, SK_SEG_SIZE);
    seg->next = binfo->pool.free_segs;
    seg->prev = NULL;
    binfo->pool.free_segs = seg;
    binfo->pool.free_seg_count++;
  }
}

static void sk_validate_persisted_desc(const sk_persisted_type_desc_t* pd,
                                       const char* fileName) {
  // Retired slots whose arena slice was reclaimed have slot_capacity == 0.
  if ((pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0 &&
      pd->slot_capacity == 0) {
    return;
  }
  if (pd->slot_capacity < 4 * sizeof(void*) || (pd->arena_offset & 7u) != 0 ||
      (pd->slot_capacity & 7u) != 0 ||
      (size_t)pd->arena_offset > VTABLE_ARENA_SIZE ||
      (size_t)pd->slot_capacity >
          VTABLE_ARENA_SIZE - (size_t)pd->arena_offset) {
    fprintf(stderr,
            "Error: corrupt persisted type descriptor bounds in %s; delete it "
            "and rerun with --init\n",
            fileName);
    exit(ERROR_MAPPING_VERSION);
  }
  if (pd->saved_gctype != NULL) {
    const char* p = (const char*)pd->saved_gctype;
    if (binfo == NULL || !sk_is_blob_ptr((void*)p) ||
        pd->gctype_size < sizeof(SKIP_gc_type_t) ||
        p + pd->gctype_size > binfo->end) {
      fprintf(stderr,
              "Error: corrupt saved_gctype pointer in %s; delete it and rerun "
              "with --init\n",
              fileName);
      exit(ERROR_MAPPING_VERSION);
    }
  }
}

static void sk_fill_live_vtable(uint32_t persisted_idx, uint32_t arena_offset,
                                uint32_t slot_capacity,
                                const sk_runtime_type_desc_t* rdesc) {
  if (slot_capacity < 4 * sizeof(void*)) {
    return;
  }
  void** dst = (void**)((char*)VTABLE_ARENA_ADDR + arena_offset);
  size_t words = slot_capacity / sizeof(void*);
  if (rdesc == NULL || rdesc->vtable_addr == NULL) {
    for (size_t i = 0; i < words; i++) {
      dst[i] = (void*)&sk_stale_closure_trap;
    }
    dst[1] = NULL;
    dst[2] = (void*)sk_empty_ancestors;
    dst[3] = (void*)(uintptr_t)(rdesc != NULL ? rdesc->class_hash : 0);
    return;
  }
  size_t copy_words = (size_t)4 + rdesc->vtable_slots;
  if (copy_words > words) copy_words = words;
  memcpy(dst, rdesc->vtable_addr, copy_words * sizeof(void*));
  for (size_t i = copy_words; i < words; i++) {
    dst[i] = (void*)&sk_stale_closure_trap;
  }
  sk_vt_map_put((void**)rdesc->vtable_addr, dst);
  if ((rdesc->flags & SK_TYPE_FLAG_SINGLETON) != 0 &&
      rdesc->singleton_addr != NULL) {
    sk_singleton_map_put(rdesc->singleton_addr, persisted_idx);
  }
}

static void sk_fill_sentinel_vtable(uint32_t arena_offset,
                                    uint32_t slot_capacity,
                                    const sk_persisted_type_desc_t* pdesc,
                                    const SKIP_gc_type_t* saved_gctype) {
  if (slot_capacity < 4 * sizeof(void*)) return;
  void** dst = (void**)((char*)VTABLE_ARENA_ADDR + arena_offset);
  size_t words = slot_capacity / sizeof(void*);
  for (size_t i = 0; i < words; i++) {
    dst[i] = (void*)&sk_stale_closure_trap;
  }
  dst[0] = (void*)&sk_stale_closure_trap;
  dst[1] = (void*)saved_gctype;
  dst[2] = (void*)sk_empty_ancestors;
  dst[3] = (void*)(uintptr_t)pdesc->class_hash;
}

static void sk_type_registry_ensure_cap(file_mapping_t* m, uint32_t needed) {
  if (needed <= m->type_cap) return;
  uint32_t ncap = m->type_cap == 0 ? 1024 : m->type_cap * 2;
  while (ncap < needed) ncap *= 2;
  size_t nbytes =
      ((size_t)ncap * sizeof(sk_persisted_type_desc_t) + SK_SEG_MASK) &
      ~SK_SEG_MASK;
  sk_persisted_type_desc_t* narr =
      (sk_persisted_type_desc_t*)sk_alloc_blob_extent(nbytes);
  memset(narr, 0, nbytes);
  if (m->type_entries != NULL && m->type_count > 0) {
    memcpy(narr, m->type_entries,
           (size_t)m->type_count * sizeof(sk_persisted_type_desc_t));
  }
  void* old_arr = m->type_entries;
  size_t old_bytes = m->type_entries_bytes;
  m->type_entries = narr;
  m->type_cap = ncap;
  m->type_entries_bytes = nbytes;
  if (old_arr != NULL) {
    sk_free_blob_extent(old_arr, old_bytes);
  }
}

// Appends a copy of `ty` into an immutable 64 KiB .blobs segment (never moved
// or freed) and returns its permanent persistent address.
static const SKIP_gc_type_t* sk_type_registry_append_gctype(
    file_mapping_t* m, const SKIP_gc_type_t* ty, uint32_t* out_size) {
  if (ty == NULL) {
    *out_size = 0;
    return NULL;
  }
  size_t sz = sk_gctype_byte_size(ty);
  size_t off = (m->type_gctype_off + 7) & ~(size_t)7;
  if (m->type_gctype_cur == NULL || off + sz > m->type_gctype_cur_cap) {
    size_t seg_cap =
        sz > SK_SEG_SIZE ? ((sz + SK_SEG_MASK) & ~SK_SEG_MASK) : SK_SEG_SIZE;
    uint8_t* seg = (uint8_t*)sk_alloc_blob_extent(seg_cap);
    memset(seg, 0, seg_cap);
    m->type_gctype_cur = seg;
    m->type_gctype_cur_cap = seg_cap;
    m->type_gctype_off = 0;
    m->type_gctype_total_bytes += seg_cap;
    off = 0;
  }
  uint8_t* dst = m->type_gctype_cur + off;
  memcpy(dst, ty, sz);
  m->type_gctype_off = off + sz;
  *out_size = (uint32_t)sz;
  return (const SKIP_gc_type_t*)dst;
}

static uint32_t sk_type_registry_append(file_mapping_t* m,
                                        const sk_runtime_type_desc_t* rdesc,
                                        int allow_arena_reuse) {
  sk_type_registry_ensure_cap(m, m->type_count + 1);
  uint32_t cap = sk_vtable_slot_capacity(rdesc->vtable_slots);
  uint32_t arena_off = 0;
  uint32_t slot_cap = cap;
  int reused = 0;
  if (allow_arena_reuse) {
    for (uint32_t i = 0; i < m->type_count; i++) {
      sk_persisted_type_desc_t* old = &m->type_entries[i];
      if ((old->reserved & SK_PERSISTED_FLAG_RETIRED) != 0 &&
          old->slot_capacity >= cap && old->slot_capacity <= cap * 2) {
        arena_off = old->arena_offset;
        slot_cap = old->slot_capacity;
        old->slot_capacity = 0;
        reused = 1;
        break;
      }
    }
  }
  if (!reused) {
    arena_off = (m->vtable_arena_head + 15u) & ~15u;
    if ((size_t)arena_off + cap > VTABLE_ARENA_SIZE) {
      fprintf(stderr, "Error: persistent vtable arena exhausted\n");
      exit(ERROR_MAPPING_MEMORY);
    }
    m->vtable_arena_head = arena_off + cap;
  }

  const SKIP_gc_type_t* ty =
      rdesc->vtable_addr != NULL
          ? (const SKIP_gc_type_t*)((void**)rdesc->vtable_addr)[1]
          : NULL;
  uint32_t gc_sz = 0;
  const SKIP_gc_type_t* saved_ty =
      sk_type_registry_append_gctype(m, ty, &gc_sz);

  uint32_t idx = m->type_count;
  sk_persisted_type_desc_t* dst = &m->type_entries[idx];
  dst->class_hash = rdesc->class_hash;
  dst->layout_hash = rdesc->layout_hash;
  dst->transitive_code_hash = rdesc->transitive_code_hash;
  dst->saved_gctype = saved_ty;
  dst->canonical_singleton = NULL;
  dst->arena_offset = arena_off;
  dst->slot_capacity = slot_cap;
  dst->flags = rdesc->flags;
  dst->gctype_size = gc_sz;
  dst->reserved = 0;
  dst->writer_build_hash = sk_current_build_hash();
  __atomic_store_n(&m->type_count, idx + 1, __ATOMIC_RELEASE);
  return idx;
}

// Fast lookup table for current binary's catalog entries by class_hash.
typedef struct {
  uint64_t key;
  uint32_t index;  // 1-based (0 = empty)
} sk_u64_idx_t;

static size_t sk_u64_mix(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  return (size_t)x;
}

static sk_u64_idx_t* sk_build_class_hash_index(
    const sk_runtime_type_desc_t* entries, size_t count, size_t* out_mask) {
  size_t cap = 64;
  while (cap < count * 2 + 16) cap *= 2;
  sk_u64_idx_t* tab = (sk_u64_idx_t*)calloc(cap, sizeof(sk_u64_idx_t));
  if (tab == NULL) {
    fprintf(stderr, "Error: out of memory building class catalog index\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  size_t mask = cap - 1;
  for (size_t i = 0; i < count; i++) {
    uint64_t k = entries[i].class_hash;
    size_t idx = sk_u64_mix(k) & mask;
    while (tab[idx].index != 0) idx = (idx + 1) & mask;
    tab[idx].key = k;
    tab[idx].index = (uint32_t)(i + 1);
  }
  *out_mask = mask;
  return tab;
}

static int sk_find_by_class_hash(const sk_u64_idx_t* tab, size_t mask,
                                 const sk_runtime_type_desc_t* entries,
                                 uint64_t class_hash) {
  size_t idx = sk_u64_mix(class_hash) & mask;
  while (tab[idx].index != 0) {
    uint32_t eidx = tab[idx].index - 1;
    if (entries[eidx].class_hash == class_hash) {
      return (int)eidx;
    }
    idx = (idx + 1) & mask;
  }
  return -1;
}

static inline int sk_palloc_is_string(const void* obj) {
  return (((uintptr_t)((void* const*)obj)[-1]) & 2u) != 0;
}

// O(P + R) hash-bucketed FIFO index for matching shifted ::ClosureN classes by
// (layout_hash, transitive_code_hash) in catalog order.
typedef struct {
  uint64_t layout_hash;
  uint64_t code_hash;
  int head;
  int tail;
  uint8_t occupied;
} sk_closure_bucket_t;

typedef struct {
  sk_closure_bucket_t* buckets;
  size_t mask;
  int* next;
} sk_closure_hash_index_t;

static size_t sk_u64_pair_mix(uint64_t a, uint64_t b) {
  return sk_u64_mix(a ^ (b * 0x9e3779b97f4a7c15ULL));
}

static void sk_closure_index_init(sk_closure_hash_index_t* ci,
                                  const sk_runtime_type_desc_t* rentries,
                                  size_t rcount, const uint8_t* rmatched) {
  size_t cap = 64;
  while (cap < rcount * 2 + 16) cap *= 2;
  ci->buckets = (sk_closure_bucket_t*)calloc(cap, sizeof(sk_closure_bucket_t));
  ci->next = (int*)malloc((rcount > 0 ? rcount : 1) * sizeof(int));
  if (ci->buckets == NULL || ci->next == NULL) {
    fprintf(stderr, "Error: out of memory building closure match index\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  ci->mask = cap - 1;
  for (size_t i = 0; i < cap; i++) {
    ci->buckets[i].head = -1;
    ci->buckets[i].tail = -1;
    ci->buckets[i].occupied = 0;
  }
  for (size_t j = 0; j < rcount; j++) {
    ci->next[j] = -1;
    if (rmatched != NULL && rmatched[j]) continue;
    const sk_runtime_type_desc_t* rd = &rentries[j];
    if ((rd->flags & SK_TYPE_FLAG_CLOSURE) == 0 ||
        rd->transitive_code_hash == 0) {
      continue;
    }
    size_t idx =
        sk_u64_pair_mix(rd->layout_hash, rd->transitive_code_hash) & ci->mask;
    while (ci->buckets[idx].occupied) {
      if (ci->buckets[idx].layout_hash == rd->layout_hash &&
          ci->buckets[idx].code_hash == rd->transitive_code_hash) {
        break;
      }
      idx = (idx + 1) & ci->mask;
    }
    if (!ci->buckets[idx].occupied) {
      ci->buckets[idx].occupied = 1;
      ci->buckets[idx].layout_hash = rd->layout_hash;
      ci->buckets[idx].code_hash = rd->transitive_code_hash;
      ci->buckets[idx].head = (int)j;
      ci->buckets[idx].tail = (int)j;
    } else {
      ci->next[ci->buckets[idx].tail] = (int)j;
      ci->buckets[idx].tail = (int)j;
    }
  }
}

static void sk_closure_index_free(sk_closure_hash_index_t* ci) {
  free(ci->buckets);
  free(ci->next);
  ci->buckets = NULL;
  ci->next = NULL;
  ci->mask = 0;
}

static int sk_closure_index_match(sk_closure_hash_index_t* ci,
                                  const sk_runtime_type_desc_t* rentries,
                                  uint8_t* rmatched, uint64_t layout_hash,
                                  uint64_t code_hash, uint32_t slot_capacity) {
  if (ci->buckets == NULL || code_hash == 0) return -1;
  size_t idx = sk_u64_pair_mix(layout_hash, code_hash) & ci->mask;
  while (ci->buckets[idx].occupied) {
    if (ci->buckets[idx].layout_hash == layout_hash &&
        ci->buckets[idx].code_hash == code_hash) {
      int prev = -1;
      int cur = ci->buckets[idx].head;
      while (cur >= 0) {
        int nxt = ci->next[cur];
        const sk_runtime_type_desc_t* rd = &rentries[cur];
        size_t need_bytes = ((size_t)4 + rd->vtable_slots) * sizeof(void*);
        if ((rmatched == NULL || !rmatched[cur]) &&
            need_bytes <= slot_capacity) {
          if (rmatched != NULL) {
            // Unlink matched entry from the bucket FIFO queue.
            if (prev < 0) {
              ci->buckets[idx].head = nxt;
            } else {
              ci->next[prev] = nxt;
            }
            if (ci->buckets[idx].tail == cur) {
              ci->buckets[idx].tail = prev;
            }
            rmatched[cur] = 1;
          }
          return cur;
        }
        prev = cur;
        cur = nxt;
      }
      return -1;
    }
    idx = (idx + 1) & ci->mask;
  }
  return -1;
}

enum {
  SK_BAD_NONE = 0,
  SK_BAD_LAYOUT = (1u << 0),
  SK_BAD_CAPACITY = (1u << 1),
  SK_BAD_CODE = (1u << 2),
  SK_BAD_REMOVED = (1u << 3),
  SK_BAD_EXTERNAL_PTR = (1u << 4),
  SK_BAD_STALE_CLOSURE = (1u << 5),
  SK_BAD_SCHEMA_MASK =
      (SK_BAD_LAYOUT | SK_BAD_CAPACITY | SK_BAD_CODE | SK_BAD_REMOVED),
};

typedef struct {
  void* obj;
  const SKIP_gc_type_t* parent_ty;
  uint8_t via_mapper;
} sk_bfs_item_t;

static void sk_bfs_push_checked(sk_bfs_item_t** stack, size_t* qlen,
                                size_t* qcap, void* obj,
                                const SKIP_gc_type_t* parent_ty,
                                uint8_t via_mapper) {
  if (obj == NULL) return;
  if (*qlen == *qcap) {
    size_t ncap = (*qcap) * 2;
    sk_bfs_item_t* ns =
        (sk_bfs_item_t*)realloc(*stack, ncap * sizeof(sk_bfs_item_t));
    if (ns == NULL) {
      fprintf(stderr, "Error: out of memory validating persistent heap\n");
      exit(ERROR_OUT_OF_MEMORY);
    }
    *stack = ns;
    *qcap = ncap;
  }
  (*stack)[*qlen].obj = obj;
  (*stack)[*qlen].parent_ty = parent_ty;
  (*stack)[*qlen].via_mapper = via_mapper;
  (*qlen)++;
}

static const char* sk_gctype_name(const SKIP_gc_type_t* ty) {
  if (ty == NULL || !ty->m_hasName) return NULL;
  size_t mask_words = 0;
  if ((ty->m_refsHintMask & 1) != 0) {
    size_t words = (size_t)ty->m_userByteSize / sizeof(void*);
    mask_words = (words + 63) / 64;
  }
  return (const char*)ty + sizeof(SKIP_gc_type_t) +
         mask_words * sizeof(SkipInt);
}

static int sk_is_eager_parent_type(const SKIP_gc_type_t* ty) {
  const char* name = sk_gctype_name(ty);
  if (name == NULL) return 0;
  return strcmp(name, "SKStore.Parent") == 0 ||
         strcmp(name, "SKStore.TLazyDir") == 0 ||
         strncmp(name, "SKStore.TLazyDir<", 17) == 0 ||
         strcmp(name, "SKStore.Reducer") == 0 ||
         strncmp(name, "SKStore.Reducer<", 16) == 0;
}

static int sk_is_mapper_wrapper_type(const SKIP_gc_type_t* ty) {
  const char* name = sk_gctype_name(ty);
  if (name == NULL) return 0;
  // All concrete Mapper/PureMapper/LazyCompute/IReducer subclasses carry
  // SK_TYPE_FLAG_REPLACEABLE (checked via `is_replaceable_slot`). Keep only
  // `Some<` (for `?Reducer` / `?Mapper` option wrappers) and legacy
  // `SKStore.Lambda*` names for state.db files written by older binaries.
  return strncmp(name, "Some<", 5) == 0 ||
         strcmp(name, "SKStore.LambdaMapper") == 0 ||
         strncmp(name, "SKStore.LambdaMapper<", 21) == 0 ||
         strcmp(name, "SKStore.LambdaPureMapper") == 0 ||
         strncmp(name, "SKStore.LambdaPureMapper<", 25) == 0 ||
         strcmp(name, "SKStore.LambdaLazyCompute") == 0 ||
         strncmp(name, "SKStore.LambdaLazyCompute<", 26) == 0;
}

static int sk_ptr_set_insert(void*** set, size_t* cap, size_t* len, void* ptr) {
  if (*cap == 0 || (*len + 1) * 10 >= (*cap) * 7) {
    size_t ncap = *cap == 0 ? 128 : (*cap) * 2;
    void** nset = (void**)calloc(ncap, sizeof(void*));
    if (nset == NULL) {
      fprintf(stderr, "Error: out of memory validating persistent heap\n");
      exit(ERROR_OUT_OF_MEMORY);
    }
    size_t mask = ncap - 1;
    for (size_t i = 0; i < *cap; i++) {
      if ((*set)[i] != NULL) {
        size_t idx = sk_vt_ptr_hash((*set)[i]) & mask;
        while (nset[idx] != NULL) idx = (idx + 1) & mask;
        nset[idx] = (*set)[i];
      }
    }
    free(*set);
    *set = nset;
    *cap = ncap;
  }
  size_t mask = *cap - 1;
  size_t idx = sk_vt_ptr_hash(ptr) & mask;
  while ((*set)[idx] != NULL) {
    if ((*set)[idx] == ptr) return 0;
    idx = (idx + 1) & mask;
  }
  (*set)[idx] = ptr;
  (*len)++;
  return 1;
}

// Read-only BFS over live objects reachable from ginfo->contexts, const_tab,
// and pconsts to check whether any live object belongs to an incompatible
// persisted slot (bad layout, vtable capacity overflow, changed storage
// invariant code, removed non-closure class, live ExternalPointer, or
typedef struct {
  size_t byte;
  uint8_t mask;
  uint8_t in_g;
} sk_vis_mark_t;

// unmatched closure/replaceable class reachable outside an EagerDir Parent
// mapper slot). Runs before mutating state.db so mismatches fail cleanly.
static int sk_heap_has_live_bad_layout(const file_mapping_t* m,
                                       const uint8_t* bad_by_slot_idx,
                                       uint32_t pcount, uint8_t* saw_mapper_ref,
                                       uint8_t* stale_const_slots,
                                       uint32_t* out_bad_slot_idx,
                                       const SKIP_gc_type_t** out_parent_ty) {
  if (out_parent_ty != NULL) *out_parent_ty = NULL;
  if (ginfo == NULL) return 0;

  uintptr_t g_base = (uintptr_t)ginfo;
  uintptr_t g_head = (uintptr_t)ginfo->head;
  size_t g_bits = g_head > g_base ? ((g_head - g_base) >> 3) : 0;
  size_t g_vbytes = (g_bits + 7) >> 3;
  uint8_t* g_vis = g_vbytes > 0 ? (uint8_t*)calloc(g_vbytes, 1) : NULL;

  uintptr_t b_base = binfo != NULL ? (uintptr_t)binfo : 0;
  uintptr_t b_head = binfo != NULL ? (uintptr_t)binfo->head : 0;
  size_t b_bits = b_head > b_base ? ((b_head - b_base) >> 3) : 0;
  size_t b_vbytes = (b_bits + 7) >> 3;
  uint8_t* b_vis = b_vbytes > 0 ? (uint8_t*)calloc(b_vbytes, 1) : NULL;

  void** mvis = NULL;
  size_t mvis_cap = 0;
  size_t mvis_len = 0;

  sk_vis_mark_t* const_vis = NULL;
  size_t const_vis_cap = 0;
  size_t const_vis_len = 0;

  // Map arena_offset -> persisted slot index for O(1) bad-slot check.
  size_t amap_cap = 64;
  while (amap_cap < (size_t)pcount * 2 + 16) amap_cap *= 2;
  sk_u64_idx_t* amap = (sk_u64_idx_t*)calloc(amap_cap, sizeof(sk_u64_idx_t));
  size_t qcap = 4096;
  size_t qlen = 0;
  sk_bfs_item_t* stack = (sk_bfs_item_t*)malloc(qcap * sizeof(sk_bfs_item_t));
  if ((g_vbytes > 0 && g_vis == NULL) || (b_vbytes > 0 && b_vis == NULL) ||
      stack == NULL || amap == NULL) {
    free(g_vis);
    free(b_vis);
    free(amap);
    free(stack);
    fprintf(stderr, "Error: out of memory validating persistent heap\n");
    exit(ERROR_OUT_OF_MEMORY);
  }

  size_t amap_mask = amap_cap - 1;
  for (uint32_t i = 0; i < pcount; i++) {
    int is_rep = (m->type_entries[i].flags & SK_TYPE_FLAG_REPLACEABLE) != 0;
    if (bad_by_slot_idx[i] == SK_BAD_NONE && !is_rep) continue;
    if ((m->type_entries[i].reserved & SK_PERSISTED_FLAG_RETIRED) != 0 &&
        m->type_entries[i].slot_capacity == 0) {
      continue;
    }
    uint64_t vaddr = (uint64_t)((uintptr_t)VTABLE_ARENA_ADDR +
                                m->type_entries[i].arena_offset);
    size_t idx = sk_u64_mix(vaddr) & amap_mask;
    while (amap[idx].index != 0) idx = (idx + 1) & amap_mask;
    amap[idx].key = vaddr;
    amap[idx].index = i + 1;
  }

  // Seed BFS with ginfo->contexts and legacy pconsts first; const_tab entries
  // are validated individually afterwards so a const_tab entry holding only a
  // stale closure from a previous binary can be evicted and recomputed cleanly.
  sk_bfs_push_checked(&stack, &qlen, &qcap, ginfo->contexts, NULL, 0);
  if (m->pconsts != NULL && m->pconsts_len > 0) {
    for (size_t i = 0; i < m->pconsts_len; i++) {
      if (m->pconsts[i] != NULL) {
        sk_bfs_push_checked(&stack, &qlen, &qcap, m->pconsts[i], NULL, 0);
      }
    }
  }

  int found_bad = 0;
  size_t const_idx = 0;
  int scanning_const = 0;
  for (;;) {
    while (qlen == 0 && !found_bad) {
      if (m->const_tab == NULL || const_idx >= m->const_tab_cap) {
        break;
      }
      size_t ci = const_idx++;
      if ((m->const_tab[ci].name_hash_lo != 0 ||
           m->const_tab[ci].name_hash_hi != 0) &&
          m->const_tab[ci].value != NULL) {
        scanning_const = 1;
        const_vis_len = 0;
        sk_bfs_push_checked(&stack, &qlen, &qcap, m->const_tab[ci].value, NULL,
                            0);
      }
    }
    if (qlen == 0 || found_bad) break;
    sk_bfs_item_t item = stack[--qlen];
    void* obj = item.obj;
    const SKIP_gc_type_t* parent_ty = item.parent_ty;
    uint8_t via_mapper = item.via_mapper;
    if (obj == NULL || sk_is_tagged_int(obj)) continue;

    uintptr_t p = (uintptr_t)obj;
    int in_g = (p >= g_base && p < g_head);
    int in_b = (!in_g && b_vis != NULL && p >= b_base && p < b_head);
    if (!in_g && !in_b) continue;

    if (sk_palloc_is_string(obj)) continue;

    void** vt = container_of((char*)obj, sk_class_inst_t, data)->vtable;
    if (vt == NULL) continue;
    const SKIP_gc_type_t* ty = (const SKIP_gc_type_t*)vt[1];

    // Look up whether this vtable belongs to a flagged or replaceable slot.
    uint32_t bad_slot = 0;
    uint8_t bad_mask = SK_BAD_NONE;
    int is_replaceable_slot = 0;
    uint64_t vaddr = (uint64_t)(uintptr_t)vt;
    size_t aidx = sk_u64_mix(vaddr) & amap_mask;
    while (amap[aidx].index != 0) {
      if (amap[aidx].key == vaddr) {
        bad_slot = amap[aidx].index - 1;
        bad_mask = bad_by_slot_idx[bad_slot];
        is_replaceable_slot =
            (m->type_entries[bad_slot].flags & SK_TYPE_FLAG_REPLACEABLE) != 0;
        break;
      }
      aidx = (aidx + 1) & amap_mask;
    }

    uint8_t child_via_mapper = 0;
    if (via_mapper) {
      if ((bad_mask & ~SK_BAD_STALE_CLOSURE) != 0) {
        *out_bad_slot_idx = bad_slot;
        if (out_parent_ty != NULL) *out_parent_ty = parent_ty;
        found_bad = 1;
        break;
      }
      if ((bad_mask & SK_BAD_STALE_CLOSURE) != 0) {
        if (saw_mapper_ref != NULL) saw_mapper_ref[bad_slot] = 1;
        if (!sk_ptr_set_insert(&mvis, &mvis_cap, &mvis_len, obj)) continue;
        // Expand captured fields while keeping via_mapper = 1 for nested
        // closures owned by this EagerDir mapper (e.g. Handle.sk's
        // dynamicMapFun wrapping the user's mapFun). Any non-closure bad-layout
        // capture still fails above, and because `obj` is not marked in
        // g_vis/b_vis, any non-Parent reference to it is still rejected.
        child_via_mapper = 1;
      } else if (sk_is_mapper_wrapper_type(ty) || vt[0] != NULL ||
                 is_replaceable_slot) {
        if (!sk_ptr_set_insert(&mvis, &mvis_cap, &mvis_len, obj)) continue;
        child_via_mapper = 1;
      } else {
        // Non-mapper child of Parent (e.g., ranges): process as normal node.
        via_mapper = 0;
      }
    }

    if (!via_mapper) {
      size_t vbyte = 0;
      uint8_t vmask = 0;
      if (in_g) {
        size_t bit = (p - g_base) >> 3;
        vbyte = bit >> 3;
        vmask = (uint8_t)(1u << (bit & 7));
        if (vbyte >= g_vbytes || (g_vis[vbyte] & vmask)) continue;
        g_vis[vbyte] |= vmask;
      } else {
        size_t bit = (p - b_base) >> 3;
        vbyte = bit >> 3;
        vmask = (uint8_t)(1u << (bit & 7));
        if (vbyte >= b_vbytes || (b_vis[vbyte] & vmask)) continue;
        b_vis[vbyte] |= vmask;
      }
      if (scanning_const) {
        if (const_vis_len == const_vis_cap) {
          size_t ncap = const_vis_cap == 0 ? 64 : const_vis_cap * 2;
          sk_vis_mark_t* nbuf =
              (sk_vis_mark_t*)realloc(const_vis, ncap * sizeof(sk_vis_mark_t));
          if (nbuf == NULL) {
            fprintf(stderr,
                    "Error: out of memory validating persistent heap\n");
            exit(ERROR_OUT_OF_MEMORY);
          }
          const_vis = nbuf;
          const_vis_cap = ncap;
        }
        const_vis[const_vis_len].byte = vbyte;
        const_vis[const_vis_len].mask = vmask;
        const_vis[const_vis_len].in_g = (uint8_t)(in_g ? 1 : 0);
        const_vis_len++;
      }

      if (bad_mask != SK_BAD_NONE) {
        if (scanning_const && stale_const_slots != NULL &&
            (bad_mask & ~SK_BAD_STALE_CLOSURE) == 0) {
          stale_const_slots[const_idx - 1] = 1;
          for (size_t vi = 0; vi < const_vis_len; vi++) {
            if (const_vis[vi].in_g) {
              g_vis[const_vis[vi].byte] &= (uint8_t)(~const_vis[vi].mask);
            } else {
              b_vis[const_vis[vi].byte] &= (uint8_t)(~const_vis[vi].mask);
            }
          }
          const_vis_len = 0;
          qlen = 0;
          continue;
        }
        *out_bad_slot_idx = bad_slot;
        if (out_parent_ty != NULL) *out_parent_ty = parent_ty;
        found_bad = 1;
        break;
      }
      if (sk_is_eager_parent_type(ty)) {
        child_via_mapper = 1;
      }
    }

    if (ty == NULL || (ty->m_refsHintMask & 1) == 0) continue;

    size_t len = skip_object_len(ty, (char*)obj);
    size_t step = (size_t)ty->m_userByteSize;
    size_t words = step / sizeof(void*);
    const SkipInt* ref_mask = ty->m_refMask;
    char* cur = (char*)obj;
    char* end = cur + step * len;
    while (cur < end) {
      size_t rem = words;
      size_t mslot = 0;
      char* c = cur;
      while (rem > 0) {
        size_t chunk = rem < 64 ? rem : 64;
        uint64_t rbits = ref_mask[mslot];
        if (chunk < 64) rbits &= (UINT64_C(1) << chunk) - 1;
        while (rbits != 0) {
          unsigned int bit = (unsigned int)__builtin_ctzll(rbits);
          rbits &= rbits - 1;
          void* child = *(void**)(c + (size_t)bit * sizeof(void*));
          if (child != NULL && !sk_is_tagged_int(child)) {
            sk_bfs_push_checked(&stack, &qlen, &qcap, child, ty,
                                child_via_mapper);
          }
        }
        c += chunk * sizeof(void*);
        rem -= chunk;
        mslot++;
      }
      cur += step;
    }
  }

  free(const_vis);
  free(mvis);
  free(g_vis);
  free(b_vis);
  free(amap);
  free(stack);
  return found_bad;
}

static void sk_vtable_arena_init_nofile(void) {
  sk_vt_map_reset();
  sk_vtable_arena_enabled = 0;
  sk_local_type_count = 0;
  sk_cross_binary_reload_mode = 0;
  const sk_runtime_type_desc_t* entries = NULL;
  size_t count = 0;
  sk_active_type_catalog(&entries, &count);
  if (entries != NULL && count > 0) {
    sk_register_closure_gc_entries(entries, count);
  }
}

static void sk_vtable_arena_init_on_create(file_mapping_t* mapping) {
  sk_vt_map_reset();
  sk_vtable_arena_enabled = 0;
  sk_local_type_count = 0;
  sk_cross_binary_reload_mode = 0;

  if (binfo == NULL) return;
  const sk_runtime_type_desc_t* entries = NULL;
  size_t count = 0;
  sk_active_type_catalog(&entries, &count);
  if (entries == NULL || count == 0) return;

  sk_map_vtable_arena();
  sk_type_registry_ensure_cap(mapping, (uint32_t)count);
  for (size_t i = 0; i < count; i++) {
    uint32_t idx = sk_type_registry_append(mapping, &entries[i], 0);
    const sk_persisted_type_desc_t* pdesc = &mapping->type_entries[idx];
    if (entries[i].vtable_addr != NULL) {
      sk_fill_live_vtable(idx, pdesc->arena_offset, pdesc->slot_capacity,
                          &entries[i]);
    }
  }
  sk_local_type_count = mapping->type_count;
  sk_vtable_arena_enabled = 1;
  sk_register_closure_gc_entries(entries, count);
}

static void sk_vtable_arena_init_on_load(file_mapping_t* mapping,
                                         const char* fileName,
                                         const file_mapping_header_t* identity,
                                         int same_build_id, int first_user) {
  sk_vt_map_reset();
  sk_vtable_arena_enabled = 0;
  sk_local_type_count = 0;
  sk_cross_binary_reload_mode = same_build_id ? 0 : (first_user ? 2 : 1);

  const sk_runtime_type_desc_t* rentries = NULL;
  size_t rcount = 0;
  sk_active_type_catalog(&rentries, &rcount);
  if (rentries == NULL || rcount == 0) {
    fprintf(stderr,
            "Error: %s uses a persistent type registry, but this executable "
            "has no type catalog\n",
            fileName);
    exit(ERROR_MAPPING_VERSION);
  }

  sk_map_vtable_arena();

  int need_lock = !first_user;
  if (need_lock) {
    sk_global_lock();
  }

  uint32_t live_ext_ptrs =
      __atomic_load_n(&mapping->live_external_pointers, __ATOMIC_ACQUIRE);

  uint32_t pcount = __atomic_load_n(&mapping->type_count, __ATOMIC_ACQUIRE);
  size_t rmask = 0;
  sk_u64_idx_t* rindex = sk_build_class_hash_index(rentries, rcount, &rmask);
  uint8_t* rmatched = (uint8_t*)calloc(rcount, 1);
  int* pmatch = (int*)malloc((size_t)pcount * sizeof(int));
  uint8_t* pbad_reason = (uint8_t*)calloc(pcount, 1);
  uint8_t* saw_mapper_ref = (uint8_t*)calloc(pcount, 1);
  if (rmatched == NULL || pmatch == NULL || pbad_reason == NULL ||
      saw_mapper_ref == NULL) {
    if (need_lock) sk_global_unlock();
    free(rindex);
    free(rmatched);
    free(pmatch);
    free(pbad_reason);
    free(saw_mapper_ref);
    fprintf(stderr, "Error: out of memory validating type catalog\n");
    exit(ERROR_OUT_OF_MEMORY);
  }

  uint32_t cur_build_hash = sk_current_build_hash();
  int ext_ptr_invalid =
      !same_build_id ||
      (identity != NULL && mapping->header.image_base != identity->image_base);
  int any_bad = 0;
  int has_ext_ptr_type = 0;
  for (uint32_t i = 0; i < pcount; i++) {
    pmatch[i] = -1;
    const sk_persisted_type_desc_t* pd = &mapping->type_entries[i];
    sk_validate_persisted_desc(pd, fileName);
    if ((pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0) {
      continue;
    }
    if ((pd->flags & SK_TYPE_FLAG_EXTERNAL_PTR) != 0) {
      has_ext_ptr_type = 1;
      if (ext_ptr_invalid && live_ext_ptrs > 0) {
        pbad_reason[i] |= SK_BAD_EXTERNAL_PTR;
        any_bad = 1;
      }
    }

    int ri = sk_find_by_class_hash(rindex, rmask, rentries, pd->class_hash);
    int is_closure = (pd->flags & SK_TYPE_FLAG_CLOSURE) != 0;
    int is_storage_inv = (pd->flags & SK_TYPE_FLAG_STORAGE_INVARIANT) != 0;
    int is_replaceable = (pd->flags & SK_TYPE_FLAG_REPLACEABLE) != 0;
    int same_writer = (cur_build_hash != 0)
                          ? (pd->writer_build_hash != 0 &&
                             pd->writer_build_hash == cur_build_hash)
                          : (pd->writer_build_hash == 0 && same_build_id);

    if (is_closure) {
      if (ri >= 0) {
        const sk_runtime_type_desc_t* rd = &rentries[ri];
        size_t need_bytes = ((size_t)4 + rd->vtable_slots) * sizeof(void*);
        int code_ok =
            (pd->transitive_code_hash != 0)
                ? (pd->transitive_code_hash == rd->transitive_code_hash)
                : same_writer;
        if (pd->layout_hash == rd->layout_hash && code_ok &&
            need_bytes <= pd->slot_capacity) {
          pmatch[i] = ri;
          rmatched[ri] = 1;
        }
      }
    } else {
      // Allow N->1 matching across historical slots of the same class_hash and
      // validate every incompatible or removed non-closure entry (even when
      // same_build_id == 1, since another process may have appended a class
      // missing from this binary while leaving header.build_id unchanged).
      if (ri < 0) {
        if (!is_replaceable) {
          pbad_reason[i] |= SK_BAD_REMOVED;
          any_bad = 1;
        }
      } else {
        const sk_runtime_type_desc_t* rd = &rentries[ri];
        size_t need_bytes = ((size_t)4 + rd->vtable_slots) * sizeof(void*);
        int code_ok =
            (!is_storage_inv && !is_replaceable) ||
            ((pd->transitive_code_hash != 0)
                 ? (pd->transitive_code_hash == rd->transitive_code_hash)
                 : same_writer);
        if (pd->layout_hash != rd->layout_hash) {
          if (!is_replaceable) {
            pbad_reason[i] |= SK_BAD_LAYOUT;
            any_bad = 1;
          }
        } else if (need_bytes > pd->slot_capacity) {
          if (!is_replaceable) {
            pbad_reason[i] |= SK_BAD_CAPACITY;
            any_bad = 1;
          }
        } else if (!code_ok) {
          // Storage-invariant classes (Key/Hashable/Orderable/IReducer) reject
          // reload on code change; replaceable non-lambda Mapper classes fall
          // back to a sentinel vtable so EagerDir swaps them in place on reload
          // (and BFS below rejects them if referenced outside EagerDir).
          if (!is_replaceable) {
            pbad_reason[i] |= SK_BAD_CODE;
            any_bad = 1;
          }
        } else {
          pmatch[i] = ri;
          rmatched[ri] = 1;
        }
      }
    }
  }

  // Fallback when ExternalPointer was tracked without a flagged catalog type
  // (e.g. synthetic tests calling sk_track_external_pointer_interned directly).
  if (ext_ptr_invalid && live_ext_ptrs > 0 && !has_ext_ptr_type) {
    if (need_lock) sk_global_unlock();
    free(rindex);
    free(rmatched);
    free(pmatch);
    free(pbad_reason);
    free(saw_mapper_ref);
    fprintf(stderr,
            "Error: cannot hot-reload %s across different binaries or load "
            "addresses while live ExternalPointer values exist in state.db\n",
            fileName);
    exit(ERROR_MAPPING_SCHEMA_MISMATCH);
  }

  // Second pass in O(P + R) for closures whose compiler-generated ::ClosureN
  // suffix shifted in a previous or current reload: match in catalog order on
  // (layout_hash, transitive_code_hash). Runs even when same_build_id == 1
  // because state.db retains historical slots from earlier binaries whose
  // class_hash differs from the current binary's shifted ::ClosureN suffix.
  {
    sk_closure_hash_index_t cindex;
    sk_closure_index_init(&cindex, rentries, rcount, rmatched);
    for (uint32_t i = 0; i < pcount; i++) {
      if (pmatch[i] >= 0) continue;
      const sk_persisted_type_desc_t* pd = &mapping->type_entries[i];
      if ((pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0) continue;
      if ((pd->flags & SK_TYPE_FLAG_CLOSURE) == 0 ||
          pd->transitive_code_hash == 0) {
        continue;
      }
      int cand =
          sk_closure_index_match(&cindex, rentries, rmatched, pd->layout_hash,
                                 pd->transitive_code_hash, pd->slot_capacity);
      if (cand >= 0) {
        pmatch[i] = cand;
      }
    }
    sk_closure_index_free(&cindex);

    // N->1 fallback for historical duplicate closure slots (e.g. after rollback
    // B1 -> B2 -> B1) whose (layout_hash, transitive_code_hash) matches an
    // already-matched runtime closure.
    sk_closure_hash_index_t all_cindex;
    sk_closure_index_init(&all_cindex, rentries, rcount, NULL);
    for (uint32_t i = 0; i < pcount; i++) {
      if (pmatch[i] >= 0) continue;
      const sk_persisted_type_desc_t* pd = &mapping->type_entries[i];
      if ((pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0) continue;
      if ((pd->flags & SK_TYPE_FLAG_CLOSURE) == 0 ||
          pd->transitive_code_hash == 0) {
        continue;
      }
      int cand =
          sk_closure_index_match(&all_cindex, rentries, NULL, pd->layout_hash,
                                 pd->transitive_code_hash, pd->slot_capacity);
      if (cand >= 0) {
        pmatch[i] = cand;
      }
    }
    sk_closure_index_free(&all_cindex);
  }

  // Flag any unmatched closure or REPLACEABLE slot so the BFS verifies that
  // live instances exist exclusively inside EagerDir Parent mapper slots (and
  // rejects stale closures/mappers stored in LazyDir, Files, or captures).
  for (uint32_t i = 0; i < pcount; i++) {
    if (pmatch[i] >= 0) continue;
    const sk_persisted_type_desc_t* pd = &mapping->type_entries[i];
    if ((pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0) continue;
    if ((pd->flags & (SK_TYPE_FLAG_CLOSURE | SK_TYPE_FLAG_REPLACEABLE)) != 0) {
      pbad_reason[i] |= SK_BAD_STALE_CLOSURE;
      any_bad = 1;
    }
  }

  // Concurrent cross-binary mode (mode 1): reject any binary that would append
  // new/modified types into state.db while another binary holds LOCK_SH,
  // because committing objects of those types would expose the running binary
  // to sentinel vtable traps (exit 46).
  if (!first_user && !same_build_id) {
    for (size_t j = 0; j < rcount; j++) {
      if (!rmatched[j]) {
        const SKIP_gc_type_t* rty =
            rentries[j].vtable_addr != NULL
                ? (const SKIP_gc_type_t*)((void**)rentries[j].vtable_addr)[1]
                : NULL;
        const char* rname = sk_gctype_name(rty);
        uint64_t rhash = rentries[j].class_hash;
        if (need_lock) sk_global_unlock();
        free(rindex);
        free(rmatched);
        free(pmatch);
        free(pbad_reason);
        free(saw_mapper_ref);
        fprintf(stderr,
                "Error: cannot concurrently hot-reload %s with a different "
                "binary introducing new or modified types (0x%" PRIx64
                " %s) while another process holds LOCK_SH; stop existing "
                "processes for an exclusive reload\n",
                fileName, rhash, rname != NULL ? rname : "<unnamed>");
        exit(ERROR_MAPPING_SCHEMA_MISMATCH);
      }
    }
  }

  // Populate our private VTABLE_ARENA_ADDR before validating live objects (so
  // no byte of state.db has been mutated yet if validation fails).
  for (uint32_t i = 0; i < pcount; i++) {
    const sk_persisted_type_desc_t* pd = &mapping->type_entries[i];
    if ((pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0 &&
        pd->slot_capacity == 0) {
      continue;
    }
    if (pmatch[i] >= 0 && rentries[pmatch[i]].vtable_addr != NULL) {
      sk_fill_live_vtable(i, pd->arena_offset, pd->slot_capacity,
                          &rentries[pmatch[i]]);
    } else {
      sk_fill_sentinel_vtable(pd->arena_offset, pd->slot_capacity, pd,
                              pd->saved_gctype);
    }
  }

  // v1 schema validation: reject reload before mutating state.db if any live
  // object in state.db has an incompatible layout, capacity overflow, changed
  // storage-invariant code, removed class, live ExternalPointer, or stale
  // closure/replaceable mapper referenced outside EagerDir Parent slots.
  uint8_t* stale_const_slots = NULL;
  if (any_bad && first_user && mapping->const_tab != NULL &&
      mapping->const_tab_cap > 0) {
    stale_const_slots = (uint8_t*)calloc(mapping->const_tab_cap, 1);
  }
  if (any_bad) {
    uint32_t bad_idx = 0;
    const SKIP_gc_type_t* bad_parent_ty = NULL;
    int reject = 0;
    if (!first_user && !same_build_id) {
      // Concurrent cross-binary (mode 1): another binary holds LOCK_SH and may
      // allocate objects of any non-retired incompatible or stale type at any
      // moment. Reject without relying on a point-in-time BFS.
      for (uint32_t i = 0; i < pcount; i++) {
        if (pbad_reason[i] != SK_BAD_NONE) {
          bad_idx = i;
          reject = 1;
          break;
        }
      }
    } else if (sk_heap_has_live_bad_layout(mapping, pbad_reason, pcount,
                                           saw_mapper_ref, stale_const_slots,
                                           &bad_idx, &bad_parent_ty)) {
      reject = 1;
    }
    if (reject) {
      uint64_t bad_hash = mapping->type_entries[bad_idx].class_hash;
      uint8_t reason = pbad_reason[bad_idx];
      const char* parent_name = sk_gctype_name(bad_parent_ty);
      if (need_lock) sk_global_unlock();
      free(stale_const_slots);
      free(rindex);
      free(rmatched);
      free(pmatch);
      free(pbad_reason);
      free(saw_mapper_ref);
      if ((reason & SK_BAD_EXTERNAL_PTR) != 0) {
        fprintf(stderr,
                "Error: cannot hot-reload %s across different binaries while "
                "live ExternalPointer values exist in state.db\n",
                fileName);
      } else if ((reason & SK_BAD_CAPACITY) != 0) {
        fprintf(stderr,
                "Error: cannot hot-reload %s: vtable of live class 0x%" PRIx64
                " exceeds its reserved arena slot capacity; delete %s and "
                "rerun with --init\n",
                fileName, bad_hash, fileName);
      } else if ((reason & SK_BAD_CODE) != 0) {
        fprintf(stderr,
                "Error: cannot hot-reload %s: live objects of "
                "storage-invariant class 0x%" PRIx64
                " have changed code (Key/Hashable/Orderable/IReducer); delete "
                "%s and rerun with --init\n",
                fileName, bad_hash, fileName);
      } else if ((reason & SK_BAD_REMOVED) != 0) {
        fprintf(stderr,
                "Error: cannot hot-reload %s: live objects exist for removed "
                "class 0x%" PRIx64 "; delete %s and rerun with --init\n",
                fileName, bad_hash, fileName);
      } else if ((reason & SK_BAD_LAYOUT) != 0) {
        fprintf(stderr,
                "Error: cannot hot-reload %s: live objects of class "
                "0x%" PRIx64
                " have an incompatible layout; delete %s and rerun with "
                "--init\n",
                fileName, bad_hash, fileName);
      } else {
        fprintf(stderr,
                "Error: cannot hot-reload %s: live stale closure or "
                "replaceable mapper 0x%" PRIx64
                " is referenced outside an EagerDir mapper slot (from %s); "
                "delete %s and rerun with --init\n",
                fileName, bad_hash,
                parent_name != NULL ? parent_name : "<root>", fileName);
      }
      exit(ERROR_MAPPING_SCHEMA_MISMATCH);
    }
  }

  // Pre-check vtable arena capacity before mutating state.db or opening the
  // reload transaction so an arena OOM never leaves a partial reload behind.
  // When allow_reuse will be enabled (first_user && same_build_id), mirror
  // sk_type_registry_append's reuse of retired arena slices so valid reloads
  // that fit in recycled slices are not rejected.
  {
    int pre_allow_reuse = first_user && same_build_id;
    uint32_t* sim_retired = NULL;
    uint32_t sim_retired_count = 0;
    if (pre_allow_reuse && pcount > 0) {
      sim_retired = (uint32_t*)calloc(pcount, sizeof(uint32_t));
      if (sim_retired == NULL) {
        if (need_lock) sk_global_unlock();
        free(stale_const_slots);
        free(rindex);
        free(rmatched);
        free(pmatch);
        free(pbad_reason);
        free(saw_mapper_ref);
        exit(ERROR_OUT_OF_MEMORY);
      }
      for (uint32_t i = 0; i < pcount; i++) {
        const sk_persisted_type_desc_t* pd = &mapping->type_entries[i];
        int already_retired = (pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0;
        int will_retire =
            any_bad && (((pbad_reason[i] & SK_BAD_SCHEMA_MASK) != 0) ||
                        ((pbad_reason[i] & SK_BAD_STALE_CLOSURE) != 0 &&
                         !saw_mapper_ref[i]));
        if ((already_retired || will_retire) && pd->slot_capacity > 0) {
          sim_retired[sim_retired_count++] = pd->slot_capacity;
        }
      }
    }
    size_t sim_head = (mapping->vtable_arena_head + 15u) & ~15u;
    for (size_t j = 0; j < rcount; j++) {
      if (rmatched[j]) continue;
      uint32_t cap = sk_vtable_slot_capacity(rentries[j].vtable_slots);
      int reused = 0;
      if (sim_retired != NULL) {
        for (uint32_t k = 0; k < sim_retired_count; k++) {
          if (sim_retired[k] >= cap && sim_retired[k] <= cap * 2) {
            sim_retired[k] = 0;
            reused = 1;
            break;
          }
        }
      }
      if (!reused) {
        sim_head = (sim_head + 15u) & ~15u;
        if (sim_head + cap > VTABLE_ARENA_SIZE) {
          free(sim_retired);
          if (need_lock) sk_global_unlock();
          free(stale_const_slots);
          free(rindex);
          free(rmatched);
          free(pmatch);
          free(pbad_reason);
          free(saw_mapper_ref);
          fprintf(stderr, "Error: persistent vtable arena exhausted\n");
          exit(ERROR_MAPPING_MEMORY);
        }
        sim_head += cap;
      }
    }
    free(sim_retired);
  }

  // Evict stale const_tab entries only after all read-only validation and
  // vtable arena capacity pre-checks succeed, and fail closed on OOM rather
  // than keeping known-stale closures live.
  if (stale_const_slots != NULL) {
    int any_evicted = 0;
    for (size_t i = 0; i < mapping->const_tab_cap; i++) {
      if (stale_const_slots[i]) {
        any_evicted = 1;
        break;
      }
    }
    if (any_evicted) {
      size_t cap = mapping->const_tab_cap;
      sk_const_entry_t* copy =
          (sk_const_entry_t*)malloc(cap * sizeof(sk_const_entry_t));
      if (copy == NULL) {
        if (need_lock) sk_global_unlock();
        free(stale_const_slots);
        free(rindex);
        free(rmatched);
        free(pmatch);
        free(pbad_reason);
        free(saw_mapper_ref);
        exit(ERROR_OUT_OF_MEMORY);
      }
      memcpy(copy, mapping->const_tab, cap * sizeof(sk_const_entry_t));
      memset(mapping->const_tab, 0, cap * sizeof(sk_const_entry_t));
      size_t mask = cap - 1;
      size_t new_len = 0;
      for (size_t i = 0; i < cap; i++) {
        if (stale_const_slots[i]) continue;
        if (copy[i].name_hash_lo != 0 || copy[i].name_hash_hi != 0) {
          size_t idx =
              sk_u64_pair_mix(copy[i].name_hash_lo, copy[i].name_hash_hi) &
              mask;
          while (mapping->const_tab[idx].name_hash_lo != 0 ||
                 mapping->const_tab[idx].name_hash_hi != 0) {
            idx = (idx + 1) & mask;
          }
          mapping->const_tab[idx] = copy[i];
          new_len++;
        }
      }
      mapping->const_tab_len = new_len;
      free(copy);
    }
    free(stale_const_slots);
  }

  // Validation and arena capacity pre-check succeeded. Now initialize gmutex
  // for first_user (kept after read-only validation so a rejected reload never
  // mutates a single byte of state.db).
  if (first_user) {
    sk_global_lock_init();
  }

  // Enter reload mutation transaction when exclusive owner, writing a rollback
  // journal first so a crash mid-reload does not brick state.db.
  int opened_tx = 0;
  if (first_user && !same_build_id) {
    mapping->header.journal_type_count = pcount;
    mapping->header.journal_vtable_arena_head = mapping->vtable_arena_head;
    mapping->header.journal_build_id_size = mapping->header.build_id_size;
    mapping->header.journal_image_base = mapping->header.image_base;
    memcpy(mapping->header.journal_build_id, mapping->header.build_id,
           sizeof(mapping->header.journal_build_id));
    mapping->header.journal_flags = SK_JOURNAL_FLAG_VALID;
    __sync_synchronize();
    mapping->header.reload_in_progress = 1;
    __sync_synchronize();
    opened_tx = 1;
  }

  // Retire validated historical entries with zero live objects so future
  // startups do not repeat the full heap BFS.
  if (first_user && any_bad) {
    sk_global_lock();
    for (uint32_t i = 0; i < pcount; i++) {
      int retire_schema = (pbad_reason[i] & SK_BAD_SCHEMA_MASK) != 0;
      int retire_dead_closure =
          ((pbad_reason[i] & SK_BAD_STALE_CLOSURE) != 0 && !saw_mapper_ref[i]);
      if (retire_schema || retire_dead_closure) {
        mapping->type_entries[i].reserved |= SK_PERSISTED_FLAG_RETIRED;
        if (mapping->type_entries[i].canonical_singleton != NULL) {
          sk_free_root(mapping->type_entries[i].canonical_singleton);
          mapping->type_entries[i].canonical_singleton = NULL;
        }
      }
    }
    sk_global_unlock();
    if (ext_ptr_invalid && live_ext_ptrs > 0 && has_ext_ptr_type) {
      __atomic_store_n(&mapping->live_external_pointers, 0, __ATOMIC_RELEASE);
    }
  }

  // Append any classes present in this binary that are not yet in the
  // persistent registry (new classes, modified closures, or dead replaced
  // classes). Only reuse retired arena slices in exclusive mode when not
  // inside a journaled rollback transaction (so journal rollback stays exact).
  int allow_reuse = first_user && !opened_tx;
  for (size_t j = 0; j < rcount; j++) {
    if (rmatched[j]) continue;
    uint32_t idx = sk_type_registry_append(mapping, &rentries[j], allow_reuse);
    const sk_persisted_type_desc_t* pd = &mapping->type_entries[idx];
    if (rentries[j].vtable_addr != NULL) {
      sk_fill_live_vtable(idx, pd->arena_offset, pd->slot_capacity,
                          &rentries[j]);
    } else {
      sk_fill_sentinel_vtable(pd->arena_offset, pd->slot_capacity, pd,
                              pd->saved_gctype);
    }
  }

  // Record the new binary's identity after an exclusive reload so subsequent
  // runs of B2 see same_build_id == 1 and rollbacks B2 -> B1 see
  // same_build_id == 0 (also refresh image_base after same-build ASLR restart).
  if (first_user && identity != NULL) {
    if (!same_build_id) {
      mapping->header.build_id_size = identity->build_id_size;
      memcpy(mapping->header.build_id, identity->build_id,
             sizeof(mapping->header.build_id));
    }
    mapping->header.image_base = identity->image_base;
  }

  if (opened_tx) {
    // Keep reload_in_progress = 1 and LOCK_EX held across
    // SKIP_initializeSkip() until sk_persist_consts() /
    // sk_finish_persistent_init() commits constant updates, including for
    // library hosts that initialize without sk_init().
    sk_reload_tx_open = 1;
  }

  sk_local_type_count = __atomic_load_n(&mapping->type_count, __ATOMIC_ACQUIRE);
  sk_vtable_arena_enabled = 1;
  sk_register_closure_gc_entries(rentries, rcount);

  if (need_lock) {
    sk_global_unlock();
  }

  free(rindex);
  free(rmatched);
  free(pmatch);
  free(pbad_reason);
  free(saw_mapper_ref);
}

static void sk_sync_vtable_arena_locked(void) {
  if (!sk_vtable_arena_enabled || ginfo == NULL) return;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  uint32_t cur_count = __atomic_load_n(&m->type_count, __ATOMIC_ACQUIRE);
  if (__builtin_expect(sk_local_type_count >= cur_count, 1)) return;

  const sk_runtime_type_desc_t* rentries = NULL;
  size_t rcount = 0;
  sk_active_type_catalog(&rentries, &rcount);

  size_t rmask = 0;
  sk_u64_idx_t* rindex =
      rcount > 0 ? sk_build_class_hash_index(rentries, rcount, &rmask) : NULL;
  sk_closure_hash_index_t cindex = {NULL, 0, NULL};
  if (rcount > 0) {
    sk_closure_index_init(&cindex, rentries, rcount, NULL);
  }

  uint32_t cur_build_hash = sk_current_build_hash();
  int same_header_build = (sk_cross_binary_reload_mode == 0);
  for (uint32_t i = sk_local_type_count; i < cur_count; i++) {
    const sk_persisted_type_desc_t* pd = &m->type_entries[i];
    sk_validate_persisted_desc(pd, "state.db");
    if ((pd->reserved & SK_PERSISTED_FLAG_RETIRED) != 0) {
      if (pd->slot_capacity > 0) {
        sk_fill_sentinel_vtable(pd->arena_offset, pd->slot_capacity, pd,
                                pd->saved_gctype);
      }
      continue;
    }
    int ri = rindex != NULL ? sk_find_by_class_hash(rindex, rmask, rentries,
                                                    pd->class_hash)
                            : -1;
    int matched = 0;
    int is_closure = (pd->flags & SK_TYPE_FLAG_CLOSURE) != 0;
    int is_storage_inv = (pd->flags & SK_TYPE_FLAG_STORAGE_INVARIANT) != 0;
    int is_replaceable = (pd->flags & SK_TYPE_FLAG_REPLACEABLE) != 0;
    int same_writer = (cur_build_hash != 0)
                          ? (pd->writer_build_hash != 0 &&
                             pd->writer_build_hash == cur_build_hash)
                          : (pd->writer_build_hash == 0 && same_header_build);
    if (ri >= 0) {
      const sk_runtime_type_desc_t* rd = &rentries[ri];
      size_t need_bytes = ((size_t)4 + rd->vtable_slots) * sizeof(void*);
      int code_ok =
          (!is_closure && !is_storage_inv && !is_replaceable) ||
          ((pd->transitive_code_hash != 0)
               ? (pd->transitive_code_hash == rd->transitive_code_hash)
               : same_writer);
      if (pd->layout_hash == rd->layout_hash &&
          need_bytes <= pd->slot_capacity && code_ok &&
          rd->vtable_addr != NULL) {
        sk_fill_live_vtable(i, pd->arena_offset, pd->slot_capacity, rd);
        matched = 1;
      }
    }
    if (!matched && is_closure && pd->transitive_code_hash != 0) {
      int cand =
          sk_closure_index_match(&cindex, rentries, NULL, pd->layout_hash,
                                 pd->transitive_code_hash, pd->slot_capacity);
      if (cand >= 0 && rentries[cand].vtable_addr != NULL) {
        sk_fill_live_vtable(i, pd->arena_offset, pd->slot_capacity,
                            &rentries[cand]);
        matched = 1;
      }
    }
    if (!matched) {
      sk_fill_sentinel_vtable(pd->arena_offset, pd->slot_capacity, pd,
                              pd->saved_gctype);
    }
  }
  sk_local_type_count = cur_count;
  sk_closure_index_free(&cindex);
  free(rindex);
}

uint32_t sk_get_persisted_type_count(void) {
  if (ginfo == NULL) return 0;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  return __atomic_load_n(&m->type_count, __ATOMIC_ACQUIRE);
}

const sk_persisted_type_desc_t* sk_get_persisted_type_entries(void) {
  if (ginfo == NULL) return NULL;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  return m->type_entries;
}

const SKIP_gc_type_t* sk_get_persisted_type_gctype(
    const sk_persisted_type_desc_t* desc) {
  if (desc == NULL || desc->gctype_size == 0) return NULL;
  return desc->saved_gctype;
}

static void sk_const_tab_grow(file_mapping_t* m) {
  size_t old_cap = m->const_tab_cap;
  sk_const_entry_t* old_tab = m->const_tab;
  size_t old_bytes = m->const_tab_bytes;
  size_t ncap = old_cap == 0 ? 1024 : old_cap * 2;
  size_t nbytes =
      (ncap * sizeof(sk_const_entry_t) + SK_SEG_MASK) & ~SK_SEG_MASK;
  sk_const_entry_t* ntab = (sk_const_entry_t*)sk_alloc_blob_extent(nbytes);
  memset(ntab, 0, nbytes);
  size_t mask = ncap - 1;
  if (old_tab != NULL) {
    for (size_t i = 0; i < old_cap; i++) {
      if (old_tab[i].name_hash_lo != 0 || old_tab[i].name_hash_hi != 0) {
        size_t idx =
            sk_u64_pair_mix(old_tab[i].name_hash_lo, old_tab[i].name_hash_hi) &
            mask;
        while (ntab[idx].name_hash_lo != 0 || ntab[idx].name_hash_hi != 0) {
          idx = (idx + 1) & mask;
        }
        ntab[idx] = old_tab[i];
      }
    }
  }
  m->const_tab = ntab;
  m->const_tab_cap = ncap;
  m->const_tab_bytes = nbytes;
  if (old_tab != NULL) {
    sk_free_blob_extent(old_tab, old_bytes);
  }
}

void* sk_const_tab_lookup_with_writer(uint64_t name_hash_lo,
                                      uint64_t name_hash_hi, int* out_found,
                                      uint32_t* out_writer_hash) {
  if (name_hash_lo == 0 && name_hash_hi == 0) name_hash_lo = 1;
  *out_found = 0;
  if (out_writer_hash != NULL) *out_writer_hash = 0;
  if (ginfo == NULL) return NULL;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  if (m->const_tab == NULL || m->const_tab_cap == 0) return NULL;
  size_t mask = m->const_tab_cap - 1;
  size_t idx = sk_u64_pair_mix(name_hash_lo, name_hash_hi) & mask;
  while (m->const_tab[idx].name_hash_lo != 0 ||
         m->const_tab[idx].name_hash_hi != 0) {
    if (m->const_tab[idx].name_hash_lo == name_hash_lo &&
        m->const_tab[idx].name_hash_hi == name_hash_hi) {
      *out_found = 1;
      if (out_writer_hash != NULL) {
        *out_writer_hash = m->const_tab[idx].writer_build_hash;
      }
      return m->const_tab[idx].value;
    }
    idx = (idx + 1) & mask;
  }
  return NULL;
}

void* sk_const_tab_lookup(uint64_t name_hash_lo, uint64_t name_hash_hi,
                          int* out_found) {
  return sk_const_tab_lookup_with_writer(name_hash_lo, name_hash_hi, out_found,
                                         NULL);
}

void sk_const_tab_put(uint64_t name_hash_lo, uint64_t name_hash_hi,
                      void* value) {
  if (name_hash_lo == 0 && name_hash_hi == 0) name_hash_lo = 1;
  if (ginfo == NULL || binfo == NULL) return;
  // Once const_tab is mutated during a reload transaction, rewinding the
  // vtable arena head on rollback could leave const_tab entries pointing at
  // recycled arena offsets, so invalidate the rollback journal first.
  sk_invalidate_reload_journal();
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  if (m->const_tab == NULL ||
      (m->const_tab_len + 1) * 10 >= m->const_tab_cap * 7) {
    sk_const_tab_grow(m);
  }
  uint32_t cur_build = sk_current_build_hash();
  size_t mask = m->const_tab_cap - 1;
  size_t idx = sk_u64_pair_mix(name_hash_lo, name_hash_hi) & mask;
  while (m->const_tab[idx].name_hash_lo != 0 ||
         m->const_tab[idx].name_hash_hi != 0) {
    if (m->const_tab[idx].name_hash_lo == name_hash_lo &&
        m->const_tab[idx].name_hash_hi == name_hash_hi) {
      m->const_tab[idx].value = value;
      m->const_tab[idx].writer_build_hash = cur_build;
      return;
    }
    idx = (idx + 1) & mask;
  }
  m->const_tab[idx].name_hash_lo = name_hash_lo;
  m->const_tab[idx].name_hash_hi = name_hash_hi;
  m->const_tab[idx].value = value;
  m->const_tab[idx].writer_build_hash = cur_build;
  m->const_tab[idx].pad = 0;
  m->const_tab_len++;
}

void* sk_palloc(size_t size) {
  sk_check_has_lock();
  size_t slot_sz = 0;
  void* ptr =
      sk_pool_alloc(&ginfo->pool, &ginfo->head, &ginfo->end, sk_grow_mapping,
                    size, &slot_sz, "Error: out of persistent memory.\n");
  ginfo->total_palloc_size += slot_sz;
  return ptr;
}

void* sk_palloc_noscan(size_t size) {
  sk_check_has_lock();
  if (binfo == NULL) return sk_palloc(size);
  size_t slot_sz = 0;
  void* ptr = sk_palloc_blob_raw(size, &slot_sz);
  binfo->total_palloc_size += slot_sz;
  return ptr;
}

static void* sk_palloc_str(size_t size) {
  sk_check_has_lock();
  if (binfo == NULL) return sk_palloc(size);
  size_t slot_sz = 0;
  void* ptr =
      sk_pool_alloc_in(&binfo->pool, &binfo->str_partial, SK_SEG_FLAG_STR_POOL,
                       &binfo->head, &binfo->end, sk_grow_blob_mapping, size,
                       &slot_sz, "Error: out of persistent blobs memory.\n");
  binfo->total_palloc_size += slot_sz;
  return ptr;
}

void sk_pfree_size(void* chunk, size_t size) {
  sk_check_has_lock();
  size_t slot_sz = 0;
  if (sk_is_blob_ptr(chunk)) {
    slot_t slot = sk_slot_of_size(size);
    size_t chunk_sz = sk_size_of_slot(slot);
    sk_partial_lists_t* partial = &binfo->pool.partial;
    if (chunk_sz <= SK_SEG_SMALL_MAX) {
      sk_seg_t* seg = (sk_seg_t*)((uintptr_t)chunk & ~SK_SEG_MASK);
      if ((seg->flags & SK_SEG_FLAG_STR_POOL) != 0) {
        partial = &binfo->str_partial;
      }
    }
    sk_pool_free_in(&binfo->pool, partial, blobs_base, sk_blobs_fd, chunk, size,
                    &slot_sz);
    binfo->total_palloc_size -= slot_sz;
    return;
  }
  sk_pool_free(&ginfo->pool,
               ginfo->fileName != NULL ? (void*)BOTTOM_ADDR : NULL, sk_data_fd,
               chunk, size, &slot_sz);
  ginfo->total_palloc_size -= slot_sz;
}

/*****************************************************************************/
/* Persistent string interning table (lives in state.db.blobs). */
/*****************************************************************************/

static size_t sk_str_tab_hash(uint32_t hash, uint32_t size) {
  return (size_t)hash ^ ((size_t)size * 2654435761u);
}

static void sk_str_tab_grow(void) {
  size_t old_cap = binfo->str_tab_cap;
  char** old_tab = binfo->str_tab;
  size_t old_bytes = binfo->str_tab_bytes;
  size_t new_cap = old_cap == 0 ? 16384u : old_cap * 2;
  size_t new_bytes = 0;
  char** new_tab =
      (char**)sk_palloc_blob_raw(new_cap * sizeof(char*), &new_bytes);
  memset(new_tab, 0, new_cap * sizeof(char*));
  size_t mask = new_cap - 1;
  if (old_tab != NULL) {
    for (size_t i = 0; i < old_cap; i++) {
      char* entry = old_tab[i];
      if (entry == NULL) continue;
      sk_string_t* es = get_sk_string(entry);
      size_t idx = sk_str_tab_hash(es->hash, es->size) & mask;
      while (new_tab[idx] != NULL) idx = (idx + 1) & mask;
      new_tab[idx] = entry;
    }
  }
  binfo->str_tab = new_tab;
  binfo->str_tab_cap = new_cap;
  binfo->str_tab_bytes = new_bytes;
  if (old_tab != NULL) {
    sk_pfree_blob_raw(old_tab, old_bytes);
  }
}

char* sk_intern_string_palloc(char* obj) {
  sk_check_has_lock();
  sk_string_t* s = get_sk_string(obj);
  uint32_t hash = s->hash;
  uint32_t size = s->size;

  if (binfo != NULL) {
    if (binfo->str_tab == NULL ||
        (binfo->str_tab_len + 1) * 10 >= binfo->str_tab_cap * 7) {
      sk_str_tab_grow();
    }
    size_t mask = binfo->str_tab_cap - 1;
    size_t idx = sk_str_tab_hash(hash, size) & mask;
    while (binfo->str_tab[idx] != NULL) {
      char* entry = binfo->str_tab[idx];
      sk_string_t* es = get_sk_string(entry);
      if (es->hash == hash && es->size == size &&
          (size == 0 || memcmp(entry, obj, size) == 0)) {
        // 64-bit string refcount sits at (uintptr_t*)entry - 2.
        uintptr_t* rc = (uintptr_t*)entry - 2;
        *rc = *rc + 1;
        return entry;
      }
      idx = (idx + 1) & mask;
    }

    size_t memsize = (size_t)size + 1 + sk_string_header_size;
    char* mem = (char*)sk_palloc_str(memsize + sizeof(uintptr_t));
    *(uintptr_t*)mem = 1;
    mem += sizeof(uintptr_t);
    memcpy(mem, obj - sk_string_header_size, memsize);
    char* res = mem + sk_string_header_size;
    binfo->str_tab[idx] = res;
    binfo->str_tab_len++;
    return res;
  }

  size_t memsize = (size_t)size + 1 + sk_string_header_size;
  char* mem = (char*)sk_palloc(memsize + sizeof(uintptr_t));
  *(uintptr_t*)mem = 1;
  mem += sizeof(uintptr_t);
  memcpy(mem, obj - sk_string_header_size, memsize);
  return mem + sk_string_header_size;
}

void sk_unintern_string(char* obj) {
  sk_check_has_lock();
  if (binfo == NULL || binfo->str_tab == NULL || !sk_is_blob_ptr(obj)) return;
  sk_string_t* s = get_sk_string(obj);
  size_t mask = binfo->str_tab_cap - 1;
  size_t idx = sk_str_tab_hash(s->hash, s->size) & mask;
  while (binfo->str_tab[idx] != NULL) {
    if (binfo->str_tab[idx] == obj) {
      // Backward-shift deletion (Knuth Algorithm R): zero tombstones.
      size_t hole = idx;
      size_t next = (hole + 1) & mask;
      while (binfo->str_tab[next] != NULL) {
        char* cand = binfo->str_tab[next];
        sk_string_t* cs = get_sk_string(cand);
        size_t home = sk_str_tab_hash(cs->hash, cs->size) & mask;
        // Move cand to hole iff home is cyclically <= hole < next.
        if ((hole < next && (home <= hole || home > next)) ||
            (hole > next && (home <= hole && home > next))) {
          binfo->str_tab[hole] = cand;
          hole = next;
        }
        next = (next + 1) & mask;
      }
      binfo->str_tab[hole] = NULL;
      binfo->str_tab_len--;
      return;
    }
    idx = (idx + 1) & mask;
  }
}

/*****************************************************************************/
/* Persistent heap breakdown diagnostics (Jalon 0). */
/*****************************************************************************/

enum {
  SK_BKT_64 = 0,
  SK_BKT_256 = 1,
  SK_BKT_1K = 2,
  SK_BKT_4K = 3,
  SK_BKT_64K = 4,
  SK_BKT_LARGE = 5,
  SK_BKT_COUNT = 6,
};

static size_t sk_size_bucket(size_t bytes) {
  if (bytes <= 64) return SK_BKT_64;
  if (bytes <= 256) return SK_BKT_256;
  if (bytes <= 1024) return SK_BKT_1K;
  if (bytes <= 4096) return SK_BKT_4K;
  if (bytes <= 65536) return SK_BKT_64K;
  return SK_BKT_LARGE;
}

typedef struct {
  uint64_t str_cnt, str_payload, str_palloc;
  uint64_t ns_arr_cnt, ns_arr_payload, ns_arr_palloc;
  uint64_t ns_obj_cnt, ns_obj_payload, ns_obj_palloc;
  uint64_t sc_arr_cnt, sc_arr_payload, sc_arr_palloc;
  uint64_t sc_obj_cnt, sc_obj_payload, sc_obj_palloc;
  uint64_t str_bkt_cnt[SK_BKT_COUNT];
  uint64_t str_bkt_palloc[SK_BKT_COUNT];
  uint64_t ns_arr_bkt_cnt[SK_BKT_COUNT];
  uint64_t ns_arr_bkt_palloc[SK_BKT_COUNT];
} sk_pstats_t;

typedef struct {
  char* str;
  uint32_t hash;
  uint32_t size;
} sk_str_dedup_entry_t;

typedef struct {
  uint8_t* visited;
  size_t visited_bytes;
  uintptr_t base;
  uintptr_t head;
  uint8_t* b_visited;
  size_t b_visited_bytes;
  uintptr_t b_base;
  uintptr_t b_head;
  sk_pstats_t total;
  sk_str_dedup_entry_t* dedup;
  size_t dedup_cap;
  size_t dedup_len;
  uint64_t dup_str_cnt;
  uint64_t dup_str_palloc;
  uint64_t dup_str_payload;
  void* root_contexts;
  uint64_t total_palloc;
} sk_pstats_ctx_t;

static sk_pstats_ctx_t g_pstats = {0};

static void sk_pstats_dedup_grow(void) {
  size_t new_cap =
      g_pstats.dedup_cap == 0 ? (1u << 20) : g_pstats.dedup_cap * 2;
  sk_str_dedup_entry_t* nt =
      (sk_str_dedup_entry_t*)calloc(new_cap, sizeof(sk_str_dedup_entry_t));
  if (nt == NULL) return;
  size_t mask = new_cap - 1;
  if (g_pstats.dedup != NULL) {
    for (size_t i = 0; i < g_pstats.dedup_cap; i++) {
      sk_str_dedup_entry_t e = g_pstats.dedup[i];
      if (e.str == NULL) continue;
      size_t idx = ((size_t)e.hash ^ ((size_t)e.size * 2654435761u)) & mask;
      while (nt[idx].str != NULL) idx = (idx + 1) & mask;
      nt[idx] = e;
    }
    free(g_pstats.dedup);
  }
  g_pstats.dedup = nt;
  g_pstats.dedup_cap = new_cap;
}

static void sk_pstats_record_string_dedup(char* obj, uint32_t hash,
                                          uint32_t size, size_t palloc_sz) {
  if (g_pstats.dedup == NULL ||
      g_pstats.dedup_len * 10 >= g_pstats.dedup_cap * 7) {
    sk_pstats_dedup_grow();
    if (g_pstats.dedup == NULL ||
        g_pstats.dedup_len * 10 >= g_pstats.dedup_cap * 7) {
      return;
    }
  }
  size_t mask = g_pstats.dedup_cap - 1;
  size_t idx = ((size_t)hash ^ ((size_t)size * 2654435761u)) & mask;
  while (g_pstats.dedup[idx].str != NULL) {
    sk_str_dedup_entry_t* e = &g_pstats.dedup[idx];
    if (e->hash == hash && e->size == size &&
        (size == 0 || memcmp(e->str, obj, size) == 0)) {
      g_pstats.dup_str_cnt++;
      g_pstats.dup_str_palloc += palloc_sz;
      g_pstats.dup_str_payload += size;
      return;
    }
    idx = (idx + 1) & mask;
  }
  g_pstats.dedup[idx] = (sk_str_dedup_entry_t){obj, hash, size};
  g_pstats.dedup_len++;
}

static int sk_pstats_is_persistent(void* ptr) {
  uintptr_t p = (uintptr_t)ptr;
  if (p >= g_pstats.base && p < g_pstats.head) return 1;
  if (g_pstats.b_visited != NULL && p >= g_pstats.b_base && p < g_pstats.b_head)
    return 1;
  return 0;
}

static int sk_pstats_mark(void* ptr) {
  uintptr_t p = (uintptr_t)ptr;
  if (p >= g_pstats.base && p < g_pstats.head) {
    size_t bit = (p - g_pstats.base) >> 3;
    size_t byte = bit >> 3;
    uint8_t mask = (uint8_t)(1u << (bit & 7));
    if (byte >= g_pstats.visited_bytes) return 0;
    if (g_pstats.visited[byte] & mask) return 0;
    g_pstats.visited[byte] |= mask;
    return 1;
  }
  if (g_pstats.b_visited != NULL && p >= g_pstats.b_base &&
      p < g_pstats.b_head) {
    size_t bit = (p - g_pstats.b_base) >> 3;
    size_t byte = bit >> 3;
    uint8_t mask = (uint8_t)(1u << (bit & 7));
    if (byte >= g_pstats.b_visited_bytes) return 0;
    if (g_pstats.b_visited[byte] & mask) return 0;
    g_pstats.b_visited[byte] |= mask;
    return 1;
  }
  return 0;
}

static void sk_pstats_add(sk_pstats_t* dst, const sk_pstats_t* src) {
  dst->str_cnt += src->str_cnt;
  dst->str_payload += src->str_payload;
  dst->str_palloc += src->str_palloc;
  dst->ns_arr_cnt += src->ns_arr_cnt;
  dst->ns_arr_payload += src->ns_arr_payload;
  dst->ns_arr_palloc += src->ns_arr_palloc;
  dst->ns_obj_cnt += src->ns_obj_cnt;
  dst->ns_obj_payload += src->ns_obj_payload;
  dst->ns_obj_palloc += src->ns_obj_palloc;
  dst->sc_arr_cnt += src->sc_arr_cnt;
  dst->sc_arr_payload += src->sc_arr_payload;
  dst->sc_arr_palloc += src->sc_arr_palloc;
  dst->sc_obj_cnt += src->sc_obj_cnt;
  dst->sc_obj_payload += src->sc_obj_payload;
  dst->sc_obj_palloc += src->sc_obj_palloc;
  for (size_t i = 0; i < SK_BKT_COUNT; i++) {
    dst->str_bkt_cnt[i] += src->str_bkt_cnt[i];
    dst->str_bkt_palloc[i] += src->str_bkt_palloc[i];
    dst->ns_arr_bkt_cnt[i] += src->ns_arr_bkt_cnt[i];
    dst->ns_arr_bkt_palloc[i] += src->ns_arr_bkt_palloc[i];
  }
}

typedef struct {
  void* obj;
  uintptr_t depth;
} sk_pstats_item_t;

typedef struct {
  sk_pstats_item_t* data;
  size_t len;
  size_t cap;
} sk_pstats_stack_t;

static int sk_pstats_stack_push(sk_pstats_stack_t* st, void* obj,
                                uintptr_t depth) {
  if (st->len == st->cap) {
    size_t ncap = st->cap == 0 ? 1024 : st->cap * 2;
    sk_pstats_item_t* nd =
        (sk_pstats_item_t*)realloc(st->data, ncap * sizeof(sk_pstats_item_t));
    if (nd == NULL) return 0;
    st->data = nd;
    st->cap = ncap;
  }
  st->data[st->len].obj = obj;
  st->data[st->len].depth = depth;
  st->len++;
  return 1;
}

static int sk_pstats_push_children(sk_pstats_stack_t* st, char* obj,
                                   SKIP_gc_type_t* ty, uintptr_t child_depth) {
  if ((ty->m_refsHintMask & 1) == 0) return 1;
  size_t len = skip_object_len(ty, obj);
  size_t memsize = ty->m_userByteSize * len;
  const size_t mask_bits = sizeof(ty->m_refMask[0]) * 8;
  char* cursor = obj;
  char* limit = obj + memsize;
  while (cursor < limit) {
    size_t remaining = ty->m_userByteSize;
    size_t slot = 0;
    while (remaining > 0) {
      for (size_t bit = 0; bit < mask_bits && remaining > 0; bit++) {
        if ((ty->m_refMask[slot] >> bit) & 1) {
          void* child = *(void**)cursor;
          if (child != NULL) {
            if (!sk_pstats_stack_push(st, child, child_depth)) return 0;
          }
        }
        cursor += sizeof(void*);
        remaining -= sizeof(void*);
      }
      slot++;
    }
  }
  return 1;
}

static void sk_pstats_walk_internal(void* root, const char* label,
                                    size_t label_len) {
  if (root == NULL || g_pstats.visited == NULL) return;
  sk_pstats_t st_local = {0};
  sk_pstats_stack_t stack = {NULL, 0, 0};
  if (!sk_pstats_stack_push(&stack, root, 0)) {
    free(stack.data);
    return;
  }

  while (stack.len > 0) {
    sk_pstats_item_t item = stack.data[--stack.len];
    char* obj = (char*)item.obj;
    uintptr_t depth = item.depth;
    if (sk_is_tagged_int(obj)) continue;
    uintptr_t u = (uintptr_t)obj;
    if (u < 64 || u >= (uintptr_t)-64) continue;

    if (!sk_pstats_is_persistent(obj)) {
      // Allow expanding the transient wrapper (BreakdownRoot / mclone Context)
      // up to depth 2 to reach persistent sub-objects.
      if (depth < 2 && !SKIP_is_string(obj)) {
        SKIP_gc_type_t* ty = get_gc_type(obj);
        if (ty != NULL && ty != epointer_ty) {
          if (!sk_pstats_push_children(&stack, obj, ty, depth + 1)) {
            free(stack.data);
            return;
          }
        }
      }
      continue;
    }

    if (!sk_pstats_mark(obj)) continue;

    if (SKIP_is_string(obj)) {
      sk_string_t* s = get_sk_string(obj);
      size_t payload = (size_t)s->size + 1;
      size_t alloc_sz = payload + sk_string_header_size + sizeof(uintptr_t);
      size_t palloc_sz = sk_size_of_slot(sk_slot_of_size(alloc_sz));
      size_t bkt = sk_size_bucket(s->size);
      st_local.str_cnt++;
      st_local.str_payload += payload;
      st_local.str_palloc += palloc_sz;
      st_local.str_bkt_cnt[bkt]++;
      st_local.str_bkt_palloc[bkt] += palloc_sz;
      sk_pstats_record_string_dedup(obj, s->hash, s->size, palloc_sz);
      continue;
    }

    SKIP_gc_type_t* ty = get_gc_type(obj);
    size_t len = skip_object_len(ty, obj);
    size_t payload = (size_t)ty->m_userByteSize * len;
    size_t left = uninterned_metadata_byte_size(ty);
    size_t alloc_sz = payload + left + sizeof(uintptr_t);
    size_t palloc_sz = sk_size_of_slot(sk_slot_of_size(alloc_sz));
    int is_arr = ty_is_array(ty);
    int has_refs = (ty != epointer_ty) && ((ty->m_refsHintMask & 1) != 0);

    if (!has_refs) {
      if (is_arr) {
        size_t bkt = sk_size_bucket(payload);
        st_local.ns_arr_cnt++;
        st_local.ns_arr_payload += payload;
        st_local.ns_arr_palloc += palloc_sz;
        st_local.ns_arr_bkt_cnt[bkt]++;
        st_local.ns_arr_bkt_palloc[bkt] += palloc_sz;
      } else {
        st_local.ns_obj_cnt++;
        st_local.ns_obj_payload += payload;
        st_local.ns_obj_palloc += palloc_sz;
      }
    } else {
      if (is_arr) {
        st_local.sc_arr_cnt++;
        st_local.sc_arr_payload += payload;
        st_local.sc_arr_palloc += palloc_sz;
      } else {
        st_local.sc_obj_cnt++;
        st_local.sc_obj_payload += payload;
        st_local.sc_obj_palloc += palloc_sz;
      }
      if (!sk_pstats_push_children(&stack, obj, ty, 2)) {
        free(stack.data);
        return;
      }
    }
  }
  free(stack.data);

  sk_pstats_add(&g_pstats.total, &st_local);
  uint64_t noscan =
      st_local.str_palloc + st_local.ns_arr_palloc + st_local.ns_obj_palloc;
  uint64_t scan = st_local.sc_arr_palloc + st_local.sc_obj_palloc;
  uint64_t sum = noscan + scan;
  if (sum > 0) {
    fprintf(stderr,
            "##BREAKDOWN_DIR## %.*s total=%" PRIu64 " scan=%" PRIu64
            " noscan=%" PRIu64 " str=%" PRIu64 " ns_arr=%" PRIu64
            " ns_obj=%" PRIu64 " sc_arr=%" PRIu64 " sc_obj=%" PRIu64
            " objs=%" PRIu64 "\n",
            (int)label_len, label, sum, scan, noscan, st_local.str_palloc,
            st_local.ns_arr_palloc, st_local.ns_obj_palloc,
            st_local.sc_arr_palloc, st_local.sc_obj_palloc,
            st_local.str_cnt + st_local.ns_arr_cnt + st_local.ns_obj_cnt +
                st_local.sc_arr_cnt + st_local.sc_obj_cnt);
  }
}

static pthread_mutex_t sk_pstats_mutex = PTHREAD_MUTEX_INITIALIZER;
static __thread int sk_pstats_owner = 0;

static void sk_partial_free_summary(const sk_partial_lists_t* partial,
                                    uint64_t* out_partial_free_bytes,
                                    uint64_t* out_partial_free_chunks) {
  uint64_t bytes = *out_partial_free_bytes;
  uint64_t chunks = *out_partial_free_chunks;
  for (size_t slot = 0; slot < SK_SMALL_SLOT_COUNT; slot++) {
    size_t sz = sk_size_of_slot(slot);
    for (unsigned b = 0; b < SK_PARTIAL_BUCKETS; b++) {
      for (sk_seg_t* seg = partial->buckets[slot][b]; seg != NULL;
           seg = seg->next) {
        void* cur = seg->free_list;
        while (cur != NULL) {
          chunks++;
          bytes += sz;
          cur = *(void**)cur;
        }
      }
    }
  }
  *out_partial_free_bytes = bytes;
  *out_partial_free_chunks = chunks;
}

static void sk_pool_free_summary(const sk_pool_t* pool,
                                 uint64_t* out_partial_free_bytes,
                                 uint64_t* out_partial_free_chunks) {
  *out_partial_free_bytes = 0;
  *out_partial_free_chunks = 0;
  sk_partial_free_summary(&pool->partial, out_partial_free_bytes,
                          out_partial_free_chunks);
}

void SKIP_palloc_stats_begin(void) {
  if (ginfo == NULL || sk_pstats_owner) return;
  // Snapshot persistent heap metadata under `sk_global_lock` BEFORE taking
  // `sk_pstats_mutex` so lock ordering is strictly `gmutex` ->
  // `sk_pstats_mutex` (never AB-BA deadlocking with callers already holding
  // `sk_global_lock`).
  int acquired = 0;
  if (!sk_thread_has_lock) {
    sk_global_lock();
    acquired = 1;
  }
  uintptr_t base = (uintptr_t)ginfo;
  uintptr_t head = (uintptr_t)ginfo->head;
  size_t span = head > base ? (head - base) : 0;

  uintptr_t b_base = 0;
  uintptr_t b_head = 0;
  size_t bspan = 0;
  if (binfo != NULL) {
    b_base = (uintptr_t)binfo;
    b_head = (uintptr_t)binfo->head;
    bspan = b_head > b_base ? (b_head - b_base) : 0;
  }

  uint64_t partial_bytes = 0, partial_chunks = 0;
  sk_pool_free_summary(&ginfo->pool, &partial_bytes, &partial_chunks);
  uint64_t mapped_end = (uint64_t)(ginfo->end - (char*)ginfo);
  uint64_t total_palloc = (uint64_t)ginfo->total_palloc_size;
  void* root_contexts = ginfo->contexts;
  if (root_contexts != NULL && !sk_is_static(root_contexts)) {
    sk_incr_ref_count(root_contexts);
  }
  uint64_t free_segs = ginfo->pool.free_seg_count;
  uint64_t large_free = ginfo->pool.large_free_bytes;
  uint64_t punched = ginfo->pool.punched_bytes;
  int has_binfo = binfo != NULL;
  uint64_t bpartial_bytes = 0, bpartial_chunks = 0;
  uint64_t b_bumped = 0, b_mapped = 0, b_palloc = 0;
  uint64_t b_free_segs = 0, b_large_free = 0, b_punched = 0;
  size_t b_str_tab_len = 0, b_str_tab_cap = 0, b_str_tab_bytes = 0;
  if (has_binfo) {
    sk_pool_free_summary(&binfo->pool, &bpartial_bytes, &bpartial_chunks);
    sk_partial_free_summary(&binfo->str_partial, &bpartial_bytes,
                            &bpartial_chunks);
    b_bumped = (uint64_t)(binfo->head - blobs_base);
    b_mapped = (uint64_t)(binfo->end - blobs_base);
    b_palloc = (uint64_t)binfo->total_palloc_size;
    b_str_tab_len = binfo->str_tab_len;
    b_str_tab_cap = binfo->str_tab_cap;
    b_str_tab_bytes = binfo->str_tab_bytes;
    b_free_segs = binfo->pool.free_seg_count;
    b_large_free = binfo->pool.large_free_bytes;
    b_punched = binfo->pool.punched_bytes;
  }
  if (acquired) {
    sk_global_unlock();
  }

  pthread_mutex_lock(&sk_pstats_mutex);
  sk_pstats_owner = 1;
  memset(&g_pstats, 0, sizeof(g_pstats));
  g_pstats.base = base;
  g_pstats.head = head;
  g_pstats.visited_bytes = (span >> 6) + 1;
  g_pstats.visited = (uint8_t*)calloc(g_pstats.visited_bytes, 1);
  if (has_binfo) {
    g_pstats.b_base = b_base;
    g_pstats.b_head = b_head;
    g_pstats.b_visited_bytes = (bspan >> 6) + 1;
    g_pstats.b_visited = (uint8_t*)calloc(g_pstats.b_visited_bytes, 1);
  }
  g_pstats.root_contexts = root_contexts;
  g_pstats.total_palloc = total_palloc + b_palloc;
  fprintf(stderr,
          "##BREAKDOWN_HEAP## bumped=%" PRIu64 " mapped_end=%" PRIu64
          " total_palloc=%" PRIu64 " partial_free=%" PRIu64
          " partial_chunks=%" PRIu64 " free_segs=%" PRIu64
          " large_free=%" PRIu64 " punched=%" PRIu64 "\n",
          (uint64_t)span, mapped_end, total_palloc, partial_bytes,
          partial_chunks, free_segs, large_free, punched);
  if (has_binfo) {
    fprintf(stderr,
            "##BREAKDOWN_BLOBS## bumped=%" PRIu64 " mapped_end=%" PRIu64
            " total_palloc=%" PRIu64
            " str_tab_len=%zu str_tab_cap=%zu"
            " str_tab_bytes=%zu partial_free=%" PRIu64 " free_segs=%" PRIu64
            " large_free=%" PRIu64 " punched=%" PRIu64 "\n",
            b_bumped, b_mapped, b_palloc, b_str_tab_len, b_str_tab_cap,
            b_str_tab_bytes, bpartial_bytes, b_free_segs, b_large_free,
            b_punched);
  }
}

void SKIP_palloc_stats_walk(void* root, char* label) {
  if (ginfo == NULL || !sk_pstats_owner) return;
  size_t len = SKIP_String_byteSize(label);
  sk_pstats_walk_internal(root, label, len);
}

void SKIP_palloc_stats_end(void) {
  if (ginfo == NULL || !sk_pstats_owner) return;
  void* root_contexts = g_pstats.root_contexts;
  uint64_t expected_palloc = g_pstats.total_palloc;
  if (root_contexts != NULL) {
    sk_pstats_walk_internal(root_contexts, "@gcontexts_other",
                            strlen("@gcontexts_other"));
  }
  const sk_pstats_t* t = &g_pstats.total;
  uint64_t noscan = t->str_palloc + t->ns_arr_palloc + t->ns_obj_palloc;
  uint64_t scan = t->sc_arr_palloc + t->sc_obj_palloc;
  uint64_t walked = noscan + scan;
  uint64_t payload = t->str_payload + t->ns_arr_payload + t->ns_obj_payload +
                     t->sc_arr_payload + t->sc_obj_payload;
  fprintf(stderr,
          "##BREAKDOWN_TOTAL## walked_palloc=%" PRIu64 " total_palloc=%" PRIu64
          " payload=%" PRIu64 " scan=%" PRIu64 " noscan=%" PRIu64
          " str=%" PRIu64 " (cnt=%" PRIu64 " payload=%" PRIu64
          ")"
          " ns_arr=%" PRIu64 " (cnt=%" PRIu64 " payload=%" PRIu64
          ")"
          " ns_obj=%" PRIu64 " (cnt=%" PRIu64
          ")"
          " sc_arr=%" PRIu64 " (cnt=%" PRIu64
          ")"
          " sc_obj=%" PRIu64 " (cnt=%" PRIu64 ")\n",
          walked, expected_palloc, payload, scan, noscan, t->str_palloc,
          t->str_cnt, t->str_payload, t->ns_arr_palloc, t->ns_arr_cnt,
          t->ns_arr_payload, t->ns_obj_palloc, t->ns_obj_cnt, t->sc_arr_palloc,
          t->sc_arr_cnt, t->sc_obj_palloc, t->sc_obj_cnt);
  fprintf(stderr,
          "##BREAKDOWN_STR_DEDUP## unique_cnt=%zu dup_cnt=%" PRIu64
          " dup_palloc=%" PRIu64 " dup_payload=%" PRIu64 "\n",
          g_pstats.dedup_len, g_pstats.dup_str_cnt, g_pstats.dup_str_palloc,
          g_pstats.dup_str_payload);
  static const char* bkt_names[SK_BKT_COUNT] = {"<=64B", "65..256B", "257..1K",
                                                "1..4K", "4..64K",   ">64K"};
  for (size_t i = 0; i < SK_BKT_COUNT; i++) {
    fprintf(stderr,
            "##BREAKDOWN_BKT## %s str_cnt=%" PRIu64 " str_palloc=%" PRIu64
            " ns_arr_cnt=%" PRIu64 " ns_arr_palloc=%" PRIu64 "\n",
            bkt_names[i], t->str_bkt_cnt[i], t->str_bkt_palloc[i],
            t->ns_arr_bkt_cnt[i], t->ns_arr_bkt_palloc[i]);
  }
  free(g_pstats.visited);
  free(g_pstats.b_visited);
  free(g_pstats.dedup);
  memset(&g_pstats, 0, sizeof(g_pstats));
  sk_pstats_owner = 0;
  pthread_mutex_unlock(&sk_pstats_mutex);
  if (root_contexts != NULL && !sk_is_static(root_contexts)) {
    int acquired = 0;
    if (!sk_thread_has_lock) {
      sk_global_lock();
      acquired = 1;
    }
    sk_free_root(root_contexts);
    if (acquired) {
      sk_global_unlock();
    }
  }
}

/*****************************************************************************/
/* Persistent heap stats & threshold-based compaction (Jalon 4). */
/*****************************************************************************/

SkipInt SKIP_get_persistent_live_bytes(void) {
  if (ginfo == NULL) return 0;
  size_t live = ginfo->total_palloc_size;
  if (binfo != NULL) live += binfo->total_palloc_size;
  return (SkipInt)live;
}

SkipInt SKIP_get_persistent_mapped_bytes(void) {
  if (ginfo == NULL) return 0;
  size_t mapped =
      ginfo->head > (char*)ginfo ? (size_t)(ginfo->head - (char*)ginfo) : 0;
  if (binfo != NULL && binfo->head > blobs_base) {
    mapped += (size_t)(binfo->head - blobs_base);
  }
  return (SkipInt)mapped;
}

SkipInt SKIP_get_persistent_punched_bytes(void) {
  if (ginfo == NULL) return 0;
  size_t punched = (size_t)ginfo->pool.punched_bytes;
  if (binfo != NULL) punched += (size_t)binfo->pool.punched_bytes;
  return (SkipInt)punched;
}

typedef struct {
  void* key;
  void* val;
} sk_compact_fwd_entry_t;

typedef struct {
  sk_compact_fwd_entry_t* entries;
  size_t cap;
  size_t len;
} sk_compact_fwd_t;

#define SK_COMPACT_DEDUP_MAX_BYTES ((size_t)4096)

typedef struct {
  uint64_t hash;
  void* obj;
} sk_compact_dedup_entry_t;

typedef struct {
  sk_compact_dedup_entry_t* entries;
  size_t cap;
  size_t len;
} sk_compact_dedup_t;

typedef struct {
  void** value;
  void** slot;
} sk_compact_work_t;

typedef struct {
  sk_compact_work_t* data;
  size_t len;
  size_t cap;
} sk_compact_stack_t;

static inline size_t sk_compact_ptr_hash(void* p) {
  uintptr_t x = (uintptr_t)p;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return (size_t)x;
}

static void sk_compact_fwd_init(sk_compact_fwd_t* t, size_t cap) {
  t->entries = (sk_compact_fwd_entry_t*)calloc(cap, sizeof(*t->entries));
  if (t->entries == NULL) {
    fprintf(stderr, "Error: out of memory initializing compaction table\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  t->cap = cap;
  t->len = 0;
}

static void sk_compact_fwd_grow(sk_compact_fwd_t* t) {
  size_t ncap = t->cap * 2;
  sk_compact_fwd_entry_t* ne =
      (sk_compact_fwd_entry_t*)calloc(ncap, sizeof(*ne));
  if (ne == NULL) {
    fprintf(stderr, "Error: out of memory growing compaction table\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  size_t mask = ncap - 1;
  for (size_t i = 0; i < t->cap; i++) {
    if (t->entries[i].key != NULL) {
      size_t idx = sk_compact_ptr_hash(t->entries[i].key) & mask;
      while (ne[idx].key != NULL) idx = (idx + 1) & mask;
      ne[idx] = t->entries[i];
    }
  }
  free(t->entries);
  t->entries = ne;
  t->cap = ncap;
}

static void* sk_compact_fwd_find(sk_compact_fwd_t* t, void* key) {
  if (t->entries == NULL) return NULL;
  size_t mask = t->cap - 1;
  size_t idx = sk_compact_ptr_hash(key) & mask;
  while (t->entries[idx].key != NULL) {
    if (t->entries[idx].key == key) return t->entries[idx].val;
    idx = (idx + 1) & mask;
  }
  return NULL;
}

static void sk_compact_fwd_add(sk_compact_fwd_t* t, void* key, void* val) {
  if (t->entries == NULL) {
    sk_compact_fwd_init(t, 1024);
  } else if ((t->len + 1) * 10 >= t->cap * 7) {
    sk_compact_fwd_grow(t);
  }
  size_t mask = t->cap - 1;
  size_t idx = sk_compact_ptr_hash(key) & mask;
  while (t->entries[idx].key != NULL) {
    if (t->entries[idx].key == key) {
      t->entries[idx].val = val;
      return;
    }
    idx = (idx + 1) & mask;
  }
  t->entries[idx].key = key;
  t->entries[idx].val = val;
  t->len++;
}

static void sk_compact_dedup_init(sk_compact_dedup_t* t, size_t cap) {
  t->entries = (sk_compact_dedup_entry_t*)calloc(cap, sizeof(*t->entries));
  if (t->entries == NULL) {
    fprintf(stderr,
            "Error: out of memory initializing compaction dedup table\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  t->cap = cap;
  t->len = 0;
}

static void sk_compact_dedup_grow(sk_compact_dedup_t* t) {
  size_t ncap = t->cap * 2;
  sk_compact_dedup_entry_t* ne =
      (sk_compact_dedup_entry_t*)calloc(ncap, sizeof(*ne));
  if (ne == NULL) {
    fprintf(stderr, "Error: out of memory growing compaction dedup table\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  size_t mask = ncap - 1;
  for (size_t i = 0; i < t->cap; i++) {
    if (t->entries[i].obj != NULL) {
      size_t idx = (size_t)t->entries[i].hash & mask;
      while (ne[idx].obj != NULL) idx = (idx + 1) & mask;
      ne[idx] = t->entries[i];
    }
  }
  free(t->entries);
  t->entries = ne;
  t->cap = ncap;
}

static inline uint64_t sk_compact_dedup_hash(SKIP_gc_type_t* ty, void* vtable,
                                             size_t len, const void* bytes,
                                             size_t memsize) {
  uint64_t type_tag = ty->m_typeIdentity != 0 ? (uint64_t)ty->m_typeIdentity
                                              : (uint64_t)(uintptr_t)vtable;
  uint64_t seed = SK_HASH_SEED ^ sk_rapid_mix(type_tag, (uint64_t)len);
  seed = sk_rapid_mix(seed, (uint64_t)memsize);
  return sk_rapidhash_bytes(bytes, memsize, seed);
}

static inline int sk_compact_dedup_equal(char* cand, char* src,
                                         SKIP_gc_type_t* ty, void* vtable,
                                         size_t len, size_t memsize) {
  if (container_of(cand, sk_class_inst_t, data)->vtable != (void**)vtable) {
    return 0;
  }
  if (skip_object_len(ty, cand) != len) {
    return 0;
  }
  return memsize == 0 || memcmp(cand, src, memsize) == 0;
}

// Single-probe lookup-or-reserve in the dedup table. Ensures headroom before
// probing so on a miss `*out_idx` is ready for direct insertion without a
// second probe.
static inline void* sk_compact_dedup_probe(sk_compact_dedup_t* t, uint64_t hash,
                                           char* src, SKIP_gc_type_t* ty,
                                           void* vtable, size_t len,
                                           size_t memsize, size_t* out_idx) {
  if (__builtin_expect(t->entries == NULL, 0)) {
    sk_compact_dedup_init(t, 512);
  } else if (__builtin_expect((t->len + 1) * 10 >= t->cap * 7, 0)) {
    sk_compact_dedup_grow(t);
  }
  size_t mask = t->cap - 1;
  size_t idx = (size_t)hash & mask;
  while (t->entries[idx].obj != NULL) {
    if (t->entries[idx].hash == hash &&
        sk_compact_dedup_equal((char*)t->entries[idx].obj, src, ty, vtable, len,
                               memsize)) {
      return t->entries[idx].obj;
    }
    idx = (idx + 1) & mask;
  }
  *out_idx = idx;
  return NULL;
}

__attribute__((noinline)) static void sk_compact_stack_grow(
    sk_compact_stack_t* st, sk_compact_work_t* inline_buf) {
  size_t ncap = st->cap * 2;
  sk_compact_work_t* nd;
  if (st->data == inline_buf) {
    nd = (sk_compact_work_t*)malloc(ncap * sizeof(*nd));
    if (nd != NULL) {
      memcpy(nd, inline_buf, st->len * sizeof(*nd));
    }
  } else {
    nd = (sk_compact_work_t*)realloc(st->data, ncap * sizeof(*nd));
  }
  if (nd == NULL) {
    fprintf(stderr, "Error: out of memory growing compaction stack\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  st->data = nd;
  st->cap = ncap;
}

static inline void sk_compact_stack_push(sk_compact_stack_t* st,
                                         sk_compact_work_t* inline_buf,
                                         void** value, void** slot) {
  if (__builtin_expect(st->len == st->cap, 0)) {
    sk_compact_stack_grow(st, inline_buf);
  }
  st->data[st->len].value = value;
  st->data[st->len].slot = slot;
  st->len++;
}

// Deep-copy a persistent object graph into fresh dense 64 KiB segments while
// preserving DAG sharing, string deduplication, static globals, and
// ExternalPointer identity. Uses raw malloc/calloc/realloc so OOM never
// throws a Skip exception across sk_global_lock / detached partial segments.
static void* sk_compact_clone_graph(void* root) {
  if (root == NULL || sk_is_static(root)) return root;

  sk_compact_fwd_t fwd = {NULL, 0, 0};
  sk_compact_dedup_t dedup = {NULL, 0, 0};

  sk_compact_work_t inline_st[256];
  sk_compact_stack_t st = {inline_st, 0, 256};

  void* new_root = root;
  sk_compact_stack_push(&st, inline_st, &root, &new_root);

  while (st.len > 0) {
    sk_compact_work_t cell = st.data[--st.len];
    char* src = (char*)(*cell.value);
    if (src == NULL || sk_is_static(src)) {
      *cell.slot = src;
      continue;
    }

    // Deduplicated strings live in `binfo` and stay shared via refcount.
    if (SKIP_is_string(src)) {
      (*((uintptr_t*)src - 2))++;
      *cell.slot = src;
      continue;
    }

    SKIP_gc_type_t* ty = get_gc_type(src);
    size_t leftsize = uninterned_metadata_byte_size(ty);
    // Never duplicate ExternalPointer, Mutex, or Condition objects in place:
    // destructors must run once and POSIX mutexes/condvars cannot be memcpy'd.
    if (__builtin_expect(ty == epointer_ty ||
                             (sk_mutex_ty != NULL && ty == sk_mutex_ty) ||
                             (sk_cond_ty != NULL && ty == sk_cond_ty),
                         0)) {
      (*(uintptr_t*)(src - leftsize - sizeof(uintptr_t)))++;
      *cell.slot = src;
      continue;
    }

    // Objects with refcount == 1 have a single incoming pointer in the entire
    // persistent graph (`old_root` has refcount == 1), so they can never be
    // revisited during cloning — skip the forwarding hash table completely.
    uintptr_t src_rc = *(uintptr_t*)(src - leftsize - sizeof(uintptr_t));
    if (src_rc > 1) {
      void* existing = sk_compact_fwd_find(&fwd, src);
      if (existing != NULL) {
        (*(uintptr_t*)((char*)existing - leftsize - sizeof(uintptr_t)))++;
        *cell.slot = existing;
        continue;
      }
    }

    size_t len = skip_object_len(ty, src);
    size_t memsize = (size_t)ty->m_userByteSize * len;
    size_t alloc_size = memsize + leftsize + sizeof(uintptr_t);
    int is_noscan = ((ty->m_refsHintMask & 1) == 0);
    int can_dedup = is_noscan && memsize <= SK_COMPACT_DEDUP_MAX_BYTES;
    uint64_t dedup_hash = 0;
    size_t dedup_idx = 0;
    if (can_dedup) {
      void* vtable = (void*)container_of(src, sk_class_inst_t, data)->vtable;
      dedup_hash = sk_compact_dedup_hash(ty, vtable, len, src, memsize);
      void* dup = sk_compact_dedup_probe(&dedup, dedup_hash, src, ty, vtable,
                                         len, memsize, &dedup_idx);
      if (dup != NULL) {
        (*(uintptr_t*)((char*)dup - leftsize - sizeof(uintptr_t)))++;
        if (src_rc > 1) {
          sk_compact_fwd_add(&fwd, src, dup);
        }
        *cell.slot = dup;
        continue;
      }
    }

    char* raw = is_noscan ? (char*)sk_palloc_noscan(alloc_size)
                          : (char*)sk_palloc(alloc_size);
    *(uintptr_t*)raw = 1;  // initial refcount = 1
    char* dst_meta = raw + sizeof(uintptr_t);
    memcpy(dst_meta, src - leftsize, leftsize + memsize);
    char* dst = dst_meta + leftsize;

    if (can_dedup) {
      dedup.entries[dedup_idx].hash = dedup_hash;
      dedup.entries[dedup_idx].obj = dst;
      dedup.len++;
    }
    if (src_rc > 1) {
      sk_compact_fwd_add(&fwd, src, dst);
    }
    *cell.slot = dst;

    if (!is_noscan) {
      const SkipInt* ref_mask = ty->m_refMask;
      size_t elem_sz = (size_t)ty->m_userByteSize;
      size_t words = elem_sz / sizeof(void*);
      const size_t mask_bits = sizeof(*ref_mask) * 8;
      if (words > 0) {
        if (elem_sz == sizeof(void*)) {
          if ((ref_mask[0] & 1) != 0) {
            void** sslots = (void**)src;
            void** dslots = (void**)dst;
            for (size_t e = 0; e < len; e++) {
              if (sslots[e] != NULL && !sk_is_tagged_int(sslots[e])) {
                sk_compact_stack_push(&st, inline_st, sslots + e, dslots + e);
              }
            }
          }
        } else if (__builtin_expect(words <= mask_bits, 1)) {
          uint64_t m0 = (uint64_t)ref_mask[0];
          if (words < 64) {
            m0 &= ((uint64_t)1 << words) - 1;
          }
          if (m0 != 0) {
            for (size_t e = 0; e < len; e++) {
              char* se = src + e * elem_sz;
              char* de = dst + e * elem_sz;
              uint64_t m = m0;
              do {
                size_t w = (size_t)__builtin_ctzll(m);
                m &= m - 1;
                void** sptr = (void**)(se + w * sizeof(void*));
                if (*sptr != NULL && !sk_is_tagged_int(*sptr)) {
                  void** dslot = (void**)(de + w * sizeof(void*));
                  sk_compact_stack_push(&st, inline_st, sptr, dslot);
                }
              } while (m != 0);
            }
          }
        } else {
          size_t mask_words = (words + mask_bits - 1) / mask_bits;
          for (size_t e = 0; e < len; e++) {
            char* se = src + e * elem_sz;
            char* de = dst + e * elem_sz;
            for (size_t mi = 0; mi < mask_words; mi++) {
              uint64_t m = (uint64_t)ref_mask[mi];
              size_t base_w = mi * mask_bits;
              while (m != 0) {
                unsigned bit = (unsigned)__builtin_ctzll(m);
                m &= m - 1;
                size_t w = base_w + bit;
                if (w >= words) break;
                void** sptr = (void**)(se + w * sizeof(void*));
                if (*sptr != NULL && !sk_is_tagged_int(*sptr)) {
                  void** dslot = (void**)(de + w * sizeof(void*));
                  sk_compact_stack_push(&st, inline_st, sptr, dslot);
                }
              }
            }
          }
        }
      }
    }
  }

  if (st.data != inline_st) free(st.data);
  free(fwd.entries);
  free(dedup.entries);
  return new_root;
}

#if defined(SKIP64) && !defined(__wasm__)
#define SK_COMPACT_FWD_SHARDS 64
#define SK_COMPACT_MAX_WORKERS 16

typedef struct {
  pthread_mutex_t lock;
  sk_compact_fwd_t fwd;
} sk_compact_fwd_shard_t;

typedef struct {
  pthread_mutex_t lock;
  sk_compact_dedup_t dedup;
} sk_compact_dedup_shard_t;

typedef struct {
  pthread_mutex_t pool_lock;
  sk_compact_fwd_shard_t shards[SK_COMPACT_FWD_SHARDS];
  sk_compact_dedup_shard_t dedup_shards[SK_COMPACT_FWD_SHARDS];
  sk_compact_work_t* tasks;
  size_t task_count;
  size_t next_task;
} sk_compact_shared_t;

typedef struct {
  sk_compact_shared_t* shared;
  sk_seg_t* g_active[SK_SMALL_SLOT_COUNT];
  sk_seg_t* b_active[SK_SMALL_SLOT_COUNT];
  size_t g_bytes;
  size_t b_bytes;
} sk_compact_worker_t;

static int sk_compact_resolve_workers(void) {
  const char* env = getenv("SK_COMPACT_WORKERS");
  if (env != NULL && env[0] != '\0') {
    char* end = NULL;
    long v = strtol(env, &end, 10);
    if (end != env && v >= 1) {
      if (v > SK_COMPACT_MAX_WORKERS) v = SK_COMPACT_MAX_WORKERS;
      return (int)v;
    }
  }
  long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
  if (ncpu <= 1) return 1;
  if (ncpu > 4) ncpu = 4;
  return (int)ncpu;
}

static inline size_t sk_compact_shard_index(void* src) {
  uint64_t h = (uint64_t)(uintptr_t)src;
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return (size_t)(h & (SK_COMPACT_FWD_SHARDS - 1));
}

static void* sk_compact_worker_alloc(sk_compact_worker_t* w, int is_noscan,
                                     size_t size) {
  int use_blobs = (is_noscan && binfo != NULL);
  slot_t slot = sk_slot_of_size(size);
  size_t chunk_sz = sk_size_of_slot(slot);
  if (use_blobs) {
    w->b_bytes += chunk_sz;
  } else {
    w->g_bytes += chunk_sz;
  }

  if (__builtin_expect(chunk_sz <= SK_SEG_SMALL_MAX, 1)) {
    sk_seg_t** active = use_blobs ? w->b_active : w->g_active;
    sk_seg_t* seg = active[slot];
    if (__builtin_expect(seg != NULL && seg->bump_off + chunk_sz <= SK_SEG_SIZE,
                         1)) {
      void* ptr = (char*)seg + seg->bump_off;
      seg->bump_off += (uint32_t)chunk_sz;
      seg->live_count++;
      return ptr;
    }
    sk_pool_t* pool = use_blobs ? &binfo->pool : &ginfo->pool;
    char** head_ptr = use_blobs ? &binfo->head : &ginfo->head;
    char** end_ptr = use_blobs ? &binfo->end : &ginfo->end;
    int (*grow_fn)(size_t) = use_blobs ? sk_grow_blob_mapping : sk_grow_mapping;
    const char* oom_msg = use_blobs ? "Error: out of persistent blobs memory.\n"
                                    : "Error: out of persistent memory.\n";

    pthread_mutex_lock(&w->shared->pool_lock);
    sk_seg_t* nseg;
    if (pool->free_segs != NULL) {
      nseg = pool->free_segs;
      pool->free_segs = nseg->next;
      pool->free_seg_count--;
      sk_pool_unpunch_bytes(pool, SK_SEG_SIZE);
    } else {
      nseg = (sk_seg_t*)sk_pool_bump_segs(head_ptr, end_ptr, grow_fn,
                                          SK_SEG_SIZE, oom_msg);
    }
    pthread_mutex_unlock(&w->shared->pool_lock);

    nseg->slot = (uint16_t)slot;
    nseg->in_partial = 0;
    nseg->live_count = 1;
    nseg->bump_off = (uint32_t)(SK_SEG_HDR_SIZE + chunk_sz);
    nseg->flags = 0;
    nseg->cap = (uint16_t)((SK_SEG_SIZE - SK_SEG_HDR_SIZE) / chunk_sz);
    nseg->free_list = NULL;
    nseg->prev = NULL;
    nseg->next = NULL;
    nseg->lo_thresh = nseg->cap;
    nseg->hi_thresh = nseg->cap;
    if (nseg->bump_off + chunk_sz <= SK_SEG_SIZE) {
      active[slot] = nseg;
    } else {
      active[slot] = NULL;
    }
    return (char*)nseg + SK_SEG_HDR_SIZE;
  }

  sk_pool_t* pool = use_blobs ? &binfo->pool : &ginfo->pool;
  char** head_ptr = use_blobs ? &binfo->head : &ginfo->head;
  char** end_ptr = use_blobs ? &binfo->end : &ginfo->end;
  int (*grow_fn)(size_t) = use_blobs ? sk_grow_blob_mapping : sk_grow_mapping;
  const char* oom_msg = use_blobs ? "Error: out of persistent blobs memory.\n"
                                  : "Error: out of persistent memory.\n";
  pthread_mutex_lock(&w->shared->pool_lock);
  void* ptr = sk_pool_alloc_large(pool, head_ptr, end_ptr, grow_fn, slot,
                                  chunk_sz, oom_msg);
  pthread_mutex_unlock(&w->shared->pool_lock);
  return ptr;
}

static inline void sk_compact_push_children(sk_compact_stack_t* st,
                                            sk_compact_work_t* inline_st,
                                            SKIP_gc_type_t* ty, char* src,
                                            char* dst, size_t len) {
  const SkipInt* ref_mask = ty->m_refMask;
  size_t elem_sz = (size_t)ty->m_userByteSize;
  size_t words = elem_sz / sizeof(void*);
  const size_t mask_bits = sizeof(*ref_mask) * 8;
  if (words == 0) return;
  if (elem_sz == sizeof(void*)) {
    if ((ref_mask[0] & 1) != 0) {
      void** sslots = (void**)src;
      void** dslots = (void**)dst;
      for (size_t e = 0; e < len; e++) {
        if (sslots[e] != NULL && !sk_is_tagged_int(sslots[e])) {
          sk_compact_stack_push(st, inline_st, sslots + e, dslots + e);
        }
      }
    }
  } else if (__builtin_expect(words <= mask_bits, 1)) {
    uint64_t m0 = (uint64_t)ref_mask[0];
    if (words < 64) {
      m0 &= ((uint64_t)1 << words) - 1;
    }
    if (m0 != 0) {
      for (size_t e = 0; e < len; e++) {
        char* se = src + e * elem_sz;
        char* de = dst + e * elem_sz;
        uint64_t m = m0;
        do {
          size_t w = (size_t)__builtin_ctzll(m);
          m &= m - 1;
          void** sptr = (void**)(se + w * sizeof(void*));
          if (*sptr != NULL && !sk_is_tagged_int(*sptr)) {
            void** dslot = (void**)(de + w * sizeof(void*));
            sk_compact_stack_push(st, inline_st, sptr, dslot);
          }
        } while (m != 0);
      }
    }
  } else {
    size_t mask_words = (words + mask_bits - 1) / mask_bits;
    for (size_t e = 0; e < len; e++) {
      char* se = src + e * elem_sz;
      char* de = dst + e * elem_sz;
      for (size_t mi = 0; mi < mask_words; mi++) {
        uint64_t m = (uint64_t)ref_mask[mi];
        size_t base_w = mi * mask_bits;
        while (m != 0) {
          unsigned bit = (unsigned)__builtin_ctzll(m);
          m &= m - 1;
          size_t w = base_w + bit;
          if (w >= words) break;
          void** sptr = (void**)(se + w * sizeof(void*));
          if (*sptr != NULL && !sk_is_tagged_int(*sptr)) {
            void** dslot = (void**)(de + w * sizeof(void*));
            sk_compact_stack_push(st, inline_st, sptr, dslot);
          }
        }
      }
    }
  }
}

static void sk_compact_process_cell_par(sk_compact_worker_t* w,
                                        sk_compact_stack_t* out_st,
                                        sk_compact_work_t* out_inline,
                                        sk_compact_work_t cell, int locked) {
  char* src = (char*)(*cell.value);
  if (src == NULL || sk_is_static(src)) {
    *cell.slot = src;
    return;
  }

  if (SKIP_is_string(src)) {
    uintptr_t* rc_ptr = (uintptr_t*)src - 2;
    if (locked) {
      __atomic_fetch_add(rc_ptr, 1, __ATOMIC_RELAXED);
    } else {
      (*rc_ptr)++;
    }
    *cell.slot = src;
    return;
  }

  SKIP_gc_type_t* ty = get_gc_type(src);
  size_t leftsize = uninterned_metadata_byte_size(ty);
  if (__builtin_expect(ty == epointer_ty ||
                           (sk_mutex_ty != NULL && ty == sk_mutex_ty) ||
                           (sk_cond_ty != NULL && ty == sk_cond_ty),
                       0)) {
    uintptr_t* rc_ptr = (uintptr_t*)(src - leftsize - sizeof(uintptr_t));
    if (locked) {
      __atomic_fetch_add(rc_ptr, 1, __ATOMIC_RELAXED);
    } else {
      (*rc_ptr)++;
    }
    *cell.slot = src;
    return;
  }

  uintptr_t src_rc = *(uintptr_t*)(src - leftsize - sizeof(uintptr_t));
  size_t len = skip_object_len(ty, src);
  size_t memsize = (size_t)ty->m_userByteSize * len;
  size_t alloc_size = memsize + leftsize + sizeof(uintptr_t);
  int is_noscan = ((ty->m_refsHintMask & 1) == 0);
  int can_dedup = is_noscan && memsize <= SK_COMPACT_DEDUP_MAX_BYTES;

  // Strict lock ordering: fwd_shard -> dedup_shard -> pool_lock.
  if (src_rc > 1) {
    sk_compact_fwd_shard_t* shard =
        &w->shared->shards[sk_compact_shard_index(src)];
    if (locked) pthread_mutex_lock(&shard->lock);
    void* existing = sk_compact_fwd_find(&shard->fwd, src);
    if (existing != NULL) {
      uintptr_t* dst_rc =
          (uintptr_t*)((char*)existing - leftsize - sizeof(uintptr_t));
      if (locked) {
        __atomic_fetch_add(dst_rc, 1, __ATOMIC_RELAXED);
      } else {
        (*dst_rc)++;
      }
      *cell.slot = existing;
      if (locked) pthread_mutex_unlock(&shard->lock);
      return;
    }
    if (can_dedup) {
      void* vtable = (void*)container_of(src, sk_class_inst_t, data)->vtable;
      uint64_t dedup_hash =
          sk_compact_dedup_hash(ty, vtable, len, src, memsize);
      sk_compact_dedup_shard_t* dshard =
          &w->shared->dedup_shards[dedup_hash & (SK_COMPACT_FWD_SHARDS - 1)];
      if (locked) pthread_mutex_lock(&dshard->lock);
      size_t dedup_idx = 0;
      void* dup = sk_compact_dedup_probe(&dshard->dedup, dedup_hash, src, ty,
                                         vtable, len, memsize, &dedup_idx);
      if (dup != NULL) {
        uintptr_t* dup_rc =
            (uintptr_t*)((char*)dup - leftsize - sizeof(uintptr_t));
        if (locked) {
          __atomic_fetch_add(dup_rc, 1, __ATOMIC_RELAXED);
        } else {
          (*dup_rc)++;
        }
        sk_compact_fwd_add(&shard->fwd, src, dup);
        if (locked) pthread_mutex_unlock(&dshard->lock);
        if (locked) pthread_mutex_unlock(&shard->lock);
        *cell.slot = dup;
        return;
      }
      char* raw = (char*)sk_compact_worker_alloc(w, is_noscan, alloc_size);
      *(uintptr_t*)raw = 1;
      char* dst_meta = raw + sizeof(uintptr_t);
      memcpy(dst_meta, src - leftsize, leftsize + memsize);
      char* dst = dst_meta + leftsize;
      dshard->dedup.entries[dedup_idx].hash = dedup_hash;
      dshard->dedup.entries[dedup_idx].obj = dst;
      dshard->dedup.len++;
      sk_compact_fwd_add(&shard->fwd, src, dst);
      if (locked) pthread_mutex_unlock(&dshard->lock);
      if (locked) pthread_mutex_unlock(&shard->lock);
      *cell.slot = dst;
      return;
    }
    char* raw = (char*)sk_compact_worker_alloc(w, is_noscan, alloc_size);
    *(uintptr_t*)raw = 1;
    char* dst_meta = raw + sizeof(uintptr_t);
    memcpy(dst_meta, src - leftsize, leftsize + memsize);
    char* dst = dst_meta + leftsize;
    sk_compact_fwd_add(&shard->fwd, src, dst);
    if (locked) pthread_mutex_unlock(&shard->lock);
    *cell.slot = dst;
    if (!is_noscan) {
      sk_compact_push_children(out_st, out_inline, ty, src, dst, len);
    }
    return;
  }

  if (can_dedup) {
    void* vtable = (void*)container_of(src, sk_class_inst_t, data)->vtable;
    uint64_t dedup_hash = sk_compact_dedup_hash(ty, vtable, len, src, memsize);
    sk_compact_dedup_shard_t* dshard =
        &w->shared->dedup_shards[dedup_hash & (SK_COMPACT_FWD_SHARDS - 1)];
    if (locked) pthread_mutex_lock(&dshard->lock);
    size_t dedup_idx = 0;
    void* dup = sk_compact_dedup_probe(&dshard->dedup, dedup_hash, src, ty,
                                       vtable, len, memsize, &dedup_idx);
    if (dup != NULL) {
      uintptr_t* dup_rc =
          (uintptr_t*)((char*)dup - leftsize - sizeof(uintptr_t));
      if (locked) {
        __atomic_fetch_add(dup_rc, 1, __ATOMIC_RELAXED);
      } else {
        (*dup_rc)++;
      }
      if (locked) pthread_mutex_unlock(&dshard->lock);
      *cell.slot = dup;
      return;
    }
    char* raw = (char*)sk_compact_worker_alloc(w, is_noscan, alloc_size);
    *(uintptr_t*)raw = 1;
    char* dst_meta = raw + sizeof(uintptr_t);
    memcpy(dst_meta, src - leftsize, leftsize + memsize);
    char* dst = dst_meta + leftsize;
    dshard->dedup.entries[dedup_idx].hash = dedup_hash;
    dshard->dedup.entries[dedup_idx].obj = dst;
    dshard->dedup.len++;
    if (locked) pthread_mutex_unlock(&dshard->lock);
    *cell.slot = dst;
    return;
  }

  char* raw = (char*)sk_compact_worker_alloc(w, is_noscan, alloc_size);
  *(uintptr_t*)raw = 1;
  char* dst_meta = raw + sizeof(uintptr_t);
  memcpy(dst_meta, src - leftsize, leftsize + memsize);
  char* dst = dst_meta + leftsize;
  *cell.slot = dst;
  if (!is_noscan) {
    sk_compact_push_children(out_st, out_inline, ty, src, dst, len);
  }
}

static void* sk_compact_worker_run(void* arg) {
  sk_compact_worker_t* w = (sk_compact_worker_t*)arg;
  sk_compact_shared_t* shared = w->shared;
  sk_compact_work_t inline_st[256];
  sk_compact_stack_t st = {inline_st, 0, 256};

  for (;;) {
    size_t idx = __atomic_fetch_add(&shared->next_task, 1, __ATOMIC_RELAXED);
    if (idx >= shared->task_count) break;
    sk_compact_process_cell_par(w, &st, inline_st, shared->tasks[idx], 1);
    while (st.len > 0) {
      sk_compact_work_t cell = st.data[--st.len];
      sk_compact_process_cell_par(w, &st, inline_st, cell, 1);
    }
  }

  if (st.data != inline_st) free(st.data);
  return NULL;
}

static void sk_compact_merge_worker_segs(
    sk_pool_t* pool, sk_seg_t* active[SK_SMALL_SLOT_COUNT]) {
  for (size_t s = 0; s < SK_SMALL_SLOT_COUNT; s++) {
    sk_seg_t* seg = active[s];
    if (seg != NULL) {
      size_t chunk_sz = sk_size_of_slot((slot_t)s);
      if (seg->bump_off + chunk_sz <= SK_SEG_SIZE) {
        sk_partial_push(&pool->partial, (slot_t)s,
                        sk_seg_bucket(seg->live_count, seg->cap), seg);
      }
      active[s] = NULL;
    }
  }
}

static void* sk_compact_clone_graph_parallel(void* root, int workers) {
  if (root == NULL || sk_is_static(root)) return root;
  if (workers <= 1) return sk_compact_clone_graph(root);

  sk_compact_shared_t shared;
  memset(&shared, 0, sizeof(shared));
  pthread_mutex_init(&shared.pool_lock, NULL);
  for (size_t i = 0; i < SK_COMPACT_FWD_SHARDS; i++) {
    pthread_mutex_init(&shared.shards[i].lock, NULL);
    pthread_mutex_init(&shared.dedup_shards[i].lock, NULL);
  }

  sk_compact_worker_t warr[SK_COMPACT_MAX_WORKERS];
  memset(warr, 0, sizeof(warr));
  for (int i = 0; i < workers; i++) {
    warr[i].shared = &shared;
  }

  // Phase 1: BFS from `root` on the main thread until we have enough
  // independent subtrees to feed all workers (or the whole small graph is
  // done).
  sk_compact_work_t inline_q[512];
  sk_compact_stack_t q = {inline_q, 0, 512};
  void* new_root = root;
  sk_compact_stack_push(&q, inline_q, &root, &new_root);

  size_t q_head = 0;
  size_t target_tasks = (size_t)workers * 32;
  while (q_head < q.len && (q.len - q_head) < target_tasks) {
    sk_compact_work_t cell = q.data[q_head++];
    sk_compact_process_cell_par(&warr[0], &q, inline_q, cell, 0);
  }

  size_t remaining = q.len - q_head;
  if (remaining > 0) {
    if (remaining < (size_t)workers * 4) {
      // Small graph: finish directly on main thread without thread spawn.
      sk_compact_work_t inline_st[256];
      sk_compact_stack_t st = {inline_st, 0, 256};
      while (q_head < q.len) {
        sk_compact_process_cell_par(&warr[0], &st, inline_st, q.data[q_head++],
                                    0);
        while (st.len > 0) {
          sk_compact_process_cell_par(&warr[0], &st, inline_st,
                                      st.data[--st.len], 0);
        }
      }
      if (st.data != inline_st) free(st.data);
    } else {
      shared.tasks = q.data + q_head;
      shared.task_count = remaining;
      shared.next_task = 0;

      pthread_t threads[SK_COMPACT_MAX_WORKERS];
      int spawned = 0;
      for (int i = 1; i < workers; i++) {
        if (pthread_create(&threads[i], NULL, sk_compact_worker_run,
                           &warr[i]) == 0) {
          spawned++;
        } else {
          // If thread creation fails, reduce active worker count gracefully.
          workers = i;
          break;
        }
      }
      // Run worker 0 on the calling thread.
      sk_compact_worker_run(&warr[0]);
      for (int i = 1; i <= spawned; i++) {
        pthread_join(threads[i], NULL);
      }
    }
  }

  // Phase 3: merge worker segment caches and byte accounting back into pools.
  for (int i = 0; i < workers; i++) {
    ginfo->total_palloc_size += warr[i].g_bytes;
    sk_compact_merge_worker_segs(&ginfo->pool, warr[i].g_active);
    if (binfo != NULL) {
      binfo->total_palloc_size += warr[i].b_bytes;
      sk_compact_merge_worker_segs(&binfo->pool, warr[i].b_active);
    }
  }

  if (q.data != inline_q) free(q.data);
  for (size_t i = 0; i < SK_COMPACT_FWD_SHARDS; i++) {
    free(shared.shards[i].fwd.entries);
    pthread_mutex_destroy(&shared.shards[i].lock);
    free(shared.dedup_shards[i].dedup.entries);
    pthread_mutex_destroy(&shared.dedup_shards[i].lock);
  }
  pthread_mutex_destroy(&shared.pool_lock);
  return new_root;
}
#endif

static size_t sk_pool_reclaimable_segs(sk_pool_t* pool) {
  size_t reclaimable = 0;
  for (size_t s = 0; s < SK_SMALL_SLOT_COUNT; s++) {
    size_t slot_sz = sk_size_of_slot(s);
    size_t cap_per_seg = (SK_SEG_SIZE - SK_SEG_HDR_SIZE) / slot_sz;
    if (cap_per_seg == 0) continue;
    size_t seg_count = 0;
    size_t live_objs = 0;
    for (unsigned b = 0; b < SK_PARTIAL_BUCKETS; b++) {
      for (sk_seg_t* seg = pool->partial.buckets[s][b]; seg != NULL;
           seg = seg->next) {
        seg_count++;
        live_objs += (size_t)seg->live_count;
      }
    }
    if (seg_count > 1) {
      size_t min_segs = (live_objs + cap_per_seg - 1) / cap_per_seg;
      if (min_segs == 0) min_segs = 1;
      if (seg_count > min_segs) {
        reclaimable += seg_count - min_segs;
      }
    }
  }
  return reclaimable;
}

static size_t sk_palloc_occupied_bytes(void) {
  if (ginfo == NULL) return 0;
  file_mapping_t* m =
      (file_mapping_t*)((char*)ginfo - offsetof(file_mapping_t, ginfo_data));
  size_t fn_len = ginfo->fileName != NULL ? strlen(ginfo->fileName) + 1 : 0;
  char* g_seg_base =
      (char*)(((uintptr_t)(m->persistent_fileName + fn_len) + SK_SEG_MASK) &
              ~SK_SEG_MASK);
  size_t g_span =
      ginfo->head > g_seg_base ? (size_t)(ginfo->head - g_seg_base) : 0;
  size_t g_free = (size_t)ginfo->pool.free_seg_count * SK_SEG_SIZE +
                  (size_t)ginfo->pool.large_free_bytes;
  size_t occupied = g_span > g_free ? (g_span - g_free) : 0;

  if (binfo != NULL && blobs_base != NULL) {
    blob_mapping_t* bmap = (blob_mapping_t*)blobs_base;
    char* b_seg_base =
        (char*)(((uintptr_t)(bmap + 1) + SK_SEG_MASK) & ~SK_SEG_MASK);
    size_t b_span =
        binfo->head > b_seg_base ? (size_t)(binfo->head - b_seg_base) : 0;
    size_t b_str_tab = (binfo->str_tab_bytes + SK_SEG_MASK) & ~SK_SEG_MASK;
    size_t b_meta =
        m->type_entries_bytes + m->type_gctype_total_bytes + m->const_tab_bytes;
    size_t b_free = (size_t)binfo->pool.free_seg_count * SK_SEG_SIZE +
                    (size_t)binfo->pool.large_free_bytes + b_str_tab + b_meta;
    if (b_span > b_free) {
      occupied += b_span - b_free;
    }
  }
  return occupied;
}

static size_t sk_detach_partial_segs(sk_pool_t* pool, sk_seg_t*** out_list) {
  size_t cap = 64;
  size_t len = 0;
  sk_seg_t** list = (sk_seg_t**)malloc(cap * sizeof(sk_seg_t*));
  if (list == NULL) {
    fprintf(stderr, "Error: out of memory detaching segments for compaction\n");
    exit(ERROR_OUT_OF_MEMORY);
  }
  for (size_t s = 0; s < SK_SMALL_SLOT_COUNT; s++) {
    pool->partial.active[s] = NULL;
    for (unsigned b = 0; b < SK_PARTIAL_BUCKETS; b++) {
      sk_seg_t* seg = pool->partial.buckets[s][b];
      pool->partial.buckets[s][b] = NULL;
      while (seg != NULL) {
        sk_seg_t* next = seg->next;
        seg->prev = NULL;
        seg->next = NULL;
        seg->in_partial = 0;
        seg->lo_thresh = seg->cap;
        seg->hi_thresh = seg->cap;
        if (len == cap) {
          cap *= 2;
          sk_seg_t** nl = (sk_seg_t**)realloc(list, cap * sizeof(sk_seg_t*));
          if (nl == NULL) {
            free(list);
            fprintf(stderr,
                    "Error: out of memory growing compaction segment list\n");
            exit(ERROR_OUT_OF_MEMORY);
          }
          list = nl;
        }
        list[len++] = seg;
        seg = next;
      }
    }
  }
  *out_list = list;
  return len;
}

static void sk_reattach_surviving_partials(sk_pool_t* pool, sk_seg_t** list,
                                           size_t len) {
  for (size_t i = 0; i < len; i++) {
    sk_seg_t* seg = list[i];
    if (seg->live_count > 0 && !seg->in_partial) {
      size_t chunk_sz = sk_size_of_slot(seg->slot);
      if (seg->free_list != NULL || seg->bump_off + chunk_sz <= SK_SEG_SIZE) {
        sk_partial_push(&pool->partial, seg->slot,
                        sk_seg_bucket(seg->live_count, seg->cap), seg);
      }
    }
  }
  free(list);
}

// Compact `ginfo->contexts` into fresh dense 64 KiB segments when reclaimable
// partial-segment fragmentation would drop occupied segment bytes below
// `threshold * occupied_bytes` (or unconditionally when `threshold >= 1.0`),
// reclaiming emptied segments via `FALLOC_FL_PUNCH_HOLE` / `MADV_DONTNEED`.
// `sync` controls whether `sk_commit` synchronously flushes with `MS_SYNC`
// (pass 0 for non-sync pipelines such as `SKStore.runPipeline` to avoid
// multi-second `msync` stalls on incremental CLI builds).
// Returns 1 if compacted, else 0.
SkipInt SKIP_palloc_compact_if_needed_sync(double threshold, uint32_t sync) {
  if (ginfo == NULL) return 0;
  if (!(threshold > 0.0)) return 0;  // rejects <= 0 and NaN
  int acquired = 0;
  if (!sk_thread_has_lock) {
    sk_global_lock();
    acquired = 1;
  }
  void* old_root = ginfo->contexts;
  // Bail out if there is no root or if another reader/transaction holds a
  // borrowed reference (cloning while refcount > 1 would double live memory
  // without freeing old segments).
  if (old_root == NULL || sk_is_static(old_root) ||
      sk_get_ref_count(old_root) != 1) {
    if (acquired) sk_global_unlock();
    return 0;
  }
  size_t g_reclaim = sk_pool_reclaimable_segs(&ginfo->pool);
  size_t b_reclaim = binfo != NULL ? sk_pool_reclaimable_segs(&binfo->pool) : 0;
  if (g_reclaim < (size_t)ginfo->pool.compact_unreclaimable_segs) {
    ginfo->pool.compact_unreclaimable_segs = (uint64_t)g_reclaim;
  }
  if (binfo != NULL &&
      b_reclaim < (size_t)binfo->pool.compact_unreclaimable_segs) {
    binfo->pool.compact_unreclaimable_segs = (uint64_t)b_reclaim;
  }
  if (threshold < 1.0) {
    size_t net_reclaimable_segs =
        (g_reclaim - (size_t)ginfo->pool.compact_unreclaimable_segs) +
        (binfo != NULL
             ? (b_reclaim - (size_t)binfo->pool.compact_unreclaimable_segs)
             : 0);
    size_t occupied = sk_palloc_occupied_bytes();
    if (net_reclaimable_segs == 0 || occupied == 0) {
      if (acquired) sk_global_unlock();
      return 0;
    }
    size_t reclaimable_bytes = net_reclaimable_segs * SK_SEG_SIZE;
    size_t after_bytes =
        occupied > reclaimable_bytes ? (occupied - reclaimable_bytes) : 0;
    if ((double)after_bytes / (double)occupied >= threshold) {
      if (acquired) sk_global_unlock();
      return 0;
    }
  }

  sk_seg_t** g_saved = NULL;
  size_t g_saved_len = sk_detach_partial_segs(&ginfo->pool, &g_saved);
  sk_seg_t** b_saved = NULL;
  size_t b_saved_len =
      binfo != NULL ? sk_detach_partial_segs(&binfo->pool, &b_saved) : 0;

#if defined(SKIP64) && !defined(__wasm__)
  void* new_root =
      sk_compact_clone_graph_parallel(old_root, sk_compact_resolve_workers());
#else
  void* new_root = sk_compact_clone_graph(old_root);
#endif
  sk_commit((Contexts)new_root, sync);
  sk_free_root(old_root);

  sk_reattach_surviving_partials(&ginfo->pool, g_saved, g_saved_len);
  if (binfo != NULL) {
    sk_reattach_surviving_partials(&binfo->pool, b_saved, b_saved_len);
  }
  // Persist per-pool partial-segment fragmentation that compaction could not
  // shrink (e.g. deduplicated strings in `binfo` or pinned objects in `ginfo`)
  // in the mapped pool headers so fresh CLI processes do not re-trigger
  // fruitless compactions on every subsequent `--data` run.
  ginfo->pool.compact_unreclaimable_segs =
      (uint64_t)sk_pool_reclaimable_segs(&ginfo->pool);
  if (binfo != NULL) {
    binfo->pool.compact_unreclaimable_segs =
        (uint64_t)sk_pool_reclaimable_segs(&binfo->pool);
  }
  if (acquired) sk_global_unlock();
  return 1;
}

SkipInt SKIP_palloc_compact_if_needed(double threshold) {
  return SKIP_palloc_compact_if_needed_sync(threshold, 1);
}
