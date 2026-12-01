/*
 * Portable scalar implementation of XXH3_128bits / XXH3_128bits_withSeed
 * following the official xxHash v0.8 specification. Zero libc dependencies
 * so the same code compiles cleanly for native SKIP64 and freestanding
 * Wasm32 SKIP32, producing bit-for-bit identical digests.
 *
 * Adapted from xxHash (https://github.com/Cyan4973/xxHash):
 * Copyright (C) 2012-2023 Yann Collet
 *
 * BSD 2-Clause License (https://www.opensource.org/licenses/bsd-license.php)
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * * Redistributions of source code must retain the above copyright notice,
 *   this list of conditions and the following disclaimer.
 * * Redistributions in binary form must reproduce the above copyright notice,
 *   this list of conditions and the following disclaimer in the documentation
 *   and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "runtime.h"

#define XXH3_PRIME32_1 UINT32_C(0x9E3779B1)
#define XXH3_PRIME32_2 UINT32_C(0x85EBCA77)
#define XXH3_PRIME32_3 UINT32_C(0xC2B2AE3D)

#define XXH3_PRIME64_1 UINT64_C(0x9E3779B185EBCA87)
#define XXH3_PRIME64_2 UINT64_C(0xC2B2AE3D27D4EB4F)
#define XXH3_PRIME64_3 UINT64_C(0x165667B19E3779F9)
#define XXH3_PRIME64_4 UINT64_C(0x85EBCA77C2B2AE63)
#define XXH3_PRIME64_5 UINT64_C(0x27D4EB2F165667C5)

#define XXH3_PRIME_MX1 UINT64_C(0x165667919E3779F9)
#define XXH3_PRIME_MX2 UINT64_C(0x9FB21C651E98DF25)

#define XXH3_SECRET_DEFAULT_SIZE 192
#define XXH3_STRIPE_LEN 64
#define XXH3_SECRET_CONSUME_RATE 8
#define XXH3_ACC_NB 8
#define XXH3_MIDSIZE_MAX 240
#define XXH3_MIDSIZE_STARTOFFSET 3
#define XXH3_MIDSIZE_LASTOFFSET 17
#define XXH3_SECRET_LASTACC_START 7
#define XXH3_SECRET_MERGEACCS_START 11

static const uint8_t xxh3_kSecret[XXH3_SECRET_DEFAULT_SIZE] = {
    0xb8, 0xfe, 0x6c, 0x39, 0x23, 0xa4, 0x4b, 0xbe, 0x7c, 0x01, 0x81, 0x2c,
    0xf7, 0x21, 0xad, 0x1c, 0xde, 0xd4, 0x6d, 0xe9, 0x83, 0x90, 0x97, 0xdb,
    0x72, 0x40, 0xa4, 0xa4, 0xb7, 0xb3, 0x67, 0x1f, 0xcb, 0x79, 0xe6, 0x4e,
    0xcc, 0xc0, 0xe5, 0x78, 0x82, 0x5a, 0xd0, 0x7d, 0xcc, 0xff, 0x72, 0x21,
    0xb8, 0x08, 0x46, 0x74, 0xf7, 0x43, 0x24, 0x8e, 0xe0, 0x35, 0x90, 0xe6,
    0x81, 0x3a, 0x26, 0x4c, 0x3c, 0x28, 0x52, 0xbb, 0x91, 0xc3, 0x00, 0xcb,
    0x88, 0xd0, 0x65, 0x8b, 0x1b, 0x53, 0x2e, 0xa3, 0x71, 0x64, 0x48, 0x97,
    0xa2, 0x0d, 0xf9, 0x4e, 0x38, 0x19, 0xef, 0x46, 0xa9, 0xde, 0xac, 0xd8,
    0xa8, 0xfa, 0x76, 0x3f, 0xe3, 0x9c, 0x34, 0x3f, 0xf9, 0xdc, 0xbb, 0xc7,
    0xc7, 0x0b, 0x4f, 0x1d, 0x8a, 0x51, 0xe0, 0x4b, 0xcd, 0xb4, 0x59, 0x31,
    0xc8, 0x9f, 0x7e, 0xc9, 0xd9, 0x78, 0x73, 0x64, 0xea, 0xc5, 0xac, 0x83,
    0x34, 0xd3, 0xeb, 0xc3, 0xc5, 0x81, 0xa0, 0xff, 0xfa, 0x13, 0x63, 0xeb,
    0x17, 0x0d, 0xdd, 0x51, 0xb7, 0xf0, 0xda, 0x49, 0xd3, 0x16, 0x55, 0x26,
    0x29, 0xd4, 0x68, 0x9e, 0x2b, 0x16, 0xbe, 0x58, 0x7d, 0x47, 0xa1, 0xfc,
    0x8f, 0xf8, 0xb8, 0xd1, 0x7a, 0xd0, 0x31, 0xce, 0x45, 0xcb, 0x3a, 0x8f,
    0x95, 0x16, 0x04, 0x28, 0xaf, 0xd7, 0xfb, 0xca, 0xbb, 0x4b, 0x40, 0x7e,
};

typedef struct {
  uint64_t low64;
  uint64_t high64;
} xxh3_u128_t;

static inline uint32_t xxh3_read32le(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline uint64_t xxh3_read64le(const uint8_t* p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline void xxh3_write64le(uint8_t* dst, uint64_t v) {
  memcpy(dst, &v, sizeof(v));
}

static inline uint32_t xxh3_swap32(uint32_t x) {
  return __builtin_bswap32(x);
}

static inline uint64_t xxh3_swap64(uint64_t x) {
  return __builtin_bswap64(x);
}

static inline uint32_t xxh3_rotl32(uint32_t x, unsigned int r) {
  return (x << r) | (x >> (32 - r));
}

static inline uint64_t xxh3_xorshift64(uint64_t v64, int shift) {
  return v64 ^ (v64 >> shift);
}

static inline uint64_t xxh3_mul32to64(uint32_t x, uint32_t y) {
  return (uint64_t)x * (uint64_t)y;
}

static inline xxh3_u128_t xxh3_mul64to128(uint64_t lhs, uint64_t rhs) {
  SkipUInt128 product = (SkipUInt128)lhs * (SkipUInt128)rhs;
  xxh3_u128_t r;
  r.low64 = (uint64_t)product;
  r.high64 = (uint64_t)(product >> 64);
  return r;
}

static inline uint64_t xxh3_mul128_fold64(uint64_t lhs, uint64_t rhs) {
  xxh3_u128_t p = xxh3_mul64to128(lhs, rhs);
  return p.low64 ^ p.high64;
}

static inline uint64_t xxh3_xxh64_avalanche(uint64_t h) {
  h ^= h >> 33;
  h *= XXH3_PRIME64_2;
  h ^= h >> 29;
  h *= XXH3_PRIME64_3;
  h ^= h >> 32;
  return h;
}

static inline uint64_t xxh3_avalanche(uint64_t h) {
  h = xxh3_xorshift64(h, 37);
  h *= XXH3_PRIME_MX1;
  h = xxh3_xorshift64(h, 32);
  return h;
}

static inline xxh3_u128_t xxh3_len_1to3_128b(const uint8_t* input, size_t len,
                                             const uint8_t* secret,
                                             uint64_t seed) {
  uint8_t c1 = input[0];
  uint8_t c2 = input[len >> 1];
  uint8_t c3 = input[len - 1];
  uint32_t combinedl = ((uint32_t)c1 << 16) | ((uint32_t)c2 << 24) |
                       ((uint32_t)c3 << 0) | ((uint32_t)len << 8);
  uint32_t combinedh = xxh3_rotl32(xxh3_swap32(combinedl), 13);
  uint64_t bitflipl =
      (uint64_t)(xxh3_read32le(secret) ^ xxh3_read32le(secret + 4)) + seed;
  uint64_t bitfliph =
      (uint64_t)(xxh3_read32le(secret + 8) ^ xxh3_read32le(secret + 12)) - seed;
  uint64_t keyed_lo = (uint64_t)combinedl ^ bitflipl;
  uint64_t keyed_hi = (uint64_t)combinedh ^ bitfliph;
  xxh3_u128_t h128;
  h128.low64 = xxh3_xxh64_avalanche(keyed_lo);
  h128.high64 = xxh3_xxh64_avalanche(keyed_hi);
  return h128;
}

static inline xxh3_u128_t xxh3_len_4to8_128b(const uint8_t* input, size_t len,
                                             const uint8_t* secret,
                                             uint64_t seed) {
  seed ^= (uint64_t)xxh3_swap32((uint32_t)seed) << 32;
  uint32_t input_lo = xxh3_read32le(input);
  uint32_t input_hi = xxh3_read32le(input + len - 4);
  uint64_t input_64 = input_lo + ((uint64_t)input_hi << 32);
  uint64_t bitflip =
      (xxh3_read64le(secret + 16) ^ xxh3_read64le(secret + 24)) ^ seed;
  uint64_t keyed = input_64 ^ bitflip;

  xxh3_u128_t m128 = xxh3_mul64to128(keyed, XXH3_PRIME64_1 + (len << 2));
  m128.high64 += (m128.low64 << 1);
  m128.low64 ^= (m128.high64 >> 3);

  m128.low64 = xxh3_xorshift64(m128.low64, 35);
  m128.low64 *= XXH3_PRIME_MX2;
  m128.low64 = xxh3_xorshift64(m128.low64, 28);
  m128.high64 = xxh3_avalanche(m128.high64);
  return m128;
}

static inline xxh3_u128_t xxh3_len_9to16_128b(const uint8_t* input, size_t len,
                                              const uint8_t* secret,
                                              uint64_t seed) {
  uint64_t bitflipl =
      (xxh3_read64le(secret + 32) ^ xxh3_read64le(secret + 40)) - seed;
  uint64_t bitfliph =
      (xxh3_read64le(secret + 48) ^ xxh3_read64le(secret + 56)) + seed;
  uint64_t input_lo = xxh3_read64le(input);
  uint64_t input_hi = xxh3_read64le(input + len - 8);
  xxh3_u128_t m128 =
      xxh3_mul64to128(input_lo ^ input_hi ^ bitflipl, XXH3_PRIME64_1);
  m128.low64 += ((uint64_t)(len - 1) << 54);
  input_hi ^= bitfliph;
  m128.high64 +=
      input_hi + xxh3_mul32to64((uint32_t)input_hi, XXH3_PRIME32_2 - 1);
  m128.low64 ^= xxh3_swap64(m128.high64);

  xxh3_u128_t h128 = xxh3_mul64to128(m128.low64, XXH3_PRIME64_2);
  h128.high64 += m128.high64 * XXH3_PRIME64_2;
  h128.low64 = xxh3_avalanche(h128.low64);
  h128.high64 = xxh3_avalanche(h128.high64);
  return h128;
}

static inline xxh3_u128_t xxh3_len_0to16_128b(const uint8_t* input, size_t len,
                                              const uint8_t* secret,
                                              uint64_t seed) {
  if (len > 8) return xxh3_len_9to16_128b(input, len, secret, seed);
  if (len >= 4) return xxh3_len_4to8_128b(input, len, secret, seed);
  if (len > 0) return xxh3_len_1to3_128b(input, len, secret, seed);
  xxh3_u128_t h128;
  uint64_t bitflipl = xxh3_read64le(secret + 64) ^ xxh3_read64le(secret + 72);
  uint64_t bitfliph = xxh3_read64le(secret + 80) ^ xxh3_read64le(secret + 88);
  h128.low64 = xxh3_xxh64_avalanche(seed ^ bitflipl);
  h128.high64 = xxh3_xxh64_avalanche(seed ^ bitfliph);
  return h128;
}

static inline xxh3_u128_t xxh3_mix32B(xxh3_u128_t acc, const uint8_t* input_1,
                                      const uint8_t* input_2,
                                      const uint8_t* secret, uint64_t seed) {
  uint64_t i1_lo = xxh3_read64le(input_1);
  uint64_t i1_hi = xxh3_read64le(input_1 + 8);
  uint64_t i2_lo = xxh3_read64le(input_2);
  uint64_t i2_hi = xxh3_read64le(input_2 + 8);

  acc.low64 += xxh3_mul128_fold64(i1_lo ^ (xxh3_read64le(secret) + seed),
                                  i1_hi ^ (xxh3_read64le(secret + 8) - seed));
  acc.low64 ^= i2_lo + i2_hi;

  acc.high64 += xxh3_mul128_fold64(i2_lo ^ (xxh3_read64le(secret + 16) + seed),
                                   i2_hi ^ (xxh3_read64le(secret + 24) - seed));
  acc.high64 ^= i1_lo + i1_hi;
  return acc;
}

static inline xxh3_u128_t xxh3_len_17to128_128b(const uint8_t* input,
                                                size_t len,
                                                const uint8_t* secret,
                                                uint64_t seed) {
  xxh3_u128_t acc;
  acc.low64 = len * XXH3_PRIME64_1;
  acc.high64 = 0;

  if (len > 32) {
    if (len > 64) {
      if (len > 96) {
        acc = xxh3_mix32B(acc, input + 48, input + len - 64, secret + 96, seed);
      }
      acc = xxh3_mix32B(acc, input + 32, input + len - 48, secret + 64, seed);
    }
    acc = xxh3_mix32B(acc, input + 16, input + len - 32, secret + 32, seed);
  }
  acc = xxh3_mix32B(acc, input, input + len - 16, secret, seed);

  xxh3_u128_t h128;
  h128.low64 = acc.low64 + acc.high64;
  h128.high64 = (acc.low64 * XXH3_PRIME64_1) + (acc.high64 * XXH3_PRIME64_4) +
                ((len - seed) * XXH3_PRIME64_2);
  h128.low64 = xxh3_avalanche(h128.low64);
  h128.high64 = (uint64_t)0 - xxh3_avalanche(h128.high64);
  return h128;
}

static xxh3_u128_t xxh3_len_129to240_128b(const uint8_t* input, size_t len,
                                          const uint8_t* secret,
                                          uint64_t seed) {
  xxh3_u128_t acc;
  acc.low64 = len * XXH3_PRIME64_1;
  acc.high64 = 0;

  size_t nbRounds = len / 32;
  for (size_t i = 0; i < 4; i++) {
    acc = xxh3_mix32B(acc, input + (32 * i), input + (32 * i) + 16,
                      secret + (32 * i), seed);
  }
  acc.low64 = xxh3_avalanche(acc.low64);
  acc.high64 = xxh3_avalanche(acc.high64);

  for (size_t i = 4; i < nbRounds; i++) {
    acc = xxh3_mix32B(acc, input + (32 * i), input + (32 * i) + 16,
                      secret + XXH3_MIDSIZE_STARTOFFSET + (32 * (i - 4)), seed);
  }
  acc = xxh3_mix32B(acc, input + len - 16, input + len - 32,
                    secret + 136 - XXH3_MIDSIZE_LASTOFFSET - 16,
                    (uint64_t)0 - seed);

  xxh3_u128_t h128;
  h128.low64 = acc.low64 + acc.high64;
  h128.high64 = (acc.low64 * XXH3_PRIME64_1) + (acc.high64 * XXH3_PRIME64_4) +
                ((len - seed) * XXH3_PRIME64_2);
  h128.low64 = xxh3_avalanche(h128.low64);
  h128.high64 = (uint64_t)0 - xxh3_avalanche(h128.high64);
  return h128;
}

static inline void xxh3_accumulate_512(uint64_t acc[XXH3_ACC_NB],
                                       const uint8_t* input,
                                       const uint8_t* secret) {
  for (size_t i = 0; i < XXH3_ACC_NB; i++) {
    uint64_t data_val = xxh3_read64le(input + 8 * i);
    uint64_t data_key = data_val ^ xxh3_read64le(secret + 8 * i);
    acc[i ^ 1] += data_val;
    acc[i] += xxh3_mul32to64((uint32_t)data_key, (uint32_t)(data_key >> 32));
  }
}

static inline void xxh3_scramble_acc(uint64_t acc[XXH3_ACC_NB],
                                     const uint8_t* secret) {
  for (size_t i = 0; i < XXH3_ACC_NB; i++) {
    uint64_t key64 = xxh3_read64le(secret + 8 * i);
    uint64_t acc64 = acc[i];
    acc64 = xxh3_xorshift64(acc64, 47);
    acc64 ^= key64;
    acc64 *= XXH3_PRIME32_1;
    acc[i] = acc64;
  }
}

static inline void xxh3_init_custom_secret(
    uint8_t custom[XXH3_SECRET_DEFAULT_SIZE], uint64_t seed) {
  size_t nbRounds = XXH3_SECRET_DEFAULT_SIZE / 16;
  for (size_t i = 0; i < nbRounds; i++) {
    uint64_t lo = xxh3_read64le(xxh3_kSecret + 16 * i) + seed;
    uint64_t hi = xxh3_read64le(xxh3_kSecret + 16 * i + 8) - seed;
    xxh3_write64le(custom + 16 * i, lo);
    xxh3_write64le(custom + 16 * i + 8, hi);
  }
}

static inline uint64_t xxh3_merge_accs(const uint64_t acc[XXH3_ACC_NB],
                                       const uint8_t* secret, uint64_t start) {
  uint64_t result64 = start;
  for (size_t i = 0; i < 4; i++) {
    result64 +=
        xxh3_mul128_fold64(acc[2 * i] ^ xxh3_read64le(secret + 16 * i),
                           acc[2 * i + 1] ^ xxh3_read64le(secret + 16 * i + 8));
  }
  return xxh3_avalanche(result64);
}

static xxh3_u128_t xxh3_hash_long_128b(const uint8_t* input, size_t len,
                                       const uint8_t* secret) {
  uint64_t acc[XXH3_ACC_NB] = {
      XXH3_PRIME32_3, XXH3_PRIME64_1, XXH3_PRIME64_2, XXH3_PRIME64_3,
      XXH3_PRIME64_4, XXH3_PRIME32_2, XXH3_PRIME64_5, XXH3_PRIME32_1,
  };

  size_t nbStripesPerBlock =
      (XXH3_SECRET_DEFAULT_SIZE - XXH3_STRIPE_LEN) / XXH3_SECRET_CONSUME_RATE;
  size_t block_len = XXH3_STRIPE_LEN * nbStripesPerBlock;
  size_t nb_blocks = (len - 1) / block_len;

  for (size_t n = 0; n < nb_blocks; n++) {
    for (size_t s = 0; s < nbStripesPerBlock; s++) {
      xxh3_accumulate_512(acc, input + n * block_len + s * XXH3_STRIPE_LEN,
                          secret + s * XXH3_SECRET_CONSUME_RATE);
    }
    xxh3_scramble_acc(acc, secret + XXH3_SECRET_DEFAULT_SIZE - XXH3_STRIPE_LEN);
  }

  size_t nbStripes = ((len - 1) - (block_len * nb_blocks)) / XXH3_STRIPE_LEN;
  for (size_t s = 0; s < nbStripes; s++) {
    xxh3_accumulate_512(acc,
                        input + nb_blocks * block_len + s * XXH3_STRIPE_LEN,
                        secret + s * XXH3_SECRET_CONSUME_RATE);
  }
  xxh3_accumulate_512(acc, input + len - XXH3_STRIPE_LEN,
                      secret + XXH3_SECRET_DEFAULT_SIZE - XXH3_STRIPE_LEN -
                          XXH3_SECRET_LASTACC_START);

  xxh3_u128_t h128;
  h128.low64 = xxh3_merge_accs(acc, secret + XXH3_SECRET_MERGEACCS_START,
                               (uint64_t)len * XXH3_PRIME64_1);
  h128.high64 = xxh3_merge_accs(acc,
                                secret + XXH3_SECRET_DEFAULT_SIZE -
                                    sizeof(acc) - XXH3_SECRET_MERGEACCS_START,
                                ~((uint64_t)len * XXH3_PRIME64_2));
  return h128;
}

static xxh3_u128_t sk_xxh3_128_bytes(const uint8_t* input, size_t len,
                                     uint64_t seed) {
  if (len <= 16) {
    return xxh3_len_0to16_128b(input, len, xxh3_kSecret, seed);
  }
  if (len <= 128) {
    return xxh3_len_17to128_128b(input, len, xxh3_kSecret, seed);
  }
  if (len <= XXH3_MIDSIZE_MAX) {
    return xxh3_len_129to240_128b(input, len, xxh3_kSecret, seed);
  }
  if (seed == 0) {
    return xxh3_hash_long_128b(input, len, xxh3_kSecret);
  }
  uint8_t custom[XXH3_SECRET_DEFAULT_SIZE];
  xxh3_init_custom_secret(custom, seed);
  return xxh3_hash_long_128b(input, len, custom);
}

static inline SkipUInt128 xxh3_pack_u128(xxh3_u128_t h) {
  return ((SkipUInt128)h.high64 << 64) | (SkipUInt128)h.low64;
}

SkipUInt128 SKIP_xxh3_128_string(char* obj, SkipInt seed) {
  sk_string_t* str = get_sk_string(obj);
  return xxh3_pack_u128(sk_xxh3_128_bytes((const uint8_t*)obj,
                                          (size_t)str->size, (uint64_t)seed));
}

SkipUInt128 SKIP_xxh3_128_combine(SkipInt a_lo, SkipInt a_hi, SkipInt b_lo,
                                  SkipInt b_hi) {
  uint8_t buf[32];
  xxh3_write64le(buf, (uint64_t)a_lo);
  xxh3_write64le(buf + 8, (uint64_t)a_hi);
  xxh3_write64le(buf + 16, (uint64_t)b_lo);
  xxh3_write64le(buf + 24, (uint64_t)b_hi);
  return xxh3_pack_u128(sk_xxh3_128_bytes(buf, sizeof(buf), 0));
}
