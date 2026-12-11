// Regression test for SKIP64 inline GC allocators in `preamble64.ll`:
// verifies that `SKIP_gc_alloc_{scan,noscan}_inl`,
// `SKIP_gc_set_alloc_bit_{scan,noscan}_inl`, and
// `SKIP_gc_set_alloc_bits_mask_{scan,noscan}_inl` zero the first 16 bytes of
// every newly recorded `alloc_bits` slot so stale data in recycled nursery
// blocks cannot mimic a vtable pointer during conservative native stack
// scanning if a dead allocation's vtable store is eliminated by LLVM -O2.
#define _DEFAULT_SOURCE
#define SKIP64 1
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../copy.c"
#include "../gc_heap.c"
#include "../obstack.c"
#include "../runtime.c"
#include "../stack.c"
#include "../string.c"

void* sk_malloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return p;
}
void sk_free_size(void* p, size_t size) {
  (void)size;
  free(p);
}
void sk_intern_set_gc_owns_hook(int (*hook)(const void*)) {
  (void)hook;
}
void SKIP_throw_cruntime(int32_t code) {
  fprintf(stderr, "SKIP_throw_cruntime(%" PRId32 ")\n", code);
  exit(code);
}
void* SKIP_getExn(void) {
  return NULL;
}
void SKIP_invalid_utf8(void) {
  abort();
}

extern void* test_gc_alloc_scan_inl(size_t size);
extern void* test_gc_alloc_noscan_inl(size_t size);
extern void test_gc_set_alloc_bit_scan_inl(void* p);
extern void test_gc_set_alloc_bit_noscan_inl(void* p);
extern void test_gc_set_alloc_bits_mask_scan_inl(void* base, uint64_t rel_mask);
extern void test_gc_set_alloc_bits_mask_noscan_inl(void* base,
                                                   uint64_t rel_mask);

// Fill an entire nursery block's data area with a bogus 8-aligned non-vtable
// pointer (pointing to ASCII text whose second word is an invalid address),
// recycle it into `empty_blocks` via minor GC, then allocate from it via the
// preamble64 inline allocators without writing headers and trigger minor +
// major GC with conservative native stack pointers into that block.
static _Alignas(8) const
    char kFakeStr[32] = "QuickCheck.Perturb\0\0\0\0\0\0\0\0\0\0\0\0\0";

static void poison_block_payload(sk_gc_block_t* blk) {
  uintptr_t bogus = (uintptr_t)kFakeStr;
  assert((bogus & 7) == 0);
  uint64_t* words = (uint64_t*)((char*)blk + SK_GC_DATA_START);
  size_t count = (SK_GC_BLOCK_SIZE - SK_GC_DATA_START) / sizeof(uint64_t);
  for (size_t i = 0; i < count; i++) {
    words[i] = (uint64_t)bogus;
  }
}

static uintptr_t block_of(void* p) {
  return (uintptr_t)p & ~(uintptr_t)(SK_GC_BLOCK_SIZE - 1);
}

// Pick an address inside a 1024-byte chunk where `bi = ((off >> 3) & 63) == 60`
// so `rel_mask = (1ULL << 0) | (1ULL << 3) | (1ULL << 6)` spans two adjacent
// `alloc_bits` words (`wi` and `wi + 1`, exercising `chk_hi` -> `set_hi`).
static char* pick_cross_word_base(void* chunk) {
  uintptr_t b = (uintptr_t)chunk;
  uintptr_t cand = (b & ~(uintptr_t)511) + 480;
  if (cand < b + 24) {
    cand += 512;
  }
  assert(cand >= b + 24 && cand + 72 <= b + 1024);
  assert((((cand & (SK_GC_BLOCK_SIZE - 1)) >> 3) & 63) == 60);
  return (char*)cand;
}

