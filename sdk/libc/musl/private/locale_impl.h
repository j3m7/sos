// In place of musl's internal/locale_impl.h: there is one locale, "C" (libc/locale.c), and nothing is translated.
#ifndef MUSL_PRIVATE_LOCALE_IMPL_H
#define MUSL_PRIVATE_LOCALE_IMPL_H
#include "features.h"
#include <locale.h>
#include <stdlib.h>
struct __locale_map { char name[8]; };
struct __locale_struct { const struct __locale_map *cat[6]; };
extern hidden const struct __locale_struct __c_locale;
#define C_LOCALE ((locale_t)&__c_locale)
#define CURRENT_LOCALE C_LOCALE
#undef MB_CUR_MAX              // the public one calls a function, which is made of this
#define MB_CUR_MAX 1
#define LCTRANS(message, category, locale) (message)
#endif
