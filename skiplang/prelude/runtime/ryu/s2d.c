// Copyright 2019 Ulf Adams
//
// The contents of this file may be used under the terms of the Apache License,
// Version 2.0.
//
//    (See accompanying file LICENSE-Apache or copy at
//     http://www.apache.org/licenses/LICENSE-2.0)
//
// Alternatively, the contents of this file may be used under the terms of
// the Boost Software License, Version 1.0.
//    (See accompanying file LICENSE-Boost or copy at
//     https://www.boost.org/LICENSE_1_0.txt)
//
// Unless required by applicable law or agreed to in writing, this software
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.

#include <stdbool.h>
#include <stdint.h>
#ifdef SKIP32
// WASM: no libc. memcpy is a compiler builtin; assert is a no-op.
void* memcpy(void*, const void*, unsigned long);
#define assert(x) ((void) 0)
#else
#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#endif

#include "ryu/ryu_parse.h"

#ifdef RYU_DEBUG
#include <inttypes.h>
#include <stdio.h>
#endif

#include "ryu/common.h"
#include "ryu/d2s_intrinsics.h"

#if defined(RYU_OPTIMIZE_SIZE)
#include "ryu/d2s_small_table.h"
#else
#include "ryu/d2s_full_table.h"
#endif

#define DOUBLE_MANTISSA_BITS 52
#define DOUBLE_EXPONENT_BITS 11
#define DOUBLE_EXPONENT_BIAS 1023

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>

static inline uint32_t floor_log2(const uint64_t value) {
  unsigned long index;
  return _BitScanReverse64(&index, value) ? (uint32_t) index : 64;
}

#elif defined(_MSC_VER)
// _BitScanReverse64 does not exist on 32-bit x86 MSVC (issue #242); scan
// the two 32-bit halves separately instead.
#include <intrin.h>

static inline uint32_t floor_log2(const uint64_t value) {
  unsigned long index;
  if ((value >> 32) != 0) {
    return _BitScanReverse(&index, (unsigned long) (value >> 32)) ? 32 + (uint32_t) index : 64;
  }
  return _BitScanReverse(&index, (unsigned long) value) ? (uint32_t) index : 64;
}

#else

static inline uint32_t floor_log2(const uint64_t value) {
  return (uint32_t) (63 - __builtin_clzll(value));
}

#endif

// The max function is already defined on Windows.
static inline int32_t max32(int32_t a, int32_t b) {
  return a < b ? b : a;
}

static inline double int64Bits2Double(uint64_t bits) {
  double f;
  memcpy(&f, &bits, sizeof(double));
  return f;
}

// Cap explicit exponent magnitude well above UINT32_MAX so adding/subtracting
// fractional or integer digit counts never overflows int64_t while preserving
// exact overflow/underflow classification.
#define RYU_MAX_EXPONENT 10000000000LL

// Exact round-to-nearest-even conversion for inputs with >17 significant digits
// whose 17-digit bracket [m10, m10+1] straddles a rounding midpoint.
// Every exact IEEE-754 double midpoint has <= 768 significant decimal digits,
// so 800 digits + a sticky truncation flag preserves exact ties-to-even
// rounding for arbitrarily long inputs with zero heap allocation and no libc.
#define RYU_DECIMAL_MAX_DIGITS 800

typedef struct {
  uint8_t d[RYU_DECIMAL_MAX_DIGITS];
  int32_t nd;
  int32_t dp;
  bool trunc;
} ryu_decimal;

static void ryu_decimal_trim(ryu_decimal* a) {
  while (a->nd > 0 && a->d[a->nd - 1] == 0) {
    a->nd--;
  }
  if (a->nd == 0) {
    a->dp = 0;
  }
}

