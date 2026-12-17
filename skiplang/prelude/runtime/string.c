#include "rapidhash.h"
#include "runtime.h"
#include "ryu/ryu.h"
#include "ryu/ryu_parse.h"

#ifdef SKIP64
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#endif

/*****************************************************************************/
/* String implementation */
/*****************************************************************************/

static void (*sk_string_gc_pin_push_hook)(void) = NULL;
static void (*sk_string_gc_pin_pop_hook)(void) = NULL;

void sk_string_set_gc_pin_hooks(void (*push_fn)(void), void (*pop_fn)(void)) {
  sk_string_gc_pin_push_hook = push_fn;
  sk_string_gc_pin_pop_hook = pop_fn;
}

static inline void sk_string_pin_push(void) {
#ifdef SKIP32
  if (sk_string_gc_pin_push_hook != NULL) sk_string_gc_pin_push_hook();
#endif
}

static inline void sk_string_pin_pop(void) {
#ifdef SKIP32
  if (sk_string_gc_pin_pop_hook != NULL) sk_string_gc_pin_pop_hook();
#endif
}

uint32_t SKIP_is_string(char* obj) {
  if (__builtin_expect(obj == NULL || sk_is_tagged_int(obj), 0)) return 0;
  void** vtable_ptr = container_of(obj, sk_class_inst_t, data)->vtable;
  return (uintptr_t)vtable_ptr & 0x2;
}

void sk_string_set_hash(char* obj) {
  sk_string_t* str = get_sk_string(obj);
  uint64_t h = sk_rapidhash_bytes(str->data, str->size, SK_HASH_SEED);
  // Fold all 64 bits into 32 bits and set bit 1 (SKIP_is_string tag).
  str->hash = ((uint32_t)(h ^ (h >> 32))) | 0x2u;
}

// The size of the represented string, in bytes, excludes nul terminator.
uint32_t SKIP_String_byteSize(char* obj) {
  sk_string_t* str = get_sk_string(obj);
  return str->size;
}

SkipInt SKIP_String_hash(char* obj) {
  sk_string_t* str = get_sk_string(obj);
  return (SkipInt)str->hash;
}

// Maximum byte length of a Skip String (excluding header and NUL terminator).
// Keeps `sk_string_header_size + size + 1` free of uint32_t / 32-bit size_t
// wraparound and keeps `size != (uint32_t)-1` (forwarding sentinel in
// copy/intern).
#define SK_STRING_MAX_BYTES \
  ((uint32_t)(UINT32_MAX - (uint32_t)sk_string_header_size - 1u))

// Allocates and nul-terminates a string (tagged with bit 1 in hash so GC
// immediately recognizes it as a String before `sk_string_set_hash` runs).
char* sk_string_alloc(uint32_t size) {
  if (__builtin_expect(size > SK_STRING_MAX_BYTES, 0)) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  sk_string_t* obj = (sk_string_t*)SKIP_Obstack_alloc(sk_string_header_size +
                                                      (size_t)size + 1);
  obj->size = size;
  obj->hash = 2;
  char* str = &obj->data[0];
  str[size] = '\0';
  return str;
}

char* sk_string_create(const char* buffer, uint32_t size) {
  char* result = sk_string_alloc(size);
  memcpy(result, buffer, size);
  sk_string_set_hash(result);
  return result;
}

char* sk_string_create_pinned(const char* buffer, uint32_t size) {
  sk_string_pin_push();
  char* result = sk_string_create(buffer, size);
  sk_string_pin_pop();
  return result;
}

char* SKIP_String__fromUtf8(char* /* class */, char* array) {
  uint32_t size = SKIP_getArraySize(array);
  sk_string_pin_push();
  char* result = sk_string_create(array, size);
  sk_string_pin_pop();
  return result;
}

uint8_t SKIP_String_getByte(unsigned char* bytes, SkipInt idx) {
  return (uint8_t)bytes[idx];
}

/* Must match the layout of StringIterator in the standard library. */
typedef struct {
  char* string_data;
  SkipInt i;
} sk_StringIterator;

char* SKIP_String_StringIterator__substring(sk_StringIterator* argStart,
                                            sk_StringIterator* argEnd) {
  SkipInt start = argStart->i;
  SkipInt end = argEnd->i;
  SkipInt size = end - start;
  char* buffer = argStart->string_data + start;
  sk_string_pin_push();
  char* result = sk_string_create(buffer, size);
  sk_string_pin_pop();
  return result;
}

