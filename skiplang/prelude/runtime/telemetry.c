#include "runtime.h"

#ifdef SKIP64
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#endif

#ifdef SKIP32
#define __thread
extern void SKIP_print_error_raw(char* s);
#endif

// Sink modes:
//   0 = NULL (drop without buffering)
//   1 = STDERR (write to stderr on flush / crash)
//   2 = BUFFER (retain in memory until SKIP_telemetry_drain)
//   3 = FD (SKIP64: write to configured fd; SKIP32: falls back to stderr)
#define SK_TELEM_SINK_NULL 0
#define SK_TELEM_SINK_STDERR 1
#define SK_TELEM_SINK_BUFFER 2
#define SK_TELEM_SINK_FD 3

#define SK_TELEM_LEVEL_OFF 4
#define SK_TELEM_SPAN_STACK_MAX 64
#define SK_TELEM_WORKER_STACK_MAX 16
#ifdef SKIP64
#define SK_TELEM_SPAN_DYN_MAX 4096U
#endif

#ifdef SKIP32
#define SK_TELEM_WASM_CAP 65536
#define SK_TELEM_WASM_STAGE_CAP 65536
#define SK_TELEM_WASM_HANDLES_MAX 64
static char g_wasm_buf[SK_TELEM_WASM_CAP];
static char g_wasm_worker_buf[SK_TELEM_WASM_CAP];
static char g_wasm_stage_buf[SK_TELEM_WASM_STAGE_CAP];
static size_t g_wasm_stage_used = 0;

typedef struct {
  uint64_t id;
  size_t off;
  size_t len;
  int active;
} sk_telem_wasm_handle_t;

static sk_telem_wasm_handle_t g_wasm_handles[SK_TELEM_WASM_HANDLES_MAX];
static uint64_t g_wasm_next_handle_id = 1;
#else
#define SK_TELEM_INIT_CAP 4096
#define SK_TELEM_SHRINK_CAP (64U * 1024U)
#define SK_TELEM_FLUSH_CAP (4U * 1024U * 1024U)
#define SK_TELEM_BUFFER_MAX_CAP (64U * 1024U * 1024U)
#endif

// Packed single-word configuration to avoid torn multi-field updates:
//   bit  0     : enabled (0 or 1)
//   bits 1..3  : min_level (0..4)
//   bits 4..6  : sink (0..3)
//   bit  7     : fd_valid (1 when 0 <= fd <= INT_MAX, else 0)
//   bits 32..63: (uint32_t)fd when fd_valid == 1, else 0
#define SK_TELEM_CFG_DEFAULT                                                   \
  (((uint64_t)SK_TELEM_LEVEL_OFF << 1) | ((uint64_t)SK_TELEM_SINK_NULL << 4) | \
   ((uint64_t)1 << 7) | ((uint64_t)2 << 32))

static uint64_t g_telem_cfg = SK_TELEM_CFG_DEFAULT;
static int64_t g_telem_dropped = 0;
static uint64_t g_next_event_id = 1;

typedef struct {
  int64_t enabled;
  int64_t min_level;
  int64_t sink;
  int64_t fd;  // -1 when out of range
} sk_telem_cfg_t;

static inline uint64_t sk_telem_pack_cfg(int64_t enabled, int64_t min_level,
                                         int64_t sink, int64_t fd) {
  uint64_t e = enabled ? 1ULL : 0ULL;
  uint64_t lvl = (min_level < 0) ? 0ULL
                                 : (min_level > SK_TELEM_LEVEL_OFF
                                        ? (uint64_t)SK_TELEM_LEVEL_OFF
                                        : (uint64_t)min_level);
  uint64_t s = (sink < 0 || sink > SK_TELEM_SINK_FD)
                   ? (uint64_t)SK_TELEM_SINK_NULL
                   : (uint64_t)sink;
  uint64_t fd_valid = 0ULL;
  uint64_t fd_u32 = 0ULL;
#ifdef SKIP64
  if (fd >= 0 && fd <= (int64_t)INT_MAX) {
    fd_valid = 1ULL;
    fd_u32 = (uint64_t)(uint32_t)fd;
  }
#else
  if (fd >= 0 && fd <= 2147483647LL) {
    fd_valid = 1ULL;
    fd_u32 = (uint64_t)(uint32_t)fd;
  }
#endif
  return e | (lvl << 1) | (s << 4) | (fd_valid << 7) | (fd_u32 << 32);
}

static inline sk_telem_cfg_t sk_telem_load_cfg(void) {
#ifdef SKIP64
  uint64_t raw = __atomic_load_n(&g_telem_cfg, __ATOMIC_ACQUIRE);
#else
  uint64_t raw = g_telem_cfg;
#endif
  sk_telem_cfg_t cfg;
  cfg.enabled = (int64_t)(raw & 1ULL);
  cfg.min_level = (int64_t)((raw >> 1) & 7ULL);
  cfg.sink = (int64_t)((raw >> 4) & 7ULL);
  cfg.fd = ((raw >> 7) & 1ULL) ? (int64_t)(uint32_t)(raw >> 32) : -1;
  return cfg;
}

static inline void sk_telem_store_cfg(uint64_t raw) {
#ifdef SKIP64
  __atomic_store_n(&g_telem_cfg, raw, __ATOMIC_RELEASE);
#else
  g_telem_cfg = raw;
#endif
}

typedef struct {
  uint64_t id;
  uint64_t prev_id;
  uint64_t prev_tick;
  uint64_t prev_dir_hi;
  uint64_t prev_dir_lo;
} sk_telem_span_frame_t;

typedef struct sk_telem_worker_frame {
  uint64_t active_id;
  uint64_t active_tick;
  uint64_t active_dir_hi;
  uint64_t active_dir_lo;
  size_t span_depth;
  size_t span_base;
#ifdef SKIP64
  char* buf;
  size_t len;
  size_t cap;
  size_t skipped;
  struct sk_telem_worker_frame* prev;
#else
  char* buf;
  size_t len;
  size_t cap;
#endif
} sk_telem_worker_frame_t;

