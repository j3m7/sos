// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The one locale there is, "C": one byte is a character, and nothing is translated.

#include <errno.h>
#include <string.h>

#include "musl/private/locale_impl.h"

const struct __locale_struct __c_locale;

static int known(const char *name) { return !*name || !strcmp(name, "C") || !strcmp(name, "POSIX"); }

char *setlocale(int category, const char *name) {
    return category < 0 || category > LC_ALL || (name && !known(name)) ? NULL : "C";
}

locale_t newlocale(int mask, const char *name, locale_t base) {
    (void)mask; (void)base;
    if (known(name))
        return C_LOCALE;
    errno = ENOENT;
    return NULL;
}
locale_t uselocale(locale_t to) { (void)to; return LC_GLOBAL_LOCALE; }
locale_t duplocale(locale_t of) { (void)of; return C_LOCALE; }
void freelocale(locale_t of) { (void)of; }
