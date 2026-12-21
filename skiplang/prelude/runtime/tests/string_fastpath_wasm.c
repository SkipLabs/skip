// Standalone Wasm32 test for preamble32.ll's SKIP_String_eq cached-header
// fast path (mistralai/skip#309). run.sh compiles preamble32.ll with a thin
// IR caller and links it against the real string.c (SKIP32) below. The test
// verifies that the preamble wrapper agrees with SKIP_String_cmp == 0 -- the
// pre-fast-path definition of SKIP_String_eq -- on every case: pointer
// equality, equal-content distinct pointers, different sizes/hashes,
// early- and late-different content, deliberate hash collisions, empty
// strings, UTF-8 with embedded NUL/0xFF bytes, and string data pointers that
// are 4 mod 8 (wasm32 heap strings are only 4-byte aligned, so the 8-byte
// header load must use align 4 and still read the right bytes).
#include <stddef.h>
#include <stdint.h>

#include "../string.c"

// Minimal wasm32 (-nostdlib) runtime stubs, mirroring string_hash.c.
void* memcpy(void* restrict dst, const void* restrict src, size_t n) {
  unsigned char* d = (unsigned char*)dst;
  const unsigned char* s = (const unsigned char*)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
  return dst;
}

void* memset(void* b, int c, size_t len) {
  unsigned char* d = (unsigned char*)b;
  for (size_t i = 0; i < len; i++) d[i] = (unsigned char)c;
  return b;
}

__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t code) {
  (void)code;
  __builtin_trap();
}

uint32_t SKIP_getArraySize(char* obj) {
  (void)obj;
  __builtin_trap();
}

void SKIP_invalid_utf8(void) {
  __builtin_trap();
}

char* SKIP_floatToString(double f) {
  (void)f;
  __builtin_trap();
}

int d2s_skip_buffered_n(double f, char* result) {
  (void)f;
  (void)result;
  __builtin_trap();
}

enum Status s2d_n_size(const char* buffer, const size_t len, double* result) {
  (void)buffer;
  (void)len;
  (void)result;
  __builtin_trap();
}

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

// Bump allocator over an 8-aligned static heap. Returns 4-byte-aligned
// pointers like the wasm32 obstack, so string data pointers land in both
// mod-8 classes depending on allocation sizes.
static uint64_t heap[8192];
static size_t heap_off = 0;

char* SKIP_Obstack_alloc(size_t size) {
  size_t aligned = (heap_off + 3u) & ~(size_t)3u;
  if (aligned + size > sizeof(heap)) __builtin_trap();
  char* p = (char*)heap + aligned;
  heap_off = aligned + size;
  return p;
}

// Defined in the LLVM IR wrapper compiled with preamble32.ll (see run.sh
// run_wasm_string_fastpath).
extern _Bool test_preamble_string_eq(char* a, char* b);

#define check(cond)               \
  do {                            \
    if (!(cond)) return __LINE__; \
  } while (0)

static char* make_str(const char* data, uint32_t size) {
  char* s = sk_string_alloc(size);
  if (size > 0) memcpy(s, data, size);
  sk_string_set_hash(s);
  return s;
}

// Force the next allocation into the requested mod-8 offset class (the heap
// base is 8-aligned and allocations are 4-aligned, so one 4-byte dummy
// allocation flips the class). String data starts at allocation + 8, so the
// data pointer keeps the allocation's mod-8 class.
static void force_next_mod8(uint32_t mod8) {
  size_t aligned = (heap_off + 3u) & ~(size_t)3u;
  if ((uint32_t)(aligned & 7u) != mod8) {
    char* dummy = SKIP_Obstack_alloc(4);
    (void)dummy;
  }
}

// Golden reference: the pre-fast-path definition of SKIP_String_eq.
static int ref_eq(char* a, char* b) {
  return SKIP_String_cmp((unsigned char*)a, (unsigned char*)b) == 0;
}

// Every pair must agree with the reference in both argument orders.
#define check_pair(a, b)                                  \
  do {                                                    \
    check(test_preamble_string_eq(a, b) == ref_eq(a, b)); \
    check(test_preamble_string_eq(b, a) == ref_eq(b, a)); \
  } while (0)

