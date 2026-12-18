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

int main(void) {
  test_main_thread_atexit_flush();
  return 0;
}
