#include <stdbool.h>

#include "runtime.h"
#include "xoroshiro128plus.h"

void* exn = (void*)0;

__attribute__((noreturn)) void SKIP_throw(void* exc) {
  exn = exc;
  SKIP_gc_set_exn_root(exc);
  __builtin_wasm_throw(0, exc);
}

__attribute__((noreturn)) void SKIP_rethrow(void* exc) {
  exn = exc;
  SKIP_gc_set_exn_root(exc);
  __builtin_wasm_throw(0, exc);
}

void SKIP_saveExn(void* exc) {
  exn = exc;
  SKIP_gc_set_exn_root(exc);
}

void SKIP_replaceExn(void* exc) {
  exn = exc;
  SKIP_gc_set_exn_root(exc);
}

void SKIP_replaceExnWithOld(void* old_exc, void* new_exc) {
  (void)old_exc;
  exn = new_exc;
  SKIP_gc_set_exn_root(new_exc);
}

void* SKIP_getExn() {
  return exn;
}

void SKIP_clearExn(void) {
  exn = (void*)0;
  SKIP_gc_set_exn_root((void*)0);
}

int32_t SKIP_backtrace_capture(int32_t skip_frames) {
  (void)skip_frames;
  return 0;
}

int32_t SKIP_backtrace_load_exception(void* exc) {
  (void)exc;
  return -1;
}

int64_t SKIP_backtrace_get_pc(int32_t idx) {
  (void)idx;
  return 0;
}

int32_t SKIP_backtrace_is_truncated(void) {
  return 0;
}

void SKIP_backtrace_sym_reset(void) {}

void SKIP_backtrace_sym_push_pc(int64_t pc) {
  (void)pc;
}

int32_t SKIP_backtrace_sym_run(int32_t full) {
  (void)full;
  return 0;
}

int64_t SKIP_backtrace_sym_address(int32_t idx) {
  (void)idx;
  return 0;
}

char* SKIP_backtrace_sym_symbol(int32_t idx) {
  (void)idx;
  return sk_string_create("", 0);
}

char* SKIP_backtrace_sym_file(int32_t idx) {
  (void)idx;
  return sk_string_create("", 0);
}

int32_t SKIP_backtrace_sym_line(int32_t idx) {
  (void)idx;
  return 0;
}

int32_t SKIP_backtrace_sym_inlined(int32_t idx) {
  (void)idx;
  return 0;
}

char* SKIP_backtrace_wasm_raw(void* exc) {
  (void)exc;
  return sk_string_create("", 0);
}

char* end_of_static;
extern unsigned char* bump_pointer;
unsigned char* real_heap_end;
unsigned char* heap_end;
extern SKIP_gc_type_t* epointer_ty;

void reset_heap_end() {
  heap_end = real_heap_end;
}

#ifdef __wasm__
extern void sk_memory_set_grow_hook(void (*hook)(uintptr_t));

static void sk32_on_memory_grow(uintptr_t new_limit) {
  real_heap_end = (unsigned char*)new_limit;
  heap_end = real_heap_end;
}
#endif

unsigned char* decr_heap_end(size_t size) {
  heap_end -= size;
  return heap_end;
}

#ifdef __wasm__
static inline uintptr_t sk32_wasm_pages_limit(size_t pages) {
  if (pages >= 65536U) return UINTPTR_MAX;
  return (uintptr_t)pages * 65536U;
}

static inline size_t sk32_wasm_bytes_to_pages(uintptr_t bytes) {
  if (bytes == 0) return 0;
  return (size_t)(((bytes - 1U) / 65536U) + 1U);
}

void SKIP_reanchor_heap_end() {
  size_t cur_pages = __builtin_wasm_memory_size(0);
  uintptr_t wasm_end = sk32_wasm_pages_limit(cur_pages);
  if ((uintptr_t)bump_pointer > wasm_end) {
    uintptr_t need_bytes = (uintptr_t)bump_pointer - wasm_end;
    size_t need_pages = sk32_wasm_bytes_to_pages(need_bytes);
    if (cur_pages >= 65535U || need_pages > 65535U - cur_pages ||
        __builtin_wasm_memory_grow(0, need_pages) == (size_t)-1) {
      SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
    }
    wasm_end = sk32_wasm_pages_limit(__builtin_wasm_memory_size(0));
  }
  real_heap_end = (unsigned char*)wasm_end;
  heap_end = real_heap_end;
  sk_memory_set_grow_hook(sk32_on_memory_grow);
}
#endif

