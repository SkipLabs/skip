// Copyright (c) Mistral AI.
//
// Portable native UBSan test for runtime/telemetry.c edge cases:
// main-thread atexit flush, deep span_stack nesting (>64), buffer high-water
// mark shrinking, streaming sink EAGAIN/dropped counting, and UTF-8 JSON
// sanitization.
#define SKIP64 1
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../telemetry.c"

// Minimal string stubs for standalone testing of telemetry.c.
typedef struct {
  uint32_t size;
  uint32_t hash;
  char data[];
} test_sk_string_t;

char* sk_string_create(const char* buffer, uint32_t size) {
  test_sk_string_t* s =
      (test_sk_string_t*)malloc(sizeof(test_sk_string_t) + (size_t)size + 1);
  assert(s != NULL);
  s->size = size;
  s->hash = 0;
  if (size > 0) {
    memcpy(s->data, buffer, size);
  }
  s->data[size] = '\0';
  return s->data;
}

uint32_t SKIP_String_byteSize(char* obj) {
  test_sk_string_t* s =
      (test_sk_string_t*)(obj - offsetof(test_sk_string_t, data));
  return s->size;
}

static void free_test_sk_string(char* obj) {
  test_sk_string_t* s =
      (test_sk_string_t*)(obj - offsetof(test_sk_string_t, data));
  free(s);
}

static void test_main_thread_atexit_flush(void) {
  int fds[2];
  assert(pipe(fds) == 0);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    close(fds[0]);
    SKIP_telemetry_configure(1, 0, SK_TELEM_SINK_FD, fds[1]);
    char* msg = sk_string_create("atexit-hello", 12);
    char* empty = sk_string_create("", 0);
    SKIP_telemetry_log(2, msg, empty, 0);
    free_test_sk_string(msg);
    free_test_sk_string(empty);
    // Exit cleanly WITHOUT calling SKIP_telemetry_flush(): atexit must flush.
    exit(0);
  }
  close(fds[1]);
  char buf[1024];
  size_t total = 0;
  for (;;) {
    ssize_t r = read(fds[0], buf + total, sizeof(buf) - 1 - total);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) break;
    total += (size_t)r;
  }
  close(fds[0]);
  buf[total] = '\0';
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(strstr(buf, "\"msg\":\"atexit-hello\"") != NULL);
}

static void test_deep_span_stack_nesting(void) {
  SKIP_telemetry_configure(1, 0, SK_TELEM_SINK_BUFFER, 2);
  char* drained0 = SKIP_telemetry_drain();
  free_test_sk_string(drained0);

  enum { kDepth = 100 };
  int64_t ids[kDepth];
  char* kind = sk_string_create("nested", 6);
  SKIP_telemetry_set_tick(500);
  for (int i = 0; i < kDepth; i++) {
    SKIP_telemetry_set_tick(1000 + i);
    ids[i] = SKIP_telemetry_start(0, 10 + i, 20 + i, kind);
    assert(ids[i] > 0);
  }
  assert(g_tls.span_depth == kDepth);
  // Unwind in reverse order with zero caller-supplied prev_* args: every level
  // (including levels > 64) must restore its exact enclosing tick/id/dir.
  for (int i = kDepth - 1; i >= 0; i--) {
    SKIP_telemetry_end(ids[i], 0, 0, 0, -1, -1);
    assert(SKIP_telemetry_active_tick() == 1000 + i);
    assert(SKIP_telemetry_active_id() == (i == 0 ? 0 : ids[i - 1]));
    if (i > 0) {
      assert(g_tls.active_dir_hi == (uint64_t)(10 + i - 1));
      assert(g_tls.active_dir_lo == (uint64_t)(20 + i - 1));
    } else {
      assert(g_tls.active_dir_hi == 0);
      assert(g_tls.active_dir_lo == 0);
    }
  }
  assert(g_tls.span_depth == 0);
  free_test_sk_string(kind);
  SKIP_telemetry_configure(0, SK_TELEM_LEVEL_OFF, SK_TELEM_SINK_NULL, 2);
  char* drained = SKIP_telemetry_drain();
  free_test_sk_string(drained);
}

