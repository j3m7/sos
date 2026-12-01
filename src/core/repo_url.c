// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where the /sys installs fetch from (core/repo_url.h).

#include "core/repo_url.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

bool repo_url(const char *version, const char *path, char *url, size_t cap) {
    if (cap)
        url[0] = '\0';
    if (!version || strlen(version) != 12)
        return false;
    for (const char *p = version; *p; p++)
        if (!isxdigit((unsigned char)*p))
            return false;
    int n = snprintf(url, cap, REPO_RAW_FMT, version, path);
    if (n < 0 || (size_t)n >= cap) {
        if (cap)
            url[0] = '\0';
        return false;
    }
    return true;
}
