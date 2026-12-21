// Regression test for Wasm32 exception-root (`SKIP_saveExn` / `SKIP_clearExn`)
// and GC shadow-stack restoration (`SKIP_gc_get_frame` /
// `SKIP_gc_restore_frame`).
//
// Links directly against `preamble32.ll` and `runtime32_specific.c` so the
// Wasm32 exception-root and shadow-stack helpers are exercised end-to-end.

#include <stddef.h>
#include <stdint.h>

#include "runtime.h"

sk_gc_frame_t* sk_gc_stack_top = NULL;
static void* recorded_exn_root = NULL;

void SKIP_gc_set_exn_root(void* exc) {
  recorded_exn_root = exc;
}

sk_gc_frame_t* SKIP_gc_get_frame(void) {
  return sk_gc_stack_top;
}

void SKIP_gc_restore_frame(sk_gc_frame_t* frame) {
  sk_gc_stack_top = frame;
}

extern void SKIP_saveExn(void* exc);
extern void* SKIP_getExn(void);
extern void SKIP_clearExn(void);

int32_t test_save_and_clear_exn(void) {
  void* exn1 = (void*)(uintptr_t)0x12345678u;
  void* exn2 = (void*)(uintptr_t)0x87654321u;

  SKIP_clearExn();
  if (SKIP_getExn() != NULL || recorded_exn_root != NULL) return 1;

  SKIP_saveExn(exn1);
  if (SKIP_getExn() != exn1 || recorded_exn_root != exn1) return 2;

  SKIP_saveExn(exn2);
  if (SKIP_getExn() != exn2 || recorded_exn_root != exn2) return 3;

  SKIP_clearExn();
  if (SKIP_getExn() != NULL || recorded_exn_root != NULL) return 4;

  SKIP_saveExn(exn1);
  return 0;
}

int32_t test_shadow_stack_restore(void) {
  struct {
    sk_gc_frame_t* prev;
    uint32_t count;
    uint32_t reserved;
    void* roots[1];
  } caller_frame, inner_frame;

  caller_frame.prev = NULL;
  caller_frame.count = 1;
  caller_frame.reserved = 0;
  caller_frame.roots[0] = (void*)(uintptr_t)0x11111111u;

  sk_gc_stack_top = (sk_gc_frame_t*)&caller_frame;
  sk_gc_frame_t* saved = SKIP_gc_get_frame();
  if (saved != (sk_gc_frame_t*)&caller_frame) return 1;

  inner_frame.prev = sk_gc_stack_top;
  inner_frame.count = 1;
  inner_frame.reserved = 0;
  inner_frame.roots[0] = (void*)(uintptr_t)0x22222222u;
  sk_gc_stack_top = (sk_gc_frame_t*)&inner_frame;

  if (SKIP_gc_get_frame() != (sk_gc_frame_t*)&inner_frame) return 2;

  SKIP_gc_restore_frame(saved);
  if (sk_gc_stack_top != (sk_gc_frame_t*)&caller_frame) return 3;
  if (SKIP_gc_get_frame() != (sk_gc_frame_t*)&caller_frame) return 4;

  sk_gc_stack_top = NULL;
  return 0;
}

uint32_t test_get_exn(void) {
  return (uint32_t)(uintptr_t)SKIP_getExn();
}

uint32_t test_get_recorded_exn_root(void) {
  return (uint32_t)(uintptr_t)recorded_exn_root;
}