unsigned char* SKIP_String__fromChars(const unsigned char* /* dumb */,
                                      unsigned char* src_) {
  uint32_t* src = (uint32_t*)src_;
  uint32_t size = SKIP_getArraySize((char*)src_);
  SkipInt i;
  uint64_t result_size = 0;
  for (i = 0; i < size; i++) {
    uint32_t code = src[i];
    if (code < 0) {
      SKIP_invalid_utf8();
    } else if (code < 0x80) {
      result_size++;
    } else if (code < 0x800) {
      result_size += 2;
    } else if (code < 0x10000) {
      result_size += 3;
    } else if (code < 0x110000) {
      result_size += 4;
    } else {
      SKIP_invalid_utf8();
    }
  }
  if (__builtin_expect(result_size > SK_STRING_MAX_BYTES, 0)) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  sk_string_pin_push();
  unsigned char* result =
      (unsigned char*)sk_string_alloc((uint32_t)result_size);
  sk_string_pin_pop();
  size_t j = 0;
  for (i = 0; i < size; i++) {
    uint32_t code = src[i];
    if (code < 0) {
      SKIP_invalid_utf8();
    } else if (code < 0x80) {
      result[j] = (unsigned char)code;
      j++;
    } else if (code < 0x800) {
      result[j] = (unsigned char)(192 + code / 64);
      j++;
      result[j] = (unsigned char)(128 + code % 64);
      j++;
    } else if (code < 0x10000) {
      result[j] = (unsigned char)(224 + code / 4096);
      j++;
      result[j] = (unsigned char)(128 + code / 64 % 64);
      j++;
      result[j] = (unsigned char)(128 + code % 64);
      j++;
    } else if (code < 0x110000) {
      result[j] = (unsigned char)(240 + code / 262144);
      j++;
      result[j] = (unsigned char)(128 + code / 4096 % 64);
      j++;
      result[j] = (unsigned char)(128 + code / 64 % 64);
      j++;
      result[j] = (unsigned char)(128 + code % 64);
      j++;
    } else {
      SKIP_invalid_utf8();
    }
  }
  sk_string_set_hash((char*)result);
  return result;
}

char* SKIP_String_concat2(char* str1, char* str2) {
  uint32_t size1 = SKIP_String_byteSize(str1);
  uint32_t size2 = SKIP_String_byteSize(str2);
  uint64_t total = (uint64_t)size1 + (uint64_t)size2;
  if (__builtin_expect(total > SK_STRING_MAX_BYTES, 0)) {
    SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
  }
  sk_string_pin_push();
  char* result = sk_string_alloc((uint32_t)total);
  sk_string_pin_pop();
  memcpy(result, (const char*)str1, size1);
  memcpy(result + size1, (const char*)str2, size2);
  sk_string_set_hash(result);
  return result;
}

char* SKIP_String_concatN(char** arr) {
  uint32_t arr_size = SKIP_getArraySize((char*)arr);
  uint64_t byte_size = 0;
  unsigned int i;

  for (i = 0; i < arr_size; i++) {
    uint32_t s = SKIP_String_byteSize(arr[i]);
    if (__builtin_expect(s > SK_STRING_MAX_BYTES - byte_size, 0)) {
      SKIP_throw_cruntime(ERROR_OUT_OF_MEMORY);
    }
    byte_size += s;
  }

  sk_string_pin_push();
  char* result = sk_string_alloc((uint32_t)byte_size);
  sk_string_pin_pop();
  char* buffer = result;

  for (i = 0; i < arr_size; i++) {
    uint32_t str_size = SKIP_String_byteSize(arr[i]);
    memcpy(buffer, (const char*)arr[i], str_size);
    buffer += str_size;
  }

  sk_string_set_hash(result);
  return result;
}

SkipInt SKIP_String_cmp(unsigned char* str1, unsigned char* str2) {
  if (str1 == str2) return 0;
  SkipInt size1 = SKIP_String_byteSize((char*)str1);
  SkipInt size2 = SKIP_String_byteSize((char*)str2);
  SkipInt size = size1 < size2 ? size1 : size2;
#ifdef SKIP64
  int order = memcmp(str1, str2, size);
  if (order != 0) return (SkipInt)order;
#else
  // The wasm runtime's memcmp compares signed chars. Keep unsigned byte
  // ordering here, including for UTF-8 strings.
  for (SkipInt i = 0; i < size; ++i) {
    int order = str1[i] - str2[i];
    if (order != 0) return (SkipInt)order;
  }
#endif
  return size1 < size2 ? (SkipInt)-1 : size1 > size2 ? 1 : 0;
}

