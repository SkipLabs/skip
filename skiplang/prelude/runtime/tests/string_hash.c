// Standalone native and Wasm regression tests for versioned sk_string_set_hash
// (weak SKIP_string_hash_version = 1 default vs strong override to 2).
#ifdef SKIP32
#define STRING_HASH_TEST_WASM 1
#else
#define SKIP64 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#endif

#include "../string.c"

#ifdef STRING_HASH_TEST_WASM
#define check(cond)               \
  do {                            \
    if (!(cond)) return __LINE__; \
  } while (0)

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

double SKIP_js_parse_float(char* str) {
  (void)str;
  __builtin_trap();
}
#else
#define check(cond) assert(cond)
#endif

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

__attribute__((noreturn)) void SKIP_throw_cruntime(int32_t code) {
  (void)code;
  __builtin_trap();
}

char* SKIP_Obstack_alloc(size_t size) {
  (void)size;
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

int d2s_buffered_n(double f, char* result) {
  (void)f;
  (void)result;
  __builtin_trap();
}

enum Status s2d_n(const char* buffer, const int len, double* result) {
  (void)buffer;
  (void)len;
  (void)result;
  __builtin_trap();
}

// Skip strings allocated by the obstack or emitted statically are always
// aligned to at least sk_class_inst_t (8 bytes on 64-bit) so SKIP_is_string's
// vtable-slot load is aligned under UBSan.
typedef struct {
  _Alignas(sk_class_inst_t) sk_string_t header;
  char data[256];
} test_string_t;

static uint32_t hash_bytes(const void* bytes, uint32_t len) {
  test_string_t s;
  s.header.size = len;
  s.header.hash = 0;
  if (len > 0) memcpy(s.data, bytes, len);
  s.data[len] = '\0';
  sk_string_set_hash(s.data);
  if (!SKIP_is_string(s.data)) return 0;
  return (uint32_t)SKIP_String_hash(s.data);
}

static uint32_t expected_v2(const void* bytes, uint32_t len) {
  uint64_t h = sk_rapidhash_bytes(bytes, len, SK_HASH_SEED);
  return ((uint32_t)(h ^ (h >> 32))) | 0x2u;
}

int run_string_hash_tests(uint32_t expected_version) {
  check(SKIP_string_hash_version == expected_version);

  if (expected_version == 1) {
    // Legacy v1 hashes: acc = acc * 31 + byte; acc |= 0x2.
    check(hash_bytes("", 0) == 2u);
    check(hash_bytes("abc", 3) == 96354u);
    check(hash_bytes("hello", 5) == 99162322u);
    return 0;
  }

  check(expected_version >= 2);

  // Pinned v2 rapidhash vectors (verified identical on 128-bit native and
  // 32-bit-limb Wasm).
  check(hash_bytes("", 0) == 0x2e853f3bu);
  check(hash_bytes("a", 1) == 0xbad3dd96u);
  check(hash_bytes("ab", 2) == 0x0804796au);
  check(hash_bytes("abc", 3) == 0xbc18c58eu);
  check(hash_bytes("abc", 3) != 96354u);
  check(hash_bytes("abcd", 4) == 0xd9eb4d76u);
  check(hash_bytes("hello", 5) == 0x98ab705fu);
  check(hash_bytes("hello", 5) != 99162322u);
  check(hash_bytes("0123456789abcdef", 16) == 0xdbb928a3u);
  check(hash_bytes("0123456789abcdef0", 17) == 0x2c3fc98fu);
  check(hash_bytes("0123456789abcdef0123456789abcdef", 32) == 0x5b6368ffu);
  check(hash_bytes("0123456789abcdef0123456789abcdef0", 33) == 0xbf6c0e1au);
  check(hash_bytes("0123456789abcdef0123456789abcdef0123456789abcdef", 48) ==
        0x8c6b917bu);
  check(hash_bytes("0123456789abcdef0123456789abcdef0123456789abcdef0", 49) ==
        0x04b7d893u);

  // Multi-byte UTF-8 (2-, 3-, and 4-byte sequences with bytes >= 0x80).
  static const unsigned char utf8_sample[] = {
      'c',  'a',  'f', 0xc3, 0xa9, ' ',  0xe2,
      0x82, 0xac, ' ', 0xf0, 0x9f, 0x9a, 0x80,
  };
  check(hash_bytes(utf8_sample, sizeof(utf8_sample)) == 0x20414fc7u);

  // Cover every rapidhash length regime and verify tag bit 1.
  unsigned char buf[200];
  for (uint32_t i = 0; i < sizeof(buf); i++) {
    buf[i] = (unsigned char)((i * 37u + 13u) & 0xffu);
  }
  static const uint32_t lengths[] = {
      0,  1,  2,  3,  4,  5,  7,  8,  9,  12, 15, 16,  17,  24,
      31, 32, 33, 40, 47, 48, 49, 64, 95, 96, 97, 144, 200,
  };
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
    uint32_t len = lengths[i];
    uint32_t got = hash_bytes(buf, len);
    check((got & 0x2u) == 0x2u);
    check(got == expected_v2(buf, len));
  }
  check(hash_bytes(buf, 200) == 0x2af9ef62u);

  // Embedded NUL bytes: hash must honor sk_string_t.size, not stop at '\0'.
  static const char nul_a[3] = {'a', '\0', 'b'};
  static const char nul_b[3] = {'a', '\0', 'c'};
  check(hash_bytes(nul_a, 3) != hash_bytes(nul_b, 3));

  return 0;
}

#ifndef STRING_HASH_TEST_WASM
int main(int argc, char** argv) {
  uint32_t expected_version =
      (argc > 1 && strcmp(argv[1], "v2") == 0) ? 2u : 1u;
  int rc = run_string_hash_tests(expected_version);
  assert(rc == 0);
  printf("sk_string_set_hash v%u checks: OK\n", expected_version);
  return 0;
}
#endif