void SKIP_skstore_init(uint32_t size) {
#ifdef __wasm__
  // On Wasm32, always anchor `real_heap_end` to the actual linear memory end so
  // `sk32_try_wasm_grow` (which requires `limit == wasm_end` to avoid growing
  // while a top-of-heap obstack is active) remains enabled regardless of the
  // `size` hint passed by the host.
  (void)size;
  real_heap_end =
      (unsigned char*)sk32_wasm_pages_limit(__builtin_wasm_memory_size(0));
  heap_end = real_heap_end;
  sk_memory_set_grow_hook(sk32_on_memory_grow);
#else
  real_heap_end = bump_pointer + size;
  heap_end = real_heap_end;
#endif
  end_of_static = (char*)bump_pointer;
  char* obj = sk_get_external_pointer();
  epointer_ty = get_gc_type(obj);
}

void SKIP_destroy_Obstack(void*);

void SKIP_skstore_end_of_init() {
  if ((char*)bump_pointer != (char*)0) {
    SKIP_destroy_Obstack((char*)0);
  }
}

int sk_is_static(void* ptr) {
  return (char*)ptr < end_of_static;
}

void SKIP_register_type_catalog(const sk_runtime_type_desc_t* entries,
                                size_t count) {
  (void)entries;
  (void)count;
}

uint32_t sk_get_persisted_type_count(void) {
  return 0;
}

const sk_persisted_type_desc_t* sk_get_persisted_type_entries(void) {
  return NULL;
}

const SKIP_gc_type_t* sk_get_persisted_type_gctype(
    const sk_persisted_type_desc_t* desc) {
  (void)desc;
  return NULL;
}

int sk_vtable_arena_active(void) {
  return 0;
}

void** sk_vtable_to_arena(void** vtable) {
  return vtable;
}

int sk_is_vtable_arena_ptr(const void* ptr) {
  (void)ptr;
  return 0;
}

void sk_track_external_pointer_interned(void) {}

void sk_track_external_pointer_freed(void) {}

int sk_singleton_lookup(void* rodata_obj, void** out_canon, uint32_t* out_idx) {
  (void)rodata_obj;
  (void)out_canon;
  (void)out_idx;
  return 0;
}

void sk_singleton_store(uint32_t idx, void* canon) {
  (void)idx;
  (void)canon;
}

int sk_is_cross_binary_reload(void) {
  return 0;
}

char* sk_new_named_const(char* cst, uint64_t name_hash_lo,
                         uint64_t name_hash_hi) {
  (void)name_hash_lo;
  (void)name_hash_hi;
  return sk_new_const(cst);
}

void sk_staging() {}

void sk_commit(char* new_root, uint32_t /* sync */) {
  sk_contexts_set_unsafe(new_root);
}

char* SKIP_read_file(char* /* filename_obj */) {
  SKIP_throw_cruntime(ERROR_NOT_IMPLEMENTED);
  return (void*)0;
}

int64_t SKIP_get_mtime_ns(char* /* path */) {
  return 0;
}

void* contexts;

void sk_global_lock() {}

void sk_global_unlock() {}

uint32_t SKIP_has_context(Fork fork) {
  return (uint32_t)(contexts != NULL ? SKIP_has_fork_context(contexts, fork)
                                     : 0);
}

Contexts SKIP_contexts_get_unsafe() {
  if (contexts != NULL) {
    sk_incr_ref_count(contexts);
  }
  return contexts;
}

Contexts SKIP_contexts_get() {
  return SKIP_contexts_get_unsafe();
}

void sk_contexts_set(Contexts obj) {
  contexts = obj;
}

void sk_contexts_set_unsafe(Contexts obj) {
  contexts = obj;
}

// Allocate a strictly increasing symbol ID that is strictly greater than
// `largerThan` (matching `palloc.c`'s contract for callers such as
// `Time::next`, `ReadFilter` IDs, and SQL primary keys/versions).
SkipInt SKIP_genSym(SkipInt largerThan) {
  static SkipInt gid = 1;

  if (largerThan > 1024ULL * 1024ULL * 1024ULL) {
    SKIP_throw_cruntime(2);
  }

  if (largerThan >= gid) {
    gid = largerThan + 1;
  }

  return gid++;
}