/* 8 bytes with all bits set, which is not valid utf8, but is larger than
   any valid utf8 when compared bytewise */
char* SKIP_largest_string() {
  static unsigned char buffer[] = {255, 255, 255, 255, 255, 255, 255, 255};
  return sk_string_create((char*)buffer, 8);
}

/*****************************************************************************/
/* Unsafe char access */
/*****************************************************************************/

void* SKIP_String_unsafeSlice(unsigned char* str, SkipInt n1, SkipInt n2) {
  size_t size = n2 - n1;
  sk_string_pin_push();
  char* result = sk_string_alloc(size);
  sk_string_pin_pop();
  memcpy(result, str + n1, size);
  sk_string_set_hash(result);
  return result;
}

// Copies the UTF-8 bytes of `str` into `dest` (the data pointer of a
// mutable Array<UInt8>) starting at `offset`, as a single memcpy. No bounds
// check: only called via the bounds-checked Sequence.copyStringBytesTo.
// Returns the number of bytes copied (the byte size of str).
SkipInt SKIP_Sequence_unsafeCopyStringBytesTo(char* str, char* dest,
                                              SkipInt offset) {
  sk_string_t* s = get_sk_string(str);
  memcpy(dest + offset, s->data, s->size);
  return (SkipInt)s->size;
}

/**
 * Format any double (including negative values, -0.0, inf, -inf, and nan)
 * using Ryu shortest representation with Skip's formatting conventions:
 *   - Special values: "nan" (sign dropped), "inf", "-inf", "0.0", "-0.0"
 *   - Fixed notation for exponents in [-4, 14]
 *   - Scientific notation otherwise
 *   - Integer-valued floats get ".0" suffix
 *   - Exponent format: e+N, e-0N (single digit), e-NN (multi digit)
 *
 * Uses Ryu's d2s_buffered_n() which has no libc dependency, so this
 * works in both SKIP64 (native) and SKIP32 (WASM).
 */
char* SKIP_Float_toStringShortest(double value) {
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  uint64_t abs_bits = bits & 0x7fffffffffffffffULL;
  int neg = (bits >> 63) != 0;

  if (__builtin_expect(abs_bits >= 0x7ff0000000000000ULL, 0)) {
    if (abs_bits > 0x7ff0000000000000ULL) {
      return sk_string_create("nan", 3);
    }
    return neg ? sk_string_create("-inf", 4) : sk_string_create("inf", 3);
  }
  if (__builtin_expect(abs_bits == 0, 0)) {
    return neg ? sk_string_create("-0.0", 4) : sk_string_create("0.0", 3);
  }

  double abs_val;
  memcpy(&abs_val, &abs_bits, sizeof(abs_val));

  /* Ryu writes d[.ddd]E[-]x, at most 23 characters for positive finite values.
   */
  char ryu[RYU_D2S_BUFFER_SIZE];
  int ryu_len = d2s_buffered_n(abs_val, ryu);

  /* Split it into its significant digits (at most 17) and decimal exponent:
   * abs_val = 0.d1d2... * 10^(exp + 1). */
  char digits[20] = {0};
  int nd = 0;
  int pos = 0;
  for (; pos < ryu_len && ryu[pos] != 'E'; pos++) {
    if (ryu[pos] != '.') digits[nd++] = ryu[pos];
  }
  if (__builtin_expect(nd == 0, 0)) {
    return neg ? sk_string_create("-0.0", 4) : sk_string_create("0.0", 3);
  }
  int exp_neg = (pos + 1 < ryu_len) && (ryu[++pos] == '-');
  int exp = 0;
  for (pos += exp_neg; pos < ryu_len; pos++) exp = exp * 10 + ryu[pos] - '0';
  if (exp_neg) exp = -exp;

  /* At most 24 characters: "-", 17 digits, "." and "e-308" (scientific). */
  char out[64];
  int len = 0;
  if (neg) out[len++] = '-';
  if (exp >= -4 && exp <= 14) {
    /* Fixed notation: emit the digit of weight 10^w for w from the highest
     * (at least 10^0) down to the lowest (at least 10^-1), zero-padded. */
    int lowest = exp - nd + 1 < -1 ? exp - nd + 1 : -1;
    for (int w = exp > 0 ? exp : 0; w >= lowest; w--) {
      int i = exp - w;
      out[len++] = i >= 0 && i < nd ? digits[i] : '0';
      if (w == 0) out[len++] = '.';
    }
  } else {
    /* Scientific notation: d.ddd (or d.0) and e+N, e-0N or e-NN. */
    out[len++] = digits[0];
    out[len++] = '.';
    for (int i = 1; i < nd; i++) out[len++] = digits[i];
    if (nd == 1) out[len++] = '0';
    out[len++] = 'e';
    out[len++] = exp < 0 ? '-' : '+';
    int e = exp < 0 ? -exp : exp;
    if (e >= 100) out[len++] = (char)('0' + e / 100);
    if (e >= 10 || exp < 0) out[len++] = (char)('0' + e / 10 % 10);
    out[len++] = (char)('0' + e % 10);
  }
  return sk_string_create(out, (uint32_t)len);
}