typedef struct {
  uint64_t active_id;
  uint64_t active_tick;
  uint64_t active_dir_hi;
  uint64_t active_dir_lo;
  char* buf;
  size_t len;
  size_t cap;
  int64_t dropped;
  sk_telem_span_frame_t span_stack[SK_TELEM_SPAN_STACK_MAX];
  size_t span_depth;
  size_t span_base;
#ifdef SKIP64
  sk_telem_span_frame_t* span_dyn;
  size_t span_dyn_cap;
  sk_telem_worker_frame_t worker_inline[SK_TELEM_WORKER_STACK_MAX];
  size_t worker_inline_depth;
  sk_telem_worker_frame_t* saved_frame;
  size_t skipped_worker_frames;
  int dtor_registered;
#else
  sk_telem_worker_frame_t worker_stack[SK_TELEM_WORKER_STACK_MAX];
  size_t worker_depth;
  size_t worker_overflow;
#endif
} sk_telem_tls_t;

static __thread sk_telem_tls_t g_tls;

#ifdef SKIP64
static pthread_mutex_t g_telem_write_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_telem_handles_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_telem_key_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_telem_atfork_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_telem_tls_key;
static int g_telem_key_ready = 0;

typedef struct {
  uint64_t id;
  char* buf;
  size_t len;
} sk_telem_handle_entry_t;

static sk_telem_handle_entry_t* g_telem_handles = NULL;
static size_t g_telem_handles_len = 0;
static size_t g_telem_handles_cap = 0;
static uint64_t g_telem_next_handle_id = 1;

static void sk_telem_atfork_prepare(void) {
  pthread_mutex_lock(&g_telem_write_mu);
  pthread_mutex_lock(&g_telem_handles_mu);
}

static void sk_telem_atfork_parent(void) {
  pthread_mutex_unlock(&g_telem_handles_mu);
  pthread_mutex_unlock(&g_telem_write_mu);
}

static void sk_telem_atfork_child(void) {
  pthread_mutex_unlock(&g_telem_handles_mu);
  pthread_mutex_unlock(&g_telem_write_mu);
}

static void sk_telem_init_atfork(void) {
  (void)pthread_atfork(sk_telem_atfork_prepare, sk_telem_atfork_parent,
                       sk_telem_atfork_child);
}

static void sk_telem_ensure_atfork(void) {
  (void)pthread_once(&g_telem_atfork_once, sk_telem_init_atfork);
}

static void sk_telem_write_sink_ex(int64_t sink, int64_t fd, const char* data,
                                   size_t len, int trylock);

static void sk_telem_write_sink(int64_t sink, int64_t fd, const char* data,
                                size_t len) {
  sk_telem_write_sink_ex(sink, fd, data, len, 0);
}

static void sk_telem_atexit(void) {
  sk_telem_tls_t* tls = &g_tls;
  if (tls->buf == NULL || tls->len == 0 || tls->saved_frame != NULL ||
      tls->worker_inline_depth > 0) {
    return;
  }
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (cfg.sink == SK_TELEM_SINK_STDERR || cfg.sink == SK_TELEM_SINK_FD) {
    sk_telem_write_sink_ex(cfg.sink, cfg.fd, tls->buf, tls->len, 1);
    tls->len = 0;
  }
}

static void sk_telem_tls_dtor(void* arg) {
  sk_telem_tls_t* tls = (sk_telem_tls_t*)arg;
  if (tls == NULL) return;
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (tls->buf != NULL) {
    if (tls->len > 0 &&
        (cfg.sink == SK_TELEM_SINK_STDERR || cfg.sink == SK_TELEM_SINK_FD)) {
      sk_telem_write_sink(cfg.sink, cfg.fd, tls->buf, tls->len);
    }
    free(tls->buf);
    tls->buf = NULL;
    tls->len = 0;
    tls->cap = 0;
  }
  if (tls->span_dyn != NULL) {
    free(tls->span_dyn);
    tls->span_dyn = NULL;
    tls->span_dyn_cap = 0;
  }
  while (tls->saved_frame != NULL) {
    sk_telem_worker_frame_t* f = tls->saved_frame;
    tls->saved_frame = f->prev;
    if (f->buf != NULL) {
      free(f->buf);
    }
    free(f);
  }
  while (tls->worker_inline_depth > 0) {
    sk_telem_worker_frame_t* f =
        &tls->worker_inline[--tls->worker_inline_depth];
    if (f->buf != NULL) {
      free(f->buf);
      f->buf = NULL;
    }
  }
  tls->dtor_registered = 0;
}

static void sk_telem_init_key(void) {
  if (pthread_key_create(&g_telem_tls_key, sk_telem_tls_dtor) == 0) {
    g_telem_key_ready = 1;
  }
  (void)atexit(sk_telem_atexit);
}

static void sk_telem_register_dtor(sk_telem_tls_t* tls) {
  if (tls->dtor_registered) return;
  (void)pthread_once(&g_telem_key_once, sk_telem_init_key);
  if (!g_telem_key_ready) return;
  if (pthread_setspecific(g_telem_tls_key, tls) == 0) {
    tls->dtor_registered = 1;
  }
}

static int64_t sk_telem_handles_insert(char* buf, size_t len) {
  sk_telem_ensure_atfork();
  pthread_mutex_lock(&g_telem_handles_mu);
  if (g_telem_handles_len == g_telem_handles_cap) {
    size_t new_cap = g_telem_handles_cap == 0 ? 16 : g_telem_handles_cap * 2;
    if (new_cap < g_telem_handles_cap ||
        new_cap > ((size_t)-1) / sizeof(sk_telem_handle_entry_t)) {
      pthread_mutex_unlock(&g_telem_handles_mu);
      return 0;
    }
    sk_telem_handle_entry_t* grown = (sk_telem_handle_entry_t*)realloc(
        g_telem_handles, new_cap * sizeof(sk_telem_handle_entry_t));
    if (grown == NULL) {
      pthread_mutex_unlock(&g_telem_handles_mu);
      return 0;
    }
    g_telem_handles = grown;
    g_telem_handles_cap = new_cap;
  }
  uint64_t id = g_telem_next_handle_id++;
  if (id == 0) {
    id = g_telem_next_handle_id++;
  }
  g_telem_handles[g_telem_handles_len].id = id;
  g_telem_handles[g_telem_handles_len].buf = buf;
  g_telem_handles[g_telem_handles_len].len = len;
  g_telem_handles_len++;
  pthread_mutex_unlock(&g_telem_handles_mu);
  return (int64_t)id;
}

