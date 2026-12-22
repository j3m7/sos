// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/httpd/httpd_path.c: a request's target, the bytes up to the first NUL. Checked: a path that
// is taken has no empty name, none starting with '.', no control character and no '/' at either
// end; the user is one name; and the redirect made from it, or none for
// a query that isn't printable, is printable, stays on this host and
// names the same place again.

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "httpd/httpd_path.h"

static void check_names(const char *s) {
    for (;;) {
        size_t n = strcspn(s, "/");
        if (n == 0 || *s == '.')
            abort();
        for (size_t i = 0; i < n; i++)
            if ((unsigned char)s[i] < ' ' || s[i] == 0x7F)
                abort();
        if (!s[n])
            return;
        s += n + 1;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static httpd_path_t p, again;
    char *target = malloc(size + 1);
    if (!target)
        return 0;
    memcpy(target, data, size);
    target[size] = '\0';
    int st = httpd_path_parse(target, &p);
    if (st && st != 400 && st != 404 && st != 414)
        abort();
    if (st == 0) {
        if (p.path[0])
            check_names(p.path);
        if (p.user[0]) {
            check_names(p.user);
            if (strchr(p.user, '/'))
                abort();
        }
        size_t room = 3 * strlen(target) + 3;
        char *loc = malloc(room);
        if (!loc)
            abort();
        size_t n = httpd_path_location(&p, loc, room);
        bool plain = true;
        for (const char *q = p.query; *q; q++)
            plain = plain && *q > ' ' && *q < 0x7F;
        if ((n != 0) != plain)
            abort();
        if (n && (n != strlen(loc) || loc[0] != '/' || loc[1] == '/'))
            abort();
        for (size_t i = 0; i < n; i++)
            if (loc[i] <= ' ' || loc[i] >= 0x7F)
                abort();
        if (n && (httpd_path_parse(loc, &again) || strcmp(again.user, p.user) ||
            strcmp(again.path, p.path) || !again.dir || strcmp(again.query, p.query)))
            abort();
        free(loc);
    }
    free(target);
    return 0;
}