char* sk_new_const(char* cst) {
  return SKIP_intern_shared(cst);
}

void* SKIP_intern_const(void* obj, void** slot) {
  (void)slot;
  return sk_new_const((char*)obj);
}

void* SKIP_intern_named_const_slot(void* obj, void** slot,
                                   uint64_t name_hash_lo,
                                   uint64_t name_hash_hi) {
  (void)slot;
  return SKIP_intern_named_const(obj, name_hash_lo, name_hash_hi);
}

void SKIP_register_const_slot(void** slot) {
  (void)slot;
}

uint32_t SKIP_is_nofile_mode(void) {
  return 1;
}

char* SKIP_persistent_heap_path(void) {
  return sk_string_create("", 0);
}

void SKIP_open_persistent_heap(char* path_obj, uint32_t is_create,
                               int64_t capacity) {
  (void)path_obj;
  (void)is_create;
  (void)capacity;
  SKIP_throw_cruntime(ERROR_NOT_IMPLEMENTED);
}

void SKIP_ensure_no_aslr(void) {}

void SKIP_throw_EndOfFile();

int64_t SKIP_posix_isatty(int64_t /* fd */) {
  return 0;
}

void* SKIP_exec(char* /* cmd */) {
  // Not implemented
  return NULL;
}

void SKIP_write_to_proc(void* /* proc */, char* /* str */) {
  // Not implemented.
}

void SKIP_wait_for_proc(void* /* proc */) {
  // Not implemented
}

void sk_check_has_lock() {
  // always true in wasm mode.
}

void SKIP_print_persistent_size() {
  // Not implemented
}

void SKIP_palloc_stats_begin(void) {
  // Not implemented
}

void SKIP_palloc_stats_walk(void* /* root */, char* /* label */) {
  // Not implemented
}

void SKIP_palloc_stats_end(void) {
  // Not implemented
}

// Persistent string interning table for Wasm32 (lives in noscan segments).
static char** sk32_str_tab = NULL;
static size_t sk32_str_tab_cap = 0;
static size_t sk32_str_tab_len = 0;

static size_t sk32_str_tab_hash(uint32_t hash, uint32_t size) {
  return (size_t)hash ^ ((size_t)size * 2654435761u);
}

static void sk32_str_tab_grow(void) {
  size_t old_cap = sk32_str_tab_cap;
  char** old_tab = sk32_str_tab;
  size_t new_cap = old_cap == 0 ? 4096u : old_cap * 2;
  char** new_tab = (char**)sk_palloc_noscan(new_cap * sizeof(char*));
  memset(new_tab, 0, new_cap * sizeof(char*));
  size_t mask = new_cap - 1;
  if (old_tab != NULL) {
    for (size_t i = 0; i < old_cap; i++) {
      char* entry = old_tab[i];
      if (entry == NULL) continue;
      sk_string_t* es = get_sk_string(entry);
      size_t idx = sk32_str_tab_hash(es->hash, es->size) & mask;
      while (new_tab[idx] != NULL) idx = (idx + 1) & mask;
      new_tab[idx] = entry;
    }
  }
  sk_persistent_write((char*)new_tab, new_cap * sizeof(char*));
  sk32_str_tab = new_tab;
  sk32_str_tab_cap = new_cap;
  if (old_tab != NULL) {
    sk_pfree_size(old_tab, old_cap * sizeof(char*));
  }
}

char* sk_intern_string_palloc(char* obj) {
  sk_string_t* s = get_sk_string(obj);
  uint32_t hash = s->hash;
  uint32_t size = s->size;

  if (sk32_str_tab == NULL ||
      (sk32_str_tab_len + 1) * 10 >= sk32_str_tab_cap * 7) {
    sk32_str_tab_grow();
  }
  size_t mask = sk32_str_tab_cap - 1;
  size_t idx = sk32_str_tab_hash(hash, size) & mask;
  while (sk32_str_tab[idx] != NULL) {
    char* entry = sk32_str_tab[idx];
    sk_string_t* es = get_sk_string(entry);
    if (es->hash == hash && es->size == size &&
        (size == 0 || memcmp(entry, obj, size) == 0)) {
      sk_incr_ref_count(entry);
      return entry;
    }
    idx = (idx + 1) & mask;
  }

  size_t memsize = (size_t)size + 1 + sk_string_header_size;
  char* mem = (char*)sk_palloc_noscan(memsize + sizeof(uintptr_t));
  *(uintptr_t*)mem = 1;
  mem += sizeof(uintptr_t);
  memcpy(mem, obj - sk_string_header_size, memsize);
  char* res = mem + sk_string_header_size;
  sk_persistent_write(res - sk_string_header_size - sizeof(uintptr_t),
                      memsize + sizeof(uintptr_t));
  sk32_str_tab[idx] = res;
  sk_persistent_write((char*)&sk32_str_tab[idx], sizeof(char*));
  sk32_str_tab_len++;
  return res;
}

