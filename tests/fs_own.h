// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For the tests of a module that works as one user (FS_USER, "nobody", unless they say): the
// directories and files the test lays out for it are that user's own, as the firmware's mount
// leaves a user's home and /var/mail/<uid> (docs/design/permissions.md §5). The layout's own
// directories (/var, /var/conf, /sys) stay root's.

#ifndef SOS_TESTS_FS_OWN_H
#define SOS_TESTS_FS_OWN_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fs/fs.h"

// Each path (and no other) given to `uid`, as the system; ends with NULL. A path that isn't
// there is skipped.
static inline void own_paths(uint16_t uid, const char *first, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, first);
    for (const char *p = first; p; p = __builtin_va_arg(ap, const char *))
        (void)fs_set_owner(&FS_SYSTEM, p, uid, uid);
    __builtin_va_end(ap);
}

// `path` and every directory above it that is `top` or below it (top "/": all but the root), given to `uid`: a test's way
// of laying files down where the firmware would have (a user's own tree), whatever made them.
static inline void own_under(uint16_t uid, const char *path, const char *top) {
    char p[256];
    size_t tl = strlen(top);
    if (strlen(path) >= sizeof(p))
        return;
    for (char *e = p + snprintf(p, sizeof(p), "%s", path); e > p; e--) {
        if (*e != '/' && *e != '\0')
            continue;
        char c = *e;
        *e = '\0';
        if (strlen(p) >= tl && !strncmp(p, top, tl) && (tl == 1 || p[tl] == '/' || p[tl] == '\0'))
            (void)fs_set_owner(&FS_SYSTEM, p, uid, uid);
        *e = c;
    }
}

#endif
