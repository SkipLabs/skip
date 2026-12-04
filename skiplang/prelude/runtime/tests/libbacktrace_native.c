#include <assert.h>
#include <backtrace.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static struct backtrace_state* g_state = NULL;

static void error_cb(void* data, const char* msg, int errnum) {
  (void)data;
  fprintf(stderr, "libbacktrace error: %s (%d)\n", msg, errnum);
}

typedef struct {
  uintptr_t pcs[32];
  int count;
} Capture;

static int simple_cb(void* data, uintptr_t pc) {
  Capture* cap = (Capture*)data;
  if (cap->count < 32) {
    cap->pcs[cap->count++] = pc;
  }
  return cap->count >= 32 ? 1 : 0;
}

typedef struct {
  int saw_marker;
  int saw_file;
  int saw_sym;
} Resolve;

static int pcinfo_cb(void* data, uintptr_t pc, const char* filename, int lineno,
                     const char* function) {
  (void)pc;
  Resolve* r = (Resolve*)data;
  if (function != NULL && strstr(function, "marker_frame") != NULL) {
    r->saw_marker = 1;
    if (filename != NULL && lineno > 0) {
      r->saw_file = 1;
    }
  }
  return 0;
}

static void syminfo_cb(void* data, uintptr_t pc, const char* symname,
                       uintptr_t symval, uintptr_t symsize) {
  (void)pc;
  (void)symval;
  (void)symsize;
  Resolve* r = (Resolve*)data;
  if (symname != NULL && strstr(symname, "marker_frame") != NULL) {
    r->saw_sym = 1;
  }
}

__attribute__((noinline)) static void marker_frame(Capture* cap) {
  backtrace_simple(g_state, 0, simple_cb, error_cb, cap);
  __asm__ volatile("" ::: "memory");
}

static void* worker_main(void* arg) {
  (void)arg;
  Capture cap = {0};
  marker_frame(&cap);
  assert(cap.count > 0);
  Resolve r = {0};
  for (int i = 0; i < cap.count; ++i) {
    if (cap.pcs[i] == 0) continue;
    backtrace_pcinfo(g_state, cap.pcs[i] - 1, pcinfo_cb, error_cb, &r);
    backtrace_syminfo(g_state, cap.pcs[i] - 1, syminfo_cb, error_cb, &r);
  }
  assert(r.saw_marker || r.saw_sym);
  return NULL;
}

int main(void) {
  g_state = backtrace_create_state(NULL, 1, error_cb, NULL);
  assert(g_state != NULL);

  pthread_t threads[4];
  for (int i = 0; i < 4; ++i) {
    assert(pthread_create(&threads[i], NULL, worker_main, NULL) == 0);
  }
  for (int i = 0; i < 4; ++i) {
    assert(pthread_join(threads[i], NULL) == 0);
  }
  return 0;
}