__attribute__((noinline)) static void run_test(uintptr_t stack_high) {
  SKIP_gc_enable();
  g_gc_heap.stack_high = stack_high;
  g_gc_heap.stress_mode = 0;

  // Prime SCAN and NOSCAN blocks, poison their payloads with stale non-vtable
  // pointers, and recycle them into `empty_blocks`.
  (void)SKIP_gc_alloc_scan(24);
  (void)SKIP_gc_alloc_noscan(24);
  sk_gc_block_t* scan_blk = g_gc_heap.cur_blk[SK_GC_KIND_SCAN];
  sk_gc_block_t* noscan_blk = g_gc_heap.cur_blk[SK_GC_KIND_NOSCAN];
  assert(scan_blk != NULL && noscan_blk != NULL);
  poison_block_payload(scan_blk);
  poison_block_payload(noscan_blk);
  // Clear pointers so minor GC recycles both blocks into `empty_blocks`.
  scan_blk = NULL;
  noscan_blk = NULL;
  SKIP_gc_collect_minor();

  // Allocate via the preamble64 inline fast path (first allocation pulls the
  // recycled poisoned block via slow path; subsequent allocations hit the
  // inline fast path into the still-poisoned remainder of the same block).
  void* s0 = test_gc_alloc_scan_inl(24);
  void* s1 = test_gc_alloc_scan_inl(24);
  void* s_small0 = test_gc_alloc_scan_inl(0);
  void* s_small8 = test_gc_alloc_scan_inl(8);
  void* s2 = test_gc_alloc_scan_inl(48);
  test_gc_set_alloc_bit_scan_inl((char*)s2 + 24);
  void* s_chunk = test_gc_alloc_scan_inl(1024);
  char* s_mask_base = pick_cross_word_base(s_chunk);
  test_gc_set_alloc_bits_mask_scan_inl(s_mask_base, 0);
  test_gc_set_alloc_bits_mask_scan_inl(s_mask_base,
                                       (1ULL << 0) | (1ULL << 3) | (1ULL << 6));

  void* n0 = test_gc_alloc_noscan_inl(24);
  void* n1 = test_gc_alloc_noscan_inl(24);
  void* n_small0 = test_gc_alloc_noscan_inl(0);
  void* n_small8 = test_gc_alloc_noscan_inl(8);
  void* n2 = test_gc_alloc_noscan_inl(48);
  test_gc_set_alloc_bit_noscan_inl((char*)n2 + 24);
  void* n_chunk = test_gc_alloc_noscan_inl(1024);
  char* n_mask_base = pick_cross_word_base(n_chunk);
  test_gc_set_alloc_bits_mask_noscan_inl(n_mask_base, 0);
  test_gc_set_alloc_bits_mask_noscan_inl(
      n_mask_base, (1ULL << 0) | (1ULL << 3) | (1ULL << 6));

  // Confirm all follow-up allocations stayed inside the recycled poisoned
  // blocks (proving the inline fast path ran rather than allocating fresh
  // zeroed blocks).
  uintptr_t s_blk = block_of(s0);
  assert(block_of(s1) == s_blk);
  assert(block_of(s_small0) == s_blk);
  assert(block_of(s_small8) == s_blk);
  assert(block_of(s2) == s_blk);
  assert(block_of(s_chunk) == s_blk);

  uintptr_t n_blk = block_of(n0);
  assert(block_of(n1) == n_blk);
  assert(block_of(n_small0) == n_blk);
  assert(block_of(n_small8) == n_blk);
  assert(block_of(n2) == n_blk);
  assert(block_of(n_chunk) == n_blk);

  // Every recorded `alloc_bits` slot must have its first 16 bytes zeroed so
  // `sk_gc_resolve_mem_to_obj` never dereferences stale bytes as a vtable.
  void* slots[20] = {
      s0,
      s1,
      s_small0,
      s_small8,
      s2,
      (char*)s2 + 24,
      s_chunk,
      s_mask_base,
      s_mask_base + 24,
      s_mask_base + 48,
      n0,
      n1,
      n_small0,
      n_small8,
      n2,
      (char*)n2 + 24,
      n_chunk,
      n_mask_base,
      n_mask_base + 24,
      n_mask_base + 48,
  };
  for (int i = 0; i < 20; i++) {
    uint64_t* w = (uint64_t*)slots[i];
    assert(w[0] == 0);
    assert(w[1] == 0);
  }

  // Keep conservative native stack pointers directly onto every uninitialized
  // slot (volatile pointers in a callee frame below `stack_high`) and run both
  // minor and major GC — must resolve cleanly to NULL with zero crashes.
  void* volatile roots[20];
  assert((uintptr_t)&roots[19] < stack_high);
  for (int i = 0; i < 20; i++) {
    roots[i] = slots[i];
  }
  SKIP_gc_collect_minor();
  SKIP_gc_collect();
  assert(roots[0] == s0 && roots[19] == n_mask_base + 48);
}

int main(void) {
  volatile uintptr_t stack_anchor = 0;
  run_test((uintptr_t)&stack_anchor);
  printf("GC inline alloc header checks: OK\n");
  return 0;
}
