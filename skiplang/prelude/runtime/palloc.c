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
#else
#define BOTTOM_ADDR ((void*)0x0000001000000000)
#define BLOBS_BOTTOM_ADDR ((void*)0x0000010000000000)
#endif
#define BLOBS_INITIAL_CAPACITY (1024L * 1024L * 4L)
#define FTABLE_SIZE 512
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
size_t* pconsts_len = NULL;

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

void sk_check_has_lock() {
  if ((ginfo->fileName != NULL) && !sk_thread_has_lock) {
    fprintf(stderr, "INTERNAL ERROR: unsafe operation\n");
    SKIP_throw_cruntime(ERROR_INTERNAL_LOCK);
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
static pthread_mutex_t sk_global_thread_lock = PTHREAD_MUTEX_INITIALIZER;

static int sk_flock(int fd, int operation);

// The mutex in the mapping is unused on macOS.
void sk_global_lock_init() {}

static void sk_global_lock_open(const char* fileName) {
  size_t length = strlen(fileName);
  char* lockName = malloc(length + sizeof(".lock"));
  if (lockName == NULL) {
    perror("malloc");
    exit(ERROR_LOCKING);
  }
  memcpy(lockName, fileName, length);
  memcpy(lockName + length, ".lock", sizeof(".lock"));
  sk_global_lock_fd = open(lockName, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (sk_global_lock_fd == -1) {
    perror("ERROR: could not open persistent lock file");
    exit(ERROR_LOCKING);
  }
  free(lockName);
}

void sk_global_lock() {
  if (ginfo->fileName == NULL) {
    return;
  }

  if (pthread_mutex_lock(&sk_global_thread_lock) != 0 ||
      sk_flock(sk_global_lock_fd, LOCK_EX) != 0) {
    perror("Internal error: locking failed");
    exit(ERROR_LOCKING);
  }
  sk_is_locked = 1;
  sk_thread_has_lock = 1;
}

void sk_global_unlock() {
  if (ginfo->fileName == NULL) {
    return;
  }

  sk_is_locked = 0;
  sk_thread_has_lock = 0;
  if (sk_flock(sk_global_lock_fd, LOCK_UN) != 0 ||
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
  if (ginfo->fileName == NULL) {
    return;
  }

  int code = pthread_mutex_lock(gmutex);

  if (code == 0) {
    sk_is_locked = 1;
    sk_thread_has_lock = 1;
    return;
  }

#ifndef __APPLE__
  if (code == EOWNERDEAD) {
    pthread_mutex_consistent(gmutex);
    sk_is_locked = 1;
    sk_thread_has_lock = 1;
    return;
  }
#endif

  perror("Internal error: locking failed");
  exit(ERROR_LOCKING);
}

void sk_global_unlock() {
  if (ginfo->fileName == NULL) {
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
// (vtables, type descriptors, closures, constants), so only that exact image
// loaded at the same base address may reopen it. The header records both the
// image's GNU build-id / Mach-O LC_UUID (#1606) and its runtime `image_base`
// so a PIC/ASLR shared library (`.so`/`.dylib`) loaded at a different address
// is rejected cleanly instead of segfaulting on stale vtable/code pointers.
#define SK_MAPPING_MAGIC 0x36504d4e504b53ULL  // "SKPNMP6" (little-endian)
#define SK_BLOBS_MAGIC 0x34424c42504b53ULL    // "SKPBLB4" (little-endian)
#define SK_BUILD_ID_MAX 64

typedef struct {
  uint64_t magic;
  file_mapping_t* bottom_addr;
  uint64_t db_nonce;
  uint64_t image_base;
  uint32_t build_id_size;
  unsigned char build_id[SK_BUILD_ID_MAX];
} file_mapping_header_t;

typedef struct blob_mapping {
  uint64_t magic;
  uint64_t db_nonce;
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
  size_t pconsts_count;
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
static uint64_t sk_read_image_base(void) {
  Dl_info info;
  if (dladdr((const void*)&sk_read_image_base, &info) != 0 &&
      info.dli_fbase != NULL) {
    return (uint64_t)(uintptr_t)info.dli_fbase;
  }
  return (uint64_t)(uintptr_t)_dyld_get_image_header(0);
}

// Mach-O has no GNU build-id; ld64 always records an LC_UUID derived from the
// linked contents, which plays the same role.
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
  header->build_id_size = sk_read_build_id(header->build_id, SK_BUILD_ID_MAX);
  if (header->build_id_size == 0) {
    fprintf(stderr,
            "Error: this executable has no GNU build-id, which persistent "
            "files require (link with -Wl,--build-id)\n");
    exit(ERROR_MAPPING_VERSION);
  }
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
  uintptr_t a_end = a_start + a_len;
  uintptr_t b_end = b_start + b_len;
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
    sk_check_no_bootstrap_overlap(BLOBS_BOTTOM_ADDR, icapacity);
    bmap = (blob_mapping_t*)mmap(BLOBS_BOTTOM_ADDR, icapacity, prot,
                                 MAP_SHARED | MAP_FIXED, bfd, 0);
    if (bmap != MAP_FAILED && sk_flock(bfd, LOCK_SH) != 0) {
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
      bmeta.db_nonce != expected_nonce || raw_size <= 1 ||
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
  sk_check_no_bootstrap_overlap(bmeta.bottom_addr, map_size);
  blob_mapping_t* bmap =
      (blob_mapping_t*)mmap(bmeta.bottom_addr, map_size, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_FIXED, bfd, 0);
  if (bmap == MAP_FAILED) {
    perror("ERROR (BLOBS MAP FAILED)");
    exit(ERROR_MAPPING_FAILED);
  }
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

void sk_create_mapping(char* fileName, size_t icapacity) {
  file_mapping_t* mapping;
  file_mapping_header_t identity;
  memset(&identity, 0, sizeof(identity));
  int fd = -1;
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
      exit(ERROR_MAPPING_MEMORY);
    }
    sk_mapping_identity(&identity);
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
    if (ftruncate(fd, (off_t)initial + 1) != 0) {
      perror("ERROR: could not size persistent mapping");
      exit(ERROR_FILE_IO);
    }
    sk_check_no_bootstrap_overlap(BOTTOM_ADDR, icapacity);
    mapping = mmap(BOTTOM_ADDR, icapacity, prot, MAP_SHARED | MAP_FIXED, fd, 0);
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
  pconsts_len = &mapping->pconsts_count;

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
  ginfo->contexts = NULL;
  *gid = 1;
  *capacity = icapacity;  // the upper bound; the mapping grows up to this
  *pconsts = NULL;
  *pconsts_len = 0;

  if (ginfo->fileName != NULL) {
    sk_global_lock_init();
    // Keep fd open with a shared lock until exit. A later process can acquire
    // an exclusive lock only after all users of this mapping have exited.
    if (sk_flock(fd, LOCK_SH) != 0) {
      perror("ERROR: could not share persistent mapping lock");
      exit(ERROR_LOCKING);
    }
  }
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
  int first_user = sk_flock(fd, LOCK_EX | LOCK_NB) == 0;
  if (!first_user) {
    if (errno != EWOULDBLOCK || sk_flock(fd, LOCK_SH) != 0) {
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
      meta.header.build_id_size != identity.build_id_size ||
      memcmp(meta.header.build_id, identity.build_id, identity.build_id_size) !=
          0) {
    fprintf(stderr,
            "Error: wrong file format: %s was written by a different "
            "executable (build-id mismatch); delete it and rerun with "
            "--init\n",
            fileName);
    exit(ERROR_MAPPING_VERSION);
  }
  if (meta.header.image_base != identity.image_base) {
    fprintf(stderr,
            "Error: cannot reload %s: image load address changed "
            "(ASLR/PIC: was 0x%" PRIx64 ", now 0x%" PRIx64
            "); persistent mmap requires a fixed load address\n",
            fileName, meta.header.image_base, identity.image_base);
    exit(ERROR_MAPPING_VERSION);
  }

  off_t raw_size = lseek(fd, 0, SEEK_END);
  if (bytes != (ssize_t)sizeof(meta) || raw_size <= 1 ||
      (size_t)(raw_size - 1) < sizeof(meta)) {
    fprintf(stderr, "Error: persistent mapping file is truncated\n");
    exit(ERROR_MAPPING_MEMORY);
  }
  size_t fsize = (size_t)(raw_size - 1);
  size_t map_size = meta.capacity > fsize ? meta.capacity : fsize;
  int prot = PROT_READ | PROT_WRITE;
  sk_check_no_bootstrap_overlap(meta.header.bottom_addr, map_size);
  file_mapping_t* mapping = mmap(meta.header.bottom_addr, map_size, prot,
                                 MAP_SHARED | MAP_FIXED, fd, 0);

  if (mapping == MAP_FAILED) {
    perror("ERROR (MAP FAILED)");
    exit(ERROR_MAPPING_FAILED);
  }

  if (sk_data_fd >= 0) {
    close(sk_data_fd);
  }
  sk_data_fd = fd;

  gmutex = &mapping->gmutex;
  gmutex_attr = &mapping->gmutex_attr;
  ginfo = &mapping->ginfo_data;
  gid = &mapping->gid;
  capacity = &mapping->capacity;
  pconsts = &mapping->pconsts;
  pconsts_len = &mapping->pconsts_count;
  sk_load_blob_mapping(fileName, meta.header.db_nonce, first_user);
  if (first_user) {
    sk_global_lock_init();
    if (ginfo->end < (char*)mapping + fsize) {
      ginfo->end = (char*)mapping + fsize;
    }
    if (sk_flock(fd, LOCK_SH) != 0) {
      perror("ERROR: could not share persistent mapping lock");
      exit(ERROR_LOCKING);
    }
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

int sk_is_nofile_mode(void) {
  return (ginfo->fileName == NULL);
}

uint32_t SKIP_is_nofile_mode(void) {
  return (uint32_t)sk_is_nofile_mode();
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
  if (fileName != NULL) {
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
  if (ginfo->contexts != NULL) {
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
  char* old_head = ginfo->head;
  void* old_blobs_base = sk_anon_blobs_base;
  size_t old_blobs_size = sk_anon_blobs_size;
  char* old_blobs_start = (char*)binfo;
  char* old_blobs_head = binfo != NULL ? binfo->head : NULL;

  // Trim unused VA tails BEFORE mapping the file at fixed addresses so we
  // neither leak ~128 GiB of VA nor falsely collide with MAP_FIXED ranges.
  size_t old_kept = sk_trim_anon_tail(old_base, old_head, old_size);
  if (old_kept > 0) {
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

  if (is_create) {
    size_t cap = icapacity > 0 ? icapacity : parse_capacity(0, NULL);
    sk_create_mapping((char*)fileName, cap);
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

  sk_rebind_consts_for_persistent_heap(is_create);
}

void SKIP_open_persistent_heap(char* path_obj, uint32_t is_create,
                               int64_t capacity) {
  sk_string_check_c_safe(path_obj);
  size_t cap = capacity > 0 ? (size_t)capacity : 0;
  sk_open_persistent_heap(path_obj, is_create != 0, cap);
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
  for (size_t i = 0; i < old_cap; i++) {
    char* entry = old_tab[i];
    if (entry == NULL) continue;
    sk_string_t* es = get_sk_string(entry);
    size_t idx = sk_str_tab_hash(es->hash, es->size) & mask;
    while (new_tab[idx] != NULL) idx = (idx + 1) & mask;
    new_tab[idx] = entry;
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
  for (size_t i = 0; i < g_pstats.dedup_cap; i++) {
    sk_str_dedup_entry_t e = g_pstats.dedup[i];
    if (e.str == NULL) continue;
    size_t idx = ((size_t)e.hash ^ ((size_t)e.size * 2654435761u)) & mask;
    while (nt[idx].str != NULL) idx = (idx + 1) & mask;
    nt[idx] = e;
  }
  free(g_pstats.dedup);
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
              if (sslots[e] != NULL) {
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
                if (*sptr != NULL) {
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
                if (*sptr != NULL) {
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
    size_t b_free = (size_t)binfo->pool.free_seg_count * SK_SEG_SIZE +
                    (size_t)binfo->pool.large_free_bytes + b_str_tab;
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

  void* new_root = sk_compact_clone_graph(old_root);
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
