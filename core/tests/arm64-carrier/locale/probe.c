/* Compile into the GNU module. The GNU owner supplies a live C locale. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <stdlib.h>

#ifndef GW_EXPANDED_LOCALE
#define GW_EXPANDED_LOCALE 0
#endif

/* Some versions of glibc headers select __isoc23_strtol in C23 mode.
 * Exercise the same historical ELF symbol an existing GNU DSO imports. */
extern long parse_long(const char *, char **, int) __asm__("strtol");
extern long parse_c23(const char *, char **, int) __asm__("__isoc23_strtol");

static int check_numbers(int marker) {
  static const char hexadecimal[] = " \t-0x2a!";
  static const char maximum[] = "9223372036854775807";
  static const char minimum[] = "-9223372036854775808";
  static const char overflow[] = "9223372036854775808X";
  static const char underflow[] = "-9223372036854775809Y";
  static const char no_digits[] = " \t-Z";
  static const char binary[] = "0b101x";
  char *end;

  _Static_assert(sizeof(long) == 8, "ELF64 GNU long expected");
  errno = marker;
  if (parse_long(hexadecimal, &end, 0) != -42 || end != hexadecimal + 7 ||
      errno != marker) {
    return __LINE__;
  }
  if (parse_long(maximum, &end, 10) != LONG_MAX || *end || errno != marker ||
      parse_long(minimum, &end, 10) != LONG_MIN || *end || errno != marker) {
    return __LINE__;
  }
  if (parse_long(no_digits, &end, 10) != 0 || end != no_digits ||
      errno != marker) {
    return __LINE__;
  }
  if (parse_long(binary, &end, 0) != 0 || end != binary + 1 ||
      parse_c23(binary, &end, 0) != 5 || end != binary + 5 || errno != marker) {
    return __LINE__;
  }

  if (parse_long(overflow, &end, 10) != LONG_MAX || end != overflow + 19 ||
      errno != ERANGE) {
    return __LINE__;
  }
  errno = marker;
  if (parse_long(underflow, &end, 10) != LONG_MIN || end != underflow + 20 ||
      errno != ERANGE) {
    return __LINE__;
  }
  errno = marker;
  if (parse_long(maximum, &end, 1) != 0 || errno != EINVAL) {
    return __LINE__;
  }
  errno = marker;
  return 0;
}

int gw_locale_probe(void *gnu_locale, int carrier, int errno_marker) {
  locale_t loc = gnu_locale;
  if (!loc || loc == LC_GLOBAL_LOCALE || !errno_marker ||
      uselocale((locale_t)0) != LC_GLOBAL_LOCALE) {
    return __LINE__;
  }

  int error = check_numbers(errno_marker);
  if (error) {
    return error;
  }
  if (carrier && !GW_EXPANDED_LOCALE) {
    if (uselocale(loc) || errno != ENOTSUP ||
        uselocale((locale_t)0) != LC_GLOBAL_LOCALE ||
        uselocale(LC_GLOBAL_LOCALE) != LC_GLOBAL_LOCALE) {
      return __LINE__;
    }
  } else {
    if (uselocale(loc) != LC_GLOBAL_LOCALE || uselocale((locale_t)0) != loc) {
      return __LINE__;
    }
    error = check_numbers(errno_marker);
    if (uselocale(LC_GLOBAL_LOCALE) != loc ||
        uselocale((locale_t)0) != LC_GLOBAL_LOCALE) {
      return __LINE__;
    }
    if (error) {
      return error;
    }
  }
  errno = errno_marker;
  return 0;
}