void sk_unintern_string(char* obj) {
  if (sk32_str_tab == NULL) return;
  sk_string_t* s = get_sk_string(obj);
  size_t mask = sk32_str_tab_cap - 1;
  size_t idx = sk32_str_tab_hash(s->hash, s->size) & mask;
  while (sk32_str_tab[idx] != NULL) {
    if (sk32_str_tab[idx] == obj) {
      size_t hole = idx;
      size_t next = (hole + 1) & mask;
      while (sk32_str_tab[next] != NULL) {
        char* cand = sk32_str_tab[next];
        sk_string_t* cs = get_sk_string(cand);
        size_t home = sk32_str_tab_hash(cs->hash, cs->size) & mask;
        if ((hole < next && (home <= hole || home > next)) ||
            (hole > next && (home <= hole && home > next))) {
          sk32_str_tab[hole] = cand;
          sk_persistent_write((char*)&sk32_str_tab[hole], sizeof(char*));
          hole = next;
        }
        next = (next + 1) & mask;
      }
      sk32_str_tab[hole] = NULL;
      sk_persistent_write((char*)&sk32_str_tab[hole], sizeof(char*));
      sk32_str_tab_len--;
      return;
    }
    idx = (idx + 1) & mask;
  }
}

uint32_t SKIP_get_persistent_size() {
  return (uint32_t)bump_pointer;
}

extern unsigned long total_size;

SkipInt SKIP_get_persistent_live_bytes(void) {
  return (SkipInt)total_size;
}

SkipInt SKIP_get_persistent_mapped_bytes(void) {
  return (SkipInt)SKIP_get_persistent_size();
}

SkipInt SKIP_get_persistent_punched_bytes(void) {
  return 0;
}

void SKIP_palloc_register_pinned_types(void* mutex_sample, void* cond_sample) {
  (void)mutex_sample;
  (void)cond_sample;
}

SkipInt SKIP_palloc_compact_if_needed(double threshold) {
  (void)threshold;
  return 0;
}

SkipInt SKIP_palloc_compact_if_needed_sync(double threshold, uint32_t sync) {
  (void)threshold;
  (void)sync;
  return 0;
}

void SKIP_time() {
  // Not implemented
}

uint32_t SKIP_js_time_ms_lo();
uint32_t SKIP_js_time_ms_hi();

uint64_t SKIP_time_ms() {
  uint32_t lo = SKIP_js_time_ms_lo();
  uint32_t hi = SKIP_js_time_ms_hi();
  return (((uint64_t)hi) << 32) | ((uint64_t)lo);
}

uint64_t SKIP_time_ns() {
  // No nanosecond precision on 32-bit/WASM; fall back to milliseconds * 1e6.
  return SKIP_time_ms() * 1000000;
}

void SKIP_sleep_ms(uint64_t ms) {
  // Not implemented on 32-bit/WASM.
  (void)ms;
}

void SKIP_flush_stdout() {
  // Not implemented
}

int32_t SKIP_notify(char* /* filename_obj */, int32_t /* tick */) {
  // Not implemented
  return 0;
}

uint32_t SKIP_js_get_entropy();

void SKIP_random_init() {
  uint32_t lo = SKIP_js_get_entropy();
  uint32_t hi = SKIP_js_get_entropy();
  uint64_t seed = (((uint64_t)hi) << 32) | ((uint64_t)lo);
  xoroshiro128plus_init(seed);
}

uint64_t SKIP_random_next() {
  return xoroshiro128plus_next();
}

__attribute__((noreturn)) void SKIP_exit(uint64_t code) {
  SKIP_throw_cruntime((int32_t)code);
}

void* SKIP_freeze_lock(void* x) {
  return x;
}

