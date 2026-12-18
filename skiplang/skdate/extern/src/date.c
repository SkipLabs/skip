#include <langinfo.h>
#include <stdint.h>
#include <string.h>

char* sk_string_create(const char* buffer, uint32_t size);

/**
 * Retrieves the local version of variables required for formatting using format
 * specifier.
 * - A => Full weekday name.
 * - a => Abbreviated weekday name.
 * - B => Full month name.
 * - b => Abbreviated month name.
 * - c => Date/Time format string of the locale.
 * - x => Date format string of the locale.
 * - X => Time format string of the locale.
 * - r => AM/PM Time format string of the locale.
 * - p => AM or PM locale string.
 */
char* SKIP_locale(uint32_t code, int32_t value) {
  char c = (char)code;
  const char* locale;
  if (c == 'c') {
    locale = nl_langinfo(D_T_FMT);
  } else if (c == 'x') {
    locale = nl_langinfo(D_FMT);
  } else if (c == 'X') {
    locale = nl_langinfo(T_FMT);
  } else if (c == 'r') {
    locale = nl_langinfo(T_FMT_AMPM);
  } else if (c == 'p' && value == 0) {
    locale = nl_langinfo(AM_STR);
  } else if (c == 'p' && value == 1) {
    locale = nl_langinfo(PM_STR);
  } else if (c == 'A') {
    locale = nl_langinfo(DAY_1 + (value % 7));
  } else if (c == 'a') {
    locale = nl_langinfo(ABDAY_1 + (value % 7));
  } else if (c == 'B') {
    locale = nl_langinfo(MON_1 + ((value - 1) % 12));
  } else if (c == 'b') {
    locale = nl_langinfo(ABMON_1 + ((value - 1) % 12));
  } else {
    char tmp[] = {'%', '%', c, 0};
    locale = tmp;
  }
  return sk_string_create(locale, strlen(locale));
}
