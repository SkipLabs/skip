// Standalone native test for preamble64.ll's inlined SKIP_Obstack_alloc fast
// path linked against obstack.c:
// - Verifies exact 8-byte alignment, zero-size non-aliasing (8-byte step), and
//   no spare prefix word on small allocations (matching obstack.c)
// - Verifies page-boundary slow-path fallback (strict rem > aligned)
// - Verifies large-page (+8 spare prefix) and size-overflow routing to
//   SKIP_Obstack_alloc_slow
// - Verifies sk_obstack_set_gc_hook clears SKIP_obstack_head/SKIP_obstack_end
//   so the inlined fast path routes directly to the GC hook with exact size
#define SKIP64 1
#include <assert.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../obstack.c"

// Defined in the LLVM IR wrapper compiled with preamble64.ll at -O0 and -O2.
extern char* test_preamble_obstack_alloc(size_t size);

static jmp_buf g_oom_jmp;
static int g_expect_oom = 0;
static int32_t g_last_err = 0;

void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}

void sk_free_size(void* value, size_t size) {
  (void)size;
  free(value);
}

void* SKIP_copy_with_pages(void* obj, size_t nbr_pages, sk_cell_t* pages) {
  (void)nbr_pages;
  (void)pages;
  return obj;
}
SKIP_gc_type_t* get_gc_type(char* obj) {
  (void)obj;
  abort();
}
uint32_t SKIP_is_string(char* obj) {
  (void)obj;
  abort();
}
sk_string_t* get_sk_string(char* obj) {
  (void)obj;
  abort();
}
void sk_stack_init(sk_stack_t* st, size_t cap) {
  (void)st;
  (void)cap;
  abort();
}
void sk_stack_free(sk_stack_t* st) {
  (void)st;
  abort();
}
void sk_stack_push(sk_stack_t* st, void** value, void** slot) {
  (void)st;
  (void)value;
  (void)slot;
  abort();
}
sk_value_t sk_stack_pop(sk_stack_t* st) {
  (void)st;
  abort();
}

__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t code) {
  if (g_expect_oom) {
    g_last_err = code;
    longjmp(g_oom_jmp, 1);
  }
  abort();
}

static size_t g_gc_hook_calls = 0;
static size_t g_gc_hook_last_size = 0;
static char g_gc_fake_buf[4096] __attribute__((aligned(8)));

static char* fake_gc_alloc(size_t size) {
  g_gc_hook_calls++;
  g_gc_hook_last_size = size;
  return g_gc_fake_buf;
}

static void test_fast_path_alignment_and_steps(void) {
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  assert(SKIP_obstack_head != NULL && SKIP_obstack_end != NULL);

  const size_t reqs[] = {0, 1, 7, 8, 9, 15, 16, 24, 33, 128};
  const size_t expected_steps[] = {8, 8, 8, 8, 16, 16, 16, 24, 40, 128};
  const size_t n = sizeof(reqs) / sizeof(reqs[0]);

  for (size_t i = 0; i < n; i++) {
    char* before = SKIP_obstack_head;
    char* p = test_preamble_obstack_alloc(reqs[i]);
    assert(((uintptr_t)p & 7) == 0);
    assert(p == before);
    assert(SKIP_obstack_head == before + expected_steps[i]);
    if (reqs[i] > 0) {
      memset(p, (int)(0xA0 + i), reqs[i]);
    }
  }

  // Consecutive zero-size allocations must return distinct 8-byte aligned
  // addresses.
  char* z1 = test_preamble_obstack_alloc(0);
  char* z2 = test_preamble_obstack_alloc(0);
  assert(z2 == z1 + 8);

  SKIP_destroy_Obstack(saved);
  SKIP_Obstack_trim_pool();
}