char* SKIP_Float_toString(double origf) {
  return SKIP_Float_toStringShortest(origf);
}

double SKIP_Float_negate(double x) {
  return -x;
}

double SKIP_Float_fromBits(int64_t bits) {
  double d;
  memcpy(&d, &bits, sizeof(d));
  return d;
}

#ifdef SKIP32
// Implemented by the JS host (sk_runtime.ts) with Number(), which is correctly
// rounded for every input.
double SKIP_js_parse_float(char* str);
#endif

double SKIP_String__toFloat_raw(char* str) {
  size_t size = SKIP_String_byteSize((char*)str);
  if (size >= 255) {
    SKIP_throw_cruntime(ERROR_FLOAT_TOO_LARGE);
  }
#ifdef SKIP32
  // WASM has no libc strtod. Ryu's s2d is correctly rounded and avoids a call
  // into JS, but only supports up to 17 significant digits; ask the host for
  // the rest.
  double parsed;
  if (s2d_n(str, (int)size, &parsed) == SUCCESS) {
    return parsed;
  }
  return SKIP_js_parse_float(str);
#else
  // Same primary path as Wasm: Ryu's s2d, which is correctly rounded and
  // locale-independent. Inputs it rejects (more than 17 non-zero digits) go to
  // strtod, which rounds identically, so native and Wasm agree bit for bit.
  double parsed;
  if (s2d_n(str, (int)size, &parsed) == SUCCESS) {
    return parsed;
  }
  char cstr[256];
  memcpy(cstr, str, size);
  cstr[size] = 0;
  // strtod is locale-dependent (a ',' locale would parse "1.5" as 1). The
  // input grammar (validated in String.toFloatOption) uses '.' as the only
  // decimal separator, so rewrite it to the locale's decimal point first.
  char decimal_point = localeconv()->decimal_point[0];
  if (decimal_point != '.') {
    for (size_t i = 0; i < size; i++) {
      if (cstr[i] == '.') {
        cstr[i] = decimal_point;
      }
    }
  }
  return strtod(cstr, NULL);
#endif
}

void* SKIP_Unsafe_string_ptr(char* str, int64_t offset) {
  return str + offset;
}

/*****************************************************************************/
/* Multibyte utf8 string used for testing purposes. */
/*****************************************************************************/

static unsigned int test_utf8_data[] = {
    126, 240, 157, 152, 136, 225, 184, 134, 240, 157, 150, 162, 240,
    157, 149, 175, 217, 164, 225, 184, 158, 212, 141, 208, 157, 199,
    143, 240, 157, 153, 133, 198, 152, 212, 184, 226, 178, 152, 240,
    157, 153, 137, 224, 167, 166, 206, 161, 240, 157, 151, 164, 201,
    140, 240, 157, 147, 162, 200, 154, 208, 166, 240, 157, 146, 177};

static unsigned char string_utf8_buffer[sizeof(test_utf8_data) / sizeof(int)];

char* SKIP_utf8_test_string() {
  unsigned int i;
  for (i = 0; i < sizeof(string_utf8_buffer); i++) {
    string_utf8_buffer[i] = (unsigned char)test_utf8_data[i];
  }
  return sk_string_create((char*)string_utf8_buffer,
                          sizeof(string_utf8_buffer));
}

char* SKIP_invalid_utf8_test_string() {
  int i;
  for (i = 0; i < 2; i++) {
    string_utf8_buffer[i] = (unsigned char)test_utf8_data[i];
  }
  return sk_string_create((char*)string_utf8_buffer, 2);
}