static int sk_telem_handles_take(int64_t handle, char** out_buf,
                                 size_t* out_len) {
  if (handle <= 0) return 0;
  uint64_t target = (uint64_t)handle;
  sk_telem_ensure_atfork();
  pthread_mutex_lock(&g_telem_handles_mu);
  for (size_t i = 0; i < g_telem_handles_len; i++) {
    if (g_telem_handles[i].id == target) {
      *out_buf = g_telem_handles[i].buf;
      *out_len = g_telem_handles[i].len;
      g_telem_handles_len--;
      if (i < g_telem_handles_len) {
        g_telem_handles[i] = g_telem_handles[g_telem_handles_len];
      }
      pthread_mutex_unlock(&g_telem_handles_mu);
      return 1;
    }
  }
  pthread_mutex_unlock(&g_telem_handles_mu);
  return 0;
}
#endif

static uint64_t sk_telem_next_id(void) {
#ifdef SKIP64
  return __atomic_fetch_add(&g_next_event_id, 1, __ATOMIC_RELAXED);
#else
  return g_next_event_id++;
#endif
}

static uint64_t sk_telem_now_ns(void) {
#ifdef SKIP64
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
  }
  return 0;
#else
  return 0;
#endif
}

static inline void sk_telem_record_drop(sk_telem_tls_t* tls) {
  if (tls != NULL) {
    tls->dropped++;
  }
#ifdef SKIP64
  __atomic_fetch_add(&g_telem_dropped, 1, __ATOMIC_RELAXED);
#else
  g_telem_dropped++;
#endif
}

#ifdef SKIP64
static void sk_telem_write_sink_ex(int64_t sink, int64_t fd, const char* data,
                                   size_t len, int trylock) {
  if (len == 0) return;
  if (sink == SK_TELEM_SINK_NULL || sink == SK_TELEM_SINK_BUFFER) {
    return;
  }
  int target_fd = 2;
  if (sink == SK_TELEM_SINK_FD) {
    if (fd < 0 || fd > (int64_t)INT_MAX) {
      sk_telem_record_drop(&g_tls);
      return;
    }
    target_fd = (int)fd;
  }
  sk_telem_ensure_atfork();
  if (trylock) {
    if (pthread_mutex_trylock(&g_telem_write_mu) != 0) {
      sk_telem_record_drop(&g_tls);
      return;
    }
  } else {
    pthread_mutex_lock(&g_telem_write_mu);
  }
  size_t off = 0;
  int eagain_retries = 0;
  while (off < len) {
    ssize_t w = write(target_fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      if ((errno == EAGAIN || errno == EWOULDBLOCK) && !trylock &&
          eagain_retries < 3) {
        eagain_retries++;
        struct pollfd pfd;
        pfd.fd = target_fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 5);
        if (pr > 0 && (pfd.revents & POLLOUT) != 0 &&
            (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0) {
          continue;
        }
      }
      break;
    }
    if (w == 0) break;
    off += (size_t)w;
  }
  pthread_mutex_unlock(&g_telem_write_mu);
  if (off < len) {
    sk_telem_record_drop(&g_tls);
  }
}
#else
static void sk_telem_write_sink(int64_t sink, int64_t fd, const char* data,
                                size_t len) {
  if (len == 0) return;
  if (sink == SK_TELEM_SINK_NULL || sink == SK_TELEM_SINK_BUFFER) {
    return;
  }
  (void)fd;
  if (sink == SK_TELEM_SINK_STDERR || sink == SK_TELEM_SINK_FD) {
    // Pin during allocation so a moving minor GC cannot relocate C-held
    // Skip String parameters (msg/file/kind/alias/desc) in the caller.
    char* s = sk_string_create_pinned(data, (uint32_t)len);
    SKIP_print_error_raw(s);
  }
}
#endif

static void sk_telem_shift_prefix(sk_telem_tls_t* tls, size_t mark) {
  size_t partial = tls->len - mark;
  for (size_t i = 0; i < partial; i++) {
    tls->buf[i] = tls->buf[mark + i];
  }
  tls->len = partial;
}

typedef struct {
  sk_telem_tls_t* tls;
  size_t mark;
  int64_t sink;
  int64_t fd;
  int failed;
} sk_telem_ev_t;

static void sk_telem_ev_begin(sk_telem_ev_t* ev, sk_telem_tls_t* tls,
                              sk_telem_cfg_t cfg) {
  ev->tls = tls;
  ev->mark = tls->len;
  ev->sink = cfg.sink;
  ev->fd = cfg.fd;
  ev->failed = 0;
}

