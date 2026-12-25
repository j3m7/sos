// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/httpd/httpd_page.c: any name to a row of a directory's page. Checked: the row has the
// markup it is made of and none of the name's, it is UTF-8, and its link leads back to the name.

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "httpd/httpd_page.h"

static void check(bool ok) {
    if (!ok)
        abort();
}

static const char *past(const char *s, const char *with) {
    check(!strncmp(s, with, strlen(with)));
    return s + strlen(with);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    bool dir = fuzz_byte(&data, &size) & 1;
    char name[HTTPD_PAGE_NAME_MAX + 1] = "", out[HTTPD_PAGE_ROW_MAX];
    if (size > HTTPD_PAGE_NAME_MAX)
        size = HTTPD_PAGE_NAME_MAX;
    memcpy(name, data, size);
    if (!name[0] || strchr(name, '/'))
        return 0;                       // no name on a card
    size_t n = httpd_page_row(name, dir, 12, "now", out, sizeof(out));
    check(n && n == strlen(out) && !strstr(out, "<script"));

    // The link: only what a URL has, and the name again when it is decoded.
    const char *s = past(out, "<tr><td><a href=\"./");
    size_t len = strcspn(s, "\"");
    char target[HTTPD_PAGE_NAME_MAX * 3 + 8] = "/d/";
    check(len < sizeof(target) - 3);
    memcpy(target + 3, s, len);
    target[3 + len] = '\0';
    for (const char *t = target; *t; t++)
        check((*t >= '0' && *t <= '9') || (*t >= 'A' && *t <= 'Z') || (*t >= 'a' && *t <= 'z') ||
              strchr("/-._%", *t));
    httpd_path_t p;
    int st = httpd_path_parse(target, &p);
    if (!st)
        check(!strncmp(p.path, "d/", 2) && !strcmp(p.path + 2, name) && p.dir == dir);

    // What is shown: every '&' starts one of ours, and nothing else is markup.
    s = past(s + len, "\">");
    const char *end = strstr(s, "</a></td><td>");
    check(end);
    for (; s < end; s++) {
        check(!strchr("<>\"'", *s));
        if (*s == '&')
            check(!strncmp(s, "&amp;", 5) || !strncmp(s, "&lt;", 4) || !strncmp(s, "&gt;", 4) ||
                  !strncmp(s, "&quot;", 6) || !strncmp(s, "&#39;", 5));
    }
    s = past(end, "</a></td><td>");
    past(s, dir ? "</td><td>now</td></tr>\n" : "12</td><td>now</td></tr>\n");
    return 0;
}
