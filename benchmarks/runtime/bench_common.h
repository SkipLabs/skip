// Copyright (c) SkipLabs, Inc. and its affiliates. All rights reserved.
// Licensed under the MIT License.
//
// Shared timing, PRNG, RSS, JSON metric output, and runtime stub helpers for
// standalone C runtime microbenchmarks.

#ifndef SKIP_BENCH_COMMON_H
#define SKIP_BENCH_COMMON_H

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "runtime.h"

static inline uint64_t bench_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline double bench_elapsed_ms(uint64_t start_ns, uint64_t end_ns) {
  return (double)(end_ns - start_ns) / 1e6;
}

static inline double bench_peak_rss_mb(void) {
  struct rusage ru;
  if (getrusage(RUSAGE_SELF, &ru) != 0) return 0.0;
#ifdef __APPLE__
  return (double)ru.ru_maxrss / (1024.0 * 1024.0);
#else
  return (double)ru.ru_maxrss / 1024.0;
#endif
}

typedef struct {
  uint64_t state;
} bench_rng_t;

static inline void bench_rng_seed(bench_rng_t* r, uint64_t seed) {
  r->state = seed ? seed : 0x9e3779b97f4a7c15ULL;
}

static inline uint64_t bench_rng_next(bench_rng_t* r) {
  uint64_t x = r->state;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  r->state = x;
  return x * 0x2545F4914F6CDD1DULL;
}

static volatile uint64_t bench_sink_u64 = 0;
static void* volatile bench_sink_ptr = NULL;

static inline void bench_emit_metric(const char* name, double value,
                                     const char* unit, const char* better,
                                     double regression_pct) {
  printf(
      "METRIC {\"name\":\"%s\",\"value\":%.6f,\"unit\":\"%s\","
      "\"better\":\"%s\",\"regression_pct\":%.2f}\n",
      name, value, unit, better, regression_pct);
  fflush(stdout);
}

// Runtime stub definitions for standalone C benchmarks linking separate
// runtime .o files (matching libskip_runtime64.a without Skip user code).
#define BENCH_DEFINE_RUNTIME_STUBS()                              \
  void SKIP_throw_cruntime(int32_t code) {                        \
    fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);  \
    exit(code ? code : 1);                                        \
  }                                                               \
  void* SKIP_getExn(void) {                                       \
    return NULL;                                                  \
  }                                                               \
  void SKIP_invalid_utf8(void) {                                  \
    abort();                                                      \
  }                                                               \
  void SKIP_print_char(uint32_t c) {                              \
    (void)c;                                                      \
  }                                                               \
  void SKIP_exit(SkipInt code) {                                  \
    exit((int)code);                                              \
  }                                                               \
  void SKIP_call_finalize(char* a, char* b) {                     \
    (void)a;                                                      \
    (void)b;                                                      \
  }                                                               \
  uint32_t SKIP_has_fork_context(Contexts c, Fork f) {            \
    (void)c;                                                      \
    (void)f;                                                      \
    return 0;                                                     \
  }                                                               \
  char* sk_get_external_pointer(void) {                           \
    return NULL;                                                  \
  }                                                               \
  char* sk_get_external_pointer_destructor(char* o) {             \
    (void)o;                                                      \
    return NULL;                                                  \
  }                                                               \
  uint32_t sk_get_external_pointer_value(char* o) {               \
    (void)o;                                                      \
    return 0;                                                     \
  }                                                               \
  uint32_t sk_get_magic_number(char* o) {                         \
    (void)o;                                                      \
    return 0;                                                     \
  }                                                               \
  void sk_call_external_pointer_destructor(char* d, uint32_t v) { \
    (void)d;                                                      \
    (void)v;                                                      \
  }                                                               \
  void sk_global_lock(void) {}                                    \
  void sk_global_unlock(void) {}                                  \
  void sk_check_has_lock(void) {}

// Extra stubs needed only when NOT linking palloc.o (pure GC/obstack benches).
#define BENCH_DEFINE_MALLOC_STUBS()                            \
  void* sk_malloc(size_t size) {                               \
    void* p = malloc(size ? size : 1);                         \
    if (!p) abort();                                           \
    return p;                                                  \
  }                                                            \
  void sk_free_size(void* p, size_t size) {                    \
    (void)size;                                                \
    free(p);                                                   \
  }                                                            \
  int sk_is_static(void* ptr) {                                \
    (void)ptr;                                                 \
    return 0;                                                  \
  }                                                            \
  int sk_is_const(void* ptr) {                                 \
    (void)ptr;                                                 \
    return 0;                                                  \
  }                                                            \
  int sk_is_nofile_mode(void) {                                \
    return 1;                                                  \
  }                                                            \
  char* sk_new_const(char* c) {                                \
    return c;                                                  \
  }                                                            \
  __attribute__((weak)) void sk_incr_ref_count(void* p) {      \
    (void)p;                                                   \
  }                                                            \
  __attribute__((weak)) uintptr_t sk_decr_ref_count(void* p) { \
    (void)p;                                                   \
    return 1;                                                  \
  }                                                            \
  __attribute__((weak)) uintptr_t sk_get_ref_count(void* p) {  \
    (void)p;                                                   \
    return 1;                                                  \
  }                                                            \
  void sk_free_root(Contexts p) {                              \
    (void)p;                                                   \
  }                                                            \
  void* sk_palloc(size_t size) {                               \
    return sk_malloc(size);                                    \
  }                                                            \
  void* sk_palloc_noscan(size_t size) {                        \
    return sk_malloc(size);                                    \
  }                                                            \
  void sk_pfree_size(void* p, size_t size) {                   \
    sk_free_size(p, size);                                     \
  }                                                            \
  char* sk_intern_string_palloc(char* o) {                     \
    return o;                                                  \
  }                                                            \
  void sk_unintern_string(char* o) {                           \
    (void)o;                                                   \
  }

#endif  // SKIP_BENCH_COMMON_H