static int sk_telem_ev_ensure(sk_telem_ev_t* ev, size_t extra) {
  if (ev->failed) return 0;
  sk_telem_tls_t* tls = ev->tls;
  if (extra > ((size_t)-1) - tls->len) {
    ev->failed = 1;
    return 0;
  }
  size_t needed = tls->len + extra;
#ifdef SKIP32
  if (tls->buf == NULL) {
    tls->buf = g_wasm_buf;
    tls->cap = SK_TELEM_WASM_CAP;
    tls->len = 0;
    ev->mark = 0;
    needed = extra;
  }
  if (needed <= tls->cap) {
    return 1;
  }
  // Only auto-flush when on a streaming sink and NOT inside a worker frame.
  if ((ev->sink == SK_TELEM_SINK_STDERR || ev->sink == SK_TELEM_SINK_FD) &&
      tls->worker_depth == 0 && tls->worker_overflow == 0 && ev->mark > 0) {
    // Trim tls->len to ev->mark across sk_telem_write_sink so if allocation or
    // printing throws, g_wasm_buf never retains an unterminated partial line.
    size_t saved_len = tls->len;
    tls->len = ev->mark;
    sk_telem_write_sink(ev->sink, ev->fd, tls->buf, ev->mark);
    tls->len = saved_len;
    sk_telem_shift_prefix(tls, ev->mark);
    ev->mark = 0;
    if (extra <= tls->cap && tls->len <= tls->cap - extra) {
      return 1;
    }
  }
  ev->failed = 1;
  return 0;
#else
  if (needed <= tls->cap) {
    return 1;
  }
  // Flush only complete prior events (`buf[0..ev->mark]`) when exceeding
  // SK_TELEM_FLUSH_CAP on a streaming sink, and only when not inside a
  // detached worker frame whose events must be merged in deterministic order.
  if ((ev->sink == SK_TELEM_SINK_STDERR || ev->sink == SK_TELEM_SINK_FD) &&
      tls->saved_frame == NULL && tls->worker_inline_depth == 0 &&
      ev->mark > 0 && needed > SK_TELEM_FLUSH_CAP) {
    sk_telem_write_sink(ev->sink, ev->fd, tls->buf, ev->mark);
    sk_telem_shift_prefix(tls, ev->mark);
    ev->mark = 0;
    needed = tls->len + extra;
    if (needed <= tls->cap) {
      return 1;
    }
  }
  if (needed > SK_TELEM_BUFFER_MAX_CAP) {
    ev->failed = 1;
    return 0;
  }
  size_t new_cap = tls->cap == 0 ? SK_TELEM_INIT_CAP : tls->cap;
  while (new_cap < needed) {
    if (new_cap >= SK_TELEM_BUFFER_MAX_CAP / 2) {
      new_cap = SK_TELEM_BUFFER_MAX_CAP;
      break;
    }
    new_cap *= 2;
  }
  char* nb = (char*)realloc(tls->buf, new_cap);
  if (nb == NULL) {
    ev->failed = 1;
    return 0;
  }
  tls->buf = nb;
  tls->cap = new_cap;
  sk_telem_register_dtor(tls);
  return 1;
#endif
}

static int sk_telem_ev_commit(sk_telem_ev_t* ev) {
  if (ev->failed) {
    ev->tls->len = ev->mark;
    sk_telem_record_drop(ev->tls);
    return 0;
  }
  return 1;
}

static void sk_telem_append_bytes(sk_telem_ev_t* ev, const char* s, size_t n) {
  if (n == 0 || ev->failed) return;
  if (!sk_telem_ev_ensure(ev, n)) return;
  sk_telem_tls_t* tls = ev->tls;
  for (size_t i = 0; i < n; i++) {
    tls->buf[tls->len + i] = s[i];
  }
  tls->len += n;
}

static void sk_telem_append_cstr(sk_telem_ev_t* ev, const char* s) {
  size_t n = 0;
  while (s[n] != '\0') n++;
  sk_telem_append_bytes(ev, s, n);
}

static void sk_telem_append_u64(sk_telem_ev_t* ev, uint64_t v) {
  char tmp[24];
  size_t n = 0;
  if (v == 0) {
    tmp[n++] = '0';
  } else {
    char rev[24];
    size_t r = 0;
    while (v > 0) {
      rev[r++] = (char)('0' + (v % 10));
      v /= 10;
    }
    while (r > 0) {
      tmp[n++] = rev[--r];
    }
  }
  sk_telem_append_bytes(ev, tmp, n);
}

static void sk_telem_append_i64(sk_telem_ev_t* ev, int64_t v) {
  if (v < 0) {
    sk_telem_append_bytes(ev, "-", 1);
    uint64_t mag = (uint64_t)(-(v + 1)) + 1ULL;
    sk_telem_append_u64(ev, mag);
  } else {
    sk_telem_append_u64(ev, (uint64_t)v);
  }
}

static void sk_telem_append_hex128(sk_telem_ev_t* ev, uint64_t hi,
                                   uint64_t lo) {
  static const char hex[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                               '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  char out[32];
  for (int i = 0; i < 16; i++) {
    out[i] = hex[(hi >> ((15 - i) * 4)) & 0xFU];
  }
  for (int i = 0; i < 16; i++) {
    out[16 + i] = hex[(lo >> ((15 - i) * 4)) & 0xFU];
  }
  sk_telem_append_bytes(ev, out, 32);
}

static size_t sk_telem_utf8_seq_len(const char* s, size_t n, size_t i) {
  unsigned char b0 = (unsigned char)s[i];
  if (b0 >= 0xC2 && b0 <= 0xDF) {
    if (i + 1 < n) {
      unsigned char b1 = (unsigned char)s[i + 1];
      if ((b1 & 0xC0) == 0x80) return 2;
    }
    return 0;
  }
  if (b0 >= 0xE0 && b0 <= 0xEF) {
    if (i + 2 < n) {
      unsigned char b1 = (unsigned char)s[i + 1];
      unsigned char b2 = (unsigned char)s[i + 2];
      if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
        if (b0 == 0xE0 && b1 < 0xA0) return 0;   // overlong
        if (b0 == 0xED && b1 >= 0xA0) return 0;  // UTF-16 surrogate
        return 3;
      }
    }
    return 0;
  }
  if (b0 >= 0xF0 && b0 <= 0xF4) {
    if (i + 3 < n) {
      unsigned char b1 = (unsigned char)s[i + 1];
      unsigned char b2 = (unsigned char)s[i + 2];
      unsigned char b3 = (unsigned char)s[i + 3];
      if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
        if (b0 == 0xF0 && b1 < 0x90) return 0;   // overlong
        if (b0 == 0xF4 && b1 >= 0x90) return 0;  // > U+10FFFF
        return 4;
      }
    }
    return 0;
  }
  return 0;
}

