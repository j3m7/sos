// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_path.h"

#include <string.h>

static int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// The byte at *s, an escape decoded, and *s moved past it; -1 for what no name may hold. Once
// only: "%252e" gives "%2e", three characters of a name.
static int next_byte(const char **s) {
    unsigned char c = (unsigned char)*(*s)++;
    if (c == '%') {
        int hi = hex_value((*s)[0]);
        int lo = hi < 0 ? -1 : hex_value((*s)[1]);
        if (lo < 0)
            return -1;
        *s += 2;
        c = (unsigned char)(hi * 16 + lo);
        if (c == '/')
            return -1;
    }
    return c < ' ' || c == 0x7F ? -1 : c;
}

int httpd_path_parse(const char *target, httpd_path_t *out) {
    memset(out, 0, sizeof(*out));
    out->query = "";
    if (*target != '/' || strchr(target, '#'))
        return 400;
    const char *end = target + strcspn(target, "?");
    if (*end)
        out->query = end + 1;

    // Every escape first, so that a bad one is a 400 whatever else is wrong. An escape can't run
    // past `end`: a '?' is no hex digit.
    for (const char *s = target; s < end;)
        if (next_byte(&s) < 0)
            return 400;

    size_t len = 0;                     // of out->path
    bool first = true;
    const char *s = target + 1;
    out->dir = true;                    // "/" itself
    while (s < end) {
        // One name, up to a '/' or the end. The first may be a user's.
        const char *look = s;
        bool user = first && next_byte(&look) == '~';
        first = false;
        if (user)
            s = look;
        size_t n = 0;                   // of this name
        while (s < end && *s != '/') {
            char c = (char)next_byte(&s);
            if (n == 0 && c == '.')
                return 404;
            if (user) {
                if (n == CONFIG_USER_NAME_MAX)
                    return 404;         // longer than any user's
                out->user[n++] = c;
                continue;
            }
            if (n == 0 && len) {
                if (len == HTTPD_PATH_MAX)
                    return 414;
                out->path[len++] = '/';
            }
            if (len == HTTPD_PATH_MAX)
                return 414;
            out->path[len++] = c;
            n++;
        }
        if (n == 0)
            return 404;                 // "//", or "/~/"
        out->dir = s < end;
        s++;                            // past the '/'
    }
    return 0;
}

typedef struct {
    char *buf;
    size_t size, len;
    bool overflow;
} out_t;

static void put(out_t *o, char c) {
    if (o->len + 1 >= o->size)
        o->overflow = true;
    else
        o->buf[o->len++] = c;
}

// A path's bytes: '/', letters, digits and "-._" as they are, everything else escaped ('~' too,
// so that only a user's directory starts with a plain one).
static void put_encoded(out_t *o, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            strchr("/-._", c)) {
            put(o, (char)c);
        } else {
            put(o, '%');
            put(o, hex[c >> 4]);
            put(o, hex[c & 15]);
        }
    }
}

size_t httpd_path_encode(const char *s, char *out, size_t size) {
    out_t o = {.buf = out, .size = size};
    put_encoded(&o, s);
    if (o.overflow || !size)
        return 0;
    out[o.len] = '\0';
    return o.len;
}

size_t httpd_path_location(const httpd_path_t *p, char *out, size_t size) {
    out_t o = {.buf = out, .size = size};
    put(&o, '/');
    if (p->user[0]) {
        put(&o, '~');
        put_encoded(&o, p->user);
        put(&o, '/');
    }
    if (p->path[0]) {
        put_encoded(&o, p->path);
        put(&o, '/');
    }
    if (p->query[0]) {
        put(&o, '?');
        for (const char *q = p->query; *q; q++) {
            if (*q <= ' ' || *q >= 0x7F)
                return 0;
            put(&o, *q);
        }
    }
    if (o.overflow || !size)
        return 0;
    out[o.len] = '\0';
    return o.len;
}