static void test_buffer_shrinks_after_large_drain(void) {
  SKIP_telemetry_configure(1, 0, SK_TELEM_SINK_BUFFER, 2);
  char* drained0 = SKIP_telemetry_drain();
  free_test_sk_string(drained0);

  // Emit > 128 KiB so g_tls.buf grows well past SK_TELEM_SHRINK_CAP.
  char payload[4096];
  memset(payload, 'x', sizeof(payload));
  char* msg = sk_string_create(payload, (uint32_t)sizeof(payload));
  char* empty = sk_string_create("", 0);
  for (int i = 0; i < 40; i++) {
    SKIP_telemetry_log(2, msg, empty, 0);
  }
  assert(g_tls.cap > SK_TELEM_SHRINK_CAP);
  char* drained = SKIP_telemetry_drain();
  assert(SKIP_String_byteSize(drained) > 128 * 1024);
  assert(g_tls.len == 0);
  assert(g_tls.cap == SK_TELEM_INIT_CAP);
  free_test_sk_string(drained);
  free_test_sk_string(msg);
  free_test_sk_string(empty);
  SKIP_telemetry_configure(0, SK_TELEM_LEVEL_OFF, SK_TELEM_SINK_NULL, 2);
}

static void test_nonblocking_eagain_records_dropped_count(void) {
  int fds[2];
  assert(pipe(fds) == 0);
  int flags = fcntl(fds[1], F_GETFL, 0);
  assert(flags >= 0);
  assert(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0);

  // Fill the pipe completely so subsequent non-blocking writes hit EAGAIN.
  char fill[4096];
  memset(fill, 'A', sizeof(fill));
  for (;;) {
    ssize_t w = write(fds[1], fill, sizeof(fill));
    if (w < 0) {
      if (errno == EINTR) continue;
      assert(errno == EAGAIN || errno == EWOULDBLOCK);
      break;
    }
    if (w == 0) break;
  }

  int64_t before = SKIP_telemetry_dropped_count();
  SKIP_telemetry_configure(1, 0, SK_TELEM_SINK_FD, fds[1]);
  char* msg = sk_string_create("eagain-drop", 11);
  char* empty = sk_string_create("", 0);
  SKIP_telemetry_log(2, msg, empty, 0);
  SKIP_telemetry_flush();
  assert(SKIP_telemetry_dropped_count() > before);

  free_test_sk_string(msg);
  free_test_sk_string(empty);
  SKIP_telemetry_configure(0, SK_TELEM_LEVEL_OFF, SK_TELEM_SINK_NULL, 2);
  close(fds[0]);
  close(fds[1]);
}

static void test_utf8_json_sanitization(void) {
  SKIP_telemetry_configure(1, 0, SK_TELEM_SINK_BUFFER, 2);
  char* drained0 = SKIP_telemetry_drain();
  free_test_sk_string(drained0);

  // Valid UTF-8 (2-byte, 3-byte, 4-byte) + invalid bytes (0x80, 0xFF, overlong
  // 0xC0 0xAF, surrogate 0xED 0xA0 0x80, truncated 0xE2 0x82).
  const unsigned char raw[] = {
      'a',  0xC3, 0xA9,        // valid 2-byte U+00E9 (é)
      0xE2, 0x82, 0xAC,        // valid 3-byte U+20AC (€)
      0xF0, 0x9F, 0x98, 0x80,  // valid 4-byte U+1F600 (😀)
      '|',  0x80, 0xFF,        // lone continuation + invalid 0xFF
      0xC0, 0xAF,              // overlong '/'
      0xED, 0xA0, 0x80,        // UTF-16 surrogate
      0xE2, 0x82,              // truncated 3-byte sequence at end
  };
  char* msg = sk_string_create((const char*)raw, (uint32_t)sizeof(raw));
  char* empty = sk_string_create("", 0);
  SKIP_telemetry_log(2, msg, empty, 0);
  char* out = SKIP_telemetry_drain();

  const char* expected =
      "\"msg\":\"a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80|"
      "\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\\ufffd\"";
  assert(strstr(out, expected) != NULL);

  free_test_sk_string(out);
  free_test_sk_string(msg);
  free_test_sk_string(empty);
  SKIP_telemetry_configure(0, SK_TELEM_LEVEL_OFF, SK_TELEM_SINK_NULL, 2);
}

int main(void) {
  test_main_thread_atexit_flush();
  test_deep_span_stack_nesting();
  test_buffer_shrinks_after_large_drain();
  test_nonblocking_eagain_records_dropped_count();
  test_utf8_json_sanitization();
  return 0;
}
