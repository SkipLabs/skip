// Portable native UBSan test of SKIP_xxh3_128_string and
// SKIP_xxh3_128_combine (runtime/xxh3.c) against official XXH3_128bits
// reference vectors from xxhsum -H2 (v0.8.4).
#define SKIP64 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../xxh3.c"

sk_string_t* get_sk_string(char* obj) {
  return container_of(obj, sk_string_t, data);
}

static struct {
  sk_string_t header;
  char data[3000];
} input_buf;

static uint8_t raw_buf[3016];

static SkipUInt128 hash_str(const uint8_t* bytes, size_t len, uint64_t seed) {
  assert(len < sizeof(input_buf.data));
  input_buf.header.size = (uint32_t)len;
  input_buf.header.hash = 2;
  if (len > 0) {
    memcpy(input_buf.data, bytes, len);
  }
  input_buf.data[len] = '\0';
  return SKIP_xxh3_128_string(input_buf.data, (SkipInt)seed);
}

static void expect_vec(const uint8_t* bytes, size_t len, uint64_t seed,
                       uint64_t exp_hi, uint64_t exp_lo) {
  SkipUInt128 got = hash_str(bytes, len, seed);
  uint64_t got_lo = (uint64_t)got;
  uint64_t got_hi = (uint64_t)(got >> 64);
  if (got_hi != exp_hi || got_lo != exp_lo) {
    fprintf(stderr,
            "SKIP_xxh3_128_string mismatch len=%zu seed=0x%llx: "
            "got %016llx%016llx, expected %016llx%016llx\n",
            len, (unsigned long long)seed, (unsigned long long)got_hi,
            (unsigned long long)got_lo, (unsigned long long)exp_hi,
            (unsigned long long)exp_lo);
    assert(0);
  }

  // Also test unaligned offsets (0..7).
  for (size_t off = 0; off < 8; off++) {
    if (len > 0) {
      memcpy(raw_buf + off, bytes, len);
    }
    xxh3_u128_t r = sk_xxh3_128_bytes(raw_buf + off, len, seed);
    if (r.high64 != exp_hi || r.low64 != exp_lo) {
      fprintf(stderr, "sk_xxh3_128_bytes unaligned mismatch len=%zu off=%zu\n",
              len, off);
      assert(0);
    }
  }
}

int main(void) {
  // Exact strings verified with `xxhsum -H2`.
  expect_vec((const uint8_t*)"", 0, 0, UINT64_C(0x99aa06d3014798d8),
             UINT64_C(0x6001c324468d497f));
  expect_vec((const uint8_t*)"abc", 3, 0, UINT64_C(0x06b05ab6733a6185),
             UINT64_C(0x78af5f94892f3950));
  expect_vec((const uint8_t*)"hello", 5, 0, UINT64_C(0xb5e9c1ad071b3e7f),
             UINT64_C(0xc779cfaa5e523818));

  // Synthetic byte pattern covering all XXH3_128bits length regimes
  // (0, 1..3, 4..8, 9..16, 17..128, 129..240, 241..1024, >1024).
  static uint8_t pat[2500];
  for (size_t i = 0; i < sizeof(pat); i++) {
    pat[i] = (uint8_t)((i * 131 + 17) & 0xff);
  }
  expect_vec(pat, 1, 0, UINT64_C(0xf46d8182f5a4994a),
             UINT64_C(0xf319fe2bdfcdfebd));
  expect_vec(pat, 4, 0, UINT64_C(0xc867fd251db3e6d7),
             UINT64_C(0xb7a8c115066c18e7));
  expect_vec(pat, 8, 0, UINT64_C(0xc1dcf76c2349c002),
             UINT64_C(0x60bc8bccebcb0734));
  expect_vec(pat, 9, 0, UINT64_C(0x02d0cd6fb1a9d265),
             UINT64_C(0xf11ccf925dc0bf79));
  expect_vec(pat, 16, 0, UINT64_C(0x086a52d17f54b78c),
             UINT64_C(0x9803f5a245db3129));
  expect_vec(pat, 17, 0, UINT64_C(0x4721ae433384feed),
             UINT64_C(0xc2f249861431c09e));
  expect_vec(pat, 128, 0, UINT64_C(0xd25fb3a54bc43c6e),
             UINT64_C(0x37906c780c01150d));
  expect_vec(pat, 129, 0, UINT64_C(0xce245f502a54b831),
             UINT64_C(0x3dc26c2565608a13));
  expect_vec(pat, 240, 0, UINT64_C(0xb39403b41f31eeaf),
             UINT64_C(0xe1a4f0922856b524));
  expect_vec(pat, 241, 0, UINT64_C(0x06229596e1de710a),
             UINT64_C(0xed93572e52acac83));
  expect_vec(pat, 1024, 0, UINT64_C(0x73e0806b4c7d6bbc),
             UINT64_C(0xf0c5763fadfacd25));
  expect_vec(pat, 2500, 0, UINT64_C(0x420e1e3927920a32),
             UINT64_C(0x0fc7eeea7a60708b));

  // Non-zero seed changes output across all length regimes.
  uint64_t seed = UINT64_C(0x9e3779b185ebca87);
  size_t seed_lens[] = {0, 3, 5, 12, 32, 160, 300, 1200};
  for (size_t i = 0; i < sizeof(seed_lens) / sizeof(seed_lens[0]); i++) {
    SkipUInt128 h0 = hash_str(pat, seed_lens[i], 0);
    SkipUInt128 h1 = hash_str(pat, seed_lens[i], seed);
    assert(h0 != h1);
  }

  // combine128 is deterministic and asymmetric.
  SkipUInt128 c_ab = SKIP_xxh3_128_combine(1, 2, 3, 4);
  SkipUInt128 c_ba = SKIP_xxh3_128_combine(3, 4, 1, 2);
  assert(c_ab == SKIP_xxh3_128_combine(1, 2, 3, 4));
  assert(c_ab != c_ba);

  printf(
      "Native SKIP_xxh3_128_string matches XXH3_128bits reference vectors.\n");
  return 0;
}