static void sk_telem_append_json_str(sk_telem_ev_t* ev, const char* s,
                                     size_t n) {
  static const char hex[16] = {'0', '1', '2', '3', '4', '5', '6', '7',
                               '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  sk_telem_append_bytes(ev, "\"", 1);
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"') {
      sk_telem_append_bytes(ev, "\\\"", 2);
    } else if (c == '\\') {
      sk_telem_append_bytes(ev, "\\\\", 2);
    } else if (c == '\b') {
      sk_telem_append_bytes(ev, "\\b", 2);
    } else if (c == '\f') {
      sk_telem_append_bytes(ev, "\\f", 2);
    } else if (c == '\n') {
      sk_telem_append_bytes(ev, "\\n", 2);
    } else if (c == '\r') {
      sk_telem_append_bytes(ev, "\\r", 2);
    } else if (c == '\t') {
      sk_telem_append_bytes(ev, "\\t", 2);
    } else if (c < 0x20) {
      char esc[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 0xFU]};
      sk_telem_append_bytes(ev, esc, 6);
    } else if (c >= 0x80) {
      size_t seq_len = sk_telem_utf8_seq_len(s, n, i);
      if (seq_len > 0) {
        sk_telem_append_bytes(ev, s + i, seq_len);
        i += seq_len - 1;
      } else {
        sk_telem_append_bytes(ev, "\\ufffd", 6);
      }
    } else {
      char ch = (char)c;
      sk_telem_append_bytes(ev, &ch, 1);
    }
  }
  sk_telem_append_bytes(ev, "\"", 1);
}

void SKIP_telemetry_configure(int64_t enabled, int64_t min_level, int64_t sink,
                              int64_t fd) {
  sk_telem_store_cfg(sk_telem_pack_cfg(enabled, min_level, sink, fd));
}

int64_t SKIP_telemetry_is_enabled(void) {
  return sk_telem_load_cfg().enabled;
}

int64_t SKIP_telemetry_log_enabled(int64_t level) {
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (cfg.sink == SK_TELEM_SINK_NULL) return 0;
  return (level >= cfg.min_level) ? 1 : 0;
}

void SKIP_telemetry_set_tick(int64_t tick) {
  g_tls.active_tick = (uint64_t)tick;
}

int64_t SKIP_telemetry_active_tick(void) {
  return (int64_t)g_tls.active_tick;
}

int64_t SKIP_telemetry_active_id(void) {
  return (int64_t)g_tls.active_id;
}

int64_t SKIP_telemetry_dropped_count(void) {
#ifdef SKIP64
  return __atomic_load_n(&g_telem_dropped, __ATOMIC_ACQUIRE);
#else
  return g_telem_dropped;
#endif
}

static sk_telem_span_frame_t* sk_telem_span_at(sk_telem_tls_t* tls,
                                               size_t idx) {
  if (idx < SK_TELEM_SPAN_STACK_MAX) {
    return &tls->span_stack[idx];
  }
#ifdef SKIP64
  size_t dyn_idx = idx - SK_TELEM_SPAN_STACK_MAX;
  if (dyn_idx < tls->span_dyn_cap && tls->span_dyn != NULL) {
    return &tls->span_dyn[dyn_idx];
  }
#endif
  return NULL;
}

static sk_telem_span_frame_t* sk_telem_span_push(sk_telem_tls_t* tls) {
  if (tls->span_depth < SK_TELEM_SPAN_STACK_MAX) {
    return &tls->span_stack[tls->span_depth++];
  }
#ifdef SKIP64
  size_t dyn_idx = tls->span_depth - SK_TELEM_SPAN_STACK_MAX;
  if (dyn_idx >= SK_TELEM_SPAN_DYN_MAX) {
    return NULL;
  }
  if (dyn_idx >= tls->span_dyn_cap) {
    size_t new_cap = tls->span_dyn_cap == 0 ? 64U : tls->span_dyn_cap * 2U;
    if (new_cap > SK_TELEM_SPAN_DYN_MAX) {
      new_cap = SK_TELEM_SPAN_DYN_MAX;
    }
    sk_telem_span_frame_t* nb = (sk_telem_span_frame_t*)realloc(
        tls->span_dyn, new_cap * sizeof(sk_telem_span_frame_t));
    if (nb == NULL) {
      return NULL;
    }
    tls->span_dyn = nb;
    tls->span_dyn_cap = new_cap;
    sk_telem_register_dtor(tls);
  }
  tls->span_depth++;
  return &tls->span_dyn[dyn_idx];
#else
  return NULL;
#endif
}

int64_t SKIP_telemetry_start(int64_t parent_id, int64_t dir_hi, int64_t dir_lo,
                             char* kind) {
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (!cfg.enabled) return 0;
  sk_telem_tls_t* tls = &g_tls;
  uint64_t id = sk_telem_next_id();
  uint64_t pid = parent_id > 0 ? (uint64_t)parent_id : tls->active_id;

  sk_telem_span_frame_t* sf = sk_telem_span_push(tls);
  if (sf != NULL) {
    sf->id = id;
    sf->prev_id = tls->active_id;
    sf->prev_tick = tls->active_tick;
    sf->prev_dir_hi = tls->active_dir_hi;
    sf->prev_dir_lo = tls->active_dir_lo;
  }

  tls->active_id = id;
  tls->active_dir_hi = (uint64_t)dir_hi;
  tls->active_dir_lo = (uint64_t)dir_lo;

  if (cfg.sink == SK_TELEM_SINK_NULL) {
    return (int64_t)id;
  }

  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls, cfg);
  sk_telem_append_cstr(&ev, "{\"e\":\"start\",\"id\":");
  sk_telem_append_u64(&ev, id);
  sk_telem_append_cstr(&ev, ",\"parent\":");
  sk_telem_append_u64(&ev, pid);
  sk_telem_append_cstr(&ev, ",\"tick\":");
  sk_telem_append_u64(&ev, tls->active_tick);
  sk_telem_append_cstr(&ev, ",\"ts\":");
  sk_telem_append_u64(&ev, sk_telem_now_ns());
  sk_telem_append_cstr(&ev, ",\"kind\":");
  sk_telem_append_json_str(&ev, kind, (size_t)SKIP_String_byteSize(kind));
  if (dir_hi != 0 || dir_lo != 0) {
    sk_telem_append_cstr(&ev, ",\"dir\":\"");
    sk_telem_append_hex128(&ev, (uint64_t)dir_hi, (uint64_t)dir_lo);
    sk_telem_append_bytes(&ev, "\"", 1);
  }
  sk_telem_append_cstr(&ev, "}\n");
  (void)sk_telem_ev_commit(&ev);
  return (int64_t)id;
}