void* SKIP_unfreeze_lock(void* x) {
  return x;
}

void* SKIP_freeze_cond(void* x) {
  return x;
}

void* SKIP_unfreeze_cond(void* x) {
  return x;
}

void SKIP_mutex_init(void* /* lock */) {}

void SKIP_mutex_lock(void* /* lock */) {}

void SKIP_mutex_unlock(void* /* lock */) {}

void SKIP_cond_init(void* /* cond */) {}

void SKIP_cond_wait(void* /* x */, void* /* y */) {}

int32_t SKIP_cond_timedwait(void* /* x */, void* /* y */, uint32_t /* secs */) {
  return 0;
}

int32_t SKIP_cond_broadcast(void* /* c */) {
  return 0;
}

int SKIP_stdin_has_data() {
  return 1;
}

void SKIP_unix_die_on_EOF() {}

int32_t SKIP_js_open_flags(bool read, bool write, bool append, bool truncate,
                           bool create, bool create_new);

int64_t SKIP_posix_open_flags(int64_t read, int64_t write, int64_t append,
                              int64_t truncate, int64_t create,
                              int64_t create_new) {
  return SKIP_js_open_flags((bool)read, (bool)write, (bool)append,
                            (bool)truncate, (bool)create, (bool)create_new);
}

int32_t SKIP_js_open(char* path, int32_t oflag, int32_t mode);

int64_t SKIP_posix_open(char* path, int64_t oflag, int64_t mode) {
  return (int64_t)SKIP_js_open(path, (int32_t)oflag, (int32_t)mode);
}

void SKIP_js_close(int32_t fd);

void SKIP_posix_close(int64_t fd) {
  SKIP_js_close((int32_t)fd);
}

int64_t SKIP_posix_file_lock_acquire(char* path, int64_t blocking) {
  (void)path;
  (void)blocking;
  return 0;
}

void SKIP_posix_file_lock_release(int64_t fd) {
  (void)fd;
}

int64_t SKIP_posix_tcp_listen(char* host, int64_t port, int64_t backlog) {
  (void)host;
  (void)port;
  (void)backlog;
  return -38; /* -ENOSYS */
}

int64_t SKIP_posix_tcp_local_port(int64_t fd) {
  (void)fd;
  return -38; /* -ENOSYS */
}

int64_t SKIP_posix_tcp_accept(int64_t server_fd) {
  (void)server_fd;
  return -38; /* -ENOSYS */
}

int64_t SKIP_posix_tcp_connect(char* host, int64_t port) {
  (void)host;
  (void)port;
  return -38; /* -ENOSYS */
}

int64_t SKIP_posix_udp_bind(char* host, int64_t port) {
  (void)host;
  (void)port;
  return -38; /* -ENOSYS */
}

int64_t SKIP_posix_udp_sendto(int64_t fd, char* host, int64_t port, char* buf,
                              int64_t len) {
  (void)fd;
  (void)host;
  (void)port;
  (void)buf;
  (void)len;
  return -38; /* -ENOSYS */
}

int64_t SKIP_posix_udp_recvfrom(int64_t fd, char* buf, int64_t cap,
                                char* peer_host_buf, int64_t peer_host_cap,
                                int64_t* peer_meta_out) {
  (void)fd;
  (void)buf;
  (void)cap;
  (void)peer_host_buf;
  (void)peer_host_cap;
  (void)peer_meta_out;
  return -38; /* -ENOSYS */
}

void SKIP_posix_quick_exit(int64_t code) {
  SKIP_exit(code);
}

int64_t SKIP_posix_reap_child(int64_t pid, int64_t nohang,
                              int64_t* status_out) {
  (void)pid;
  (void)nohang;
  (void)status_out;
  return -38; /* -ENOSYS */
}

int64_t SKIP_posix_set_nonblocking(int64_t fd, int64_t nonblocking) {
  (void)fd;
  (void)nonblocking;
  return -38; /* -ENOSYS */
}

uint32_t SKIP_js_write(uint32_t fd, char* buf, uint32_t len);

int64_t SKIP_posix_write(int64_t fd, char* buf, int64_t len) {
  return (int64_t)SKIP_js_write((uint32_t)fd, buf, (uint32_t)len);
}

int32_t SKIP_js_read(uint32_t fd, char* buf, uint32_t len);

