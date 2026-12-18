// Standalone native test for preamble64.ll's SKIP_String_eq fast path and
// inlined SKIP_String_hash / SKIP_String_byteSize / SKIP_String_getByte.
#define SKIP64 1
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../string.c"

// Defined in the LLVM IR wrapper compiled with preamble64.ll at -O0 and -O2.
extern bool test_preamble_string_eq(char* a, char* b);
extern uint64_t test_preamble_string_hash(char* s);
extern uint32_t test_preamble_string_byte_size(char* s);
extern uint8_t test_preamble_string_get_byte(char* s, uint64_t idx);

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}
char* SKIP_Obstack_alloc(size_t size) {
  void* p = malloc(size);
  assert(p != NULL);
  return (char*)p;
}
uint32_t SKIP_getArraySize(char* arr) {
  (void)arr;
  abort();
}
void SKIP_invalid_utf8(void) {
  abort();
}
char* SKIP_floatToString(double origf) {
  (void)origf;
  abort();
}
int d2s_skip_buffered_n(double f, char* result) {
  (void)f;
  (void)result;
  abort();
}
enum Status s2d_n_size(const char* buffer, const size_t len, double* result) {
  (void)buffer;
  (void)len;
  (void)result;
  abort();
}
__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t code) {
  (void)code;
  abort();
}

static char* make_str(const char* data, uint32_t size) {
  char* s = sk_string_alloc(size);
  if (size > 0) memcpy(s, data, size);
  sk_string_set_hash(s);
  return s;
}

static void free_str(char* s) {
  free(get_sk_string(s));
}

int main(void) {
  char* empty1 = make_str("", 0);
  char* empty2 = make_str("", 0);
  char* hello1 = make_str("hello", 5);
  char* hello2 = make_str("hello", 5);
  char* world = make_str("world", 5);
  char* longer = make_str("hello!", 6);
  const char utf8_bytes[] = {(char)0xC3, (char)0xA9, (char)0xE2, (char)0x82,
                             (char)0xAC, (char)0x00, (char)0xFF};
  char* utf8_a = make_str(utf8_bytes, sizeof(utf8_bytes));
  char* utf8_b = make_str(utf8_bytes, sizeof(utf8_bytes));

  // Same-pointer fast path.
  assert(test_preamble_string_eq(empty1, empty1));
  assert(test_preamble_string_eq(hello1, hello1));

  // Distinct pointers with identical bytes (empty, ASCII, UTF-8 + NUL + 0xFF).
  assert(test_preamble_string_eq(empty1, empty2));
  assert(test_preamble_string_eq(hello1, hello2));
  assert(test_preamble_string_eq(utf8_a, utf8_b));

  // Different content / different lengths (rejected via header compare).
  assert(!test_preamble_string_eq(hello1, world));
  assert(!test_preamble_string_eq(hello1, longer));
  assert(!test_preamble_string_eq(empty1, hello1));

  // Synthetic hash collision (same hash + same size, different bytes) must
  // still fall through to memcmp and return false.
  char* col1 = make_str("abcde", 5);
  char* col2 = make_str("abcdx", 5);
  get_sk_string(col2)->hash = get_sk_string(col1)->hash;
  assert(!test_preamble_string_eq(col1, col2));

  // Verify hash (zero-extended uint32 -> uint64 even with bit 31 set),
  // byteSize, and getByte (unsigned 0..255) match string.c exactly.
  char* all[] = {empty1, hello1, world, longer, utf8_a};
  for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
    char* s = all[i];
    assert(test_preamble_string_hash(s) == SKIP_String_hash(s));
    assert(test_preamble_string_byte_size(s) == SKIP_String_byteSize(s));
    uint32_t sz = SKIP_String_byteSize(s);
    for (uint32_t j = 0; j < sz; j++) {
      assert(test_preamble_string_get_byte(s, j) ==
             SKIP_String_getByte((unsigned char*)s, j));
    }
  }

  // Explicitly test bit 31 set in hash: must zero-extend, never sign-extend.
  get_sk_string(col1)->hash = 0x80000002u;
  assert(test_preamble_string_hash(col1) == UINT64_C(0x80000002));
  assert(test_preamble_string_hash(col1) == SKIP_String_hash(col1));

  // High byte (0xFF) via getByte must zero-extend to 255.
  assert(test_preamble_string_get_byte(utf8_a, 6) == 0xFFu);

  free_str(empty1);
  free_str(empty2);
  free_str(hello1);
  free_str(hello2);
  free_str(world);
  free_str(longer);
  free_str(utf8_a);
  free_str(utf8_b);
  free_str(col1);
  free_str(col2);

  puts("string fastpath native: OK");
  return 0;
}