// Divide a by 2^k (1 <= k <= 59).
static void ryu_decimal_right_shift(ryu_decimal* a, const uint32_t k) {
  int32_t r = 0;
  int32_t w = 0;
  uint64_t n = 0;
  const uint64_t mask = (1ull << k) - 1;

  for (; (n >> k) == 0; r++) {
    if (r >= a->nd) {
      if (n == 0) {
        a->nd = 0;
        a->dp = 0;
        return;
      }
      while ((n >> k) == 0) {
        n *= 10;
        r++;
      }
      break;
    }
    n = n * 10 + a->d[r];
  }
  a->dp -= r - 1;

  for (; r < a->nd; r++) {
    uint64_t q = n >> k;
    a->d[w++] = (uint8_t) q;
    n = (n & mask) * 10 + a->d[r];
  }

  while (n > 0) {
    if (w >= RYU_DECIMAL_MAX_DIGITS) {
      a->trunc = true;
      break;
    }
    uint64_t q = n >> k;
    a->d[w++] = (uint8_t) q;
    n = (n & mask) * 10;
  }
  a->nd = w;
  ryu_decimal_trim(a);
}

// Multiply a by 2^k (1 <= k <= 59).
static void ryu_decimal_left_shift(ryu_decimal* a, const uint32_t k) {
  if (a->nd == 0) {
    return;
  }
  uint8_t rev[RYU_DECIMAL_MAX_DIGITS + 20];
  int32_t n = 0;
  uint64_t carry = 0;
  for (int32_t i = a->nd - 1; i >= 0; i--) {
    uint64_t val = (((uint64_t) a->d[i]) << k) + carry;
    uint64_t q = div10(val);
    rev[n++] = (uint8_t) (val - q * 10);
    carry = q;
  }
  while (carry > 0) {
    uint64_t q = div10(carry);
    rev[n++] = (uint8_t) (carry - q * 10);
    carry = q;
  }
  a->dp += n - a->nd;
  int32_t w = 0;
  for (int32_t i = n - 1; i >= 0; i--) {
    if (w < RYU_DECIMAL_MAX_DIGITS) {
      a->d[w++] = rev[i];
    } else if (rev[i] != 0) {
      a->trunc = true;
    }
  }
  a->nd = w;
  ryu_decimal_trim(a);
}

// Round a (with 0 <= a < 2^54) to the nearest uint64_t, ties to even.
static uint64_t ryu_decimal_round_to_even(const ryu_decimal* a) {
  uint64_t m = 0;
  for (int32_t i = 0; i < a->dp; i++) {
    m = m * 10 + (i < a->nd ? (uint64_t) a->d[i] : 0);
  }
  bool roundUp = false;
  if (a->dp >= 0 && a->dp < a->nd) {
    uint8_t firstFrac = a->d[a->dp];
    if (firstFrac > 5) {
      roundUp = true;
    } else if (firstFrac == 5) {
      // a is trimmed, so a->dp + 1 < a->nd iff a non-zero stored digit follows.
      bool hasMore = a->trunc || (a->dp + 1 < a->nd);
      roundUp = hasMore || ((m & 1) != 0);
    }
  }
  return m + (uint64_t) roundUp;
}

// Exact powers of 10 representable with zero rounding error in IEEE-754 double
// (5^22 < 2^53). Used by Clinger's fast path for significands <= 2^53.
// clang-format off
static const double POW10_EXACT[23] = {
  1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
  1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};
// clang-format on

#if defined(__GNUC__) || defined(__clang__)
#define RYU_NOINLINE __attribute__((noinline))
#else
#define RYU_NOINLINE
#endif

