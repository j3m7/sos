// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_page.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    char *buf;
    size_t size, len;
    bool overflow;
} out_t;

static void put(out_t *o, const char *s, size_t n) {
    if (o->overflow || n >= o->size - o->len) {
        o->overflow = true;
        return;
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
}

static void text(out_t *o, const char *s) {
    put(o, s, strlen(s));
}

static size_t done(out_t *o) {
    if (o->overflow)
        return 0;
    o->buf[o->len] = '\0';
    return o->len;
}

// How many bytes the UTF-8 character at s takes (RFC 3629: no overlong form, no surrogate, nothing
// past U+10FFFF), or 0 if there is none.
static size_t utf8_char(const char *s) {
    const unsigned char *u = (const unsigned char *)s;
    if (u[0] < 0x80)
        return 1;
    size_t n = u[0] >= 0xC2 && u[0] <= 0xDF ? 2 : (u[0] & 0xF0) == 0xE0 ? 3
               : u[0] >= 0xF0 && u[0] <= 0xF4 ? 4 : 0;
    if (!n)
        return 0;
    unsigned lo = u[0] == 0xE0 ? 0xA0 : u[0] == 0xF0 ? 0x90 : 0x80;
    unsigned hi = u[0] == 0xED ? 0x9F : u[0] == 0xF4 ? 0x8F : 0xBF;
    if (u[1] < lo || u[1] > hi)
        return 0;
    for (size_t i = 2; i < n; i++)
        if ((u[i] & 0xC0) != 0x80)      // the NUL at the end isn't one either
            return 0;
    return n;
}

// Somebody else's text, as text.
static void shown(out_t *o, const char *s) {
    while (*s) {
        size_t n = utf8_char(s);
        switch (*s) {
        case '&': text(o, "&amp;"); break;
        case '<': text(o, "&lt;"); break;
        case '>': text(o, "&gt;"); break;
        case '"': text(o, "&quot;"); break;
        case '\'': text(o, "&#39;"); break;
        default:
            if (n)
                put(o, s, n);
            else
                text(o, "\xEF\xBF\xBD");        // U+FFFD
            break;
        }
        s += n ? n : 1;
    }
}

static void place(out_t *o, const httpd_path_t *p) {
    text(o, "/");
    if (p->user[0]) {
        text(o, "~");
        shown(o, p->user);
        text(o, "/");
    }
    if (p->path[0]) {
        shown(o, p->path);
        text(o, "/");
    }
}

size_t httpd_page_start(const httpd_path_t *p, char *out, size_t size) {
    out_t o = {.buf = out, .size = size, .overflow = !size};
    text(&o, "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\">"
             "<meta name=\"viewport\" content=\"width=device-width\"><title>");
    place(&o, p);
    text(&o, "</title>\n<style>td{padding:0 1em 0 0}td+td{text-align:right}</style></head>\n"
             "<body><h1>");
    place(&o, p);
    text(&o, "</h1>\n");
    if (p->path[0])
        text(&o, "<p><a href=\"../\">../</a></p>\n");
    text(&o, "<table><tbody>\n");
    return done(&o);
}

size_t httpd_page_row(const char *name, bool dir, uint64_t bytes, const char *when, char *out,
                      size_t size) {
    out_t o = {.buf = out, .size = size, .overflow = !size};
    const char *slash = dir ? "/" : "";
    // "./", so that no name is read as a scheme.
    text(&o, "<tr><td><a href=\"./");
    if (!o.overflow) {
        size_t n = httpd_path_encode(name, o.buf + o.len, o.size - o.len);
        o.overflow = !n;
        o.len += n;
    }
    text(&o, slash);
    text(&o, "\">");
    shown(&o, name);
    text(&o, slash);
    text(&o, "</a></td><td>");
    if (!dir) {
        char num[24];
        snprintf(num, sizeof(num), "%llu", (unsigned long long)bytes);
        text(&o, num);
    }
    text(&o, "</td><td>");
    shown(&o, when);
    text(&o, "</td></tr>\n");
    return done(&o);
}

// The order is the card's, which looks like none, and sorting takes memory: the browser does it.
// Directories first. The same text in every page.
static const char SORT[] =
    "<script>\n"
    "const t=document.querySelector('tbody'),n=r=>r.cells[0].textContent,d=r=>n(r).endsWith('/');\n"
    "[...t.rows].sort((a,b)=>d(b)-d(a)||n(a).localeCompare(n(b))).forEach(r=>t.append(r));\n"
    "</script>\n";

size_t httpd_page_end(unsigned rows, unsigned read, char *out, size_t size) {
    out_t o = {.buf = out, .size = size, .overflow = !size};
    text(&o, "</tbody></table>\n");
    if (read) {
        char s[80];
        snprintf(s, sizeof(s), "<p>There is more: only the first %u names were read.</p>\n", read);
        text(&o, s);
    } else if (!rows) {
        text(&o, "<p>Nothing is published here.</p>\n");
    }
    if (rows > 1)
        text(&o, SORT);
    text(&o, "</body></html>\n");
    return done(&o);
}