int64_t SKIP_posix_read(int64_t fd, char* buf, int64_t len) {
  return (int64_t)SKIP_js_read((uint32_t)fd, buf, (uint32_t)len);
}

int32_t SKIP_js_get_argc();

int64_t SKIP_getArgc() {
  return (int64_t)SKIP_js_get_argc();
}

char* SKIP_js_get_argn(int32_t n);

char* SKIP_getArgN(int64_t n) {
  return SKIP_js_get_argn((int32_t)n);
}

uint32_t SKIP_js_get_envc();

int64_t SKIP_get_envc() {
  return (int64_t)SKIP_js_get_envc();
}

char* SKIP_js_get_envn(uint32_t n);

char* SKIP_get_envN(int64_t n) {
  return SKIP_js_get_envn((uint32_t)n);
}

char* SKIP_js_pipe();

char* SKIP_posix_pipe() {
  return SKIP_js_pipe();
}

char* SKIP_posix_pipe_cloexec() {
  // Wasm has no native descriptor inheritance. Keep the existing pipe bridge.
  return SKIP_posix_pipe();
}

uint32_t SKIP_js_fork();

int64_t SKIP_posix_fork() {
  return (int64_t)SKIP_js_fork();
}

void SKIP_js_dup2(uint32_t oldfd, uint32_t newfd);

void SKIP_posix_dup2(int64_t oldfd, int64_t newfd) {
  SKIP_js_dup2((uint32_t)oldfd, (uint32_t)newfd);
}

void SKIP_js_execvp(char* args_obj);

void SKIP_posix_execvp(char* args_obj) {
  SKIP_js_execvp(args_obj);
}

// Serial counterpart of the native threaded SKStore batch evaluator.
void* sk_parallel_map_evaluate(void*, int64_t, int64_t);
void* SKIP_skstore_parallel_map(void* job, int64_t count, int64_t workers,
                                _Bool retain_arenas) {
  (void)workers;
  (void)retain_arenas;
  return sk_parallel_map_evaluate(job, 0, count);
}
int64_t SKIP_parallel_map_worker_id(void) {
  return 0;
}
_Bool SKIP_parallel_map_native(void) {
  return 0;
}

// 128-bit integer compiler-rt helpers for wasm32 (built with -nostdlibinc and
// linked without libclang_rt.builtins). LLVM lowers `mul`, `sdiv`, `udiv`,
// `srem`, `urem`, and variable shifts on `i128` to calls to these symbols on
// wasm32. Marked `weak` so linking alongside libclang_rt.builtins does not
// cause duplicate symbols, and `used` so LLVM LTO does not dead-strip them
// before llc codegen introduces the libcalls.
typedef __int128 ti_int;
typedef unsigned __int128 tu_int;

static uint64_t skip_u128_lo(tu_int x) {
  return (uint64_t)x;
}
static uint64_t skip_u128_hi(tu_int x) {
  return (uint64_t)(x >> 64);
}
static tu_int skip_make_u128(uint64_t lo, uint64_t hi) {
  return ((tu_int)hi << 64) | lo;
}

__attribute__((weak, used)) tu_int __multi3(tu_int a, tu_int b) {
  uint64_t a_lo = skip_u128_lo(a);
  uint64_t a_hi = skip_u128_hi(a);
  uint64_t b_lo = skip_u128_lo(b);
  uint64_t b_hi = skip_u128_hi(b);

  uint64_t a0 = a_lo & 0xFFFFFFFFULL;
  uint64_t a1 = a_lo >> 32;
  uint64_t b0 = b_lo & 0xFFFFFFFFULL;
  uint64_t b1 = b_lo >> 32;

  uint64_t p00 = a0 * b0;
  uint64_t p01 = a0 * b1;
  uint64_t p10 = a1 * b0;
  uint64_t p11 = a1 * b1;

  uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
  uint64_t lo = (p00 & 0xFFFFFFFFULL) | (mid << 32);
  uint64_t hi =
      p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) + a_lo * b_hi + a_hi * b_lo;
  return skip_make_u128(lo, hi);
}

__attribute__((weak, used)) tu_int __ashlti3(tu_int a, int32_t b) {
  uint32_t s = (uint32_t)b & 127U;
  if (s == 0) {
    return a;
  }
  uint64_t lo = skip_u128_lo(a);
  uint64_t hi = skip_u128_hi(a);
  if (s >= 64) {
    return skip_make_u128(0, lo << (s - 64));
  }
  return skip_make_u128(lo << s, (hi << s) | (lo >> (64 - s)));
}

