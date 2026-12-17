// Native end-to-end test of SKIP_String__toFloat_raw: Ryu s2d_n_size handles
// short, >17-digit, and arbitrarily long (>255-byte) inputs directly with no
// libc strtod or locale dependence.
#define SKIP64 1
#include <assert.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../ryu/d2s.c"
#include "../ryu/s2d.c"
#include "../string.c"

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

// One Skip string: header, then up to 4095 bytes plus a terminator.
static struct {
  sk_string_t header;
  char data[4096];
} input;

static double parse(const char* str) {
  size_t size = strlen(str);
  assert(size < sizeof(input.data));
  memcpy(input.data, str, size);
  input.header.size = (uint32_t)size;
  input.data[size] = '\0';
  return SKIP_String__toFloat_raw(input.data);
}

// Bit-for-bit comparison, so -0.0 is told apart from 0.0.
static void expect(const char* str, double expected) {
  double got = parse(str);
  if (memcmp(&got, &expected, sizeof(double)) != 0) {
    fprintf(stderr, "%s: got %.17g, expected %.17g\n", str, got, expected);
    assert(0);
  }
}

int main(void) {
  // Fast path (up to 17 significant digits).
  expect("0.1", 0.1);
  expect("0.30000000000000004", 0.30000000000000004);
  expect("5.", 5.0);
  expect("0e0", 0.0);
  expect("1e0", 1.0);
  expect("10e-1", 1.0);
  expect("1E5", 100000.0);
  // Correctly rounds to the largest subnormal, not the smallest normal.
  expect("2.2250738585072011e-308", 2.2250738585072009e-308);
  expect("2.2250738585072014e-308", 2.2250738585072014e-308);
  expect("1.7976931348623157e308", 1.7976931348623157e308);
  expect("1.8e308", HUGE_VAL);  // overflows to infinity
  expect("1e-400", 0.0);        // underflows to zero
  expect("5e-324", 5e-324);     // smallest subnormal
  double neg_zero = -0.0;
  expect("-0.0e0", neg_zero);
  expect("-0", neg_zero);

  // >17 significant digits & exact midpoints.
  expect("123456789012345678", 123456789012345680.0);
  expect("0.1000000000000000000000000000001", 0.1);
  expect("99999999999999999999", 1e20);
  // Exact midpoint 2^-1075 (752 significant digits) ties to even -> 0.0;
  // nudged above rounds up to 5e-324.
  expect(
      "2.4703282292062327208828439643411068618252990130716238221279284125033775"
      "363510437593264991818081799618989828234772285886546332835517796989819938"
      "739800539093906315035659515570226392290858392449105184435931802849936536"
      "152500319370457678249219365623669863658480757001585769269903706311928279"
      "558551332927834338409351978015531246597263579574622766465272827220056374"
      "006485499977096599470454020828166226237857393450736339007967761930577506"
      "740176324673600968951340535537458516661134223766678604162159680461914467"
      "291840300530057530849048765391711386591646239524912623653881879636239373"
      "280423891018672348497668235089863388587925628302755995657524455507255189"
      "313690836254779186948667994968324049705821028513185451396213837722826145"
      "437693412532098591327667236328125e-324",
      0.0);
  expect(
      "2.4703282292062327208828439643411068618252990130716238221279284125033775"
      "363510437593264991818081799618989828234772285886546332835517796989819938"
      "739800539093906315035659515570226392290858392449105184435931802849936536"
      "152500319370457678249219365623669863658480757001585769269903706311928279"
      "558551332927834338409351978015531246597263579574622766465272827220056374"
      "006485499977096599470454020828166226237857393450736339007967761930577506"
      "740176324673600968951340535537458516661134223766678604162159680461914467"
      "291840300530057530849048765391711386591646239524912623653881879636239373"
      "280423891018672348497668235089863388587925628302755995657524455507255189"
      "313690836254779186948667994968324049705821028513185451396213837722826145"
      "43769341253209859132766723632812500001e-324",
      5e-324);

  // Inputs >= 255 bytes (previously threw ERROR_FLOAT_TOO_LARGE).
  char long_buf[3500];
  long_buf[0] = '0';
  long_buf[1] = '.';
  memset(long_buf + 2, '0', 3000);
  memcpy(long_buf + 3002, "1e+3001", 8);
  expect(long_buf, 1.0);

  long_buf[0] = '1';
  memset(long_buf + 1, '0', 3000);
  memcpy(long_buf + 3001, "e-3000", 7);
  expect(long_buf, 1.0);

  // Locale independence: '.' is always the decimal separator even under a
  // comma-decimal locale.
  if (setlocale(LC_ALL, "de_DE.UTF-8") != NULL) {
    expect("1.5", 1.5);
    expect("0.1000000000000000000000000000001", 0.1);
  }

  printf("Native String.toFloat_raw matches expected doubles.\n");
  return 0;
}
