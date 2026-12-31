// musl's names for what this library's <time.h> has, and what its files ask of its own (src/include/time.h).
#ifndef MUSL_PRIVATE_TIME_H
#define MUSL_PRIVATE_TIME_H
#include "features.h"
#include <locale.h>
#include_next <time.h>
#define __tm_gmtoff tm_gmtoff
#define __tm_zone tm_zone
hidden char *__asctime_r(const struct tm *, char *);
hidden struct tm *__gmtime_r(const time_t *restrict, struct tm *restrict);
hidden struct tm *__localtime_r(const time_t *restrict, struct tm *restrict);
hidden size_t __strftime_l(char *restrict, size_t, const char *restrict, const struct tm *restrict, locale_t);
#endif