void SKIP_telemetry_end(int64_t id, int64_t prev_id, int64_t prev_dir_hi,
                        int64_t prev_dir_lo, int64_t recomputed,
                        int64_t changed) {
  if (id == 0) return;
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_cfg_t cfg = sk_telem_load_cfg();

  if (cfg.enabled && cfg.sink != SK_TELEM_SINK_NULL) {
    sk_telem_ev_t ev;
    sk_telem_ev_begin(&ev, tls, cfg);
    sk_telem_append_cstr(&ev, "{\"e\":\"end\",\"id\":");
    sk_telem_append_u64(&ev, (uint64_t)id);
    sk_telem_append_cstr(&ev, ",\"tick\":");
    sk_telem_append_u64(&ev, tls->active_tick);
    sk_telem_append_cstr(&ev, ",\"ts\":");
    sk_telem_append_u64(&ev, sk_telem_now_ns());
    if (recomputed >= 0) {
      sk_telem_append_cstr(&ev, ",\"recomputed\":");
      sk_telem_append_i64(&ev, recomputed);
    }
    if (changed >= 0) {
      sk_telem_append_cstr(&ev, ",\"changed\":");
      sk_telem_append_i64(&ev, changed);
    }
    sk_telem_append_cstr(&ev, "}\n");
    (void)sk_telem_ev_commit(&ev);
  }

  // Always restore enclosing span context even if telemetry was disabled
  // mid-span, bounded by tls->span_base so a worker cannot pop an enclosing
  // parent frame.
  int restored = 0;
  for (size_t i = tls->span_depth; i > tls->span_base; i--) {
    sk_telem_span_frame_t* sf = sk_telem_span_at(tls, i - 1);
    if (sf != NULL && sf->id == (uint64_t)id) {
      tls->span_depth = i - 1;
      tls->active_id = sf->prev_id;
      tls->active_dir_hi = sf->prev_dir_hi;
      tls->active_dir_lo = sf->prev_dir_lo;
      tls->active_tick = sf->prev_tick;
      restored = 1;
      break;
    }
  }
  if (!restored) {
    tls->active_id = (uint64_t)prev_id;
    tls->active_dir_hi = (uint64_t)prev_dir_hi;
    tls->active_dir_lo = (uint64_t)prev_dir_lo;
  }
}

void SKIP_telemetry_log(int64_t level, char* msg, char* file, int64_t line) {
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (cfg.sink == SK_TELEM_SINK_NULL) return;
  if (level < cfg.min_level) return;
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls, cfg);
  sk_telem_append_cstr(&ev, "{\"e\":\"log\",\"id\":");
  sk_telem_append_u64(&ev, tls->active_id);
  sk_telem_append_cstr(&ev, ",\"tick\":");
  sk_telem_append_u64(&ev, tls->active_tick);
  sk_telem_append_cstr(&ev, ",\"ts\":");
  sk_telem_append_u64(&ev, sk_telem_now_ns());
  sk_telem_append_cstr(&ev, ",\"lvl\":");
  sk_telem_append_i64(&ev, level);
  if (tls->active_dir_hi != 0 || tls->active_dir_lo != 0) {
    sk_telem_append_cstr(&ev, ",\"dir\":\"");
    sk_telem_append_hex128(&ev, tls->active_dir_hi, tls->active_dir_lo);
    sk_telem_append_bytes(&ev, "\"", 1);
  }
  uint32_t file_len = SKIP_String_byteSize(file);
  if (file_len > 0) {
    sk_telem_append_cstr(&ev, ",\"file\":");
    sk_telem_append_json_str(&ev, file, (size_t)file_len);
    sk_telem_append_cstr(&ev, ",\"line\":");
    sk_telem_append_i64(&ev, line);
  }
  sk_telem_append_cstr(&ev, ",\"msg\":");
  sk_telem_append_json_str(&ev, msg, (size_t)SKIP_String_byteSize(msg));
  sk_telem_append_cstr(&ev, "}\n");
  (void)sk_telem_ev_commit(&ev);
}

void SKIP_telemetry_crash(char* msg) {
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (cfg.sink == SK_TELEM_SINK_NULL) return;
  if (!cfg.enabled && cfg.min_level >= SK_TELEM_LEVEL_OFF) {
    return;
  }
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls, cfg);
  sk_telem_append_cstr(&ev, "{\"e\":\"crash\",\"id\":");
  sk_telem_append_u64(&ev, tls->active_id);
  sk_telem_append_cstr(&ev, ",\"tick\":");
  sk_telem_append_u64(&ev, tls->active_tick);
  sk_telem_append_cstr(&ev, ",\"ts\":");
  sk_telem_append_u64(&ev, sk_telem_now_ns());
  if (tls->active_dir_hi != 0 || tls->active_dir_lo != 0) {
    sk_telem_append_cstr(&ev, ",\"dir\":\"");
    sk_telem_append_hex128(&ev, tls->active_dir_hi, tls->active_dir_lo);
    sk_telem_append_bytes(&ev, "\"", 1);
  }
  sk_telem_append_cstr(&ev, ",\"msg\":");
  sk_telem_append_json_str(&ev, msg, (size_t)SKIP_String_byteSize(msg));
  sk_telem_append_cstr(&ev, "}\n");
  (void)sk_telem_ev_commit(&ev);
  if (cfg.sink == SK_TELEM_SINK_STDERR || cfg.sink == SK_TELEM_SINK_FD) {
    SKIP_telemetry_flush();
  }
}