static char big_a[4096];
static char big_b[4096];

int run_string_fastpath_wasm_tests(void) {
  // Pointer equality short-circuits; distinct empty strings are equal.
  char* empty1 = make_str("", 0);
  char* empty2 = make_str("", 0);
  check(test_preamble_string_eq(empty1, empty1));
  check_pair(empty1, empty2);

  char* hello1 = make_str("hello", 5);
  char* hello2 = make_str("hello", 5);
  char* world = make_str("world", 5);    // same size, different content/hash
  char* longer = make_str("hello!", 6);  // different size
  check(test_preamble_string_eq(hello1, hello1));
  check_pair(hello1, hello2);  // equal content, distinct pointers
  check_pair(hello1, world);
  check_pair(hello1, longer);
  check_pair(empty1, hello1);  // empty vs non-empty

  // UTF-8 with an embedded NUL and a 0xFF byte: equality is byte-based.
  const char utf8_bytes[] = {(char)0xC3, (char)0xA9, (char)0xE2, (char)0x82,
                             (char)0xAC, (char)0x00, (char)0xFF};
  const char utf8_diff[] = {(char)0xC3, (char)0xA9, (char)0xE2, (char)0x82,
                            (char)0xAC, (char)0x00, (char)0xFE};
  char* utf8_a = make_str(utf8_bytes, sizeof(utf8_bytes));
  char* utf8_b = make_str(utf8_bytes, sizeof(utf8_bytes));
  char* utf8_c = make_str(utf8_diff, sizeof(utf8_diff));
  check_pair(utf8_a, utf8_b);
  check_pair(utf8_a, utf8_c);  // differ only in the last byte

  // Early-different and late-different content at scale.
  for (size_t i = 0; i < sizeof(big_a); i++) big_a[i] = big_b[i] = 'a';
  char* big1 = make_str(big_a, sizeof(big_a));
  char* big2 = make_str(big_b, sizeof(big_b));
  check_pair(big1, big2);  // equal at scale
  big_b[0] = 'b';
  char* big_diff0 = make_str(big_b, sizeof(big_b));
  check_pair(big1, big_diff0);  // differ at byte 0
  big_b[0] = 'a';
  big_b[sizeof(big_b) - 1] = 'b';
  char* big_diff_last = make_str(big_b, sizeof(big_b));
  check_pair(big1, big_diff_last);  // differ at the last byte (hash differs)

  // Deliberate hash collision (modelled on string_fastpath_native.c): same
  // size + same forged hash but different bytes must still fall through to
  // the byte comparison and return false.
  char* col1 = make_str("abcde", 5);
  char* col2 = make_str("abcdx", 5);
  get_sk_string(col2)->hash = get_sk_string(col1)->hash;
  check(!test_preamble_string_eq(col1, col2));
  check(!test_preamble_string_eq(col2, col1));
  check(test_preamble_string_eq(col1, col1));

  // 4-mod-8-aligned data pointers: the header is loaded as one i64 with
  // align 4, so strings whose data pointer is 4 mod 8 must still compare
  // correctly, including mixed alignment classes within a pair.
  force_next_mod8(4);
  char* mis_a = make_str("hello", 5);
  check(((uintptr_t)mis_a & 7u) == 4u);
  force_next_mod8(4);
  char* mis_b = make_str("hello", 5);
  check(((uintptr_t)mis_b & 7u) == 4u);
  force_next_mod8(4);
  char* mis_c = make_str("world", 5);
  check(((uintptr_t)mis_c & 7u) == 4u);
  check(test_preamble_string_eq(mis_a, mis_a));
  check_pair(mis_a, mis_b);
  check_pair(mis_a, mis_c);
  force_next_mod8(0);
  char* aligned = make_str("hello", 5);
  check(((uintptr_t)aligned & 7u) == 0u);
  check_pair(mis_a, aligned);

  // Tag bit: created strings are still recognized as strings (hash bit 1).
  check(SKIP_is_string(mis_a));
  check(SKIP_is_string(empty1));

  return 0;
}