static void test_page_boundary_and_large_page(void) {
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  sk_obstack_t* first_page = page;

  // Position head so exactly 24 bytes remain: allocating 24 bytes (aligned 24)
  // must take the slow path because rem > aligned (24 > 24) is false.
  SKIP_obstack_head = SKIP_obstack_end - 24;
  char* p = test_preamble_obstack_alloc(24);
  assert(page != first_page);
  assert(((uintptr_t)p & 7) == 0);
  assert(SKIP_obstack_head < SKIP_obstack_end);
  memset(p, 0x55, 24);

  // Large allocation (> PAGE_SIZE) must route to sk_large_page with +8 spare.
  sk_obstack_t* before_large = page;
  size_t big_sz = PAGE_SIZE + 256;
  char* big = test_preamble_obstack_alloc(big_sz);
  assert(page == before_large);
  assert(((uintptr_t)big & 7) == 0);
  *(uint64_t*)(big - 8) = 0xCAFEBABECAFEBABEULL;
  big[0] = 0x12;
  big[big_sz - 1] = 0x34;

  // Max normal-page allocation: size == PAGE_SIZE - sizeof(sk_obstack_t) - 8
  // fits in a freshly allocated normal page (leaving 8 bytes remaining), and
  // the next 16-byte allocation must roll over to another new page.
  size_t exact_fill = PAGE_SIZE - sizeof(sk_obstack_t) - 8;
  sk_obstack_t* before_exact = page;
  char* full = test_preamble_obstack_alloc(exact_fill);
  assert(page != before_exact);
  assert(((uintptr_t)full & 7) == 0);
  assert(SKIP_obstack_end - SKIP_obstack_head == 8);
  full[0] = 0x7A;
  full[exact_fill - 1] = 0x7B;

  sk_obstack_t* exact_page = page;
  char* after_full = test_preamble_obstack_alloc(16);
  assert(page != exact_page);
  assert(((uintptr_t)after_full & 7) == 0);
  assert(SKIP_obstack_head < SKIP_obstack_end);

  SKIP_destroy_Obstack(saved);
  SKIP_Obstack_trim_pool();
}

static void test_large_alloc_without_active_page(void) {
  // Large allocation when page == NULL (before SKIP_new_Obstack or after
  // SKIP_detach_Obstack) allocates a backing normal page and links the large
  // page at page->previous without dereferencing NULL.
  assert(page == NULL && SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);
  size_t big_sz = PAGE_SIZE + 512;
  char* big = test_preamble_obstack_alloc(big_sz);
  assert(page != NULL && page->previous != NULL);
  assert(sk_is_large_page(page->previous));
  assert(SKIP_obstack_head != NULL && SKIP_obstack_end != NULL);
  assert(((uintptr_t)big & 7) == 0);
  *(uint64_t*)(big - 8) = 0xFEEDFACECAFEBEEFULL;
  big[0] = 0x33;
  big[big_sz - 1] = 0x44;

  // A subsequent small allocation uses the backing normal page, and destroying
  // NULL frees both pages cleanly.
  sk_obstack_t* backing_page = page;
  char* small = test_preamble_obstack_alloc(32);
  assert(page == backing_page);
  assert(((uintptr_t)small & 7) == 0);
  memset(small, 0x77, 32);

  SKIP_destroy_Obstack(NULL);
  assert(page == NULL && SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);
  SKIP_Obstack_trim_pool();
}

static void expect_oom_alloc(size_t sz) {
  g_expect_oom = 1;
  g_last_err = 0;
  if (setjmp(g_oom_jmp) == 0) {
    (void)test_preamble_obstack_alloc(sz);
    assert(!"expected ERROR_OUT_OF_MEMORY");
  }
  g_expect_oom = 0;
  assert(g_last_err == ERROR_OUT_OF_MEMORY);
}

static void test_overflow_sizes_hit_slow_path(void) {
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  char* head_before = SKIP_obstack_head;

  const size_t huge_sizes[] = {
      SIZE_MAX,
      SIZE_MAX - 7,
      SIZE_MAX - 15,
      SIZE_MAX - 16,
      SIZE_MAX - sizeof(sk_obstack_t) - 14,
  };
  for (size_t i = 0; i < sizeof(huge_sizes) / sizeof(huge_sizes[0]); i++) {
    expect_oom_alloc(huge_sizes[i]);
    assert(SKIP_obstack_head == head_before);
  }

  SKIP_destroy_Obstack(saved);
  SKIP_Obstack_trim_pool();
}

