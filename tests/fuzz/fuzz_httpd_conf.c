// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/httpd/httpd_conf.c: a rules file, and after its first NUL a file's name to ask it about.
// Checked: rules that are taken keep to their limits, and what they add to a response is whole
// header lines, printable, without the server's own names.

#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "httpd/httpd_conf.h"

static void check(bool ok) {
    if (!ok)
        abort();
}

static void check_text(const char *s) {
    check(*s);
    for (; *s; s++)
        check(*s >= ' ' && *s <= '~');
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static httpd_conf_t c;
    unsigned line;
    const uint8_t *nul = size ? memchr(data, 0, size) : NULL;
    size_t n = nul ? (size_t)(nul - data) : size;
    // Blocks of their own, so that a read past either end is seen.
    char *text = malloc(n + !n);
    size_t m = nul ? size - n - 1 : 0;
    char *name = malloc(m + !m);
    if (!text || !name)
        abort();
    memcpy(text, data, n);
    if (m)
        memcpy(name, nul + 1, m);
    const char *why = httpd_conf_parse(text, n, &c, &line);
    if (why) {
        check(*why);
        goto out;
    }
    check(c.connections >= HTTPD_CONNS_MIN && c.connections <= HTTPD_CONNS_MAX);
    check(c.used <= sizeof(c.text) && c.types <= HTTPD_CONF_TYPES &&
          c.headers <= HTTPD_CONF_HEADERS && c.hosts <= HTTPD_CONF_HOSTS);
    check(c.userdir[0] && c.userdir[0] != '.' && !strchr(c.userdir, '/'));
    for (unsigned i = 0; i < c.hosts; i++)
        check_text(c.text + c.host[i]);
    const char *type = httpd_conf_type(&c, name, m);
    if (type)
        check_text(type);
    char out_buf[HTTPD_CONF_HEAD_MAX];
    size_t len = httpd_conf_headers(&c, name, m, out_buf, sizeof(out_buf));
    check(len < sizeof(out_buf) && strlen(out_buf) == len);
    bool some = false;
    for (char *s = out_buf; *s;) {
        char *end = strstr(s, "\r\n");
        check(end);
        *end = '\0';
        check_text(s);
        char *colon = strstr(s, ": ");
        check(colon && colon > s && colon[2]);
        *colon = '\0';
        check(httpd_conf_has_header(&c, name, m, s));
        for (char *p = s; *p; p++)
            *p = (char)(*p >= 'A' && *p <= 'Z' ? *p | 0x20 : *p);
        check(strcmp(s, "content-length") && strcmp(s, "connection") && strcmp(s, "location") &&
              strcmp(s, "transfer-encoding") && strcmp(s, "content-type") &&
              strcmp(s, "content-encoding") && strcmp(s, "x-content-type-options"));
        some = true;
        s = end + 2;
    }
    check(some == (len > 0));
out:
    free(text);
    free(name);
    return 0;
}