static RYU_NOINLINE uint64_t s2d_decimal_exact(const char* buffer, const size_t len, const bool signedM, const int64_t explicitExp) {
  ryu_decimal a;
  a.nd = 0;
  a.dp = 0;
  a.trunc = false;

  size_t i = 0;
  if (buffer[i] == '-') {
    i++;
  }
  bool sawDot = false;
  int64_t dp64 = 0;
  for (; i < len; i++) {
    char c = buffer[i];
    if (c == '.') {
      sawDot = true;
      continue;
    }
    if (c == 'e' || c == 'E') {
      break;
    }
    uint8_t digit = (uint8_t) (c - '0');
    if (a.nd == 0 && digit == 0) {
      if (sawDot) {
        dp64--;
      }
      continue;
    }
    if (!sawDot) {
      dp64++;
    }
    if (a.nd < RYU_DECIMAL_MAX_DIGITS) {
      a.d[a.nd++] = digit;
    } else if (digit != 0) {
      a.trunc = true;
    }
  }
  ryu_decimal_trim(&a);
  if (a.nd == 0) {
    return ((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS);
  }
  dp64 += explicitExp;
  a.dp = (int32_t) dp64;

  // Scale a into [0.5, 1.0) such that original = a * 2^exp2.
  int32_t exp2 = 0;
  while (a.dp > 0) {
    uint32_t shift;
    if (a.dp >= 20) {
      shift = 59;
    } else if (a.dp == 1) {
      shift = 1;
    } else {
      shift = (uint32_t) (3 * (a.dp - 1));
    }
    ryu_decimal_right_shift(&a, shift);
    exp2 += (int32_t) shift;
  }
  while (a.dp < 0 || (a.dp == 0 && a.d[0] < 5)) {
    uint32_t shift;
    if (a.dp <= -19) {
      shift = 59;
    } else if (a.dp == 0) {
      shift = 1;
    } else {
      shift = (uint32_t) (3 * (-a.dp));
    }
    ryu_decimal_left_shift(&a, shift);
    exp2 -= (int32_t) shift;
  }

  // original = (2 * a) * 2^(exp2 - 1), with 1.0 <= 2 * a < 2.0.
  int32_t biasedExp = exp2 + DOUBLE_EXPONENT_BIAS - 1;
  if (biasedExp >= 0x7ff) {
    return (((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS)) | (0x7ffull << DOUBLE_MANTISSA_BITS);
  }
  int32_t mantShift;
  if (biasedExp <= 0) {
    mantShift = exp2 + DOUBLE_EXPONENT_BIAS - 1 + DOUBLE_MANTISSA_BITS;
    biasedExp = 0;
    if (mantShift < 0) {
      return ((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS);
    }
  } else {
    mantShift = DOUBLE_MANTISSA_BITS + 1;
  }

  if (mantShift > 0) {
    ryu_decimal_left_shift(&a, (uint32_t) mantShift);
  }
  uint64_t ieee_m2 = ryu_decimal_round_to_even(&a);

  if (biasedExp == 0) {
    if (ieee_m2 >= (1ull << DOUBLE_MANTISSA_BITS)) {
      biasedExp = 1;
      ieee_m2 = 0;
    }
  } else {
    if (ieee_m2 >= (1ull << (DOUBLE_MANTISSA_BITS + 1))) {
      ieee_m2 >>= 1;
      biasedExp++;
      if (biasedExp >= 0x7ff) {
        return (((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS)) | (0x7ffull << DOUBLE_MANTISSA_BITS);
      }
    }
    ieee_m2 &= (1ull << DOUBLE_MANTISSA_BITS) - 1;
  }

  return (((((uint64_t) signedM) << DOUBLE_EXPONENT_BITS) | (uint64_t) biasedExp) << DOUBLE_MANTISSA_BITS) | ieee_m2;
}

// Convert m10 * 10^e10 (with 1 <= m10 < 10^17) to its nearest IEEE-754 double bits.
static uint64_t s2d_from_m10(const uint64_t m10, const int m10digits, const int32_t e10, const bool signedM) {
  if (m10digits + e10 <= -324) {
    return ((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS);
  }
  if (m10digits + e10 >= 310) {
    return (((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS)) | (0x7ffull << DOUBLE_MANTISSA_BITS);
  }

  // Convert to binary float m2 * 2^e2, while retaining information about whether the conversion
  // was exact (trailingZeros).
  int32_t e2;
  uint64_t m2;
  bool trailingZeros;
  if (e10 >= 0) {
    // The length of m * 10^e in bits is:
    //   log2(m10 * 10^e10) = log2(m10) + e10 log2(10) = log2(m10) + e10 + e10 * log2(5)
    //
    // We want to compute the DOUBLE_MANTISSA_BITS + 1 top-most bits (+1 for the implicit leading
    // one in IEEE format). We therefore choose a binary output exponent of
    //   log2(m10 * 10^e10) - (DOUBLE_MANTISSA_BITS + 1).
    //
    // We use floor(log2(5^e10)) so that we get at least this many bits; better to
    // have an additional bit than to not have enough bits.
    e2 = (int32_t) floor_log2(m10) + e10 + log2pow5(e10) - (DOUBLE_MANTISSA_BITS + 1);

    // We now compute [m10 * 10^e10 / 2^e2] = [m10 * 5^e10 / 2^(e2-e10)].
    // To that end, we use the DOUBLE_POW5_SPLIT table.
    int j = e2 - e10 - ceil_log2pow5(e10) + DOUBLE_POW5_BITCOUNT;
    assert(j >= 0);
#if defined(RYU_OPTIMIZE_SIZE)
    uint64_t pow5[2];
    double_computePow5(e10, pow5);
    m2 = mulShift64(m10, pow5, j);
#else
    assert(e10 < DOUBLE_POW5_TABLE_SIZE);
    m2 = mulShift64(m10, DOUBLE_POW5_SPLIT[e10], j);
#endif
    // We also compute if the result is exact, i.e.,
    //   [m10 * 10^e10 / 2^e2] == m10 * 10^e10 / 2^e2.
    // This can only be the case if 2^e2 divides m10 * 10^e10, which in turn requires that the
    // largest power of 2 that divides m10 + e10 is greater than e2. If e2 is less than e10, then
    // the result must be exact. Otherwise we use the existing multipleOfPowerOf2 function.
    trailingZeros = e2 < e10 || (e2 - e10 < 64 && multipleOfPowerOf2(m10, (uint32_t) (e2 - e10)));
  } else {
    e2 = (int32_t) floor_log2(m10) + e10 - ceil_log2pow5(-e10) - (DOUBLE_MANTISSA_BITS + 1);
    int j = e2 - e10 + ceil_log2pow5(-e10) - 1 + DOUBLE_POW5_INV_BITCOUNT;
#if defined(RYU_OPTIMIZE_SIZE)
    uint64_t pow5[2];
    double_computeInvPow5(-e10, pow5);
    m2 = mulShift64(m10, pow5, j);
#else
    assert(-e10 < DOUBLE_POW5_INV_TABLE_SIZE);
    m2 = mulShift64(m10, DOUBLE_POW5_INV_SPLIT[-e10], j);
#endif
    trailingZeros = multipleOfPowerOf5(m10, (uint32_t) (-e10));
  }

#ifdef RYU_DEBUG
  printf("m2 * 2^e2 = %" PRIu64 " * 2^%d\n", m2, e2);
#endif

  // Compute the final IEEE exponent.
  uint32_t ieee_e2 = (uint32_t) max32(0, e2 + DOUBLE_EXPONENT_BIAS + (int32_t) floor_log2(m2));

  if (ieee_e2 > 0x7fe) {
    // Final IEEE exponent is larger than the maximum representable; return +/-Infinity.
    return (((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS)) | (0x7ffull << DOUBLE_MANTISSA_BITS);
  }

  // We need to figure out how much we need to shift m2. The tricky part is that we need to take
  // the final IEEE exponent into account, so we need to reverse the bias and also special-case
  // the value 0.
  int32_t shift = (ieee_e2 == 0 ? 1 : (int32_t) ieee_e2) - e2 - DOUBLE_EXPONENT_BIAS - DOUBLE_MANTISSA_BITS;
  assert(shift >= 0);
#ifdef RYU_DEBUG
  printf("ieee_e2 = %d\n", ieee_e2);
  printf("shift = %d\n", shift);
#endif

  // We need to round up if the exact value is more than 0.5 above the value we computed. That's
  // equivalent to checking if the last removed bit was 1 and either the value was not just
  // trailing zeros or the result would otherwise be odd.
  //
  // We need to update trailingZeros given that we have the exact output exponent ieee_e2 now.
  trailingZeros &= (m2 & ((1ull << (shift - 1)) - 1)) == 0;
  uint64_t lastRemovedBit = (m2 >> (shift - 1)) & 1;
  bool roundUp = (lastRemovedBit != 0) && (!trailingZeros || (((m2 >> shift) & 1) != 0));

#ifdef RYU_DEBUG
  printf("roundUp = %d\n", roundUp);
  printf("ieee_m2 = %" PRIu64 "\n", (m2 >> shift) + roundUp);
#endif
  uint64_t ieee_m2 = (m2 >> shift) + roundUp;
  assert(ieee_m2 <= (1ull << (DOUBLE_MANTISSA_BITS + 1)));
  ieee_m2 &= (1ull << DOUBLE_MANTISSA_BITS) - 1;
  if (ieee_m2 == 0 && roundUp) {
    // Due to how the IEEE represents +/-Infinity, we don't need to check for overflow here.
    ieee_e2++;
  }

  return (((((uint64_t) signedM) << DOUBLE_EXPONENT_BITS) | (uint64_t) ieee_e2) << DOUBLE_MANTISSA_BITS) | ieee_m2;
}

// Fast 61-bit conservative bracket for 18-19 digit significands (10^17 <= m10 < 10^19,
// -341 <= e10 <= 308). Returns true and writes *outBits iff [m10, m10 + 1] * 10^e10
// lies strictly inside a single IEEE-754 double rounding interval (no tie possible).
static bool s2d_try_bracket_19(const uint64_t m10, const int32_t e10, const bool signedM, uint64_t* outBits) {
  if (e10 < -(DOUBLE_POW5_INV_TABLE_SIZE - 1) || e10 >= DOUBLE_POW5_TABLE_SIZE) {
    return false;
  }
  const int32_t p = (int32_t) floor_log2(m10); // 56 <= p <= 63
  int32_t e2;
  uint64_t m2_raw;
  // Choose e2 so that 2^61 <= m2_raw < 2^63, which gives j - 64 = p - 1 in [55, 62] (< 64)
  // and keeps m2_hi + half well below 2^64.
  const int32_t j = p + 63;
  if (e10 >= 0) {
    e2 = p + e10 + log2pow5(e10) - 61;
#if defined(RYU_OPTIMIZE_SIZE)
    uint64_t pow5[2];
    double_computePow5(e10, pow5);
    m2_raw = mulShift64(m10, pow5, j);
#else
    m2_raw = mulShift64(m10, DOUBLE_POW5_SPLIT[e10], j);
#endif
  } else {
    e2 = p + e10 - ceil_log2pow5(-e10) - 61;
#if defined(RYU_OPTIMIZE_SIZE)
    uint64_t pow5[2];
    double_computeInvPow5(-e10, pow5);
    m2_raw = mulShift64(m10, pow5, j);
#else
    m2_raw = mulShift64(m10, DOUBLE_POW5_INV_SPLIT[-e10], j);
#endif
  }

  // Exact value V / 2^e2 lies in [m2_lo, m2_hi]:
  // - m10 -> m10 + 1 adds at most (mul >> j) + 1 <= 2^(62 - p) + 1 <= 65.
  // - Table rounding + shift truncation adds at most 1 in either direction.
  const uint64_t delta = (1ull << (63 - p)) + 3;
  const uint64_t m2_lo = (e10 < 0) ? (m2_raw - 1) : m2_raw;
  const uint64_t m2_hi = m2_raw + delta;

  const int32_t exp_lo = e2 + DOUBLE_EXPONENT_BIAS + (int32_t) floor_log2(m2_lo);
  const int32_t exp_hi = e2 + DOUBLE_EXPONENT_BIAS + (int32_t) floor_log2(m2_hi);
  if (exp_lo != exp_hi || exp_lo <= 0 || exp_lo > 0x7fe) {
    return false;
  }

  uint32_t ieee_e2 = (uint32_t) exp_lo;
  const int32_t shift = (int32_t) floor_log2(m2_lo) - DOUBLE_MANTISSA_BITS; // 9 or 10
  const uint64_t half = 1ull << (shift - 1);
  const uint64_t q = (m2_hi + half) >> shift;
  if (((m2_lo + half - 1) >> shift) != q) {
    return false;
  }

  uint64_t ieee_m2 = q;
  if (ieee_m2 >= (1ull << (DOUBLE_MANTISSA_BITS + 1))) {
    ieee_m2 >>= 1;
    ieee_e2++;
    if (ieee_e2 >= 0x7ff) {
      *outBits = (((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS)) | (0x7ffull << DOUBLE_MANTISSA_BITS);
      return true;
    }
  }
  ieee_m2 &= (1ull << DOUBLE_MANTISSA_BITS) - 1;
  *outBits = (((((uint64_t) signedM) << DOUBLE_EXPONENT_BITS) | (uint64_t) ieee_e2) << DOUBLE_MANTISSA_BITS) | ieee_m2;
  return true;
}

enum Status s2d_n_size(const char* buffer, const size_t len, double* result) {
  if (RYU_UNLIKELY(len == 0)) {
    return INPUT_TOO_SHORT;
  }
  size_t i = 0;
  bool signedM = false;
  if (buffer[i] == '-') {
    signedM = true;
    i++;
  }

  uint64_t m10 = 0;
  int m10digits = 0;
  int64_t m10Exp = 0;
  bool hasMantissaDigit = false;
  bool truncatedNonZero = false;

  // Integer part: skip leading zeros, then parse digits in a tight loop.
  while (i < len && buffer[i] == '0') {
    hasMantissaDigit = true;
    i++;
  }
  while (i < len) {
    uint32_t d = (uint32_t) (unsigned char) (buffer[i] - '0');
    if (d > 9) {
      break;
    }
    hasMantissaDigit = true;
    if (RYU_LIKELY(m10digits < 19)) {
      m10 = 10 * m10 + d;
      m10digits++;
    } else {
      if (d != 0) {
        truncatedNonZero = true;
      }
      m10Exp++;
    }
    i++;
  }

  // Optional fractional part.
  if (i < len && buffer[i] == '.') {
    i++;
    if (m10 == 0) {
      size_t zeroStart = i;
      while (i < len && buffer[i] == '0') {
        hasMantissaDigit = true;
        i++;
      }
      m10Exp -= (int64_t) (i - zeroStart);
    }
    size_t fracStart = i;
    while (i < len) {
      uint32_t d = (uint32_t) (unsigned char) (buffer[i] - '0');
      if (d > 9) {
        break;
      }
      hasMantissaDigit = true;
      if (RYU_LIKELY(m10digits < 19)) {
        m10 = 10 * m10 + d;
        m10digits++;
        i++;
      } else {
        m10Exp -= (int64_t) (i - fracStart);
        fracStart = len;
        if (d != 0) {
          truncatedNonZero = true;
        }
        i++;
        while (i < len) {
          uint32_t d2 = (uint32_t) (unsigned char) (buffer[i] - '0');
          if (d2 > 9) {
            break;
          }
          if (d2 != 0) {
            truncatedNonZero = true;
          }
          i++;
        }
        break;
      }
    }
    if (fracStart != len) {
      m10Exp -= (int64_t) (i - fracStart);
    }
  }

  if (RYU_UNLIKELY(!hasMantissaDigit)) {
    return MALFORMED_INPUT;
  }

  // Optional exponent part.
  int64_t explicitExp = 0;
  if (i < len && ((buffer[i] == 'e') || (buffer[i] == 'E'))) {
    i++;
    bool signedE = false;
    if (i < len && ((buffer[i] == '-') || (buffer[i] == '+'))) {
      signedE = buffer[i] == '-';
      i++;
    }
    if (RYU_UNLIKELY(i == len)) {
      return MALFORMED_INPUT;
    }
    for (; i < len; i++) {
      uint32_t d = (uint32_t) (unsigned char) (buffer[i] - '0');
      if (RYU_UNLIKELY(d > 9)) {
        return MALFORMED_INPUT;
      }
      if (RYU_LIKELY(explicitExp < RYU_MAX_EXPONENT)) {
        explicitExp = 10 * explicitExp + d;
      }
    }
    if (signedE) {
      explicitExp = -explicitExp;
    }
  }
  if (RYU_UNLIKELY(i < len)) {
    return MALFORMED_INPUT;
  }

  if (RYU_UNLIKELY(m10 == 0)) {
    *result = signedM ? -0.0 : 0.0;
    return SUCCESS;
  }
  int64_t e10_64 = m10Exp + explicitExp;

#ifdef RYU_DEBUG
  printf("Input=%.*s\n", (int) (len > (size_t) INT_MAX ? (size_t) INT_MAX : len), buffer);
  printf("m10digits = %d\n", m10digits);
  printf("m10 * 10^e10 = %" PRIu64 " * 10^%" PRId64 "\n", m10, e10_64);
#endif

  if (RYU_UNLIKELY(m10digits + e10_64 <= -324)) {
    uint64_t ieee = ((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS);
    *result = int64Bits2Double(ieee);
    return SUCCESS;
  }
  if (RYU_UNLIKELY(m10digits + e10_64 >= 310)) {
    uint64_t ieee = (((uint64_t) signedM) << (DOUBLE_EXPONENT_BITS + DOUBLE_MANTISSA_BITS)) | (0x7ffull << DOUBLE_MANTISSA_BITS);
    *result = int64Bits2Double(ieee);
    return SUCCESS;
  }
  int32_t e10 = (int32_t) e10_64;

  // Clinger's fast path: m10 <= 2^53 and |e10| <= 22 are both exact IEEE-754
  // doubles, so one hardware multiply/divide is correctly rounded.
  if (RYU_LIKELY(!truncatedNonZero && m10 <= (1ull << 53) && e10 >= -22 && e10 <= 22)) {
    double val = (double) m10;
    if (e10 > 0) {
      val *= POW10_EXACT[e10];
    } else if (e10 < 0) {
      val /= POW10_EXACT[-e10];
    }
    *result = signedM ? -val : val;
    return SUCCESS;
  }

  if (RYU_LIKELY(!truncatedNonZero && m10digits <= 17)) {
    *result = int64Bits2Double(s2d_from_m10(m10, m10digits, e10, signedM));
    return SUCCESS;
  }

  // 18-19 digits or truncated >19 digits: try fast 61-bit conservative bracket
  // before falling back to the exact 800-digit decimal shifter.
  uint64_t bits;
  if (RYU_LIKELY(s2d_try_bracket_19(m10, e10, signedM, &bits))) {
    *result = int64Bits2Double(bits);
    return SUCCESS;
  }
  *result = int64Bits2Double(s2d_decimal_exact(buffer, len, signedM, explicitExp));
  return SUCCESS;
}

enum Status s2d_n(const char* buffer, const int len, double* result) {
  if (len <= 0) {
    return INPUT_TOO_SHORT;
  }
  return s2d_n_size(buffer, (size_t) len, result);
}

#ifndef SKIP32
enum Status s2d(const char* buffer, double* result) {
  return s2d_n_size(buffer, strlen(buffer), result);
}
#endif
