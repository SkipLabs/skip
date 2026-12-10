// Regression test for Wasm32 `@SKIP_etry` (`preamble32.ll`) GC shadow-stack
// rooting and unwind restoration.
//
// Links directly against `preamble32.ll` and `runtime32_specific.c` so the
// real LLVM-lowered `try_table` / `catchpad` and `SKIP_throw` / `SKIP_saveExn`
// paths are exercised end-to-end.

#include <stddef.h>
#include <stdint.h>

#include "runtime.h"

sk_gc_frame_t* sk_gc_stack_top = NULL;
static void* recorded_exn_root = NULL;
static int restore_frame_calls = 0;

void SKIP_gc_restore_frame(sk_gc_frame_t* frame) {
  sk_gc_stack_top = frame;
  restore_frame_calls++;
}

void SKIP_gc_set_exn_root(void* exc) {
  recorded_exn_root = exc;
}

extern void SKIP_etry(void* f, void* onError);
extern void SKIP_throw(void* exc) __attribute__((noreturn));
extern void* SKIP_getExn(void);
extern void SKIP_clearExn(void);

typedef void (*closure_fn_t)(void*);

typedef struct {
  closure_fn_t call;
} test_vtable_t;

// 32-bit Skip object layout: vtable pointer sits at offset -4 before the
// object pointer passed to closures.
typedef struct {
  test_vtable_t* vtable;
  uint32_t payload;
} test_closure_t;

static void* closure_ptr(test_closure_t* c) {
  return (void*)&c->payload;
}

static sk_gc_frame_t* expected_caller_frame = NULL;
static void* expected_handler_ptr = NULL;
static void* expected_exn_ptr = NULL;
static int body_ran = 0;
static int handler_ran = 0;
static int body_root_ok = 0;
static int handler_state_ok = 0;

static void normal_body_fn(void* self) {
  (void)self;
  body_ran++;
  sk_gc_frame_t* top = sk_gc_stack_top;
  if (top != NULL && top != expected_caller_frame &&
      top->prev == expected_caller_frame && top->count == 1 &&
      top->roots[0] == expected_handler_ptr) {
    body_root_ok = 1;
  }
}

static void throwing_body_fn(void* self) {
  (void)self;
  body_ran++;
  sk_gc_frame_t* top = sk_gc_stack_top;
  if (top != NULL && top != expected_caller_frame &&
      top->prev == expected_caller_frame && top->count == 1 &&
      top->roots[0] == expected_handler_ptr) {
    body_root_ok = 1;
  }
  // Simulate a nested callee pushing its own shadow-stack frame before throw.
  struct {
    sk_gc_frame_t* prev;
    uint32_t count;
    uint32_t reserved;
    void* roots[1];
  } inner_frame;
  inner_frame.prev = sk_gc_stack_top;
  inner_frame.count = 1;
  inner_frame.reserved = 0;
  inner_frame.roots[0] = self;
  sk_gc_stack_top = (sk_gc_frame_t*)&inner_frame;
  SKIP_throw(expected_exn_ptr);
}

static void handler_fn(void* self) {
  handler_ran++;
  if (self == expected_handler_ptr &&
      sk_gc_stack_top == expected_caller_frame &&
      SKIP_getExn() == expected_exn_ptr &&
      recorded_exn_root == expected_exn_ptr) {
    handler_state_ok = 1;
  }
}

int32_t test_etry_normal(void) {
  test_vtable_t body_vt = {.call = normal_body_fn};
  test_vtable_t handler_vt = {.call = handler_fn};
  test_closure_t body = {.vtable = &body_vt, .payload = 1};
  test_closure_t handler = {.vtable = &handler_vt, .payload = 2};

  sk_gc_frame_t caller_frame = {.prev = NULL, .count = 0, .reserved = 0};
  sk_gc_stack_top = &caller_frame;
  expected_caller_frame = &caller_frame;
  expected_handler_ptr = closure_ptr(&handler);
  expected_exn_ptr = NULL;
  body_ran = 0;
  handler_ran = 0;
  body_root_ok = 0;
  restore_frame_calls = 0;

  SKIP_etry(closure_ptr(&body), closure_ptr(&handler));

  if (body_ran != 1) return 1;
  if (handler_ran != 0) return 2;
  if (body_root_ok != 1) return 3;
  if (sk_gc_stack_top != &caller_frame) return 4;
  if (restore_frame_calls != 0) return 5;
  sk_gc_stack_top = NULL;
  return 0;
}

int32_t test_etry_throw(void) {
  test_vtable_t body_vt = {.call = throwing_body_fn};
  test_vtable_t handler_vt = {.call = handler_fn};
  test_closure_t body = {.vtable = &body_vt, .payload = 3};
  test_closure_t handler = {.vtable = &handler_vt, .payload = 4};

  sk_gc_frame_t caller_frame = {.prev = NULL, .count = 0, .reserved = 0};
  sk_gc_stack_top = &caller_frame;
  expected_caller_frame = &caller_frame;
  expected_handler_ptr = closure_ptr(&handler);
  expected_exn_ptr = (void*)(uintptr_t)0x12345678u;
  body_ran = 0;
  handler_ran = 0;
  body_root_ok = 0;
  handler_state_ok = 0;
  restore_frame_calls = 0;

  SKIP_etry(closure_ptr(&body), closure_ptr(&handler));

  if (body_ran != 1) return 10;
  if (handler_ran != 1) return 11;
  if (body_root_ok != 1) return 12;
  if (handler_state_ok != 1) return 13;
  if (sk_gc_stack_top != &caller_frame) return 14;
  if (restore_frame_calls != 1) return 15;
  sk_gc_stack_top = NULL;
  return 0;
}

void* test_get_exn(void) {
  return SKIP_getExn();
}

void* test_get_recorded_exn_root(void) {
  return recorded_exn_root;
}