void SKIP_telemetry_dir_meta(int64_t dir_hi, int64_t dir_lo, char* alias,
                             char* desc) {
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (!cfg.enabled || cfg.sink == SK_TELEM_SINK_NULL) return;
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls, cfg);
  sk_telem_append_cstr(&ev, "{\"e\":\"dir_meta\",\"dir\":\"");
  sk_telem_append_hex128(&ev, (uint64_t)dir_hi, (uint64_t)dir_lo);
  sk_telem_append_cstr(&ev, "\",\"alias\":");
  sk_telem_append_json_str(&ev, alias, (size_t)SKIP_String_byteSize(alias));
  uint32_t desc_len = SKIP_String_byteSize(desc);
  if (desc_len > 0) {
    sk_telem_append_cstr(&ev, ",\"desc\":");
    sk_telem_append_json_str(&ev, desc, (size_t)desc_len);
  }
  sk_telem_append_cstr(&ev, "}\n");
  (void)sk_telem_ev_commit(&ev);
}

void SKIP_telemetry_snapshot_lag(int64_t tick, int64_t min_active_tick) {
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (!cfg.enabled || cfg.sink == SK_TELEM_SINK_NULL) return;
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls, cfg);
  sk_telem_append_cstr(&ev, "{\"e\":\"snapshot_lag\",\"tick\":");
  sk_telem_append_i64(&ev, tick);
  sk_telem_append_cstr(&ev, ",\"min_active_tick\":");
  sk_telem_append_i64(&ev, min_active_tick);
  sk_telem_append_cstr(&ev, "}\n");
  (void)sk_telem_ev_commit(&ev);
}

static void sk_telem_maybe_shrink(sk_telem_tls_t* tls) {
#ifdef SKIP64
  if (tls->len == 0 && tls->buf != NULL && tls->cap > SK_TELEM_SHRINK_CAP) {
    char* nb = (char*)realloc(tls->buf, SK_TELEM_INIT_CAP);
    if (nb != NULL) {
      tls->buf = nb;
      tls->cap = SK_TELEM_INIT_CAP;
    }
  }
#else
  (void)tls;
#endif
}

void SKIP_telemetry_flush(void) {
  sk_telem_tls_t* tls = &g_tls;
#ifdef SKIP64
  if (tls->saved_frame != NULL || tls->worker_inline_depth > 0) return;
#else
  if (tls->worker_depth > 0 || tls->worker_overflow > 0) return;
#endif
  if (tls->len == 0) {
    sk_telem_maybe_shrink(tls);
    return;
  }
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (cfg.sink == SK_TELEM_SINK_BUFFER) {
    return;
  }
  sk_telem_write_sink(cfg.sink, cfg.fd, tls->buf, tls->len);
  tls->len = 0;
  sk_telem_maybe_shrink(tls);
}

char* SKIP_telemetry_drain(void) {
  sk_telem_tls_t* tls = &g_tls;
  if (tls->len == 0 || tls->buf == NULL) {
    sk_telem_maybe_shrink(tls);
    return sk_string_create("", 0);
  }
  uint32_t n =
      tls->len > (size_t)0x7fffffffU ? 0x7fffffffU : (uint32_t)tls->len;
  char* res = sk_string_create(tls->buf, n);
  tls->len = 0;
  sk_telem_maybe_shrink(tls);
  return res;
}

#ifdef SKIP64
void SKIP_telemetry_worker_set_parent(int64_t parent_id, int64_t tick,
                                      int64_t dir_hi, int64_t dir_lo) {
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_worker_frame_t* f = NULL;
  if (tls->saved_frame == NULL &&
      tls->worker_inline_depth < SK_TELEM_WORKER_STACK_MAX) {
    f = &tls->worker_inline[tls->worker_inline_depth++];
    f->prev = NULL;
  } else {
    f = (sk_telem_worker_frame_t*)malloc(sizeof(sk_telem_worker_frame_t));
    if (f == NULL) {
      // Under OOM, keep the enclosing buffer untouched and skip detachment on
      // take.
      tls->skipped_worker_frames++;
      return;
    }
    f->prev = tls->saved_frame;
    tls->saved_frame = f;
  }
  f->active_id = tls->active_id;
  f->active_tick = tls->active_tick;
  f->active_dir_hi = tls->active_dir_hi;
  f->active_dir_lo = tls->active_dir_lo;
  f->span_depth = tls->span_depth;
  f->span_base = tls->span_base;
  f->buf = tls->buf;
  f->len = tls->len;
  f->cap = tls->cap;
  f->skipped = tls->skipped_worker_frames;
  tls->skipped_worker_frames = 0;
  if (f->buf != NULL || tls->saved_frame != NULL) {
    sk_telem_register_dtor(tls);
  }

  tls->buf = NULL;
  tls->len = 0;
  tls->cap = 0;
  tls->span_base = tls->span_depth;
  tls->active_id = (uint64_t)parent_id;
  tls->active_tick = (uint64_t)tick;
  tls->active_dir_hi = (uint64_t)dir_hi;
  tls->active_dir_lo = (uint64_t)dir_lo;
}

int64_t SKIP_telemetry_worker_take(void) {
  sk_telem_tls_t* tls = &g_tls;
  if (tls->skipped_worker_frames > 0) {
    tls->skipped_worker_frames--;
    return 0;
  }
  // Never detach/steal the enclosing thread's buffer on an unmatched call.
  if (tls->saved_frame == NULL && tls->worker_inline_depth == 0) {
    return 0;
  }

  int64_t handle = 0;
  if (tls->len > 0 && tls->buf != NULL) {
    handle = sk_telem_handles_insert(tls->buf, tls->len);
    if (handle != 0) {
      tls->buf = NULL;
      tls->len = 0;
      tls->cap = 0;
    } else {
      sk_telem_record_drop(tls);
      free(tls->buf);
      tls->buf = NULL;
      tls->len = 0;
      tls->cap = 0;
    }
  } else if (tls->buf != NULL) {
    free(tls->buf);
    tls->buf = NULL;
    tls->len = 0;
    tls->cap = 0;
  }

  if (tls->saved_frame != NULL) {
    sk_telem_worker_frame_t* f = tls->saved_frame;
    tls->saved_frame = f->prev;
    tls->active_id = f->active_id;
    tls->active_tick = f->active_tick;
    tls->active_dir_hi = f->active_dir_hi;
    tls->active_dir_lo = f->active_dir_lo;
    tls->span_depth = f->span_depth;
    tls->span_base = f->span_base;
    tls->buf = f->buf;
    tls->len = f->len;
    tls->cap = f->cap;
    tls->skipped_worker_frames = f->skipped;
    free(f);
  } else if (tls->worker_inline_depth > 0) {
    sk_telem_worker_frame_t* f =
        &tls->worker_inline[--tls->worker_inline_depth];
    tls->active_id = f->active_id;
    tls->active_tick = f->active_tick;
    tls->active_dir_hi = f->active_dir_hi;
    tls->active_dir_lo = f->active_dir_lo;
    tls->span_depth = f->span_depth;
    tls->span_base = f->span_base;
    tls->buf = f->buf;
    tls->len = f->len;
    tls->cap = f->cap;
    tls->skipped_worker_frames = f->skipped;
    f->buf = NULL;
  }
  return handle;
}

