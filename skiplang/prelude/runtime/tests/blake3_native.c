// Portable native UBSan test of SKIP_blake3_128_string and
// SKIP_blake3_128_combine (runtime/blake3.c) against official BLAKE3 v1.0
// test vectors (single block, multi-block, single chunk, and multi-chunk
// Merkle trees).
#define SKIP64 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../blake3.c"

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

static struct {
  sk_string_t header;
  char data[4096];
} input_buf;

static uint8_t raw_buf[4112];

static SkipUInt128 hash_str(const uint8_t* bytes, size_t len) {
  assert(len < sizeof(input_buf.data));
  input_buf.header.size = (uint32_t)len;
  input_buf.header.hash = 2;
  if (len > 0) {
    memcpy(input_buf.data, bytes, len);
  }
  input_buf.data[len] = '\0';
  return SKIP_blake3_128_string(input_buf.data);
}

static void expect_vec(const uint8_t* bytes, size_t len, uint64_t exp_hi,
                       uint64_t exp_lo) {
  SkipUInt128 got = hash_str(bytes, len);
  uint64_t got_lo = (uint64_t)got;
  uint64_t got_hi = (uint64_t)(got >> 64);
  if (got_hi != exp_hi || got_lo != exp_lo) {
    fprintf(stderr,
            "SKIP_blake3_128_string mismatch len=%zu: "
            "got %016llx%016llx, expected %016llx%016llx\n",
            len, (unsigned long long)got_hi, (unsigned long long)got_lo,
            (unsigned long long)exp_hi, (unsigned long long)exp_lo);
    assert(0);
  }

  // Also test unaligned offsets (0..7).
  for (size_t off = 0; off < 8; off++) {
    if (len > 0) {
      memcpy(raw_buf + off, bytes, len);
    }
    uint8_t out16[16];
    sk_blake3_128_bytes(raw_buf + off, len, out16);
    SkipUInt128 u = blake3_pack_u128(out16);
    if (u != got) {
      fprintf(stderr,
              "sk_blake3_128_bytes unaligned mismatch len=%zu off=%zu\n", len,
              off);
      assert(0);
    }
  }
}

int main(void) {
  // Exact ASCII strings.
  expect_vec((const uint8_t*)"", 0, UINT64_C(0xaf1349b9f5f9a1a6),
             UINT64_C(0xa0404dea36dcc949));
  expect_vec((const uint8_t*)"abc", 3, UINT64_C(0x6437b3ac38465133),
             UINT64_C(0xffb63b75273a8db5));
  expect_vec((const uint8_t*)"hello", 5, UINT64_C(0xea8f163db3868292),
             UINT64_C(0x5e4491c5e58d4bb3));

  // Official BLAKE3 test_vectors.json pattern: input[i] = i % 251.
  static uint8_t pat[4096];
  for (size_t i = 0; i < sizeof(pat); i++) {
    pat[i] = (uint8_t)(i % 251);
  }
  expect_vec(pat, 1, UINT64_C(0x2d3adedff11b61f1),
             UINT64_C(0x4c886e35afa03673));
  expect_vec(pat, 2, UINT64_C(0x7b7015bb92cf0b31),
             UINT64_C(0x8037702a6cdd81de));
  expect_vec(pat, 3, UINT64_C(0xe1be4d7a8ab5560a),
             UINT64_C(0xa4199eea339849ba));
  expect_vec(pat, 64, UINT64_C(0x4eed7141ea4a5cd4),
             UINT64_C(0xb788606bd23f46e2));
  expect_vec(pat, 65, UINT64_C(0xde1e5fa0be70df6d),
             UINT64_C(0x2be8fffd0e99ceaa));
  expect_vec(pat, 1024, UINT64_C(0x42214739f095a406),
             UINT64_C(0xf3fc83deb889744a));
  expect_vec(pat, 1025, UINT64_C(0xd00278ae47eb27b3),
             UINT64_C(0x4faecf67b4fe263f));
  expect_vec(pat, 2048, UINT64_C(0xe776b6028c7cd22a),
             UINT64_C(0x4d0ba182a8bf6220));
  expect_vec(pat, 2049, UINT64_C(0x5f4d72f40d7a5f82),
             UINT64_C(0xb15ca2b2e44b1de3));
  expect_vec(pat, 3072, UINT64_C(0xb98cb0ff3623be03),
             UINT64_C(0x326b373de6b90952));

  // combine128 is deterministic and asymmetric.
  SkipUInt128 c_ab = SKIP_blake3_128_combine(1, 2, 3, 4);
  SkipUInt128 c_ba = SKIP_blake3_128_combine(3, 4, 1, 2);
  assert(c_ab == SKIP_blake3_128_combine(1, 2, 3, 4));
  assert(c_ab != c_ba);

  printf("Native SKIP_blake3_128_string matches BLAKE3 reference vectors.\n");
  return 0;
}
