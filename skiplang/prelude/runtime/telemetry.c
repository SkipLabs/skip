#include "runtime.h"

#ifdef SKIP64
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#endif

#ifdef SKIP32
#define __thread
extern void SKIP_print_error(char* s);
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

#ifdef SKIP32
#define SK_TELEM_WASM_CAP 65536
#define SK_TELEM_WORKER_STACK_MAX 16
static char g_wasm_buf[SK_TELEM_WASM_CAP];
#else
#define SK_TELEM_INIT_CAP 4096
#define SK_TELEM_FLUSH_CAP (4U * 1024U * 1024U)
#define SK_TELEM_BUFFER_MAX_CAP (64U * 1024U * 1024U)
#endif

static int64_t g_telem_enabled = 0;
static int64_t g_log_min_level = SK_TELEM_LEVEL_OFF;
static int64_t g_telem_sink = SK_TELEM_SINK_NULL;
static int64_t g_telem_fd = 2;
static uint64_t g_next_event_id = 1;

static inline int64_t sk_telem_load_i64(const int64_t* p) {
#ifdef SKIP64
  return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#else
  return *p;
#endif
}

static inline void sk_telem_store_i64(int64_t* p, int64_t v) {
#ifdef SKIP64
  __atomic_store_n(p, v, __ATOMIC_RELEASE);
#else
  *p = v;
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
#ifdef SKIP64
  char* buf;
  size_t len;
  size_t cap;
  size_t skipped;
  struct sk_telem_worker_frame* prev;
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
#ifdef SKIP64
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
static pthread_once_t g_telem_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_telem_tls_key;
static int g_telem_key_ready = 0;

static void sk_telem_write_sink(int64_t sink, int64_t fd, const char* data,
                                size_t len);

static void sk_telem_tls_dtor(void* arg) {
  sk_telem_tls_t* tls = (sk_telem_tls_t*)arg;
  if (tls == NULL) return;
  int64_t sink = sk_telem_load_i64(&g_telem_sink);
  int64_t fd = sk_telem_load_i64(&g_telem_fd);
  if (tls->buf != NULL) {
    if (tls->len > 0 &&
        (sink == SK_TELEM_SINK_STDERR || sink == SK_TELEM_SINK_FD)) {
      sk_telem_write_sink(sink, fd, tls->buf, tls->len);
    }
    free(tls->buf);
    tls->buf = NULL;
    tls->len = 0;
    tls->cap = 0;
  }
  while (tls->saved_frame != NULL) {
    sk_telem_worker_frame_t* f = tls->saved_frame;
    tls->saved_frame = f->prev;
    if (f->buf != NULL) {
      free(f->buf);
    }
    free(f);
  }
  tls->dtor_registered = 0;
}

static void sk_telem_init_key(void) {
  if (pthread_key_create(&g_telem_tls_key, sk_telem_tls_dtor) == 0) {
    g_telem_key_ready = 1;
  }
}

static void sk_telem_register_dtor(sk_telem_tls_t* tls) {
  if (tls->dtor_registered) return;
  (void)pthread_once(&g_telem_key_once, sk_telem_init_key);
  if (!g_telem_key_ready) return;
  if (pthread_setspecific(g_telem_tls_key, tls) == 0) {
    tls->dtor_registered = 1;
  }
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

static void sk_telem_write_sink(int64_t sink, int64_t fd, const char* data,
                                size_t len) {
  if (len == 0) return;
  if (sink == SK_TELEM_SINK_NULL || sink == SK_TELEM_SINK_BUFFER) {
    return;
  }
#ifdef SKIP64
  int target_fd = (sink == SK_TELEM_SINK_FD) ? (int)fd : 2;
  if (target_fd < 0) return;
  pthread_mutex_lock(&g_telem_write_mu);
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(target_fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (w == 0) break;
    off += (size_t)w;
  }
  pthread_mutex_unlock(&g_telem_write_mu);
#else
  (void)fd;
  if (sink == SK_TELEM_SINK_STDERR || sink == SK_TELEM_SINK_FD) {
    char* s = sk_string_create(data, (uint32_t)len);
    SKIP_print_error(s);
  }
#endif
}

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

static void sk_telem_ev_begin(sk_telem_ev_t* ev, sk_telem_tls_t* tls) {
  ev->tls = tls;
  ev->mark = tls->len;
  ev->sink = sk_telem_load_i64(&g_telem_sink);
  ev->fd = sk_telem_load_i64(&g_telem_fd);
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
  if ((ev->sink == SK_TELEM_SINK_STDERR || ev->sink == SK_TELEM_SINK_FD) &&
      ev->mark > 0) {
    sk_telem_write_sink(ev->sink, ev->fd, tls->buf, ev->mark);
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
  if (ev->sink != SK_TELEM_SINK_BUFFER && tls->saved_frame == NULL &&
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
    ev->tls->dropped++;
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
  if (ev->failed) return;
  size_t n = 0;
  while (s[n] != '\0') n++;
  sk_telem_append_bytes(ev, s, n);
}

static void sk_telem_append_u64(sk_telem_ev_t* ev, uint64_t v) {
  if (ev->failed) return;
  char tmp[24];
  size_t i = 0;
  if (v == 0) {
    tmp[i++] = '0';
  } else {
    while (v > 0) {
      tmp[i++] = (char)('0' + (v % 10));
      v /= 10;
    }
  }
  if (!sk_telem_ev_ensure(ev, i)) return;
  sk_telem_tls_t* tls = ev->tls;
  for (size_t j = 0; j < i; j++) {
    tls->buf[tls->len + j] = tmp[i - 1 - j];
  }
  tls->len += i;
}

static void sk_telem_append_i64(sk_telem_ev_t* ev, int64_t v) {
  if (ev->failed) return;
  if (v < 0) {
    sk_telem_append_bytes(ev, "-", 1);
    uint64_t uv = (uint64_t)(-(v + 1)) + 1ULL;
    sk_telem_append_u64(ev, uv);
  } else {
    sk_telem_append_u64(ev, (uint64_t)v);
  }
}

static void sk_telem_append_hex128(sk_telem_ev_t* ev, uint64_t hi,
                                   uint64_t lo) {
  if (ev->failed) return;
  static const char hex[] = "0123456789abcdef";
  char out[32];
  for (int i = 0; i < 16; i++) {
    out[i] = hex[(hi >> (60 - i * 4)) & 0xf];
    out[16 + i] = hex[(lo >> (60 - i * 4)) & 0xf];
  }
  sk_telem_append_bytes(ev, out, 32);
}

static void sk_telem_append_json_str(sk_telem_ev_t* ev, const char* s,
                                     size_t n) {
  if (ev->failed) return;
  sk_telem_append_bytes(ev, "\"", 1);
  for (size_t i = 0; i < n && !ev->failed; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"') {
      sk_telem_append_bytes(ev, "\\\"", 2);
    } else if (c == '\\') {
      sk_telem_append_bytes(ev, "\\\\", 2);
    } else if (c == '\n') {
      sk_telem_append_bytes(ev, "\\n", 2);
    } else if (c == '\r') {
      sk_telem_append_bytes(ev, "\\r", 2);
    } else if (c == '\t') {
      sk_telem_append_bytes(ev, "\\t", 2);
    } else if (c < 0x20) {
      static const char hex[] = "0123456789abcdef";
      char esc[6] = {'\\', 'u', '0', '0', hex[(c >> 4) & 0xf], hex[c & 0xf]};
      sk_telem_append_bytes(ev, esc, 6);
    } else {
      char ch = (char)c;
      sk_telem_append_bytes(ev, &ch, 1);
    }
  }
  sk_telem_append_bytes(ev, "\"", 1);
}

void SKIP_telemetry_configure(int64_t enabled, int64_t min_level, int64_t sink,
                              int64_t fd) {
  if (!enabled) {
    sk_telem_store_i64(&g_telem_enabled, 0);
    sk_telem_store_i64(&g_log_min_level, min_level);
    sk_telem_store_i64(&g_telem_fd, fd);
    sk_telem_store_i64(&g_telem_sink, sink);
  } else {
    sk_telem_store_i64(&g_telem_fd, fd);
    sk_telem_store_i64(&g_telem_sink, sink);
    sk_telem_store_i64(&g_log_min_level, min_level);
    sk_telem_store_i64(&g_telem_enabled, 1);
  }
}

int64_t SKIP_telemetry_is_enabled(void) {
  return sk_telem_load_i64(&g_telem_enabled);
}

int64_t SKIP_telemetry_log_enabled(int64_t level) {
  if (sk_telem_load_i64(&g_telem_sink) == SK_TELEM_SINK_NULL) return 0;
  return (level >= sk_telem_load_i64(&g_log_min_level)) ? 1 : 0;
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

int64_t SKIP_telemetry_start(int64_t parent_id, int64_t dir_hi, int64_t dir_lo,
                             char* kind) {
  if (!sk_telem_load_i64(&g_telem_enabled)) return 0;
  sk_telem_tls_t* tls = &g_tls;
  uint64_t id = sk_telem_next_id();
  uint64_t pid = parent_id > 0 ? (uint64_t)parent_id : tls->active_id;

  if (tls->span_depth < SK_TELEM_SPAN_STACK_MAX) {
    sk_telem_span_frame_t* sf = &tls->span_stack[tls->span_depth++];
    sf->id = id;
    sf->prev_id = tls->active_id;
    sf->prev_tick = tls->active_tick;
    sf->prev_dir_hi = tls->active_dir_hi;
    sf->prev_dir_lo = tls->active_dir_lo;
  }

  tls->active_id = id;
  tls->active_dir_hi = (uint64_t)dir_hi;
  tls->active_dir_lo = (uint64_t)dir_lo;

  if (sk_telem_load_i64(&g_telem_sink) == SK_TELEM_SINK_NULL) {
    return (int64_t)id;
  }

  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls);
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

  if (sk_telem_load_i64(&g_telem_enabled) &&
      sk_telem_load_i64(&g_telem_sink) != SK_TELEM_SINK_NULL) {
    sk_telem_ev_t ev;
    sk_telem_ev_begin(&ev, tls);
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
  // mid-span, using the pushed span stack whenever available.
  int restored = 0;
  for (size_t i = tls->span_depth; i > 0; i--) {
    if (tls->span_stack[i - 1].id == (uint64_t)id) {
      sk_telem_span_frame_t sf = tls->span_stack[i - 1];
      tls->span_depth = i - 1;
      tls->active_id = sf.prev_id;
      tls->active_dir_hi = sf.prev_dir_hi;
      tls->active_dir_lo = sf.prev_dir_lo;
      tls->active_tick = sf.prev_tick;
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
  if (sk_telem_load_i64(&g_telem_sink) == SK_TELEM_SINK_NULL) return;
  if (level < sk_telem_load_i64(&g_log_min_level)) return;
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls);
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
  int64_t sink = sk_telem_load_i64(&g_telem_sink);
  if (sink == SK_TELEM_SINK_NULL) return;
  if (!sk_telem_load_i64(&g_telem_enabled) &&
      sk_telem_load_i64(&g_log_min_level) >= SK_TELEM_LEVEL_OFF) {
    return;
  }
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls);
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
  if (sink == SK_TELEM_SINK_STDERR || sink == SK_TELEM_SINK_FD) {
    SKIP_telemetry_flush();
  }
}

void SKIP_telemetry_dir_meta(int64_t dir_hi, int64_t dir_lo, char* alias,
                             char* desc) {
  if (!sk_telem_load_i64(&g_telem_enabled)) return;
  if (sk_telem_load_i64(&g_telem_sink) == SK_TELEM_SINK_NULL) return;
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls);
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
  if (!sk_telem_load_i64(&g_telem_enabled)) return;
  if (sk_telem_load_i64(&g_telem_sink) == SK_TELEM_SINK_NULL) return;
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_ev_t ev;
  sk_telem_ev_begin(&ev, tls);
  sk_telem_append_cstr(&ev, "{\"e\":\"snapshot_lag\",\"tick\":");
  sk_telem_append_i64(&ev, tick);
  sk_telem_append_cstr(&ev, ",\"min_active_tick\":");
  sk_telem_append_i64(&ev, min_active_tick);
  sk_telem_append_cstr(&ev, "}\n");
  (void)sk_telem_ev_commit(&ev);
}

void SKIP_telemetry_flush(void) {
  sk_telem_tls_t* tls = &g_tls;
  if (tls->len == 0) return;
  int64_t sink = sk_telem_load_i64(&g_telem_sink);
  if (sink == SK_TELEM_SINK_BUFFER) {
    return;
  }
  int64_t fd = sk_telem_load_i64(&g_telem_fd);
  sk_telem_write_sink(sink, fd, tls->buf, tls->len);
  tls->len = 0;
}

char* SKIP_telemetry_drain(void) {
  sk_telem_tls_t* tls = &g_tls;
  if (tls->len == 0 || tls->buf == NULL) {
    return sk_string_create("", 0);
  }
  uint32_t n =
      tls->len > (size_t)0x7fffffffU ? 0x7fffffffU : (uint32_t)tls->len;
  char* res = sk_string_create(tls->buf, n);
  tls->len = 0;
  return res;
}

#ifdef SKIP64
typedef struct {
  char* buf;
  size_t len;
} sk_telem_detached_t;

void SKIP_telemetry_worker_set_parent(int64_t parent_id, int64_t tick,
                                      int64_t dir_hi, int64_t dir_lo) {
  sk_telem_tls_t* tls = &g_tls;
  sk_telem_worker_frame_t* f =
      (sk_telem_worker_frame_t*)malloc(sizeof(sk_telem_worker_frame_t));
  if (f == NULL) {
    // Under OOM, keep the enclosing buffer untouched and skip detachment on
    // take.
    tls->skipped_worker_frames++;
    return;
  }
  f->active_id = tls->active_id;
  f->active_tick = tls->active_tick;
  f->active_dir_hi = tls->active_dir_hi;
  f->active_dir_lo = tls->active_dir_lo;
  f->span_depth = tls->span_depth;
  f->buf = tls->buf;
  f->len = tls->len;
  f->cap = tls->cap;
  f->skipped = tls->skipped_worker_frames;
  f->prev = tls->saved_frame;
  tls->saved_frame = f;
  tls->skipped_worker_frames = 0;
  sk_telem_register_dtor(tls);

  tls->buf = NULL;
  tls->len = 0;
  tls->cap = 0;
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

  int64_t handle = 0;
  if (tls->len > 0 && tls->buf != NULL) {
    sk_telem_detached_t* d =
        (sk_telem_detached_t*)malloc(sizeof(sk_telem_detached_t));
    if (d != NULL) {
      d->buf = tls->buf;
      d->len = tls->len;
      tls->buf = NULL;
      tls->len = 0;
      tls->cap = 0;
      handle = (int64_t)(uintptr_t)d;
    } else {
      tls->dropped++;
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
    tls->buf = f->buf;
    tls->len = f->len;
    tls->cap = f->cap;
    tls->skipped_worker_frames = f->skipped;
    free(f);
  }
  return handle;
}

void SKIP_telemetry_worker_merge(int64_t handle) {
  if (handle == 0) return;
  sk_telem_detached_t* d = (sk_telem_detached_t*)(uintptr_t)handle;
  if (d->buf != NULL && d->len > 0 &&
      sk_telem_load_i64(&g_telem_sink) != SK_TELEM_SINK_NULL) {
    sk_telem_ev_t ev;
    sk_telem_ev_begin(&ev, &g_tls);
    sk_telem_append_bytes(&ev, d->buf, d->len);
    (void)sk_telem_ev_commit(&ev);
  }
  free(d->buf);
  free(d);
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
  if (tls->worker_depth > 0) {
    sk_telem_worker_frame_t f = tls->worker_stack[--tls->worker_depth];
    tls->active_id = f.active_id;
    tls->active_tick = f.active_tick;
    tls->active_dir_hi = f.active_dir_hi;
    tls->active_dir_lo = f.active_dir_lo;
    tls->span_depth = f.span_depth;
  }
  return 0;
}

void SKIP_telemetry_worker_merge(int64_t handle) {
  (void)handle;
}
#endif