void SKIP_telemetry_worker_merge(int64_t handle) {
  char* buf = NULL;
  size_t len = 0;
  if (!sk_telem_handles_take(handle, &buf, &len)) {
    return;
  }
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (buf != NULL && len > 0 && cfg.sink != SK_TELEM_SINK_NULL) {
    sk_telem_ev_t ev;
    sk_telem_ev_begin(&ev, &g_tls, cfg);
    sk_telem_append_bytes(&ev, buf, len);
    (void)sk_telem_ev_commit(&ev);
  }
  free(buf);
}
#else
void SKIP_telemetry_worker_set_parent(int64_t parent_id, int64_t tick,
                                      int64_t dir_hi, int64_t dir_lo) {
  sk_telem_tls_t* tls = &g_tls;
  if (tls->worker_depth >= SK_TELEM_WORKER_STACK_MAX) {
    tls->worker_overflow++;
    return;
  }
  sk_telem_worker_frame_t* f = &tls->worker_stack[tls->worker_depth++];
  f->active_id = tls->active_id;
  f->active_tick = tls->active_tick;
  f->active_dir_hi = tls->active_dir_hi;
  f->active_dir_lo = tls->active_dir_lo;
  f->span_depth = tls->span_depth;
  f->span_base = tls->span_base;
  f->buf = tls->buf;
  f->len = tls->len;
  f->cap = tls->cap;

  // Stage top-level worker output in g_wasm_worker_buf so rows can be
  // replayed in deterministic replayOrder on Wasm32.
  if (tls->worker_depth == 1) {
    tls->buf = g_wasm_worker_buf;
    tls->len = 0;
    tls->cap = SK_TELEM_WASM_CAP;
  }
  tls->span_base = tls->span_depth;
  tls->active_id = (uint64_t)parent_id;
  tls->active_tick = (uint64_t)tick;
  tls->active_dir_hi = (uint64_t)dir_hi;
  tls->active_dir_lo = (uint64_t)dir_lo;
}

int64_t SKIP_telemetry_worker_take(void) {
  sk_telem_tls_t* tls = &g_tls;
  if (tls->worker_overflow > 0) {
    tls->worker_overflow--;
    return 0;
  }
  if (tls->worker_depth == 0) {
    return 0;
  }
  int64_t handle = 0;
  size_t depth_before = tls->worker_depth;
  if (depth_before == 1 && tls->len > 0 && tls->buf == g_wasm_worker_buf) {
    if (tls->len <= SK_TELEM_WASM_STAGE_CAP - g_wasm_stage_used) {
      for (size_t i = 0; i < SK_TELEM_WASM_HANDLES_MAX; i++) {
        if (!g_wasm_handles[i].active) {
          size_t off = g_wasm_stage_used;
          for (size_t j = 0; j < tls->len; j++) {
            g_wasm_stage_buf[off + j] = tls->buf[j];
          }
          g_wasm_stage_used += tls->len;
          uint64_t id = g_wasm_next_handle_id++;
          if (id == 0) id = g_wasm_next_handle_id++;
          g_wasm_handles[i].id = id;
          g_wasm_handles[i].off = off;
          g_wasm_handles[i].len = tls->len;
          g_wasm_handles[i].active = 1;
          handle = (int64_t)id;
          break;
        }
      }
      if (handle == 0) sk_telem_record_drop(tls);
    } else {
      sk_telem_record_drop(tls);
    }
  }
  sk_telem_worker_frame_t f = tls->worker_stack[--tls->worker_depth];
  tls->active_id = f.active_id;
  tls->active_tick = f.active_tick;
  tls->active_dir_hi = f.active_dir_hi;
  tls->active_dir_lo = f.active_dir_lo;
  tls->span_depth = f.span_depth;
  tls->span_base = f.span_base;
  if (depth_before == 1) {
    tls->buf = f.buf;
    tls->len = f.len;
    tls->cap = f.cap;
  }
  return handle;
}

void SKIP_telemetry_worker_merge(int64_t handle) {
  if (handle <= 0) return;
  uint64_t target = (uint64_t)handle;
  size_t off = 0;
  size_t len = 0;
  int found = 0;
  int any_active = 0;
  for (size_t i = 0; i < SK_TELEM_WASM_HANDLES_MAX; i++) {
    if (g_wasm_handles[i].active) {
      if (!found && g_wasm_handles[i].id == target) {
        off = g_wasm_handles[i].off;
        len = g_wasm_handles[i].len;
        g_wasm_handles[i].active = 0;
        found = 1;
      } else {
        any_active = 1;
      }
    }
  }
  if (!found) return;
  sk_telem_cfg_t cfg = sk_telem_load_cfg();
  if (len > 0 && cfg.sink != SK_TELEM_SINK_NULL) {
    sk_telem_ev_t ev;
    sk_telem_ev_begin(&ev, &g_tls, cfg);
    sk_telem_append_bytes(&ev, g_wasm_stage_buf + off, len);
    (void)sk_telem_ev_commit(&ev);
  }
  if (!any_active) {
    g_wasm_stage_used = 0;
  }
}
#endif
