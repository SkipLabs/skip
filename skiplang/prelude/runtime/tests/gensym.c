// Unit tests for SKIP_genSym in runtime32_specific.c (wasm32) and palloc.c
// (64-bit native). Compiled for wasm32 (driven by gensym.mjs) or natively.
#ifdef SKIP32

#include "../runtime.h"

extern SkipInt SKIP_genSym(SkipInt largerThan);

// Stub SKIP_throw_cruntime so we can link runtime32_specific.c without the rest
// of the runtime and verify the overflow guard traps cleanly.
__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t code) {
  (void)code;
  __builtin_trap();
}

SkipInt test_gensym(SkipInt largerThan) {
  return SKIP_genSym(largerThan);
}

#else

#define SKIP64 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../runtime.h"

// Minimal stubs required when compiling palloc.c standalone (with
// --gc-sections / -dead_strip).
char* sk_get_external_pointer(void) {
  return NULL;
}
SKIP_gc_type_t* epointer_ty = NULL;
SKIP_gc_type_t* get_gc_type(char* obj) {
  (void)obj;
  return NULL;
}
void SKIP_throw_cruntime(int32_t code) {
  _exit(code);
}
uint32_t SKIP_has_fork_context(Fork fork, Contexts contexts) {
  (void)fork;
  (void)contexts;
  return 0;
}
void sk_incr_ref_count(void* obj) {
  (void)obj;
}
uintptr_t sk_get_ref_count(void* obj) {
  (void)obj;
  return 0;
}

#include "../palloc.c"

int main(void) {
  uint64_t counter = 1;
  gid = &counter;

  // Monotonic progression with largerThan = 0.
  assert(SKIP_genSym(0) == 1);
  assert(SKIP_genSym(0) == 2);
  assert(SKIP_genSym(0) == 3);

  // Lower bound below current counter is ignored; counter still advances.
  assert(SKIP_genSym(1) == 4);
  assert(SKIP_genSym(4) == 5);

  // Lower bound equal to current counter (6) must return strictly greater (7).
  assert(SKIP_genSym(6) == 7);
  assert(SKIP_genSym(0) == 8);

  // Jumping well above the current counter returns largerThan + 1 and keeps
  // subsequent calls strictly monotonic above it.
  assert(SKIP_genSym(100) == 101);
  assert(SKIP_genSym(0) == 102);
  assert(SKIP_genSym(50) == 103);

  // Boundary: exactly 1 GiB is accepted and returns 1 GiB + 1.
  uint64_t max_bound = 1024ULL * 1024ULL * 1024ULL;
  assert(SKIP_genSym(max_bound) == max_bound + 1);
  assert(SKIP_genSym(0) == max_bound + 2);

  // Above 1 GiB must exit with status 2.
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    freopen("/dev/null", "w", stderr);
    (void)SKIP_genSym(max_bound + 1);
    _exit(99);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 2);

  printf("Native SKIP_genSym checks passed.\n");
  return 0;
}

#endif