static void test_gc_hook_forces_slow_path(void) {
  // Start with a warm active obstack page (head/end non-NULL) to prove
  // sk_obstack_set_gc_hook clears them and forces the inline fast path to
  // route every allocation through SKIP_Obstack_alloc_slow -> gc hook.
  sk_saved_obstack_t* saved = SKIP_new_Obstack();
  assert(SKIP_obstack_head != NULL && SKIP_obstack_end != NULL);

  g_gc_hook_calls = 0;
  g_gc_hook_last_size = 0;
  sk_obstack_set_gc_hook(fake_gc_alloc);
  assert(SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);

  char* r1 = test_preamble_obstack_alloc(13);
  assert(r1 == g_gc_fake_buf);
  assert(g_gc_hook_calls == 1);
  assert(g_gc_hook_last_size == 13);

  char* r2 = test_preamble_obstack_alloc(1024);
  assert(r2 == g_gc_fake_buf);
  assert(g_gc_hook_calls == 2);
  assert(g_gc_hook_last_size == 1024);

  sk_obstack_set_gc_hook(NULL);
  SKIP_destroy_Obstack(saved);
  SKIP_Obstack_trim_pool();
}

static void test_pre_gc_nested_obstack_destroy_preserves_gc_invariant(void) {
  // Mirrors sk_init(): nested obstack regions are opened before SKIP_gc_enable
  // installs the GC alloc hook, and the inner pre-GC region is destroyed
  // afterward. Destroying that pre-GC region must NOT restore non-NULL
  // SKIP_obstack_head/SKIP_obstack_end while the GC hook is active.
  sk_saved_obstack_t* outer = SKIP_new_Obstack();
  (void)test_preamble_obstack_alloc(32);
  sk_saved_obstack_t* inner1 = SKIP_new_Obstack();
  (void)test_preamble_obstack_alloc(32);
  sk_saved_obstack_t* inner2 = SKIP_new_Obstack();
  sk_new_page();
  (void)test_preamble_obstack_alloc(32);

  g_gc_hook_calls = 0;
  g_gc_hook_last_size = 0;
  sk_obstack_set_gc_hook(fake_gc_alloc);
  assert(SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);

  // SKIP_should_GC, SKIP_switch_to_parent, and SKIP_restore_from_parent on a
  // pre-GC multi-page region must stay safe (no NULL pointer subtraction UB)
  // and must preserve SKIP_obstack_head == SKIP_obstack_end == NULL.
  assert(SKIP_should_GC(inner2) == 0);
  sk_obstack_t* leading = SKIP_switch_to_parent(inner2);
  assert(leading == NULL);
  assert(SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);
  SKIP_restore_from_parent(inner2, leading);
  assert(SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);

  // Destroying pre-GC nested regions (both with value and void) must keep
  // head/end NULL while the GC hook is active.
  void* sentinel = (void*)(uintptr_t)0x1234;
  assert(SKIP_destroy_Obstack_with_value(inner2, sentinel) == sentinel);
  assert(SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);

  SKIP_destroy_Obstack(inner1);
  assert(SKIP_obstack_head == NULL && SKIP_obstack_end == NULL);

  char* r = test_preamble_obstack_alloc(20);
  assert(r == g_gc_fake_buf);
  assert(g_gc_hook_calls == 1);
  assert(g_gc_hook_last_size == 20);

  // Clearing the GC hook while outer still has pages leaves head/end NULL;
  // SKIP_should_GC must still avoid NULL pointer subtraction.
  sk_obstack_set_gc_hook(NULL);
  assert(SKIP_should_GC(outer) == 0);
  SKIP_destroy_Obstack(outer);
  SKIP_Obstack_trim_pool();
}

int main(void) {
  test_fast_path_alignment_and_steps();
  test_page_boundary_and_large_page();
  test_large_alloc_without_active_page();
  test_overflow_sizes_hit_slow_path();
  test_gc_hook_forces_slow_path();
  test_pre_gc_nested_obstack_destroy_preserves_gc_invariant();
  puts("obstack inline fastpath native: OK");
  return 0;
}