__attribute__((weak, used)) tu_int __lshrti3(tu_int a, int32_t b) {
  uint32_t s = (uint32_t)b & 127U;
  if (s == 0) {
    return a;
  }
  uint64_t lo = skip_u128_lo(a);
  uint64_t hi = skip_u128_hi(a);
  if (s >= 64) {
    return skip_make_u128(hi >> (s - 64), 0);
  }
  return skip_make_u128((lo >> s) | (hi << (64 - s)), hi >> s);
}

__attribute__((weak, used)) ti_int __ashrti3(ti_int a, int32_t b) {
  uint32_t s = (uint32_t)b & 127U;
  if (s == 0) {
    return a;
  }
  uint64_t lo = skip_u128_lo((tu_int)a);
  int64_t hi = (int64_t)skip_u128_hi((tu_int)a);
  if (s >= 64) {
    return (ti_int)skip_make_u128((uint64_t)(hi >> (s - 64)),
                                  (uint64_t)(hi >> 63));
  }
  return (ti_int)skip_make_u128((lo >> s) | ((uint64_t)hi << (64 - s)),
                                (uint64_t)(hi >> s));
}

static tu_int skip_udivmodti4(tu_int a, tu_int b, tu_int* rem) {
  if (b == 0) {
    __builtin_trap();
  }
  if (b > a) {
    if (rem) {
      *rem = a;
    }
    return 0;
  }
  uint64_t a_hi = skip_u128_hi(a);
  uint64_t b_hi = skip_u128_hi(b);
  uint64_t a_lo = skip_u128_lo(a);
  uint64_t b_lo = skip_u128_lo(b);
  if (b_hi == 0 && a_hi == 0) {
    if (rem) {
      *rem = (tu_int)(a_lo % b_lo);
    }
    return (tu_int)(a_lo / b_lo);
  }
  int lz_a =
      a_hi ? __builtin_clzll(a_hi) : (64 + (a_lo ? __builtin_clzll(a_lo) : 64));
  int lz_b =
      b_hi ? __builtin_clzll(b_hi) : (64 + (b_lo ? __builtin_clzll(b_lo) : 64));
  int shift = lz_b - lz_a;
  tu_int q = 0;
  tu_int r = a;
  tu_int d = __ashlti3(b, shift);
  for (int i = shift; i >= 0; --i) {
    q = q << 1;
    if (r >= d) {
      r -= d;
      q |= 1;
    }
    d = d >> 1;
  }
  if (rem) {
    *rem = r;
  }
  return q;
}

__attribute__((weak, used)) tu_int __udivti3(tu_int a, tu_int b) {
  return skip_udivmodti4(a, b, (tu_int*)0);
}

__attribute__((weak, used)) tu_int __umodti3(tu_int a, tu_int b) {
  tu_int r = 0;
  skip_udivmodti4(a, b, &r);
  return r;
}

__attribute__((weak, used)) ti_int __divti3(ti_int a, ti_int b) {
  int neg_a = a < 0;
  int neg_b = b < 0;
  tu_int ua = neg_a ? -(tu_int)a : (tu_int)a;
  tu_int ub = neg_b ? -(tu_int)b : (tu_int)b;
  tu_int q = skip_udivmodti4(ua, ub, (tu_int*)0);
  return (neg_a != neg_b) ? (ti_int)(-q) : (ti_int)q;
}

__attribute__((weak, used)) ti_int __modti3(ti_int a, ti_int b) {
  int neg_a = a < 0;
  int neg_b = b < 0;
  tu_int ua = neg_a ? -(tu_int)a : (tu_int)a;
  tu_int ub = neg_b ? -(tu_int)b : (tu_int)b;
  tu_int r = 0;
  skip_udivmodti4(ua, ub, &r);
  return neg_a ? (ti_int)(-r) : (ti_int)r;
}

int sk_fs_trace_is_active(void) {
  return 0;
}

void sk_fs_trace_record(const char* path, int is_dir) {
  (void)path;
  (void)is_dir;
}

void sk_fs_trace_record_created(const char* path) {
  (void)path;
}

void SKIP_fs_trace_begin(void) {}

char* SKIP_fs_trace_end(void) {
  return sk_string_create("", 0);
}
